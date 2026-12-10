/***************************************************************************
 * Trimpod: a video's sound and the clock its pictures keep time with.
 *
 * The player writes decoded sound into a ring that a mixer channel plays, so
 * it follows every route change as music does.  Each time the mixer takes
 * some, the clock is pulled toward the time of the sample now reaching the ear;
 * between those, and through gaps in the sound, it runs on the wall clock.
 ****************************************************************************/
#include <pthread.h>
#include <string.h>
#include <time.h>

#include "config.h"
#include "pcm_mixer.h"
#include "trimpod_alsa.h"
#include "video-audio.h"

#define CHANNELS     2
#define RING_FRAMES  (1u << 17)         /* ~2.7 s at 48 kHz */
/* A chunk handed to the mixer. */
#define CHUNK_FRAMES 512
/* Beyond this the clock jumps to the sound; within it, eases over ~16 chunks. */
#define SNAP_US      50000
#define EASE_SHIFT   4

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int16_t ring[RING_FRAMES * CHANNELS];
static uint64_t read_pos, write_pos;
static uint64_t base_pos;               /* the frame that plays at base_us */
static int64_t base_us;
static unsigned int rate;
static int16_t chunk[CHUNK_FRAMES * CHANNELS];

static bool started, paused;
static int64_t held_us;                 /* the clock while stopped or paused */
static int64_t offset_us;               /* the clock minus the monotonic time */

static int64_t mono_us(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

/* The mixer's callback, on the PCM writer's thread. */
static void get_more(const void **start, size_t *size)
{
    size_t n = 0;

    pthread_mutex_lock(&lock);
    if (started && !paused)
    {
        uint64_t avail = write_pos - read_pos;

        n = avail < CHUNK_FRAMES ? avail : CHUNK_FRAMES;
        for (size_t i = 0; i < n; i++)
            memcpy(&chunk[i * CHANNELS],
                   &ring[((read_pos + i) % RING_FRAMES) * CHANNELS],
                   CHANNELS * sizeof chunk[0]);
        if (n)
        {
            int64_t pts = base_us + (int64_t)(read_pos - base_pos) * 1000000 / rate;
            int64_t ahead = pcm_alsa_output_delay_us() +
                            (int64_t)MIX_FRAME_SAMPLES * 1000000 / rate;
            int64_t error = pts - ahead - mono_us() - offset_us;

            offset_us += error > SNAP_US || error < -SNAP_US ? error
                                                             : error >> EASE_SHIFT;
        }
        read_pos += n;
    }
    pthread_mutex_unlock(&lock);
    if (!n)
    {
        n = CHUNK_FRAMES;               /* silence keeps the output open */
        memset(chunk, 0, sizeof chunk);
    }
    *start = chunk;
    *size = n * CHANNELS * sizeof chunk[0];
}

static const struct mixer_play_cbs play_cbs = { .get_more = get_more };

void video_audio_open(void)
{
    rate = mixer_get_frequency();
    video_audio_flush(0);
    paused = false;
    mixer_channel_set_amplitude(PCM_MIXER_CHAN_VIDEO, MIX_AMP_UNITY);
    mixer_channel_play_data(PCM_MIXER_CHAN_VIDEO, &play_cbs, NULL, 0);
}

void video_audio_close(void)
{
    mixer_channel_stop(PCM_MIXER_CHAN_VIDEO);   /* waits out get_more */
}

unsigned int video_audio_rate(void)
{
    return rate;
}

size_t video_audio_queued(void)
{
    size_t queued;

    pthread_mutex_lock(&lock);
    queued = write_pos - read_pos;
    pthread_mutex_unlock(&lock);
    return queued;
}

size_t video_audio_space(void)
{
    return RING_FRAMES - video_audio_queued();
}

void video_audio_write(const int16_t *frames, size_t count)
{
    pthread_mutex_lock(&lock);
    if (count > RING_FRAMES - (write_pos - read_pos))
        count = RING_FRAMES - (write_pos - read_pos);
    for (size_t i = 0; i < count; i++)
    {
        int16_t *to = &ring[((write_pos + i) % RING_FRAMES) * CHANNELS];

        if (frames)
            memcpy(to, &frames[i * CHANNELS], CHANNELS * sizeof *to);
        else
            memset(to, 0, CHANNELS * sizeof *to);
    }
    write_pos += count;
    pthread_mutex_unlock(&lock);
}

void video_audio_flush(int64_t pts_us)
{
    pthread_mutex_lock(&lock);
    read_pos = base_pos = write_pos;
    base_us = held_us = pts_us;
    started = false;
    pthread_mutex_unlock(&lock);
}

void video_clock_start(void)
{
    pthread_mutex_lock(&lock);
    offset_us = held_us - mono_us();
    started = true;
    pthread_mutex_unlock(&lock);
}

void video_clock_pause(bool pause)
{
    pthread_mutex_lock(&lock);
    if (pause && !paused && started)
        held_us = mono_us() + offset_us;
    else if (!pause && paused && started)
        offset_us = held_us - mono_us();
    paused = pause;
    pthread_mutex_unlock(&lock);
}

int64_t video_clock_us(void)
{
    int64_t now;

    pthread_mutex_lock(&lock);
    now = started && !paused ? mono_us() + offset_us : held_us;
    pthread_mutex_unlock(&lock);
    return now;
}
