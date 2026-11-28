#include "vita_avcdec.h"

#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/videodec.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "platform.h"

#include <libavutil/time.h>
#include <stdio.h>

// Wii U gamepad stream is 854x480, coded as 54x30 macroblocks (864x480)
#define GAMEPAD_WIDTH    854
#define GAMEPAD_HEIGHT   480
#define CODED_WIDTH      864
#define CODED_HEIGHT     480

// The decoder holds back (roughly) numOfRefFrames + 1 pictures before
// returning them, so ask for as few as the stream needs: libvanilla's SPS
// declares max_num_ref_frames = 1. If a setting turns out not to work,
// escalate to the next one.
//
// First try the "non-game app" variants of the setup functions. The Vita
// system software uses these for its own apps (e.g. Remote Play), and the
// low-delay mode setting is named after them, so it may only take effect for
// decoders created this way. They live in the same system library as the
// regular functions; if they fail, we use the regular ones.
typedef struct {
    int nongame;
    unsigned int refs;
    int async;
} decoder_option_t;
//
// Tested on hardware: the non-game app setup alone, or 0 reference frames,
// change nothing (the decoder still holds 3 pictures).
//
// The Vita's own PS4 Remote Play client (gaikai-player.suprx) does it
// differently, so that's tried first:
//  - sceVideodecSetConfig(codec, 2), then low-delay mode 6 (not 0, which
//    Vita Moonlight uses), then the non-game app init/query/create;
//  - decoding with the asynchronous API: sceAvcdecDecodeAuNongameapp submits
//    an access unit, sceAvcdecDecodeGetPictureNongameapp fetches finished
//    pictures separately (both take a pointer to a timeout in microseconds;
//    Remote Play uses 2 ms and 500 ms). Fetching doesn't need new input, so
//    pictures can be collected as soon as they're done.
// If that fails, fall back to the regular setup that's known to work.
static const decoder_option_t DECODER_OPTIONS[] = {
    {1, 1, 1}, {0, 1, 0}, {0, 2, 0}, {0, 4, 0}
};
#define REF_FRAME_OPTION_COUNT (sizeof(DECODER_OPTIONS) / sizeof(DECODER_OPTIONS[0]))
static int using_nongame = 0;
static int using_async = 0;

// Asynchronous decoding API (SceVideodecAsyncUser, see
// vita/SceVideodecLowDelay.yml). Signatures from how Remote Play calls them.
int sceAvcdecDecodeAuNongameapp(const SceAvcdecCtrl *decoder, const SceAvcdecAu *au, int *timeout_us);
int sceAvcdecDecodeGetPictureNongameapp(const SceAvcdecCtrl *decoder, SceAvcdecArrayPicture *array_picture, int *timeout_us);
int sceVideodecSetConfig(SceVideodecType codec, int config);
#define REMOTE_PLAY_LOW_DELAY_MODE 6
#define ASYNC_SUBMIT_TIMEOUT_US    2000
// How long to wait for this frame's picture after submitting it
#define ASYNC_PICTURE_WAIT_US      20000
// How long to wait for further pictures when catching up
#define ASYNC_DRAIN_WAIT_US        1000
static unsigned int async_logged = 0;
static _Atomic unsigned int stat_async_drained = 0;

// Exists while we're trying the non-game app setup for the first time; removed
// once a picture has been decoded that way (or the setup failed cleanly)
#define NONGAME_MARKER "ux0:data/Vanilla/nongame_decoder_trial"
static int nongame_marker_pending = 0;

static void clear_nongame_marker(void)
{
    if (nongame_marker_pending) {
        remove(NONGAME_MARKER);
        nongame_marker_pending = 0;
    }
}

// Same signatures as the regular functions (exported by SceVideodecUser,
// see vita-headers' db)
int sceVideodecInitLibraryNongameapp(SceVideodecType codec, const SceVideodecQueryInitInfoHwAvcdec *initInfo);
int sceAvcdecQueryDecoderMemSizeNongameapp(SceVideodecType codec, const SceAvcdecQueryDecoderInfo *query, SceAvcdecDecoderInfo *decoderInfo);
int sceAvcdecCreateDecoderNongameapp(SceVideodecType codec, SceAvcdecCtrl *decoder, const SceAvcdecQueryDecoderInfo *query);

static int create_decoder(SceAvcdecCtrl *d, const SceAvcdecQueryDecoderInfo *q)
{
    return using_nongame
        ? sceAvcdecCreateDecoderNongameapp(SCE_VIDEODEC_TYPE_HW_AVCDEC, d, q)
        : sceAvcdecCreateDecoder(SCE_VIDEODEC_TYPE_HW_AVCDEC, d, q);
}
static unsigned int ref_option = 0;
// Pictures decoded since the current setup was opened. A setup that has
// worked isn't the cause of later errors (e.g. after the app was in the
// background), so it's kept instead of escalating to a slower one.
static unsigned int decoded_since_open = 0;
// Last attempt to bring a closed decoder back (rate limit)
static int64_t last_recover_attempt_us = 0;
static int64_t now_us(void);

// We only ever let the decoder return one picture per call: the Vita's
// decoder rejects anything else with SCE_AVCDEC_ERROR_INVALID_PARAM (seen
// on real hardware).

// Input buffers get a little zero padding after the bitstream
#define ES_PADDING       64

// NV12 output: full-resolution Y plane followed by the interleaved UV plane
#define PICTURE_SIZE     (CODED_WIDTH * CODED_HEIGHT * 3 / 2)

// Decoded pictures are handed to the renderer without copying them, so we
// need several: one being decoded, one waiting to be displayed and one the
// renderer is still holding. One extra for safety.
#define OUTPUT_SLOTS     4

#define ALIGN(x, a)      (((x) + ((a) - 1)) & ~((a) - 1))

// Not in VitaSDK's headers under the right library, see
// vita/SceVideodecLowDelay.yml. Imported weakly.
int sceAvcdecSetLowDelayModeNongameapp(SceVideodecType codec, int mode);
#define SCE_AVCDEC_DELAY_MODE_LOW 0

// Arrival times of recently fed access units, indexed by their sequence
// number (which we pass to the decoder as the PTS)
#define ARRIVAL_HISTORY 128
#define SLOT_STRIDE      ALIGN(PICTURE_SIZE, 256 * 1024)

static SceAvcdecCtrl decoder;
static SceUID decoder_mem_uid = -1;
static SceUID picture_mem_uid = -1;
static uint8_t *picture_mem = NULL;
static uint8_t *es_buffer = NULL;
static size_t es_buffer_size = 0;
static int library_initialized = 0;
static int decoder_created = 0;
static SceAvcdecQueryDecoderInfo decoder_query;

// When the current sceAvcdecDecode call started (0 = not decoding)
static _Atomic unsigned long long decode_started_us = 0;

// Bit N set = slot N is referenced by an AVFrame somewhere in Vanilla
static _Atomic unsigned int busy_slots = 0;

// Statistics for the diagnostic log
static _Atomic unsigned int stat_decoded = 0;
static _Atomic unsigned int stat_dropped = 0;
static _Atomic unsigned int stat_errors = 0;
static _Atomic unsigned long long stat_decode_us = 0;
static _Atomic unsigned int stat_depth_sum = 0;
static _Atomic unsigned int stat_depth_count = 0;
static _Atomic unsigned int stat_depth_max = 0;
static _Atomic unsigned int stat_no_output = 0;
static _Atomic unsigned int stat_skipped = 0;

static uint32_t au_sequence = 0;
static int64_t au_arrival[ARRIVAL_HISTORY];

// Backlog handling and tracing (see "Backlog handling" below)
// Never call the decoder sooner than this after the previous call. User logs
// show that calls in quick succession (a burst of frames after a network
// hiccup) are when the decoder "skips" a picture and from then on holds one
// more frame back for good. Bursts get spread out a little instead.
#define MIN_CALL_SPACING_US  11000
#define RESYNC_AFTER_US      500000
#define RESYNC_MIN_GAP_US    5000000
#define BASELINE_START_CALL  10
#define BASELINE_END_CALL    60

// Fed access units that haven't produced a picture yet
static unsigned int held_pictures = 0;
static int64_t held_since_us = 0;
static int64_t last_resync_us = 0;
static _Atomic int resync_wanted = 0;
static int resync_useless = 0;
// How many pictures a fresh decoder holds once settled (the lowest we can
// get back to by resyncing); measured over calls BASELINE_START_CALL to
// BASELINE_END_CALL after creating the decoder
static unsigned int baseline_held = 0;
static unsigned int calls_since_create = 0;
static unsigned int held_before_resync = 0;
static int have_resynced = 0;

// Collecting held pictures with sceAvcdecDecodeStop (see collect_with_stop)
enum { STOP_UNTESTED, STOP_WORKS, STOP_BROKEN };
// Disabled: tested on hardware, after sceAvcdecDecodeStop the decoder returns
// the frame (only if it's an IDR frame), but then silently ignores every
// non-IDR frame until the next IDR, i.e. Stop really ends the stream.
static int stop_state = STOP_BROKEN;
static unsigned int stop_noop_calls = 0;
static unsigned int calls_since_first_stop = 0;
static int stop_used = 0;
static _Atomic unsigned int stat_stop_recovered = 0;
#define STOP_VERIFY_CALLS   60
#define STOP_GIVE_UP_NOOPS  30

static _Atomic unsigned int stat_resyncs = 0;
static _Atomic unsigned long long stat_paced_us = 0;

// Detailed per-call trace for the first calls after (re)creating the decoder,
// and for unusual calls, so the log shows exactly what the decoder does
#define TRACE_CALLS_AFTER_CREATE 6
#define TRACE_UNUSUAL_MAX        60
static int trace_calls_left = TRACE_CALLS_AFTER_CREATE;
static unsigned int trace_unusual_count = 0;
static int64_t last_decode_us = 0;

static SceUID alloc_phycont(const char *name, size_t size, void **base)
{
    SceUID uid = sceKernelAllocMemBlock(name, SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW, ALIGN(size, 1024 * 1024), NULL);
    if (uid < 0) {
        return uid;
    }

    int ret = sceKernelGetMemBlockBase(uid, base);
    if (ret < 0) {
        sceKernelFreeMemBlock(uid);
        return ret;
    }

    return uid;
}

static int open_with_option(const decoder_option_t *opt)
{
    unsigned int refs = opt->refs;
    using_nongame = opt->nongame;
    using_async = opt->async;
    async_logged = 0;
    int ret;

    SceVideodecQueryInitInfoHwAvcdec init;
    memset(&init, 0, sizeof(init));
    init.size = sizeof(init);
    init.horizontal = CODED_WIDTH;
    init.vertical = CODED_HEIGHT;
    init.numOfRefFrames = refs;
    init.numOfStreams = 1;

    // Ask the decoder to hand pictures back as soon as possible instead of
    // buffering a few. Remote Play also sets config 2 first and uses mode 6;
    // the regular path keeps what's been tested (mode 0, as Vita Moonlight).
    if (using_async) {
        int cfg = sceVideodecSetConfig(SCE_VIDEODEC_TYPE_HW_AVCDEC, 2);
        vpilog("sceVideodecSetConfig(2): 0x%08X\n", cfg);
    }
    int low_delay_mode = using_async ? REMOTE_PLAY_LOW_DELAY_MODE : SCE_AVCDEC_DELAY_MODE_LOW;
    int low_delay = sceAvcdecSetLowDelayModeNongameapp(SCE_VIDEODEC_TYPE_HW_AVCDEC, low_delay_mode);
    vpilog("Decoder low-delay mode %d: %s (0x%08X)\n", low_delay_mode, low_delay >= 0 ? "enabled" : "unavailable", low_delay);

    ret = using_nongame
        ? sceVideodecInitLibraryNongameapp(SCE_VIDEODEC_TYPE_HW_AVCDEC, &init)
        : sceVideodecInitLibrary(SCE_VIDEODEC_TYPE_HW_AVCDEC, &init);
    if (ret < 0) {
        vpilog("sceVideodecInitLibrary%s failed: 0x%08X\n", using_nongame ? "Nongameapp" : "", ret);
        goto fail;
    }
    library_initialized = 1;

    SceAvcdecQueryDecoderInfo query;
    memset(&query, 0, sizeof(query));
    query.horizontal = init.horizontal;
    query.vertical = init.vertical;
    query.numOfRefFrames = init.numOfRefFrames;

    SceAvcdecDecoderInfo info;
    memset(&info, 0, sizeof(info));
    // Some firmware may only honour the low-delay mode once the library
    // is up, so set it again (harmless if it already applied). Remote Play
    // sets it once, before everything else, so don't touch it there.
    if (!using_async) {
        sceAvcdecSetLowDelayModeNongameapp(SCE_VIDEODEC_TYPE_HW_AVCDEC, SCE_AVCDEC_DELAY_MODE_LOW);
    }

    ret = using_nongame
        ? sceAvcdecQueryDecoderMemSizeNongameapp(SCE_VIDEODEC_TYPE_HW_AVCDEC, &query, &info)
        : sceAvcdecQueryDecoderMemSize(SCE_VIDEODEC_TYPE_HW_AVCDEC, &query, &info);
    if (ret < 0) {
        vpilog("sceAvcdecQueryDecoderMemSize%s failed: 0x%08X\n", using_nongame ? "Nongameapp" : "", ret);
        goto fail;
    }

    memset(&decoder, 0, sizeof(decoder));
    decoder_mem_uid = alloc_phycont("vanilla_avcdec", info.frameMemSize, &decoder.frameBuf.pBuf);
    if (decoder_mem_uid < 0) {
        ret = decoder_mem_uid;
        vpilog("Failed to allocate %u bytes of decoder memory: 0x%08X\n", info.frameMemSize, ret);
        goto fail;
    }
    decoder.frameBuf.size = ALIGN(info.frameMemSize, 1024 * 1024);

    ret = create_decoder(&decoder, &query);
    if (ret < 0) {
        vpilog("sceAvcdecCreateDecoder%s failed: 0x%08X\n", using_nongame ? "Nongameapp" : "", ret);
        goto fail;
    }
    decoder_created = 1;
    decoder_query = query;
    decoded_since_open = 0;
    held_pictures = 0;
    held_since_us = 0;
    calls_since_create = 0;
    trace_calls_left = TRACE_CALLS_AFTER_CREATE;

    // Output memory may still be around from the previous session (see
    // vita_avcdec_close), in which case it's reused as-is
    if (picture_mem_uid < 0) {
        picture_mem_uid = alloc_phycont("vanilla_avcdec_out", SLOT_STRIDE * OUTPUT_SLOTS, (void **) &picture_mem);
        if (picture_mem_uid < 0) {
            ret = picture_mem_uid;
            vpilog("Failed to allocate decoder output memory: 0x%08X\n", ret);
            goto fail;
        }
    }

    vpilog("Vita hardware decoder ready (%s setup%s, %ux%u, %u reference frames, %u bytes frame memory, %d output slots)\n",
           using_nongame ? "non-game app" : "regular", using_async ? ", asynchronous decoding like Remote Play" : "", CODED_WIDTH, CODED_HEIGHT, refs, info.frameMemSize, OUTPUT_SLOTS);

    return 0;

fail:
    vita_avcdec_close();
    return ret < 0 ? ret : -1;
}

int vita_avcdec_open(void)
{
    vita_avcdec_close();

    int ret = -1;
    for (; ref_option < REF_FRAME_OPTION_COUNT; ref_option++) {
        const decoder_option_t *opt = &DECODER_OPTIONS[ref_option];
        if (opt->nongame) {
            // These functions are undocumented. If the app crashed while
            // trying them last time, the marker file is still there: skip.
            FILE *marker = fopen(NONGAME_MARKER, "rb");
            if (marker) {
                fclose(marker);
                vpilog("Skipping non-game app decoder setup (it crashed last time; delete %s to retry)\n", NONGAME_MARKER);
                continue;
            }
            marker = fopen(NONGAME_MARKER, "wb");
            if (marker) {
                fclose(marker);
            }
            nongame_marker_pending = 1;
        }
        ret = open_with_option(opt);
        if (ret == 0) {
            return 0;
        }
        if (opt->nongame) {
            clear_nongame_marker();
        }
        vpilog("Decoder setup (%s, %u reference frames) failed (0x%08X)\n",
               opt->nongame ? "non-game app" : "regular", opt->refs, ret);
    }

    // Nothing worked; start from the beginning next time
    ref_option = 0;
    return ret;
}

unsigned int vita_avcdec_errors_before_escalate(void)
{
    // The 0-reference-frame setting is an experiment: give up on it quickly
    return ref_option < REF_FRAME_OPTION_COUNT
        && (DECODER_OPTIONS[ref_option].refs == 0 || DECODER_OPTIONS[ref_option].async) ? 2 : 10;
}

int vita_avcdec_escalate(void)
{
    if (decoded_since_open > 0) {
        // This setup has decoded fine before, so the errors are temporary
        // (e.g. right after the app was in the background): keep it
        vpilog("Decoder errors with a setup that worked before, restarting it instead of changing it\n");
        return vita_avcdec_reset();
    }
    if (ref_option + 1 >= REF_FRAME_OPTION_COUNT) {
        return -1;
    }
    ref_option++;
    clear_nongame_marker();
    vpilog("Decoder keeps failing, retrying with %s setup and %u reference frames\n",
           DECODER_OPTIONS[ref_option].nongame ? "non-game app" : "regular", DECODER_OPTIONS[ref_option].refs);
    return vita_avcdec_open();
}

static void release_slot(void *opaque, uint8_t *data)
{
    unsigned int bit = 1u << (unsigned int) (uintptr_t) opaque;
    atomic_fetch_and(&busy_slots, ~bit);
}

// ---------------------------------------------------------------------------
// Backlog handling
//
// The Vita's decoder holds a fixed number of pictures back before returning
// them (3 for a fresh decoder with our settings) and returns at most one per
// call. Now and then a call returns nothing, mostly when calls come in quick
// succession after a network hiccup, and from then on it holds one more for
// good: 16.7 ms more delay each time. It only releases pictures when given
// new ones; neither picture-less input nor extra filler pictures get them
// out (tested on hardware). So we:
//  1. space calls out a little so bursts are less likely to cause this, and
//  2. if it does happen, ask the Wii U for an IDR frame and start a fresh
//     decoder on it ("resync"), which gets back down to the baseline.
// ---------------------------------------------------------------------------


static int64_t now_us(void)
{
    return av_gettime_relative();
}

static void describe_nals(const uint8_t *data, size_t size, char *out, size_t out_size)
{
    // List the NAL unit types in an Annex B buffer, e.g. "7,8,5x3"
    int types[16];
    int counts[16];
    int n = 0;
    out[0] = 0;
    for (size_t i = 0; i + 3 < size; i++) {
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
            int t = data[i + 3] & 0x1F;
            if (n > 0 && types[n - 1] == t) {
                counts[n - 1]++;
            } else if (n < 16) {
                types[n] = t;
                counts[n] = 1;
                n++;
            }
            i += 3;
        }
    }
    size_t len = 0;
    for (int i = 0; i < n && len < out_size; i++) {
        if (counts[i] > 1) {
            len += snprintf(out + len, out_size - len, "%s%dx%d", i ? "," : "", types[i], counts[i]);
        } else {
            len += snprintf(out + len, out_size - len, "%s%d", i ? "," : "", types[i]);
        }
    }
}

static void fill_picture(SceAvcdecPicture *p, int slot)
{
    uint8_t *slot_mem = picture_mem + slot * SLOT_STRIDE;
    memset(p, 0, sizeof(*p));
    p->size = sizeof(*p);
    p->frame.pixelType = SCE_AVCDEC_PIXELFORMAT_YUV420_PACKED_RASTER;
    p->frame.framePitch = CODED_WIDTH;
    p->frame.frameWidth = CODED_WIDTH;
    p->frame.frameHeight = CODED_HEIGHT;
    p->frame.pPicture[0] = slot_mem;
    p->frame.pPicture[1] = slot_mem + CODED_WIDTH * CODED_HEIGHT;
}

// One sceAvcdecDecode call with a single output picture in `slot`.
// Returns the SCE result; *got is set to whether a picture came back.
static int decode_one(const uint8_t *es, size_t size, uint32_t pts, int slot, SceAvcdecPicture *picture, int *got)
{
    SceAvcdecAu au;
    memset(&au, 0, sizeof(au));
    au.es.pBuf = (void *) es;
    au.es.size = size;
    au.dts.lower = pts;
    au.dts.upper = pts == 0xFFFFFFFF ? 0xFFFFFFFF : 0;
    au.pts.lower = pts;
    au.pts.upper = pts == 0xFFFFFFFF ? 0xFFFFFFFF : 0;

    fill_picture(picture, slot);
    SceAvcdecPicture *pictures[1] = { picture };

    SceAvcdecArrayPicture array_picture;
    memset(&array_picture, 0, sizeof(array_picture));
    array_picture.numOfElm = 1;
    array_picture.pPicture = pictures;

    SceUInt64 start = sceKernelGetProcessTimeWide();
    atomic_store(&decode_started_us, start);
    int ret;
    if (using_async) {
        // Submit, then wait (briefly) for this frame's picture
        int timeout = ASYNC_SUBMIT_TIMEOUT_US;
        ret = sceAvcdecDecodeAuNongameapp(&decoder, &au, &timeout);
        int pret = 0;
        if (ret >= 0) {
            timeout = ASYNC_PICTURE_WAIT_US;
            pret = sceAvcdecDecodeGetPictureNongameapp(&decoder, &array_picture, &timeout);
        }
        if (async_logged < 8) {
            async_logged++;
            vpilog("async decode: submit 0x%08X, get picture 0x%08X, %u picture(s), %.1f ms\n",
                   ret, pret, ret >= 0 ? array_picture.numOfOutput : 0,
                   (sceKernelGetProcessTimeWide() - start) / 1000.0);
        }
    } else {
        ret = sceAvcdecDecode(&decoder, &au, &array_picture);
    }
    atomic_store(&decode_started_us, 0);
    atomic_fetch_add(&stat_decode_us, sceKernelGetProcessTimeWide() - start);

    *got = ret >= 0 && array_picture.numOfOutput > 0;
    return ret;
}

static int picture_sequence(const SceAvcdecPicture *picture, uint32_t newest, uint32_t *out_seq);

// Asynchronous mode only: collect pictures that are already finished without
// submitting anything new (keeps the newest, in the same output slot)
static void async_collect_more(int slot, uint32_t newest, SceAvcdecPicture *picture, uint32_t *out_seq, int *have_picture, int *got)
{
    for (int i = 0; i < 4 && held_pictures > 0; i++) {
        SceAvcdecPicture p;
        fill_picture(&p, slot);
        SceAvcdecPicture *pictures[1] = { &p };
        SceAvcdecArrayPicture ap;
        memset(&ap, 0, sizeof(ap));
        ap.numOfElm = 1;
        ap.pPicture = pictures;

        int timeout = ASYNC_DRAIN_WAIT_US;
        SceUInt64 start = sceKernelGetProcessTimeWide();
        sceAvcdecDecodeGetPictureNongameapp(&decoder, &ap, &timeout);
        atomic_fetch_add(&stat_decode_us, sceKernelGetProcessTimeWide() - start);
        if (ap.numOfOutput == 0) {
            return;
        }

        uint32_t s;
        if (picture_sequence(&p, newest, &s) && (!*have_picture || s > *out_seq)) {
            *picture = p;
            *out_seq = s;
            *have_picture = 1;
            *got = 1;
            held_pictures = newest - s;
            atomic_fetch_add(&stat_async_drained, 1);
        }
    }
}

// Which fed access unit a picture belongs to; returns 0 if unknown
static int picture_sequence(const SceAvcdecPicture *picture, uint32_t newest, uint32_t *out_seq)
{
    uint32_t s = picture->info.pts.lower;
    if (picture->info.pts.upper == 0 && s <= newest && newest - s < ARRIVAL_HISTORY) {
        *out_seq = s;
        return 1;
    }
    return 0;
}

// The decoder hands back at most one picture per call and only when given a
// new one, so it stays (at least) 3 frames behind. sceAvcdecDecodeStop is
// meant for the end of a video: it returns the pictures still inside the
// decoder without being given a new one. Calling it after every frame
// collects that frame right away, as long as the decoder keeps working
// normally afterwards (checked: if the next decode calls fail, we stop using
// it; the caller then resets the decoder and asks for an IDR frame).
// Returns a negative SCE error if Stop itself failed.
static int collect_with_stop(int slot, uint32_t newest, SceAvcdecPicture *picture, uint32_t *out_seq, int *have_picture, int *got)
{
    for (int i = 0; i < 4 && held_pictures > 0; i++) {
        SceAvcdecPicture p;
        fill_picture(&p, slot);
        SceAvcdecPicture *pictures[1] = { &p };
        SceAvcdecArrayPicture ap;
        memset(&ap, 0, sizeof(ap));
        ap.numOfElm = 1;
        ap.pPicture = pictures;

        SceUInt64 start = sceKernelGetProcessTimeWide();
        int ret = sceAvcdecDecodeStop(&decoder, &ap);
        atomic_fetch_add(&stat_decode_us, sceKernelGetProcessTimeWide() - start);
        if (!stop_used) {
            stop_used = 1;
            calls_since_first_stop = 0;
            vpilog("First sceAvcdecDecodeStop: 0x%08X, %u picture(s)%s\n", ret, ret >= 0 ? ap.numOfOutput : 0,
                   ret >= 0 && ap.numOfOutput ? "" : " - nothing came out");
        }
        if (ret < 0) {
            vpilog("sceAvcdecDecodeStop failed: 0x%08X, not using it\n", ret);
            stop_state = STOP_BROKEN;
            return ret;
        }
        if (ap.numOfOutput == 0) {
            if (stop_state == STOP_UNTESTED && ++stop_noop_calls >= STOP_GIVE_UP_NOOPS) {
                vpilog("sceAvcdecDecodeStop never returns held pictures, not using it\n");
                stop_state = STOP_BROKEN;
            }
            return 0;
        }

        uint32_t s;
        if (picture_sequence(&p, newest, &s) && (!*have_picture || s > *out_seq)) {
            *picture = p;
            *out_seq = s;
            *have_picture = 1;
            *got = 1;
            held_pictures = newest - s;
            atomic_fetch_add(&stat_stop_recovered, 1);
        }
    }
    return 0;
}

int vita_avcdec_decode(const uint8_t *data, size_t size, int64_t arrival, AVFrame *frame)
{
    if (!decoder_created) {
        // A restart failed earlier (e.g. the system was still using the
        // video hardware). Try again now and then instead of giving up.
        int r = vita_avcdec_reset();
        if (r < 0) {
            return r;
        }
    }

    // Copy into our own padded buffer. The event buffer belongs to libvanilla
    // and is recycled as soon as we return.
    if (es_buffer_size < size + ES_PADDING) {
        size_t new_size = size + ES_PADDING;
        uint8_t *new_buffer = realloc(es_buffer, new_size);
        if (!new_buffer) {
            return SCE_AVCDEC_ERROR_OUT_OF_MEMORY;
        }
        es_buffer = new_buffer;
        es_buffer_size = new_size;
    }
    memcpy(es_buffer, data, size);
    memset(es_buffer + size, 0, ES_PADDING);

    // Pick an output slot nobody is using. If the renderer is somehow holding
    // all of them, we still have to decode (the next frames depend on this
    // one), but we throw the picture away.
    int slot = -1;
    {
        unsigned int busy = atomic_load(&busy_slots);
        for (int i = 0; i < OUTPUT_SLOTS; i++) {
            if (!(busy & (1u << i))) {
                slot = i;
                break;
            }
        }
    }
    int drop = (slot < 0);
    if (drop) {
        slot = 0;
    }

    // Tag the access unit with a sequence number so we can tell which input
    // each output picture belongs to (i.e. how many frames the decoder holds)
    uint32_t seq = au_sequence++;
    au_arrival[seq % ARRIVAL_HISTORY] = arrival;

    // Spread out bursts (see MIN_CALL_SPACING_US)
    int64_t call_start = now_us();
    if (last_decode_us && call_start - last_decode_us < MIN_CALL_SPACING_US) {
        int64_t wait = MIN_CALL_SPACING_US - (call_start - last_decode_us);
        atomic_fetch_add(&stat_paced_us, (unsigned long long) wait);
        sceKernelDelayThread((SceUInt) wait);
        call_start = now_us();
    }
    int64_t since_previous = last_decode_us ? call_start - last_decode_us : -1;
    last_decode_us = call_start;

    SceAvcdecPicture picture;
    int got = 0;
    int ret = decode_one(es_buffer, size, seq, slot, &picture, &got);

    if (ret < 0) {
        if (stop_used && stop_state == STOP_UNTESTED) {
            vpilog("Decoding fails after sceAvcdecDecodeStop (0x%08X), not using it\n", ret);
            stop_state = STOP_BROKEN;
        }
        atomic_fetch_add(&stat_errors, 1);
        return ret;
    }
    if (stop_used && stop_state == STOP_UNTESTED && ++calls_since_first_stop >= STOP_VERIFY_CALLS) {
        vpilog("Decoding keeps working with sceAvcdecDecodeStop after every frame\n");
        stop_state = STOP_WORKS;
    }

    uint32_t out_seq = 0;
    int have_picture = got && picture_sequence(&picture, seq, &out_seq);
    if (!got) {
        atomic_fetch_add(&stat_no_output, 1);
    }

    // How many pictures the decoder is now holding back
    unsigned int held_before = held_pictures;
    if (have_picture) {
        held_pictures = seq - out_seq;
    } else if (!got) {
        held_pictures++;
    }

    int trace = 0;
    if (trace_calls_left > 0) {
        trace_calls_left--;
        trace = 1;
    } else if ((!got || held_pictures > held_before) && trace_unusual_count < TRACE_UNUSUAL_MAX) {
        trace_unusual_count++;
        trace = 1;
    }
    if (trace) {
        char nals[64];
        describe_nals(data, size, nals, sizeof(nals));
        vpilog("decoder trace: AU #%u, %u bytes, NAL types [%s], %.1f ms after previous call: %s, now holding %u\n",
               seq, (unsigned int) size, nals, since_previous < 0 ? -1.0 : since_previous / 1000.0,
               got ? (have_picture ? "returned a picture" : "returned an untagged picture") : "returned NO picture",
               held_pictures);
    }

    // Asynchronous mode: pick up any further finished pictures
    if (using_async && held_pictures > 0) {
        unsigned int held_now = held_pictures;
        async_collect_more(slot, seq, &picture, &out_seq, &have_picture, &got);
        if (trace) {
            vpilog("decoder trace: collecting finished pictures took it from holding %u to %u\n", held_now, held_pictures);
        }
    }

    // Collect this frame right away instead of 3 frames later
    if (held_pictures > 0 && stop_state != STOP_BROKEN) {
        unsigned int held_now = held_pictures;
        int stop_ret = collect_with_stop(slot, seq, &picture, &out_seq, &have_picture, &got);
        if (trace) {
            vpilog("decoder trace: sceAvcdecDecodeStop took it from holding %u to %u\n", held_now, held_pictures);
        }
        if (stop_ret < 0) {
            atomic_fetch_add(&stat_errors, 1);
            return stop_ret;
        }
    }

    // Learn how many pictures a settled fresh decoder holds
    calls_since_create++;
    if (calls_since_create == BASELINE_START_CALL) {
        baseline_held = held_pictures;
    } else if (calls_since_create > BASELINE_START_CALL && calls_since_create <= BASELINE_END_CALL) {
        if (held_pictures < baseline_held) baseline_held = held_pictures;
        if (calls_since_create == BASELINE_END_CALL) {
            vpilog("Decoder settled on holding %u pictures back\n", baseline_held);
            if (have_resynced && baseline_held >= held_before_resync) {
                vpilog("Resync didn't reduce the delay this time\n");
            }
        }
    }

    // If the decoder holds more pictures than a fresh one would (it "skipped"
    // a picture at some point), have the caller resync on an IDR frame: a
    // short hitch, then up to several frames less delay
    int64_t now = now_us();
    if (calls_since_create <= BASELINE_END_CALL || held_pictures <= baseline_held) {
        held_since_us = 0;
    } else {
        if (!held_since_us) {
            held_since_us = now;
        }
        if (!resync_useless
            && now - held_since_us >= RESYNC_AFTER_US
            && now - last_resync_us >= RESYNC_MIN_GAP_US) {
            atomic_store(&resync_wanted, 1);
        }
    }

    if (!got) {
        return 0;
    }

    // Which input this picture came from
    int64_t picture_arrival = arrival;
    if (have_picture) {
        unsigned int depth = seq - out_seq;
        picture_arrival = au_arrival[out_seq % ARRIVAL_HISTORY];
        atomic_fetch_add(&stat_depth_sum, depth);
        atomic_fetch_add(&stat_depth_count, 1);
        unsigned int cur = atomic_load(&stat_depth_max);
        while (depth > cur && !atomic_compare_exchange_weak(&stat_depth_max, &cur, depth)) {
        }
    }

    if (drop) {
        atomic_fetch_add(&stat_dropped, 1);
        return 0;
    }

    uint8_t *out = picture_mem + slot * SLOT_STRIDE;

    // Hand the slot to the rest of Vanilla without copying. The slot stays
    // reserved until the last AVFrame referencing it is released.
    av_frame_unref(frame);
    AVBufferRef *buf = av_buffer_create(out, PICTURE_SIZE, release_slot, (void *) (uintptr_t) slot, AV_BUFFER_FLAG_READONLY);
    if (!buf) {
        return SCE_AVCDEC_ERROR_OUT_OF_MEMORY;
    }
    atomic_fetch_or(&busy_slots, 1u << slot);

    frame->buf[0] = buf;
    frame->format = AV_PIX_FMT_NV12;
    frame->width = GAMEPAD_WIDTH;
    frame->height = GAMEPAD_HEIGHT;
    frame->data[0] = out;
    frame->data[1] = out + CODED_WIDTH * CODED_HEIGHT;
    frame->linesize[0] = CODED_WIDTH;
    frame->linesize[1] = CODED_WIDTH;
    frame->pts = picture_arrival;
    // Pipeline timestamps for the latency trace: when the decode call for
    // this picture started and when the picture was ready
    frame->pkt_dts = call_start;
    frame->duration = now_us() - call_start;
    frame->best_effort_timestamp = arrival;

    atomic_fetch_add(&stat_decoded, 1);
    decoded_since_open++;
    if (nongame_marker_pending && atomic_load(&stat_decoded) >= 30) {
        clear_nongame_marker();
    }

    return 1;
}

int vita_avcdec_wants_resync(void)
{
    return atomic_load(&resync_wanted);
}

int vita_avcdec_resync(void)
{
    unsigned int held = held_pictures;
    atomic_store(&resync_wanted, 0);
    last_resync_us = now_us();
    atomic_fetch_add(&stat_resyncs, 1);
    held_before_resync = held;
    have_resynced = 1;
    int ret = vita_avcdec_reset();
    vpilog("Resynced decoder on an IDR frame (it was holding %u pictures, a fresh one holds %u)\n", held, baseline_held);
    return ret;
}

void vita_avcdec_get_backlog_stats(unsigned int *baseline, unsigned int *paced_ms, unsigned int *resyncs, unsigned int *stop_recovered, int *stop_mode)
{
    *stop_recovered = atomic_exchange(&stat_stop_recovered, 0) + atomic_exchange(&stat_async_drained, 0);
    *stop_mode = using_async ? 1 : stop_state;
    *baseline = baseline_held;
    *paced_ms = (unsigned int) (atomic_exchange(&stat_paced_us, 0) / 1000);
    *resyncs = atomic_load(&stat_resyncs);
}

int vita_avcdec_reset(void)
{
    // Throw away all decoder state (reference frames etc.) by recreating it
    // in the same memory
    if (decoder_created) {
        sceAvcdecDeleteDecoder(&decoder);
        decoder_created = 0;
    }

    int ret = -1;
    if (library_initialized && decoder_mem_uid >= 0) {
        ret = create_decoder(&decoder, &decoder_query);
        if (ret < 0) {
            vpilog("Failed to recreate decoder: 0x%08X, reinitializing it\n", ret);
        }
    }
    if (ret < 0) {
        // Start the whole library over with the same setup. If that fails
        // too, vita_avcdec_decode() keeps retrying (at most 4 times a second)
        int64_t t = now_us();
        if (last_recover_attempt_us && t - last_recover_attempt_us < 250000) {
            return SCE_AVCDEC_ERROR_NOT_INITIALIZE;
        }
        last_recover_attempt_us = t;
        unsigned int decoded_before = decoded_since_open;
        vita_avcdec_close();
        if (ref_option >= REF_FRAME_OPTION_COUNT) {
            ref_option = 0;
        }
        ret = open_with_option(&DECODER_OPTIONS[ref_option]);
        if (ret < 0) {
            vpilog("Failed to reinitialize decoder: 0x%08X, will retry\n", ret);
            decoded_since_open = decoded_before;
            return ret;
        }
        decoded_since_open = decoded_before;
        return 0;
    }
    decoder_created = 1;
    held_pictures = 0;
    held_since_us = 0;
    calls_since_create = 0;
    trace_calls_left = TRACE_CALLS_AFTER_CREATE;
    return 0;
}

unsigned int vita_avcdec_busy_ms(void)
{
    unsigned long long started = atomic_load(&decode_started_us);
    if (!started) {
        return 0;
    }
    return (unsigned int) ((sceKernelGetProcessTimeWide() - started) / 1000);
}

void vita_avcdec_close(void)
{
    if (decoder_created) {
        sceAvcdecDeleteDecoder(&decoder);
        decoder_created = 0;
    }

    if (decoder_mem_uid >= 0) {
        sceKernelFreeMemBlock(decoder_mem_uid);
        decoder_mem_uid = -1;
    }

    // Frames handed out may still reference the output memory (e.g. the
    // renderer's last displayed frame), so only free it once they're gone.
    // This is a small, fixed allocation, so if they're still around we just
    // keep it for the next session.
    if (picture_mem_uid >= 0 && atomic_load(&busy_slots) == 0) {
        sceKernelFreeMemBlock(picture_mem_uid);
        picture_mem_uid = -1;
        picture_mem = NULL;
    }

    if (library_initialized) {
        sceVideodecTermLibrary(SCE_VIDEODEC_TYPE_HW_AVCDEC);
        library_initialized = 0;
    }

    free(es_buffer);
    es_buffer = NULL;
    es_buffer_size = 0;
}

void vita_avcdec_get_depth_stats(unsigned int *avg_x10, unsigned int *max, unsigned int *no_output, unsigned int *skipped)
{
    *skipped = atomic_exchange(&stat_skipped, 0);
    unsigned int count = atomic_exchange(&stat_depth_count, 0);
    unsigned int sum = atomic_exchange(&stat_depth_sum, 0);
    *avg_x10 = count ? sum * 10 / count : 0;
    *max = atomic_exchange(&stat_depth_max, 0);
    *no_output = atomic_exchange(&stat_no_output, 0);
}

void vita_avcdec_get_stats(unsigned int *decoded, unsigned int *dropped, unsigned int *errors, unsigned long long *decode_us)
{
    *decoded = atomic_load(&stat_decoded);
    *dropped = atomic_load(&stat_dropped);
    *errors = atomic_load(&stat_errors);
    *decode_us = atomic_load(&stat_decode_us);
}
