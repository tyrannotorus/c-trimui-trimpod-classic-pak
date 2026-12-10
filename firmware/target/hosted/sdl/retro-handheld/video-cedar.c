/***************************************************************************
 * Trimpod: decodes pictures on the chip's video engine (Allwinner Cedar).
 *
 * The decoder libraries ship in trimpod/video and are loaded here, so a device
 * without a video engine still plays in software.  Each is opened by full path
 * in dependency order: one already loaded satisfies the next one's needs, so
 * the firmware's own copies, if any, are never mixed in.  Nothing registers
 * the codec plugins without the firmware's config file, so this does.
 ****************************************************************************/
#define _GNU_SOURCE /* RTLD_DEFAULT */
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
#include <libavcodec/bsf.h>
#include <vdecoder.h>
#include <memoryAdapter.h>

#include "config.h"
#include "video-decoder.h"

#define LIB_DIR ROCKBOX_DIR "/video/"
/* Room for coded pictures not yet decoded. */
#define STREAM_BYTES (4 * 1024 * 1024)
/* Decoded pictures ready ahead of the one showing. */
#define SMOOTH_FRAMES 3
#define LOG_LEVEL_ERROR 6

static const char *const libs[] = {
    "libcdc_base.so", "libVE.so", "libMemAdapter.so", "libvideoengine.so",
    "libscaledown.so", "libfbm.so", "libsbm.so", "libaftertreatment.so",
    "libawh264.so", "libawh265.so", "libawmpeg4base.so", "libawmpeg4normal.so",
    "libawmpeg2.so", "libvdecoder.so",
};

typedef void *(*vd_creator)(void *engine);

static const struct { int format; const char *lib, *create; } plugins[] = {
    { VIDEO_CODEC_FORMAT_H264,  "libawh264.so",        "CreateH264Decoder" },
    { VIDEO_CODEC_FORMAT_H265,  "libawh265.so",        "CreateH265Decoder" },
    /* MPEG-4 Part 2 initializes only as XviD. */
    { VIDEO_CODEC_FORMAT_XVID,  "libawmpeg4normal.so", "CreateMpeg4NormalDecoder" },
    { VIDEO_CODEC_FORMAT_MPEG2, "libawmpeg2.so",       "CreateMpeg2Decoder" },
};

static struct
{
    __typeof__(CreateVideoDecoder)       *create;
    __typeof__(DestroyVideoDecoder)      *destroy;
    __typeof__(InitializeVideoDecoder)   *init;
    __typeof__(ResetVideoDecoder)        *reset;
    __typeof__(DecodeVideoStream)        *decode;
    __typeof__(RequestVideoStreamBuffer) *request_buffer;
    __typeof__(SubmitVideoStreamData)    *submit;
    __typeof__(NextPictureInfo)          *next_picture;
    __typeof__(RequestPicture)           *request_picture;
    __typeof__(ReturnPicture)            *return_picture;
    __typeof__(MemAdapterGetOpsS)        *mem_ops;
    int  (*register_decoder)(int format, const char *name, vd_creator create, int copy);
    void (*set_log_level)(unsigned int level);
} cdc;

static const struct { const char *name; void **fn; } symbols[] = {
    { "CreateVideoDecoder",       (void **)&cdc.create },
    { "DestroyVideoDecoder",      (void **)&cdc.destroy },
    { "InitializeVideoDecoder",   (void **)&cdc.init },
    { "ResetVideoDecoder",        (void **)&cdc.reset },
    { "DecodeVideoStream",        (void **)&cdc.decode },
    { "RequestVideoStreamBuffer", (void **)&cdc.request_buffer },
    { "SubmitVideoStreamData",    (void **)&cdc.submit },
    { "NextPictureInfo",          (void **)&cdc.next_picture },
    { "RequestPicture",           (void **)&cdc.request_picture },
    { "ReturnPicture",            (void **)&cdc.return_picture },
    { "MemAdapterGetOpsS",        (void **)&cdc.mem_ops },
    { "VDecoderRegister",         (void **)&cdc.register_decoder },
    { "log_set_level",            (void **)&cdc.set_log_level },
};

static int loaded;                      /* 1: ready, -1: unavailable */
static struct ScMemOpsS *memops;

static void *open_lib(const char *name)
{
    char path[sizeof LIB_DIR + 32];

    snprintf(path, sizeof path, LIB_DIR "%s", name);
    return dlopen(path, RTLD_NOW | RTLD_GLOBAL);
}

static bool load(void)
{
    if (loaded)
        return loaded > 0;
    loaded = -1;
    for (size_t i = 0; i < sizeof libs / sizeof libs[0]; i++)
        if (!open_lib(libs[i]))
        {
            fprintf(stderr, "video: no hardware decoder: %s\n", dlerror());
            return false;
        }
    for (size_t i = 0; i < sizeof symbols / sizeof symbols[0]; i++)
        if (!(*symbols[i].fn = dlsym(RTLD_DEFAULT, symbols[i].name)))
        {
            fprintf(stderr, "video: hardware decoder lacks %s\n", symbols[i].name);
            return false;
        }
    cdc.set_log_level(LOG_LEVEL_ERROR);
    for (size_t i = 0; i < sizeof plugins / sizeof plugins[0]; i++)
    {
        vd_creator create = (vd_creator)dlsym(open_lib(plugins[i].lib),
                                              plugins[i].create);

        /* Fails harmlessly where the firmware's config registered it already. */
        if (create)
            cdc.register_decoder(plugins[i].format, plugins[i].create, create, 0);
    }
    memops = cdc.mem_ops();
    if (!memops || CdcMemOpen(memops) < 0)
    {
        fprintf(stderr, "video: no video memory\n");
        return false;
    }
    loaded = 1;
    return true;
}

/* ---- display-engine memory ------------------------------------------- */

void *video_cedar_alloc(size_t size, uint64_t *addr)
{
    void *mem;

    if (!load() || !(mem = CdcMemPalloc(memops, (int)size, NULL, NULL)))
        return NULL;
    *addr = (uintptr_t)CdcMemGetPhysicAddress(memops, mem);
    return mem;
}

void video_cedar_free(void *mem)
{
    CdcMemPfree(memops, mem, NULL, NULL);
}

void video_cedar_flush_cache(void *mem, size_t size)
{
    CdcMemFlushCache(memops, mem, (int)size);
}

/* ---- decoder ----------------------------------------------------------- */

static struct
{
    VideoDecoder *dec;
    AVBSFContext *bsf;          /* MP4/MKV-style H.264/H.265 to start codes */
    AVPacket *out;              /* converted, waiting for room */
    uint8_t *csd;               /* the stream's parameter sets */
    bool have_out;
    bool eos;
    bool want_data;             /* the last decode ran out of stream */
    bool want_frame;            /* ... or of picture buffers */
} c;

/* Profiles past the engine (10-bit and non-4:2:0 H.264, H.265 range
 * extensions) go to software from the start.  The configuration record's
 * second byte is the profile. */
static bool profile_supported(const AVCodecParameters *par)
{
    int profile;

    if (par->extradata_size < 2 || par->extradata[0] != 1)
        return true;                    /* in-band headers: the engine finds out */
    profile = par->extradata[1];
    if (par->codec_id == AV_CODEC_ID_H264)
        return profile != 110 && profile != 122 && profile != 244 && profile != 44;
    profile &= 0x1f;
    return profile >= 1 && profile <= 3;  /* Main, Main 10, Main Still Picture */
}

static bool is_parameter_set(const uint8_t *nal, bool hevc)
{
    int type = hevc ? (nal[0] >> 1) & 0x3f : nal[0] & 0x1f;

    return hevc ? type >= 32 && type <= 34 : type == 7 || type == 8;
}

/* The start-coded headers, less all but VPS/SPS/PPS: a long SEI there (x265
 * writes its settings in one) overruns a buffer in the engine and corrupts its
 * heap.  In the stream, the same SEI is harmless. */
static int keep_parameter_sets(const uint8_t *in, int size, bool hevc, uint8_t *out)
{
    int len = 0, i = 0;

    while (i + 3 < size)
    {
        int start, end;

        if (in[i] || in[i + 1] || in[i + 2] != 1)
        {
            i++;
            continue;
        }
        start = end = i + 3;
        while (end + 3 <= size &&
               !(!in[end] && !in[end + 1] &&
                 (in[end + 2] == 1 || (!in[end + 2] && end + 3 < size && in[end + 3] == 1))))
            end++;
        if (end + 3 > size)
            end = size;
        if (is_parameter_set(&in[start], hevc))
        {
            memcpy(out + len, "\0\0\0\1", 4);
            memcpy(out + len + 4, in + start, end - start);
            len += 4 + end - start;
        }
        i = end;
    }
    return len;
}

static bool feed(AVPacket *pkt)
{
    char *buf0, *buf1;
    int size0, size1;
    VideoStreamDataInfo data;

    if (cdc.request_buffer(c.dec, pkt->size, &buf0, &size0, &buf1, &size1, 0) != 0)
        return false;
    if (size0 + size1 < pkt->size)
        return false;
    if (pkt->size <= size0)
        memcpy(buf0, pkt->data, pkt->size);
    else
    {
        memcpy(buf0, pkt->data, size0);
        memcpy(buf1, pkt->data + size0, pkt->size - size0);
    }
    memset(&data, 0, sizeof data);
    data.pData = buf0;
    data.nLength = pkt->size;
    data.nPts = pkt->pts != AV_NOPTS_VALUE ? pkt->pts : -1;
    data.bIsFirstPart = 1;
    data.bIsLastPart = 1;
    data.bValid = 1;
    if (cdc.submit(c.dec, &data, 0) != 0)
        return false;
    c.want_data = false;
    return true;
}

static bool cedar_push(AVPacket *pkt)
{
    if (c.have_out)
    {
        if (!feed(c.out))
            return false;
        c.have_out = false;
        av_packet_unref(c.out);
    }
    if (!pkt)
    {
        c.eos = true;
        c.want_data = false;
        return true;
    }
    if (c.bsf)
    {
        if (av_bsf_send_packet(c.bsf, pkt) < 0 || av_bsf_receive_packet(c.bsf, c.out) < 0)
            return true;                /* a broken packet: dropped */
    }
    else if (av_packet_ref(c.out, pkt) < 0)
        return true;
    if (feed(c.out))
        av_packet_unref(c.out);
    else
        c.have_out = true;
    return true;
}

static int cedar_decode(void)
{
    if (c.want_data || c.want_frame)
        return 0;
    switch (cdc.decode(c.dec, c.eos, 0, 0, 0))
    {
        case VDECODE_RESULT_OK:
        case VDECODE_RESULT_FRAME_DECODED:
        case VDECODE_RESULT_CONTINUE:
        case VDECODE_RESULT_KEYFRAME_DECODED:
            return 1;
        case VDECODE_RESULT_NO_FRAME_BUFFER:
            c.want_frame = true;
            return 0;
        case VDECODE_RESULT_NO_BITSTREAM:
            c.want_data = true;
            return 0;
        default:                        /* unsupported, or a size change */
            return -1;
    }
}

static bool cedar_peek(int64_t *pts_us)
{
    VideoPicture *p = cdc.next_picture(c.dec, 0);

    if (!p)
        return false;
    *pts_us = p->nPts;
    return true;
}

static bool cedar_take(struct video_frame *f)
{
    VideoPicture *p = cdc.request_picture(c.dec, 0);

    if (!p)
        return false;
    f->format = VIDEO_FORMAT_YUV420_VUVU;
    f->addr[0] = p->phyYBufAddr;
    f->addr[1] = p->phyCBufAddr;
    f->addr[2] = 0;
    f->stride = p->nLineStride;
    f->rows = p->nHeight;
    f->crop_x = p->nLeftOffset;
    f->crop_y = p->nTopOffset;
    f->crop_w = (p->nRightOffset > 0 ? p->nRightOffset : p->nWidth) - p->nLeftOffset;
    f->crop_h = (p->nBottomOffset > 0 ? p->nBottomOffset : p->nHeight) - p->nTopOffset;
    f->pts_us = p->nPts;
    f->owner = p;
    return true;
}

static void cedar_release(struct video_frame *f)
{
    cdc.return_picture(c.dec, f->owner);
    c.want_frame = false;
}

/* Pictures taken stay valid: the engine keeps its buffers. */
static void cedar_flush(void)
{
    cdc.reset(c.dec);
    if (c.bsf)
        av_bsf_flush(c.bsf);
    av_packet_unref(c.out);
    c.have_out = c.eos = c.want_data = c.want_frame = false;
}

static bool cedar_drained(void)
{
    int64_t pts;

    return c.eos && c.want_data && !cedar_peek(&pts);
}

static void cedar_close(void)
{
    if (c.dec)
        cdc.destroy(c.dec);
    av_bsf_free(&c.bsf);
    av_packet_free(&c.out);
    av_free(c.csd);
    memset(&c, 0, sizeof c);
}

static const struct video_decoder cedar = {
    .name = "hardware",
    .push = cedar_push, .decode = cedar_decode, .peek = cedar_peek,
    .take = cedar_take, .release = cedar_release, .flush = cedar_flush,
    .drained = cedar_drained, .close = cedar_close,
};

const struct video_decoder *video_cedar_open(const AVStream *st, int64_t frame_us)
{
    const AVCodecParameters *par = st->codecpar;
    const char *bsf_name = NULL;
    const uint8_t *csd = par->extradata;
    int csd_size = par->extradata_size;
    VideoStreamInfo info;
    VConfig config;
    int format;

    switch (par->codec_id)
    {
        case AV_CODEC_ID_H264:
            format = VIDEO_CODEC_FORMAT_H264;
            bsf_name = "h264_mp4toannexb";
            break;
        case AV_CODEC_ID_HEVC:
            format = VIDEO_CODEC_FORMAT_H265;
            bsf_name = "hevc_mp4toannexb";
            break;
        case AV_CODEC_ID_MPEG4:
            format = VIDEO_CODEC_FORMAT_XVID;
            break;
        case AV_CODEC_ID_MPEG2VIDEO:
            format = VIDEO_CODEC_FORMAT_MPEG2;
            break;
        default:
            return NULL;
    }
    if (!profile_supported(par) || !load())
        return NULL;

    memset(&c, 0, sizeof c);
    if (!(c.out = av_packet_alloc()))
        return NULL;
    if (bsf_name)
    {
        if (av_bsf_alloc(av_bsf_get_by_name(bsf_name), &c.bsf) < 0 ||
            avcodec_parameters_copy(c.bsf->par_in, par) < 0)
            goto fail;
        c.bsf->time_base_in = AV_TIME_BASE_Q;
        if (av_bsf_init(c.bsf) < 0)
            goto fail;
        /* Each parameter set gains at most a start-code byte. */
        csd_size = c.bsf->par_out->extradata_size;
        if (!(c.csd = av_malloc(csd_size * 2 + 4)))
            goto fail;
        csd_size = keep_parameter_sets(c.bsf->par_out->extradata, csd_size,
                                       format == VIDEO_CODEC_FORMAT_H265, c.csd);
        csd = c.csd;
    }
    if (!(c.dec = cdc.create()))
        goto fail;

    memset(&info, 0, sizeof info);
    info.eCodecFormat = format;
    info.nWidth = par->width;
    info.nHeight = par->height;
    info.nFrameDuration = (int)frame_us;
    info.nFrameRate = (int)(1000000000LL / frame_us);  /* frames per 1000 s */
    info.bIsFramePackage = 1;
    info.pCodecSpecificData = (char *)csd;
    info.nCodecSpecificDataLen = csd ? csd_size : 0;

    memset(&config, 0, sizeof config);
    config.eOutputPixelFormat = PIXEL_FORMAT_NV21;  /* 10-bit comes out 8-bit */
    config.nVbvBufferSize = STREAM_BYTES;
    /* Left at the default, widths off a multiple of 32 drift green on the Brick. */
    config.nAlignStride = 32;
    config.nDisplayHoldingFrameBufferNum = VIDEO_HELD_FRAMES;
    config.nDecodeSmoothFrameBufferNum = SMOOTH_FRAMES;
    config.memops = memops;
    if (cdc.init(c.dec, &info, &config) != 0)
    {
        fprintf(stderr, "video: the hardware decoder refused the stream\n");
        goto fail;
    }
    cdc.set_log_level(LOG_LEVEL_ERROR);    /* the init rereads it from the config */
    return &cedar;

fail:
    cedar_close();
    return NULL;
}
