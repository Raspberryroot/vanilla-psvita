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
static const unsigned int REF_FRAME_OPTIONS[] = {1, 2, 4};
#define REF_FRAME_OPTION_COUNT (sizeof(REF_FRAME_OPTIONS) / sizeof(REF_FRAME_OPTIONS[0]))
static unsigned int ref_option = 0;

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
#define ARRIVAL_HISTORY 64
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

// Backlog handling and tracing (see drain_backlog below)
#define DRAIN_MAX_PER_CALL   8
#define DRAIN_GIVE_UP_FAILS  3
#define DRAIN_GIVE_UP_NOOPS  30
#define RESYNC_AFTER_US      300000
#define RESYNC_MIN_GAP_US    3000000

enum { DRAIN_UNTESTED, DRAIN_WORKS, DRAIN_BROKEN };
static int drain_state = DRAIN_UNTESTED;
static unsigned int drain_fail_count = 0;
static unsigned int drain_noop_count = 0;
static uint8_t param_sets[256];
static size_t param_sets_size = 0;

// Fed access units that haven't produced a picture yet
static unsigned int held_pictures = 0;
static int64_t held_since_us = 0;
static int64_t last_resync_us = 0;
static _Atomic int resync_wanted = 0;
static int resync_useless = 0;
static int resync_check_calls = 0;

static _Atomic unsigned int stat_drained = 0;
static _Atomic unsigned int stat_drain_calls = 0;
static _Atomic unsigned int stat_resyncs = 0;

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

static int open_with_refs(unsigned int refs)
{
    int ret;

    SceVideodecQueryInitInfoHwAvcdec init;
    memset(&init, 0, sizeof(init));
    init.size = sizeof(init);
    init.horizontal = CODED_WIDTH;
    init.vertical = CODED_HEIGHT;
    init.numOfRefFrames = refs;
    init.numOfStreams = 1;

    // Ask the decoder to hand pictures back as soon as possible instead of
    // buffering a few (Vita Moonlight does the same)
    int low_delay = sceAvcdecSetLowDelayModeNongameapp(SCE_VIDEODEC_TYPE_HW_AVCDEC, SCE_AVCDEC_DELAY_MODE_LOW);
    vpilog("Decoder low-delay mode: %s (0x%08X)\n", low_delay >= 0 ? "enabled" : "unavailable", low_delay);

    ret = sceVideodecInitLibrary(SCE_VIDEODEC_TYPE_HW_AVCDEC, &init);
    if (ret < 0) {
        vpilog("sceVideodecInitLibrary failed: 0x%08X\n", ret);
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
    ret = sceAvcdecQueryDecoderMemSize(SCE_VIDEODEC_TYPE_HW_AVCDEC, &query, &info);
    if (ret < 0) {
        vpilog("sceAvcdecQueryDecoderMemSize failed: 0x%08X\n", ret);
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

    ret = sceAvcdecCreateDecoder(SCE_VIDEODEC_TYPE_HW_AVCDEC, &decoder, &query);
    if (ret < 0) {
        vpilog("sceAvcdecCreateDecoder failed: 0x%08X\n", ret);
        goto fail;
    }
    decoder_created = 1;
    decoder_query = query;
    held_pictures = 0;
    held_since_us = 0;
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

    vpilog("Vita hardware decoder ready (%ux%u, %u reference frames, %u bytes frame memory, %d output slots)\n",
           CODED_WIDTH, CODED_HEIGHT, refs, info.frameMemSize, OUTPUT_SLOTS);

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
        ret = open_with_refs(REF_FRAME_OPTIONS[ref_option]);
        if (ret == 0) {
            return 0;
        }
        vpilog("Decoder setup with %u reference frames failed (0x%08X)\n", REF_FRAME_OPTIONS[ref_option], ret);
    }

    // Nothing worked; start from the beginning next time
    ref_option = 0;
    return ret;
}

int vita_avcdec_escalate(void)
{
    if (ref_option + 1 >= REF_FRAME_OPTION_COUNT) {
        return -1;
    }
    ref_option++;
    vpilog("Decoder keeps failing, retrying with %u reference frames\n", REF_FRAME_OPTIONS[ref_option]);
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
// Every access unit from the Wii U holds exactly one picture, and in normal
// operation the decoder hands that picture straight back. But user logs show
// that now and then a call returns nothing (typically right after a network
// hiccup delivered a burst of frames), and from then on every call returns
// the picture of the access unit *before*, because we can only ever take one
// picture per call. Each of these events adds one frame (16.7 ms) of latency
// for the rest of the session.
//
// So whenever the decoder holds pictures back, we try to get them out:
//  1. "Drain": feed it an access unit that contains no picture (just the
//     SPS/PPS from the last IDR frame, which is legal to repeat). If the
//     decoder hands back a held picture in return, we've caught up a frame
//     without disturbing anything.
//  2. "Resync": if draining doesn't work on this hardware, ask the Wii U for
//     an IDR frame and start a fresh decoder on it (see
//     vita_avcdec_wants_resync).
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

// Remember the SPS/PPS in front of an IDR frame for draining
static void save_param_sets(const uint8_t *data, size_t size)
{
    if (size < 5 || data[0] != 0 || data[1] != 0 || data[2] != 0 || data[3] != 1 || (data[4] & 0x1F) != 7) {
        return;
    }
    // Everything up to the first slice NAL unit
    for (size_t i = 4; i + 3 < size; i++) {
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
            int t = data[i + 3] & 0x1F;
            if (t != 7 && t != 8) {
                size_t end = i;
                if (end > 0 && data[end - 1] == 0) {
                    end--; // 4-byte start code
                }
                if (end <= sizeof(param_sets) - ES_PADDING) {
                    memcpy(param_sets, data, end);
                    memset(param_sets + end, 0, ES_PADDING);
                    param_sets_size = end;
                }
                return;
            }
            i += 3;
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
    int ret = sceAvcdecDecode(&decoder, &au, &array_picture);
    atomic_store(&decode_started_us, 0);
    atomic_fetch_add(&stat_decode_us, sceKernelGetProcessTimeWide() - start);

    *got = ret >= 0 && array_picture.numOfOutput > 0;
    return ret;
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

// Try to pull held-back pictures out of the decoder. `picture`/`out_seq`
// hold the newest picture so far and are updated in place (same slot).
static void drain_backlog(int slot, uint32_t newest, SceAvcdecPicture *picture, uint32_t *out_seq, int *have_picture)
{
    if (drain_state == DRAIN_BROKEN || param_sets_size == 0) {
        return;
    }

    for (int i = 0; i < DRAIN_MAX_PER_CALL && held_pictures > 0; i++) {
        SceAvcdecPicture drained;
        int got = 0;
        atomic_fetch_add(&stat_drain_calls, 1);
        int ret = decode_one(param_sets, param_sets_size, 0xFFFFFFFF, slot, &drained, &got);

        if (ret < 0) {
            vpilog("Drain attempt failed: 0x%08X\n", ret);
            if (++drain_fail_count >= DRAIN_GIVE_UP_FAILS) {
                vpilog("Draining held pictures doesn't work here, falling back to IDR resync\n");
                drain_state = DRAIN_BROKEN;
            }
            return;
        }

        uint32_t s;
        if (!got || !picture_sequence(&drained, newest, &s) || (*have_picture && s <= *out_seq)) {
            if (drain_state == DRAIN_UNTESTED && ++drain_noop_count >= DRAIN_GIVE_UP_NOOPS) {
                vpilog("Decoder never returns held pictures for a parameter-set access unit, falling back to IDR resync\n");
                drain_state = DRAIN_BROKEN;
            }
            return;
        }

        if (drain_state != DRAIN_WORKS) {
            vpilog("Draining works: decoder returned held picture %u (newest fed %u)\n", s, newest);
            drain_state = DRAIN_WORKS;
        }
        *picture = drained;
        *out_seq = s;
        *have_picture = 1;
        held_pictures = newest - s;
        atomic_fetch_add(&stat_drained, 1);
    }
}

int vita_avcdec_decode(const uint8_t *data, size_t size, int64_t arrival, AVFrame *frame)
{
    if (!decoder_created) {
        return SCE_AVCDEC_ERROR_NOT_INITIALIZE;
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
    save_param_sets(data, size);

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

    int64_t call_start = now_us();
    int64_t since_previous = last_decode_us ? call_start - last_decode_us : -1;
    last_decode_us = call_start;

    SceAvcdecPicture picture;
    int got = 0;
    int ret = decode_one(es_buffer, size, seq, slot, &picture, &got);

    if (ret < 0) {
        atomic_fetch_add(&stat_errors, 1);
        return ret;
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

    // Catch up if the decoder is holding pictures back
    if (held_pictures > 0) {
        drain_backlog(slot, seq, &picture, &out_seq, &have_picture);
        got = got || have_picture;
    }

    // If draining doesn't work, have the caller resync on an IDR frame
    int64_t now = now_us();
    if (held_pictures == 0) {
        held_since_us = 0;
    } else {
        if (!held_since_us) {
            held_since_us = now;
        }
        if (drain_state == DRAIN_BROKEN && !resync_useless
            && now - held_since_us >= RESYNC_AFTER_US
            && now - last_resync_us >= RESYNC_MIN_GAP_US) {
            atomic_store(&resync_wanted, 1);
        }
    }

    // A fresh decoder that immediately holds pictures back again makes
    // resyncing pointless
    if (resync_check_calls > 0) {
        if (--resync_check_calls == 0 && held_pictures > 0) {
            vpilog("Fresh decoder holds %u pictures right away, resyncing won't help; stopping resyncs\n", held_pictures);
            resync_useless = 1;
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
    int ret = vita_avcdec_reset();
    resync_check_calls = 3;
    vpilog("Resynced decoder on an IDR frame (it was holding %u pictures)\n", held);
    return ret;
}

void vita_avcdec_get_backlog_stats(unsigned int *drained, unsigned int *drain_calls, unsigned int *resyncs, int *drain_mode)
{
    *drained = atomic_exchange(&stat_drained, 0);
    *drain_calls = atomic_exchange(&stat_drain_calls, 0);
    *resyncs = atomic_load(&stat_resyncs);
    *drain_mode = drain_state;
}

int vita_avcdec_reset(void)
{
    if (!decoder_created) {
        return SCE_AVCDEC_ERROR_NOT_INITIALIZE;
    }

    // Throw away all decoder state (reference frames etc.) by recreating it
    // in the same memory
    sceAvcdecDeleteDecoder(&decoder);
    decoder_created = 0;

    int ret = sceAvcdecCreateDecoder(SCE_VIDEODEC_TYPE_HW_AVCDEC, &decoder, &decoder_query);
    if (ret < 0) {
        vpilog("Failed to recreate decoder: 0x%08X\n", ret);
        return ret;
    }
    decoder_created = 1;
    held_pictures = 0;
    held_since_us = 0;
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
