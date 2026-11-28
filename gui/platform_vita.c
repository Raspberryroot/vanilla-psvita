#include "platform_vita.h"

#include <pthread.h>
#include <stdatomic.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/display.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/motion.h>
#include <psp2/power.h>
#include <psp2/shellutil.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <vanilla.h>
#include <libavutil/time.h>

#include "config.h"
#include "menu/menu.h"
#include "vita/vita_avcdec.h"
#include "ui/ui_priv.h"
#include "ui/ui_util.h"

// Memory configuration picked up by the VitaSDK runtime. Vanilla needs much
// more heap than the default (SDL_ttf glyph caches, FFmpeg, event buffers),
// and FFmpeg/libvanilla threads need more than the 32KB default stack.
unsigned int _newlib_heap_size_user = 128 * 1024 * 1024;
unsigned int _pthread_stack_default_user = 1 * 1024 * 1024;

#define VITA_DATA_DIR "ux0:data/Vanilla"
#define VITA_LOG_FILE VITA_DATA_DIR "/vanilla.log"

// SDL's touch ID for the Vita's rear touchpad (front is 1)
#define VITA_REAR_TOUCH_ID 2

// How long a "tapped" button (e.g. SELECT -> minus) is held down for
#define TAP_DURATION_MS 80

#define MAX_REAR_FINGERS 8

// Only the top part of the rear touchpad (where the index fingers rest near
// the shoulder buttons) acts as ZL/ZR, so holding the Vita doesn't press
// them by accident. How much is a setting (vpi_config.rear_touch_percent).

static FILE *log_file = NULL;
static SDL_mutex *log_mutex = NULL;

static const char *volatile current_stage = "startup";
static volatile Uint32 frames_presented = 0;
static _Atomic unsigned long long frame_latency_sum_us = 0;
static _Atomic unsigned int frame_latency_count = 0;
static _Atomic unsigned int frame_latency_max_us = 0;
static volatile int watchdog_running = 0;
static pthread_t watchdog_thread;

static int motion_started = 0;
static Uint32 last_power_tick = 0;

static struct {
    int select_held;
    int combo_used;

    // SDL controller buttons whose press we consumed, so we also consume
    // their release
    Uint32 consumed_buttons;

    // Which Vanilla button each consumed SDL button was translated to
    int consumed_mapping[SDL_CONTROLLER_BUTTON_MAX];

    // Pending release for a tapped button
    int tap_button;
    Uint32 tap_release_time;
} combo = {0};

static struct {
    SDL_FingerID id;
    int button;
    int active;
} rear_fingers[MAX_REAR_FINGERS];

static int rear_button_count[2] = {0, 0}; // ZL, ZR

static void log_line(const char *prefix, const char *msg)
{
    if (!log_file) {
        return;
    }

    if (log_mutex) SDL_LockMutex(log_mutex);
    unsigned long long ms = sceKernelGetProcessTimeWide() / 1000;
    fprintf(log_file, "[%6llu.%03llu] %s%s", ms / 1000, ms % 1000, prefix, msg);
    size_t len = strlen(msg);
    if (len == 0 || msg[len - 1] != '\n') {
        fputc('\n', log_file);
    }
    // Writing to the memory card is slow, and libvanilla logs things like
    // lost packets from its network threads. Flush every line during startup
    // (in case of a crash), afterwards the watchdog flushes periodically.
    if (ms < 10000) {
        fflush(log_file);
    }
    if (log_mutex) SDL_UnlockMutex(log_mutex);
}

#ifndef VANILLA_VITA_DEBUG_LOG
static void sdl_log_discard(void *userdata, int category, SDL_LogPriority priority, const char *message)
{
}
#endif

// Captures SDL's own log output too (e.g. renderer errors), not just Vanilla's
static void sdl_log_output(void *userdata, int category, SDL_LogPriority priority, const char *message)
{
    static const char *prefixes[] = {"", "VERBOSE ", "DEBUG ", "", "WARN ", "ERROR ", "CRITICAL "};
    const char *prefix = (priority >= 0 && priority < (int) SDL_arraysize(prefixes)) ? prefixes[priority] : "";
    log_line(category == SDL_LOG_CATEGORY_APPLICATION ? prefix : "SDL ", message);
}


// ---------------------------------------------------------------------------
// Per-frame latency trace, from a frame reaching the frontend to the moment
// the display starts scanning it out:
//
//   arrival -> decode call starts      "decode queue"
//   (frames the decoder held back)     "held in decoder"
//   decode call                        "decode"
//   picture ready -> main loop takes it "wait for main loop"
//   -> SDL_RenderPresent returned      "upload+draw"
//   -> GPU done, buffer handed to display (display queue callback in SDL)
//                                      "GPU+flip queue"
//   -> next vblank, scanout starts     "wait for vblank"
//
// The display callback hook needs our patched SDL (vita/patches); with an
// unpatched SDL the symbols are missing and the last two stages are skipped.
// ---------------------------------------------------------------------------

extern Uint32 SDL_VITA_GXM_present_tag __attribute__((weak));
extern void (*SDL_VITA_GXM_display_hook)(Uint32 tag) __attribute__((weak));

#define TRACE_RING 16

typedef struct {
    int64_t arrival, arrival_input, decode_start, decode_us, picked_up, presented;
    _Atomic long long flipped;
    int in_use;
} frame_trace_t;

static frame_trace_t trace_ring[TRACE_RING];
static unsigned int trace_next = 0;

enum {
    STAGE_QUEUE, STAGE_HELD, STAGE_DECODE, STAGE_WAIT_MAIN, STAGE_DRAW,
    STAGE_GPU, STAGE_VBLANK, STAGE_TOTAL, STAGE_COUNT
};
static const char *const stage_names[STAGE_COUNT] = {
    "decode queue", "held in decoder", "decode", "wait for main loop",
    "upload+draw", "GPU+flip queue", "wait for vblank", "TOTAL arrival to scanout"
};

typedef struct {
    unsigned long long sum[STAGE_COUNT];
    unsigned int max[STAGE_COUNT];
    unsigned int count;
    unsigned int never_shown;
} stage_stats_t;

static stage_stats_t stage_stats;
static pthread_mutex_t stage_mutex = PTHREAD_MUTEX_INITIALIZER;

// Last vblank and the measured refresh period, from vblank_main
static _Atomic long long last_vblank_us = 0;
static _Atomic unsigned int vblank_period_ns = 16683333;
static volatile int vblank_running = 0;
static pthread_t vblank_thread;

static void *vblank_main(void *arg)
{
    sceKernelChangeThreadPriority(sceKernelGetThreadId(), 64);
    long long prev = 0;
    double period_ns = 16683333.0;
    while (vblank_running) {
        sceDisplayWaitVblankStart();
        long long now = av_gettime_relative();
        if (prev) {
            double d = (double) (now - prev) * 1000.0;
            // Ignore missed vblanks (thread didn't get scheduled in time)
            if (d > 15000000.0 && d < 18500000.0) {
                period_ns += (d - period_ns) / 64.0;
                atomic_store(&vblank_period_ns, (unsigned int) period_ns);
            }
        }
        prev = now;
        atomic_store(&last_vblank_us, now);
    }
    return NULL;
}

static void display_hook(Uint32 tag)
{
    if (tag >= 1 && tag <= TRACE_RING) {
        atomic_store(&trace_ring[tag - 1].flipped, (long long) av_gettime_relative());
    }
}

static void add_stage(stage_stats_t *st, int stage, int64_t us)
{
    if (us < 0) us = 0;
    st->sum[stage] += (unsigned long long) us;
    if ((unsigned int) us > st->max[stage]) st->max[stage] = (unsigned int) us;
}

// Main thread: account for frames whose flip has happened
static void process_traces(int64_t now)
{
    long long vblank = atomic_load(&last_vblank_us);
    long long period_us = atomic_load(&vblank_period_ns) / 1000;

    for (int i = 0; i < TRACE_RING; i++) {
        frame_trace_t *t = &trace_ring[i];
        if (!t->in_use) continue;

        long long flipped = atomic_load(&t->flipped);
        if (!flipped) {
            // Never handed to the display (superseded); give up after a while
            if (now - t->presented > 250000) {
                t->in_use = 0;
                pthread_mutex_lock(&stage_mutex);
                stage_stats.never_shown++;
                pthread_mutex_unlock(&stage_mutex);
            }
            continue;
        }

        // Scanout starts at the first vblank after the flip was queued. Wait
        // until we've seen a vblank after it so we can place it exactly.
        if (vblank < flipped || period_us <= 0) {
            if (now - flipped < 100000) continue;
            vblank = flipped; // vblank thread not running; assume immediate
        }
        long long shown = vblank - ((vblank - flipped) / period_us) * period_us;

        pthread_mutex_lock(&stage_mutex);
        stage_stats_t *st = &stage_stats;
        int64_t decoded = t->decode_start + t->decode_us;
        add_stage(st, STAGE_QUEUE, t->decode_start - t->arrival_input);
        add_stage(st, STAGE_HELD, t->arrival_input - t->arrival);
        add_stage(st, STAGE_DECODE, t->decode_us);
        add_stage(st, STAGE_WAIT_MAIN, t->picked_up - decoded);
        add_stage(st, STAGE_DRAW, t->presented - t->picked_up);
        add_stage(st, STAGE_GPU, flipped - t->presented);
        add_stage(st, STAGE_VBLANK, shown - flipped);
        add_stage(st, STAGE_TOTAL, shown - t->arrival);
        st->count++;
        pthread_mutex_unlock(&stage_mutex);

        t->in_use = 0;
    }
}

int vpi_vita_trace_available(void)
{
#ifndef VANILLA_VITA_DEBUG_LOG
    // The latency trace only feeds the log
    return 0;
#endif
    return &SDL_VITA_GXM_present_tag != NULL && &SDL_VITA_GXM_display_hook != NULL;
}

unsigned int vpi_vita_trace_begin_present(const AVFrame *frame, int64_t picked_up)
{
    if (!vpi_vita_trace_available()) {
        return 0;
    }
    SDL_VITA_GXM_display_hook = display_hook;

    if (!frame) {
        SDL_VITA_GXM_present_tag = 0;
        return 0;
    }

    unsigned int idx = trace_next;
    trace_next = (trace_next + 1) % TRACE_RING;
    frame_trace_t *t = &trace_ring[idx];
    if (t->in_use) {
        // Ring wrapped before this one was accounted for
        pthread_mutex_lock(&stage_mutex);
        stage_stats.never_shown++;
        pthread_mutex_unlock(&stage_mutex);
    }
    t->arrival = frame->pts;
    t->arrival_input = frame->best_effort_timestamp;
    t->decode_start = frame->pkt_dts;
    t->decode_us = frame->duration;
    t->picked_up = picked_up;
    t->presented = 0;
    atomic_store(&t->flipped, 0);
    t->in_use = 0;

    SDL_VITA_GXM_present_tag = idx + 1;
    return idx + 1;
}

void vpi_vita_trace_end_present(unsigned int tag)
{
    int64_t now = av_gettime_relative();
    if (tag >= 1 && tag <= TRACE_RING) {
        frame_trace_t *t = &trace_ring[tag - 1];
        t->presented = now;
        t->in_use = 1;
    }
    if (vpi_vita_trace_available()) {
        SDL_VITA_GXM_present_tag = 0;
    }
    process_traces(now);
}

static void log_stage_stats(void)
{
    stage_stats_t st;
    pthread_mutex_lock(&stage_mutex);
    st = stage_stats;
    memset(&stage_stats, 0, sizeof(stage_stats));
    pthread_mutex_unlock(&stage_mutex);

    if (!st.count) return;

    char buf[512];
    size_t len = snprintf(buf, sizeof(buf), "frame trace avg/max ms (%u frames%s):", st.count,
                          st.never_shown ? ", some never shown" : "");
    for (int i = 0; i < STAGE_COUNT && len < sizeof(buf); i++) {
        unsigned long long avg = st.sum[i] / st.count;
        len += snprintf(buf + len, sizeof(buf) - len, "%s %s %llu.%llu/%u.%u",
                        i ? (i == STAGE_TOTAL ? " =" : ",") : "", stage_names[i],
                        avg / 1000, (avg % 1000) / 100, st.max[i] / 1000, (st.max[i] % 1000) / 100);
    }
    log_line("", buf);
}

// Implemented in ui_sdl.c
void vui_sdl_vita_audio_stats(unsigned int *underruns, unsigned int *skips);

static void *watchdog_main(void *arg)
{
    const unsigned int INTERVAL_S = 2;
    Uint32 last_frames = 0;
    unsigned int last_decoded = 0, last_dropped = 0, last_errors = 0;
    unsigned long long last_decode_us = 0;
    unsigned int last_underruns = 0, last_skips = 0;

    while (watchdog_running) {
        sceKernelDelayThread(INTERVAL_S * 1000 * 1000);
        if (!watchdog_running) break;

        Uint32 frames = frames_presented;
        unsigned int decoded, dropped, errors, underruns, skips;
        unsigned long long decode_us;
        vita_avcdec_get_stats(&decoded, &dropped, &errors, &decode_us);
        vui_sdl_vita_audio_stats(&underruns, &skips);

        unsigned int new_decoded = decoded - last_decoded;
        unsigned int new_errors = errors - last_errors;
        unsigned long long avg_decode_us = (new_decoded + new_errors)
            ? (decode_us - last_decode_us) / (new_decoded + new_errors) : 0;

        char buf[384];
        snprintf(buf, sizeof(buf),
                 "heartbeat: render %u fps, decode %u fps (avg %llu.%llu ms, %u dropped, %u errors), "
                 "audio %u underruns %u skips, stage: %s",
                 (unsigned) (frames - last_frames) / INTERVAL_S,
                 new_decoded / INTERVAL_S,
                 avg_decode_us / 1000, (avg_decode_us % 1000) / 100,
                 dropped - last_dropped, new_errors,
                 underruns - last_underruns, skips - last_skips,
                 current_stage);
        log_line("", buf);

        // Network statistics for the video stream
        vanilla_video_stats_t net;
        vanilla_get_video_stats(&net);
        if (net.packets && net.elapsed_ms) {
            unsigned int kbps = (unsigned int) ((unsigned long long) net.bytes * 8 / net.elapsed_ms);
            unsigned int expected = net.packets + net.lost;
            unsigned int loss_permille = expected ? net.lost * 1000 / expected : 0;
            snprintf(buf, sizeof(buf),
                     "network: %u.%u Mbit/s, %u packets/s, loss %u.%u%% (%u lost, %u late), "
                     "queue delay avg %u ms max %u ms, console clock %u.%u%%, "
                     "reorder wait avg %u.%u ms max %u ms",
                     kbps / 1000, (kbps % 1000) / 100,
                     net.packets * 1000 / net.elapsed_ms,
                     loss_permille / 10, loss_permille % 10, net.lost, net.late,
                     net.delay_avg_us / 1000, net.delay_max_us / 1000,
                     net.clock_permille / 10, net.clock_permille % 10,
                     net.reorder_wait_avg_us / 1000, (net.reorder_wait_avg_us % 1000) / 100,
                     net.reorder_wait_max_us / 1000);
            log_line("", buf);

            snprintf(buf, sizeof(buf),
                     "latency chain: frame assembly avg %u.%u ms max %u ms, event queue avg %u.%u ms max %u ms, "
                     "backlog max %u packets %u events, input sent every %u.%u ms (max %u ms)",
                     net.assembly_avg_us / 1000, (net.assembly_avg_us % 1000) / 100, net.assembly_max_us / 1000,
                     net.event_wait_avg_us / 1000, (net.event_wait_avg_us % 1000) / 100, net.event_wait_max_us / 1000,
                     net.packet_backlog_max, net.event_backlog_max,
                     net.input_interval_avg_us / 1000, (net.input_interval_avg_us % 1000) / 100,
                     net.input_interval_max_us / 1000);
            log_line("", buf);
        }

        unsigned int lat_count = atomic_exchange(&frame_latency_count, 0);
        unsigned long long lat_sum = atomic_exchange(&frame_latency_sum_us, 0);
        unsigned int lat_max = atomic_exchange(&frame_latency_max_us, 0);
        if (lat_count && !vpi_vita_trace_available()) {
            snprintf(buf, sizeof(buf), "vita pipeline: frame arrival to on screen avg %llu.%llu ms max %u.%u ms",
                     (lat_sum / lat_count) / 1000, ((lat_sum / lat_count) % 1000) / 100,
                     lat_max / 1000, (lat_max % 1000) / 100);
            log_line("", buf);
        }

        log_stage_stats();

        unsigned int depth_avg_x10, depth_max, no_output, skipped;
        vita_avcdec_get_depth_stats(&depth_avg_x10, &depth_max, &no_output, &skipped);
        unsigned int baseline, paced_ms, resyncs, stop_recovered;
        int stop_mode;
        vita_avcdec_get_backlog_stats(&baseline, &paced_ms, &resyncs, &stop_recovered, &stop_mode);
        if (new_decoded) {
            static const char *const stop_modes[] = { "being tested", "works", "doesn't work" };
            snprintf(buf, sizeof(buf), "decoder holds back avg %u.%u frames (max %u, fresh decoder %u), %u decode calls returned no picture; "
                     "early collection %s (%u frames), bursts spaced out by %u ms total, %u resyncs so far",
                     depth_avg_x10 / 10, depth_avg_x10 % 10, depth_max, baseline, no_output,
                     stop_modes[stop_mode >= 0 && stop_mode <= 2 ? stop_mode : 0], stop_recovered, paced_ms, resyncs);
            log_line("", buf);
        }

        unsigned int busy_ms = vita_avcdec_busy_ms();
        if (busy_ms > 500) {
            snprintf(buf, sizeof(buf), "WARNING: hardware decoder call has not returned for %u ms", busy_ms);
            log_line("", buf);
        }

        if (log_mutex) SDL_LockMutex(log_mutex);
        if (log_file) fflush(log_file);
        if (log_mutex) SDL_UnlockMutex(log_mutex);

        last_frames = frames;
        last_decoded = decoded;
        last_dropped = dropped;
        last_errors = errors;
        last_decode_us = decode_us;
        last_underruns = underruns;
        last_skips = skips;
    }
    return NULL;
}

void vpi_vita_stage(const char *stage, int log)
{
    current_stage = stage;
    if (log) {
        log_line("stage: ", stage);
    }
}

void vpi_vita_frame_presented(void)
{
    frames_presented++;
}

void vpi_vita_record_frame_latency(int64_t us)
{
    if (us < 0) {
        return;
    }
    atomic_fetch_add(&frame_latency_sum_us, (unsigned long long) us);
    atomic_fetch_add(&frame_latency_count, 1);
    unsigned int cur = atomic_load(&frame_latency_max_us);
    while ((unsigned int) us > cur && !atomic_compare_exchange_weak(&frame_latency_max_us, &cur, (unsigned int) us)) {
    }
}

// While streaming, the PS button, quick menu (long press) and power-off menu
// are blocked, exactly as the Vita's PS4 Remote Play does (it calls
// sceShellUtilLock(0xF) when its stream starts). Leaving the app mid-stream
// suspends it, and the stream doesn't survive that reliably.
#define PS_BUTTON_LOCKS (SCE_SHELL_UTIL_LOCK_TYPE_PS_BTN | SCE_SHELL_UTIL_LOCK_TYPE_QUICK_MENU \
                         | SCE_SHELL_UTIL_LOCK_TYPE_POWEROFF_MENU | SCE_SHELL_UTIL_LOCK_TYPE_UNK8)
static int shell_events_ready = 0;
static int ps_button_locked = 0;

static void set_ps_button_locked(int lock)
{
    if (lock == ps_button_locked || !shell_events_ready) {
        return;
    }
    if (lock) {
        if (sceShellUtilLock(PS_BUTTON_LOCKS) >= 0) {
            ps_button_locked = 1;
        }
    } else {
        sceShellUtilUnlock(PS_BUTTON_LOCKS);
        ps_button_locked = 0;
    }
}

void vpi_vita_init(void)
{
    // Run at the Vita's highest standard clock speeds. Decoding is done in
    // hardware, but the UI, networking and audio all benefit.
    scePowerSetArmClockFrequency(444);
    scePowerSetBusClockFrequency(222);
    scePowerSetGpuClockFrequency(222);
    scePowerSetGpuXbarClockFrequency(166);

    // Let the power manager know Wi-Fi is in active use
    scePowerSetUsingWireless(SCE_TRUE);

    // Needed before sceShellUtilLock (PS button lock while streaming)
    shell_events_ready = sceShellUtilInitEvents(0) >= 0;

    sceIoMkdir(VITA_DATA_DIR, 0777);

#ifdef VANILLA_VITA_DEBUG_LOG
    // Diagnostic build: log to ux0:data/Vanilla/vanilla.log, with a watchdog
    // writing statistics every 2 seconds and the per-frame latency trace
    log_mutex = SDL_CreateMutex();
    log_file = fopen(VITA_LOG_FILE, "w");
    if (log_file) {
        setvbuf(log_file, NULL, _IOFBF, 64 * 1024);
    }

    SDL_LogSetOutputFunction(sdl_log_output, NULL);
    SDL_LogSetAllPriority(SDL_LOG_PRIORITY_INFO);
    log_line("", "Vanilla for PS Vita starting");

    watchdog_running = 1;
    if (pthread_create(&watchdog_thread, NULL, watchdog_main, NULL) != 0) {
        watchdog_running = 0;
    }

    vblank_running = 1;
    if (pthread_create(&vblank_thread, NULL, vblank_main, NULL) != 0) {
        vblank_running = 0;
    }
    log_line("", vpi_vita_trace_available() ? "Display timing trace available" : "Display timing trace unavailable (unpatched SDL)");
#else
    // Release build: no log file, no diagnostics threads
    SDL_LogSetOutputFunction(sdl_log_discard, NULL);
#endif

    if (sceMotionStartSampling() >= 0) {
        motion_started = 1;
    }

    memset(rear_fingers, 0, sizeof(rear_fingers));
    for (int i = 0; i < SDL_CONTROLLER_BUTTON_MAX; i++) {
        combo.consumed_mapping[i] = -1;
    }
    combo.tap_button = -1;

    // Only the front touchscreen should behave like a mouse. The rear
    // touchpad is handled separately as ZL/ZR.
    SDL_SetHint(SDL_HINT_VITA_TOUCH_MOUSE_DEVICE, "0");
}

void vpi_vita_quit(void)
{
    log_line("", "Vanilla exiting");
    set_ps_button_locked(0);
    if (watchdog_running) {
        watchdog_running = 0;
        pthread_join(watchdog_thread, NULL);
    }
    if (vblank_running) {
        vblank_running = 0;
        pthread_join(vblank_thread, NULL);
    }

    if (motion_started) {
        sceMotionStopSampling();
        motion_started = 0;
    }

    if (log_file) {
        fclose(log_file);
        log_file = NULL;
    }

    if (log_mutex) {
        SDL_DestroyMutex(log_mutex);
        log_mutex = NULL;
    }
}

void vpi_vita_log_va(const char *fmt, va_list va)
{
#ifndef VANILLA_VITA_DEBUG_LOG
    (void) fmt;
    (void) va;
    return;
#endif
    char buf[1024];
    vsnprintf(buf, sizeof(buf), fmt, va);
    log_line("", buf);
}

static int in_game(vui_context_t *vui)
{
    return vui->game_mode && !vui->show_hud;
}

static void send_button(vui_context_t *vui, int vanilla_btn, int pressed)
{
    if (!pressed) {
        // Always release on the console side, so nothing stays held if the
        // Vanilla menu was opened in the middle of a press
        vanilla_set_button(vanilla_btn, 0);
    }

    if (in_game(vui)) {
        if (pressed) {
            vanilla_set_button(vanilla_btn, INT16_MAX);
        }
    } else if (pressed) {
        vui_process_keydown(vui, vanilla_btn);
    } else {
        vui_process_keyup(vui, vanilla_btn);
    }
}

static void tap_button(vui_context_t *vui, int vanilla_btn)
{
    if (in_game(vui)) {
        // Hold briefly so the console registers it, released in update
        vanilla_set_button(vanilla_btn, INT16_MAX);
        combo.tap_button = vanilla_btn;
        combo.tap_release_time = SDL_GetTicks() + TAP_DURATION_MS;
    } else {
        vui_process_keydown(vui, vanilla_btn);
        vui_process_keyup(vui, vanilla_btn);
    }
}

// With "Swap L/R and ZL/ZR" on, the shoulder buttons are ZL/ZR (in game)
// and the rear touchpad is L/R. The button each press went to is remembered,
// so a release always matches its press even if the setting changes.
static int shoulder_sent[2] = {-1, -1};
static int rear_sent[2] = {VANILLA_BTN_ZL, VANILLA_BTN_ZR};

static int combo_target(int sdl_button)
{
    switch (sdl_button) {
    case SDL_CONTROLLER_BUTTON_Y:             return VANILLA_BTN_HOME; // Triangle
    case SDL_CONTROLLER_BUTTON_X:             return VANILLA_BTN_TV;   // Square
    case SDL_CONTROLLER_BUTTON_LEFTSHOULDER:  return VANILLA_BTN_L3;
    case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER: return VANILLA_BTN_R3;
    }
    return -1;
}

static int handle_controller_button(vui_context_t *vui, const SDL_ControllerButtonEvent *ev)
{
    int button = ev->button;
    int pressed = (ev->state == SDL_PRESSED);

    if (button < 0 || button >= SDL_CONTROLLER_BUTTON_MAX) {
        return 0;
    }

    if (button == SDL_CONTROLLER_BUTTON_BACK) {
        if (pressed) {
            combo.select_held = 1;
            combo.combo_used = 0;
        } else {
            combo.select_held = 0;
            if (!combo.combo_used) {
                // SELECT on its own acts as the GamePad's minus button
                tap_button(vui, VANILLA_BTN_MINUS);
            }
        }
        return 1;
    }

    Uint32 mask = 1u << button;

    if (!pressed && (combo.consumed_buttons & mask)) {
        // Release of a button whose press was part of a combo
        combo.consumed_buttons &= ~mask;
        int target = combo.consumed_mapping[button];
        combo.consumed_mapping[button] = -1;
        if (target >= 0) {
            send_button(vui, target, 0);
        }
        return 1;
    }

    if (pressed && combo.select_held) {
        if (button == SDL_CONTROLLER_BUTTON_START) {
            combo.combo_used = 1;
            combo.consumed_buttons |= mask;
            combo.consumed_mapping[button] = -1;
            vpi_menu_action(vui, VPI_ACTION_ESCAPE);
            return 1;
        }

        int target = combo_target(button);
        if (target >= 0) {
            combo.combo_used = 1;
            combo.consumed_buttons |= mask;
            combo.consumed_mapping[button] = target;
            send_button(vui, target, 1);
            return 1;
        }
    }

    if (button == SDL_CONTROLLER_BUTTON_LEFTSHOULDER || button == SDL_CONTROLLER_BUTTON_RIGHTSHOULDER) {
        int side = (button == SDL_CONTROLLER_BUTTON_RIGHTSHOULDER);
        if (pressed) {
            // Only in game: the menus keep using L/R
            if (vpi_config.swap_shoulders && in_game(vui)) {
                shoulder_sent[side] = side ? VANILLA_BTN_ZR : VANILLA_BTN_ZL;
                send_button(vui, shoulder_sent[side], 1);
                return 1;
            }
        } else if (shoulder_sent[side] >= 0) {
            send_button(vui, shoulder_sent[side], 0);
            shoulder_sent[side] = -1;
            return 1;
        }
    }

    return 0;
}

static void update_rear_button(vui_context_t *vui, int zone, int delta)
{
    int before = rear_button_count[zone];
    rear_button_count[zone] = intmax(0, before + delta);
    int after = rear_button_count[zone];

    if (before == 0 && after > 0) {
        rear_sent[zone] = vpi_config.swap_shoulders
            ? ((zone == 0) ? VANILLA_BTN_L : VANILLA_BTN_R)
            : ((zone == 0) ? VANILLA_BTN_ZL : VANILLA_BTN_ZR);
    }
    int button = rear_sent[zone];
    if (before == 0 && after > 0 && in_game(vui)) {
        vanilla_set_button(button, INT16_MAX);
    } else if (before > 0 && after == 0) {
        // Always send releases (see send_button)
        vanilla_set_button(button, 0);
    }
}

static int handle_rear_touch(vui_context_t *vui, const SDL_TouchFingerEvent *ev)
{
    int slot = -1;
    for (int i = 0; i < MAX_REAR_FINGERS; i++) {
        if (rear_fingers[i].active && rear_fingers[i].id == ev->fingerId) {
            slot = i;
            break;
        }
    }

    if (ev->type == SDL_FINGERUP) {
        if (slot >= 0) {
            if (rear_fingers[slot].button >= 0) update_rear_button(vui, rear_fingers[slot].button, -1);
            rear_fingers[slot].active = 0;
        }
        return 1;
    }

    // Left half of the rear touchpad's top area is ZL, right half is ZR, or
    // L/R with "Swap L/R and ZL/ZR" on (as
    // seen from the front, which is how SDL reports it); the rest does
    // nothing (-1)
    float active_height = vpi_config.rear_touch_percent / 100.0f; // 0 = top edge, 1 = bottom edge
    int zone = (ev->y >= active_height) ? -1 : (ev->x < 0.5f) ? 0 : 1;

    if (slot < 0) {
        for (int i = 0; i < MAX_REAR_FINGERS; i++) {
            if (!rear_fingers[i].active) {
                slot = i;
                break;
            }
        }
        if (slot < 0) {
            return 1;
        }
        rear_fingers[slot].active = 1;
        rear_fingers[slot].id = ev->fingerId;
        rear_fingers[slot].button = zone;
        if (zone >= 0) update_rear_button(vui, zone, 1);
    } else if (rear_fingers[slot].button != zone) {
        // Finger slid across the middle, or into/out of the active area
        if (rear_fingers[slot].button >= 0) update_rear_button(vui, rear_fingers[slot].button, -1);
        rear_fingers[slot].button = zone;
        if (zone >= 0) update_rear_button(vui, zone, 1);
    }

    return 1;
}

int vpi_vita_handle_event(vui_context_t *vui, const SDL_Event *ev)
{
    switch (ev->type) {
    case SDL_CONTROLLERBUTTONDOWN:
    case SDL_CONTROLLERBUTTONUP:
        return handle_controller_button(vui, &ev->cbutton);
    case SDL_FINGERDOWN:
    case SDL_FINGERUP:
    case SDL_FINGERMOTION:
        if (ev->tfinger.touchId == VITA_REAR_TOUCH_ID) {
            return handle_rear_touch(vui, &ev->tfinger);
        }
        break;
    }

    return 0;
}

static void update_motion(vui_context_t *vui)
{
    if (!motion_started || !in_game(vui)) {
        return;
    }

    SceMotionState state;
    if (sceMotionGetState(&state) < 0) {
        return;
    }

    // Convert from the Vita's motion axes to the convention SDL (and
    // therefore the rest of Vanilla) uses: X right, Y up, Z towards player.
    // This is the same remapping Vita Moonlight uses for DS4 emulation.
    static const float GRAVITY = 9.80665f;
    vanilla_set_button(VANILLA_SENSOR_ACCEL_X, pack_float(state.acceleration.x * GRAVITY));
    vanilla_set_button(VANILLA_SENSOR_ACCEL_Y, pack_float(state.acceleration.z * GRAVITY));
    vanilla_set_button(VANILLA_SENSOR_ACCEL_Z, pack_float(-state.acceleration.y * GRAVITY));
    // Pitch sign checked on hardware too: tilting up/down was inverted with +x
    vanilla_set_button(VANILLA_SENSOR_GYRO_PITCH, pack_float(-state.angularVelocity.x));
    // Yaw/roll signs checked on hardware: turning the Vita left/right (about
    // its long, upright axis while holding it in front of you) was mirrored
    // with -y.
    vanilla_set_button(VANILLA_SENSOR_GYRO_YAW, pack_float(state.angularVelocity.z));
    vanilla_set_button(VANILLA_SENSOR_GYRO_ROLL, pack_float(state.angularVelocity.y));
}

void vpi_vita_update(vui_context_t *vui)
{
    Uint32 now = SDL_GetTicks();

    // Release tapped buttons
    if (combo.tap_button >= 0 && SDL_TICKS_PASSED(now, combo.tap_release_time)) {
        vanilla_set_button(combo.tap_button, 0);
        combo.tap_button = -1;
    }

    // Keep the Vita from dimming or sleeping while the user is playing with
    // only touch/motion input
    if (vui->game_mode && SDL_TICKS_PASSED(now, last_power_tick + 1000)) {
        sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DISABLE_AUTO_SUSPEND);
        sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DISABLE_OLED_DIMMING);
        last_power_tick = now;
    }

    set_ps_button_locked(vui->game_mode && vpi_config.lock_ps_button);

    update_motion(vui);
}
