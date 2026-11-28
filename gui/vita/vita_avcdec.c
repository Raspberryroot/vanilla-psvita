#include "vita_avcdec.h"

#include <psp2/kernel/sysmem.h>
#include <psp2/videodec.h>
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

#define ALIGN_1MB(x)     (((x) + 0xFFFFF) & ~0xFFFFF)

static SceAvcdecCtrl decoder;
static SceUID decoder_mem_uid = -1;
static SceUID picture_mem_uid = -1;
static uint8_t *picture_mem = NULL;
static uint8_t *es_buffer = NULL;
static size_t es_buffer_size = 0;
static int library_initialized = 0;
static int decoder_created = 0;

static SceUID alloc_phycont(const char *name, size_t size, void **base)
{
    SceUID uid = sceKernelAllocMemBlock(name, SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW, ALIGN_1MB(size), NULL);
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
    decoder.frameBuf.size = ALIGN_1MB(info.frameMemSize);

    ret = sceAvcdecCreateDecoder(SCE_VIDEODEC_TYPE_HW_AVCDEC, &decoder, &query);
    if (ret < 0) {
        vpilog("sceAvcdecCreateDecoder failed: 0x%08X\n", ret);
        goto fail;
    }
    decoder_created = 1;

    // NV12 output: full-resolution Y plane followed by interleaved UV plane
    size_t picture_size = CODED_WIDTH * CODED_HEIGHT * 3 / 2;
    picture_mem_uid = alloc_phycont("vanilla_avcdec_out", picture_size, (void **) &picture_mem);
    if (picture_mem_uid < 0) {
        ret = picture_mem_uid;
        vpilog("Failed to allocate decoder output memory: 0x%08X\n", ret);
        goto fail;
    }

    vpilog("Vita hardware decoder ready (%ux%u, %u bytes frame memory)\n",
           CODED_WIDTH, CODED_HEIGHT, info.frameMemSize);

    return 0;

fail:
    vita_avcdec_close();
    return ret < 0 ? ret : -1;
}

int vita_avcdec_decode(const uint8_t *data, size_t size, AVFrame *frame)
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

    SceAvcdecAu au;
    memset(&au, 0, sizeof(au));
    au.es.pBuf = es_buffer;
    au.es.size = size;
    au.dts.lower = 0xFFFFFFFF;
    au.dts.upper = 0xFFFFFFFF;
    au.pts.lower = 0xFFFFFFFF;
    au.pts.upper = 0xFFFFFFFF;

    SceAvcdecPicture picture;
    memset(&picture, 0, sizeof(picture));
    picture.size = sizeof(picture);
    picture.frame.pixelType = SCE_AVCDEC_PIXELFORMAT_YUV420_PACKED_RASTER;
    picture.frame.framePitch = CODED_WIDTH;
    picture.frame.frameWidth = CODED_WIDTH;
    picture.frame.frameHeight = CODED_HEIGHT;
    picture.frame.pPicture[0] = picture_mem;
    picture.frame.pPicture[1] = picture_mem + CODED_WIDTH * CODED_HEIGHT;

    SceAvcdecPicture *pictures = &picture;
    SceAvcdecArrayPicture array_picture;
    memset(&array_picture, 0, sizeof(array_picture));
    array_picture.numOfElm = 1;
    array_picture.pPicture = &pictures;

    int ret = sceAvcdecDecode(&decoder, &au, &array_picture);
    if (ret < 0) {
        return ret;
    }

    if (array_picture.numOfOutput != 1) {
        return 0;
    }

    // Copy the visible area into a regular (cached) NV12 frame
    av_frame_unref(frame);
    frame->format = AV_PIX_FMT_NV12;
    frame->width = GAMEPAD_WIDTH;
    frame->height = GAMEPAD_HEIGHT;
    if (av_frame_get_buffer(frame, 0) < 0) {
        return SCE_AVCDEC_ERROR_OUT_OF_MEMORY;
    }

    const uint8_t *src_y = picture.frame.pPicture[0];
    const uint8_t *src_uv = picture.frame.pPicture[1];
    const int pitch = picture.frame.framePitch;

    for (int y = 0; y < GAMEPAD_HEIGHT; y++) {
        memcpy(frame->data[0] + y * frame->linesize[0], src_y + y * pitch, GAMEPAD_WIDTH);
    }
    for (int y = 0; y < GAMEPAD_HEIGHT / 2; y++) {
        // Interleaved UV: one byte pair per two luma columns
        memcpy(frame->data[1] + y * frame->linesize[1], src_uv + y * pitch, GAMEPAD_WIDTH + (GAMEPAD_WIDTH & 1));
    }

    return 1;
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

    if (picture_mem_uid >= 0) {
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
