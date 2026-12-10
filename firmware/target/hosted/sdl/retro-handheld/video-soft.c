/***************************************************************************
 * Trimpod: decodes pictures with FFmpeg, for streams the chip can't do.
 *
 * Each picture is copied into display-engine memory as three planes; 10-bit
 * pictures drop to 8 bits on the way, as the hardware decoder's do.
 ****************************************************************************/
#include <stdio.h>
#include <string.h>
#include <libavcodec/avcodec.h>
#include <libavutil/pixdesc.h>

#include "video-decoder.h"

/* Held, plus one being shown next and a couple decoded ahead. */
#define BUFFERS (VIDEO_HELD_FRAMES + 3)
#define STRIDE_ALIGN 16

struct buffer
{
    uint8_t *mem;
    uint64_t addr;
    bool busy;                  /* queued or taken */
    struct video_frame frame;
};

static struct
{
    AVCodecContext *ctx;
    AVFrame *frame;
    bool have_frame;            /* decoded, waiting for a free buffer */
    bool eos, drained;
    struct buffer buf[BUFFERS];
    size_t buf_size;
    int queue[BUFFERS];         /* ready buffers, oldest first */
    int queued;
} s;

static bool soft_push(AVPacket *pkt)
{
    int ret = avcodec_send_packet(s.ctx, pkt);

    if (ret == AVERROR(EAGAIN))
        return false;
    if (!pkt)
        s.eos = true;
    return true;                        /* errors: the packet is dropped */
}

/* Sized by the first picture. */
static bool alloc_buffers(size_t size)
{
    for (int i = 0; i < BUFFERS; i++)
        if (!(s.buf[i].mem = video_cedar_alloc(size, &s.buf[i].addr)))
        {
            fprintf(stderr, "video: no memory for pictures\n");
            return false;
        }
    s.buf_size = size;
    return true;
}

static bool fill_buffer(struct buffer *b, const AVFrame *f)
{
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(f->format);
    int depth = desc ? desc->comp[0].depth : 0;
    int w = f->width & ~1, h = f->height & ~1;
    int stride = (w + STRIDE_ALIGN - 1) & ~(STRIDE_ALIGN - 1);
    size_t size = (size_t)stride * h * 3 / 2;
    uint8_t *plane;

    if (!desc || av_pix_fmt_count_planes(f->format) != 3 || desc->log2_chroma_w != 1 ||
        desc->log2_chroma_h != 1 || (depth != 8 && depth != 10) ||
        (desc->flags & (AV_PIX_FMT_FLAG_BE | AV_PIX_FMT_FLAG_RGB)))
    {
        fprintf(stderr, "video: can't show %s pictures\n",
                desc ? desc->name : "unknown");
        return false;
    }
    if (!s.buf_size && !alloc_buffers(size))
        return false;
    if (size != s.buf_size)
    {
        fprintf(stderr, "video: the picture size changed\n");
        return false;
    }

    plane = b->mem;
    for (int p = 0; p < 3; p++)
    {
        int pw = p ? w / 2 : w, ph = p ? h / 2 : h, pstride = p ? stride / 2 : stride;

        for (int y = 0; y < ph; y++)
        {
            const uint8_t *from = f->data[p] + (ptrdiff_t)y * f->linesize[p];
            uint8_t *to = plane + (size_t)y * pstride;

            if (depth == 8)
                memcpy(to, from, pw);
            else
                for (int x = 0; x < pw; x++)
                    to[x] = ((const uint16_t *)from)[x] >> 2;
        }
        b->frame.addr[p] = b->addr + (plane - b->mem);
        plane += (size_t)pstride * ph;
    }
    video_cedar_flush_cache(b->mem, size);

    b->frame.format = VIDEO_FORMAT_YUV420_P;
    b->frame.stride = stride;
    b->frame.rows = h;
    b->frame.crop_x = b->frame.crop_y = 0;
    b->frame.crop_w = w;
    b->frame.crop_h = h;
    b->frame.pts_us = f->best_effort_timestamp;
    b->frame.owner = b;
    return true;
}

static int soft_decode(void)
{
    struct buffer *b = NULL;

    if (!s.have_frame)
    {
        int ret = avcodec_receive_frame(s.ctx, s.frame);

        if (ret == AVERROR_EOF)
            s.drained = true;
        if (ret < 0)
            return 0;
        s.have_frame = true;
    }
    for (int i = 0; i < BUFFERS && !b; i++)
        if (!s.buf[i].busy)
            b = &s.buf[i];
    if (!b)
        return 0;
    if (!fill_buffer(b, s.frame))
        return -1;
    av_frame_unref(s.frame);
    s.have_frame = false;
    b->busy = true;
    s.queue[s.queued++] = b - s.buf;
    return 1;
}

static bool soft_peek(int64_t *pts_us)
{
    if (!s.queued)
        return false;
    *pts_us = s.buf[s.queue[0]].frame.pts_us;
    return true;
}

static bool soft_take(struct video_frame *f)
{
    if (!s.queued)
        return false;
    *f = s.buf[s.queue[0]].frame;
    memmove(s.queue, s.queue + 1, --s.queued * sizeof s.queue[0]);
    return true;
}

static void soft_release(struct video_frame *f)
{
    ((struct buffer *)f->owner)->busy = false;
}

static void soft_flush(void)
{
    avcodec_flush_buffers(s.ctx);
    av_frame_unref(s.frame);
    for (int i = 0; i < s.queued; i++)
        s.buf[s.queue[i]].busy = false;
    s.queued = 0;
    s.have_frame = s.eos = s.drained = false;
}

static bool soft_drained(void)
{
    return s.drained && !s.have_frame && !s.queued;
}

static void soft_close(void)
{
    avcodec_free_context(&s.ctx);
    av_frame_free(&s.frame);
    for (int i = 0; i < BUFFERS; i++)
        if (s.buf[i].mem)
            video_cedar_free(s.buf[i].mem);
    memset(&s, 0, sizeof s);
}

static const struct video_decoder soft = {
    .name = "software",
    .push = soft_push, .decode = soft_decode, .peek = soft_peek,
    .take = soft_take, .release = soft_release, .flush = soft_flush,
    .drained = soft_drained, .close = soft_close,
};

const struct video_decoder *video_soft_open(const AVStream *st)
{
    const AVCodec *codec = avcodec_find_decoder(st->codecpar->codec_id);

    memset(&s, 0, sizeof s);
    if (!codec || !(s.ctx = avcodec_alloc_context3(codec)) ||
        !(s.frame = av_frame_alloc()) ||
        avcodec_parameters_to_context(s.ctx, st->codecpar) < 0)
        goto fail;
    s.ctx->pkt_timebase = AV_TIME_BASE_Q;
    s.ctx->thread_count = 0;            /* one per core */
    s.ctx->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
    if (avcodec_open2(s.ctx, codec, NULL) < 0)
        goto fail;
    return &soft;

fail:
    fprintf(stderr, "video: no software decoder for %s\n",
            avcodec_get_name(st->codecpar->codec_id));
    soft_close();
    return NULL;
}
