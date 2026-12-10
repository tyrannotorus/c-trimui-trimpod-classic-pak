/* Trimpod: the picture decoders the video player can use.  Timestamps are
 * microseconds into the video. */
#ifndef _VIDEO_DECODER_H_
#define _VIDEO_DECODER_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <libavformat/avformat.h>

#include "video-display.h"

struct video_decoder
{
    const char *name;
    /* Takes the packet, unless there's no room for it yet.  NULL: end of stream. */
    bool (*push)(AVPacket *pkt);
    /* > 0: made progress; 0: waiting for data or a returned frame; < 0: failed. */
    int  (*decode)(void);
    bool (*peek)(int64_t *pts_us);
    bool (*take)(struct video_frame *frame);
    void (*release)(struct video_frame *frame);
    /* Drops everything decoded but not taken. */
    void (*flush)(void);
    bool (*drained)(void);
    /* Every frame taken must be released first. */
    void (*close)(void);
};

/* The chip's decoder, or NULL if it can't decode this stream. */
const struct video_decoder *video_cedar_open(const AVStream *st, int64_t frame_us);
/* FFmpeg's, into frames the display engine can read. */
const struct video_decoder *video_soft_open(const AVStream *st);

/* Display-engine memory, from the chip decoder's allocator. */
void *video_cedar_alloc(size_t size, uint64_t *addr);
void video_cedar_free(void *mem);
void video_cedar_flush_cache(void *mem, size_t size);

#endif /* _VIDEO_DECODER_H_ */
