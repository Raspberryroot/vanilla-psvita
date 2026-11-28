#include "vita_avcdec.h"

#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/videodec.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "platform.h"

// Wii U gamepad stream is 854x480, coded as 54x30 macroblocks (864x480)
#define GAMEPAD_WIDTH    854
#define GAMEPAD_HEIGHT   480
#define CODED_WIDTH      864
#define CODED_HEIGHT     480

// The stream only uses one reference frame, but leave some headroom
#define REF_FRAMES       4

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

static uint32_t au_sequence = 0;
static int64_t au_arrival[ARRIVAL_HISTORY];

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

int vita_avcdec_open(void)
{
    int ret;

    vita_avcdec_close();

    SceVideodecQueryInitInfoHwAvcdec init;
    memset(&init, 0, sizeof(init));
    init.size = sizeof(init);
    init.horizontal = CODED_WIDTH;
    init.vertical = CODED_HEIGHT;
    init.numOfRefFrames = REF_FRAMES;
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

    vpilog("Vita hardware decoder ready (%ux%u, %u bytes frame memory, %d output slots)\n",
           CODED_WIDTH, CODED_HEIGHT, info.frameMemSize, OUTPUT_SLOTS);

    return 0;

fail:
    vita_avcdec_close();
    return ret < 0 ? ret : -1;
}

static void release_slot(void *opaque, uint8_t *data)
{
    unsigned int bit = 1u << (unsigned int) (uintptr_t) opaque;
    atomic_fetch_and(&busy_slots, ~bit);
}

static int find_free_slot(void)
{
    unsigned int busy = atomic_load(&busy_slots);
    for (int i = 0; i < OUTPUT_SLOTS; i++) {
        if (!(busy & (1u << i))) {
            return i;
        }
    }
    return -1;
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

    // Pick an output slot nobody is using. If the renderer is somehow
    // holding all of them, we still have to decode (the next frames depend
    // on this one), but we throw the picture away.
    int slot = find_free_slot();
    int drop = (slot < 0);
    if (drop) {
        slot = 0;
    }
    uint8_t *out = picture_mem + slot * SLOT_STRIDE;

    SceAvcdecAu au;
    memset(&au, 0, sizeof(au));
    au.es.pBuf = es_buffer;
    au.es.size = size;
    // Tag the access unit with a sequence number so we can tell which input
    // each output picture belongs to (i.e. how many frames the decoder holds)
    uint32_t seq = au_sequence++;
    au_arrival[seq % ARRIVAL_HISTORY] = arrival;
    au.dts.lower = seq;
    au.dts.upper = 0;
    au.pts.lower = seq;
    au.pts.upper = 0;

    SceAvcdecPicture picture;
    memset(&picture, 0, sizeof(picture));
    picture.size = sizeof(picture);
    picture.frame.pixelType = SCE_AVCDEC_PIXELFORMAT_YUV420_PACKED_RASTER;
    picture.frame.framePitch = CODED_WIDTH;
    picture.frame.frameWidth = CODED_WIDTH;
    picture.frame.frameHeight = CODED_HEIGHT;
    picture.frame.pPicture[0] = out;
    picture.frame.pPicture[1] = out + CODED_WIDTH * CODED_HEIGHT;

    SceAvcdecPicture *pictures = &picture;
    SceAvcdecArrayPicture array_picture;
    memset(&array_picture, 0, sizeof(array_picture));
    array_picture.numOfElm = 1;
    array_picture.pPicture = &pictures;

    SceUInt64 start = sceKernelGetProcessTimeWide();
    atomic_store(&decode_started_us, start);
    int ret = sceAvcdecDecode(&decoder, &au, &array_picture);
    atomic_store(&decode_started_us, 0);
    atomic_fetch_add(&stat_decode_us, sceKernelGetProcessTimeWide() - start);

    if (ret < 0) {
        atomic_fetch_add(&stat_errors, 1);
        return ret;
    }

    if (array_picture.numOfOutput != 1) {
        atomic_fetch_add(&stat_no_output, 1);
        return 0;
    }

    // Which input this picture came from
    int64_t picture_arrival = arrival;
    uint32_t out_seq = picture.info.pts.lower;
    if (picture.info.pts.upper == 0 && out_seq <= seq && seq - out_seq < ARRIVAL_HISTORY) {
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

    atomic_fetch_add(&stat_decoded, 1);

    return 1;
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

void vita_avcdec_get_depth_stats(unsigned int *avg_x10, unsigned int *max, unsigned int *no_output)
{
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
