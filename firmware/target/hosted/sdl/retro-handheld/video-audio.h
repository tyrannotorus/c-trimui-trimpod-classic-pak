/* Trimpod: a video's sound, played on a mixer channel, and the clock its
 * pictures keep time with. */
#ifndef _VIDEO_AUDIO_H_
#define _VIDEO_AUDIO_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

void video_audio_open(void);
void video_audio_close(void);

/* Stereo frames, 16-bit, at this rate. */
unsigned int video_audio_rate(void);
size_t video_audio_space(void);
size_t video_audio_queued(void);
/* frames NULL writes silence. */
void video_audio_write(const int16_t *frames, size_t count);

/* Drops what's queued; the next frame written plays at pts_us, and the clock
 * holds there until video_clock_start. */
void video_audio_flush(int64_t pts_us);

/* Microseconds into the video: follows the sound as it's heard, and the wall
 * clock while there's none. */
void video_clock_start(void);
void video_clock_pause(bool paused);
int64_t video_clock_us(void);

#endif /* _VIDEO_AUDIO_H_ */
