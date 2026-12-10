/***************************************************************************
 * Trimpod: plays a video in-app.
 *
 * A thread reads the file with FFmpeg, decodes the pictures on the chip's
 * video engine where it can (video-cedar.c) and with FFmpeg where it can't
 * (video-soft.c), and puts each on a display-engine layer (video-display.c)
 * when the clock reaches it.  The sound is decoded with FFmpeg onto a mixer
 * channel, which also keeps the clock (video-audio.c).  A seek decodes from
 * the keyframe before its target and shows nothing until the target.
 ****************************************************************************/
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswresample/swresample.h>

#include "config.h"
#include "video-audio.h"
#include "video-decoder.h"
#include "video-display.h"
#include "video-target.h"

/* Sound from one packet, resampled: the room it may need. */
#define AUDIO_OUT_FRAMES 16384
/* Sound further than 1/50 s off its timestamp is trimmed or padded. */
#define AUDIO_SLACK_DIV  50
/* The first picture after a seek waits for 1/5 s of sound, for at most 1 s. */
#define PREROLL_AUDIO_DIV 5
#define PREROLL_WAIT_US  1000000
/* Nothing to do: look again after at most this. */
#define IDLE_US          5000
#define DEFAULT_FRAME_US 40000

/* Shared with the UI thread, under lock. */
static struct
{
    pthread_mutex_t lock;
    pthread_t thread;
    bool joinable;              /* UI side only */
    char path[1024];
    int  start_ms;
    bool stop;
    int  seek_ms;               /* -1: none */
    bool alive, started;
    int  duration_ms;
} pl = { .lock = PTHREAD_MUTEX_INITIALIZER };

/* The player thread's own. */
static struct
{
    AVFormatContext *fmt;
    AVPacket *pkt;
    bool have_pkt, eof, eos_sent;
    int vi, ai;
    int64_t start_us;           /* the file's first timestamp */
    int64_t frame_us;
    const struct video_decoder *vdec;
    bool soft;
    struct video_frame held[VIDEO_HELD_FRAMES];
    int held_count;
    AVCodecContext *actx;
    AVFrame *aframe;
    SwrContext *swr;
    int swr_format, swr_rate;
    AVChannelLayout swr_layout;
    int64_t target_us;          /* where playback last (re)started */
    uint64_t audio_frames;      /* sound queued since */
    bool prerolling;
    int64_t preroll_ready_us;   /* when its picture was ready, or 0 */
} ps;

static int16_t audio_out[AUDIO_OUT_FRAMES * 2];

static int64_t mono_us(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

/* ---- the file ---------------------------------------------------------- */

/* Matroska, MP4 and AVI say all this in their headers; MPEG-TS must be read. */
static bool needs_reading(const AVFormatContext *fmt)
{
    for (unsigned int i = 0; i < fmt->nb_streams; i++)
    {
        const AVCodecParameters *par = fmt->streams[i]->codecpar;

        if (par->codec_type == AVMEDIA_TYPE_VIDEO && (!par->width || !par->height))
            return true;
        if (par->codec_type == AVMEDIA_TYPE_AUDIO &&
            (!par->sample_rate || !par->ch_layout.nb_channels))
            return true;
    }
    return false;
}

static AVFormatContext *open_input(const char *path)
{
    AVFormatContext *fmt = NULL;

    av_log_set_level(AV_LOG_ERROR);
    if (avformat_open_input(&fmt, path, NULL, NULL) < 0)
        return NULL;
    if (needs_reading(fmt))
        avformat_find_stream_info(fmt, NULL);
    return fmt;
}

static int64_t start_us(const AVFormatContext *fmt)
{
    return fmt->start_time != AV_NOPTS_VALUE ? fmt->start_time : 0;
}

/* MP4 leaves the whole file's to be worked out from its streams'. */
static int64_t duration_us(const AVFormatContext *fmt)
{
    int64_t longest = 0;

    if (fmt->duration > 0)
        return fmt->duration;
    for (unsigned int i = 0; i < fmt->nb_streams; i++)
    {
        const AVStream *st = fmt->streams[i];

        if (st->duration > 0)
            longest = FFMAX(longest, av_rescale_q(st->duration, st->time_base,
                                                  AV_TIME_BASE_Q));
    }
    return longest;
}

bool retrohh_video_probe(const char *path, struct retrohh_video_info *info)
{
    AVFormatContext *fmt = open_input(path);
    int vi;

    memset(info, 0, sizeof *info);
    if (!fmt)
        return false;
    vi = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
    if (vi >= 0)
    {
        AVStream *st = fmt->streams[vi];
        AVRational sar = av_guess_sample_aspect_ratio(fmt, st, NULL);

        info->width = st->codecpar->width;
        info->height = st->codecpar->height;
        if (sar.num > 0 && sar.den > 0)
            av_reduce(&info->ratio_num, &info->ratio_den,
                      (int64_t)info->width * sar.num, (int64_t)info->height * sar.den,
                      INT_MAX);
        for (unsigned int i = 0;
             i < fmt->nb_chapters && info->chapters < RETROHH_VIDEO_MAX_CHAPTERS; i++)
        {
            const AVChapter *ch = fmt->chapters[i];

            info->chapter_ms[info->chapters++] =
                (av_rescale_q(ch->start, ch->time_base, AV_TIME_BASE_Q) - start_us(fmt)) / 1000;
        }
    }
    avformat_close_input(&fmt);
    return vi >= 0;
}

/* ---- sound ------------------------------------------------------------- */

static bool open_audio(const AVStream *st)
{
    const AVCodec *codec = avcodec_find_decoder(st->codecpar->codec_id);

    if (codec && (ps.actx = avcodec_alloc_context3(codec)) &&
        avcodec_parameters_to_context(ps.actx, st->codecpar) >= 0)
    {
        ps.actx->pkt_timebase = AV_TIME_BASE_Q;
        if (avcodec_open2(ps.actx, codec, NULL) >= 0 && (ps.aframe = av_frame_alloc()))
            return true;
    }
    fprintf(stderr, "video: can't decode %s sound\n",
            avcodec_get_name(st->codecpar->codec_id));
    avcodec_free_context(&ps.actx);
    return false;
}

static bool audio_resampler(const AVFrame *f)
{
    AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;

    if (ps.swr && f->format == ps.swr_format && f->sample_rate == ps.swr_rate &&
        !av_channel_layout_compare(&f->ch_layout, &ps.swr_layout))
        return true;
    swr_free(&ps.swr);
    av_channel_layout_uninit(&ps.swr_layout);
    if (swr_alloc_set_opts2(&ps.swr, &stereo, AV_SAMPLE_FMT_S16, video_audio_rate(),
                            &f->ch_layout, f->format, f->sample_rate, 0, NULL) < 0 ||
        swr_init(ps.swr) < 0 || av_channel_layout_copy(&ps.swr_layout, &f->ch_layout) < 0)
    {
        swr_free(&ps.swr);
        return false;
    }
    ps.swr_format = f->format;
    ps.swr_rate = f->sample_rate;
    return true;
}

/* Keeps the sound on its timestamps: what comes early is trimmed (all of it,
 * before a seek's target), and a gap is filled with silence. */
static void audio_queue(const int16_t *pcm, size_t n, int64_t pts)
{
    unsigned int rate = video_audio_rate();
    int64_t due = ps.target_us + (int64_t)(ps.audio_frames * 1000000 / rate);

    if (pts != AV_NOPTS_VALUE)
    {
        int64_t off = (pts - due) * rate / 1000000;
        int64_t slack = rate / AUDIO_SLACK_DIV;

        if (off < -slack)
        {
            size_t skip = (uint64_t)-off < n ? (size_t)-off : n;

            pcm += skip * 2;
            n -= skip;
        }
        else if (off > slack)
        {
            size_t room = video_audio_space(), gap = (size_t)off;

            room = room > n ? room - n : 0;
            if (gap > room)
                gap = room;
            video_audio_write(NULL, gap);
            ps.audio_frames += gap;
        }
    }
    video_audio_write(pcm, n);
    ps.audio_frames += n;
}

/* NULL drains the decoder. */
static void audio_decode(const AVPacket *pkt)
{
    if (avcodec_send_packet(ps.actx, pkt) < 0)
        return;
    while (avcodec_receive_frame(ps.actx, ps.aframe) >= 0)
    {
        uint8_t *out = (uint8_t *)audio_out;
        int n = audio_resampler(ps.aframe)
              ? swr_convert(ps.swr, &out, AUDIO_OUT_FRAMES,
                            (const uint8_t *const *)ps.aframe->extended_data,
                            ps.aframe->nb_samples)
              : 0;

        if (n > 0)
            audio_queue(audio_out, n, ps.aframe->best_effort_timestamp);
        av_frame_unref(ps.aframe);
    }
}

/* ---- pictures ---------------------------------------------------------- */

static void release_held(void)
{
    for (int i = 0; i < ps.held_count; i++)
        ps.vdec->release(&ps.held[i]);
    ps.held_count = 0;
}

static void show(struct video_frame *f)
{
    video_display_show(f);
    if (ps.held_count == VIDEO_HELD_FRAMES)
    {
        ps.vdec->release(&ps.held[0]);
        memmove(ps.held, ps.held + 1, --ps.held_count * sizeof ps.held[0]);
    }
    ps.held[ps.held_count++] = *f;
}

static int64_t preroll(int64_t pts)
{
    struct video_frame f;
    int64_t now = mono_us();

    if (pts + ps.frame_us / 2 < ps.target_us)
    {
        if (ps.vdec->take(&f))          /* decoded only to reach the target */
            ps.vdec->release(&f);
        return 0;
    }
    if (!ps.preroll_ready_us)
        ps.preroll_ready_us = now;
    if (ps.actx && !ps.eof && now - ps.preroll_ready_us < PREROLL_WAIT_US &&
        video_audio_queued() < video_audio_rate() / PREROLL_AUDIO_DIV)
        return IDLE_US;
    if (!ps.vdec->take(&f))
        return 0;
    show(&f);
    ps.prerolling = false;
    video_clock_start();
    pthread_mutex_lock(&pl.lock);
    pl.started = true;
    pthread_mutex_unlock(&pl.lock);
    return 0;
}

/* Microseconds until there may be something to do. */
static int64_t present(void)
{
    struct video_frame f;
    int64_t pts, next, now;

    if (!ps.vdec->peek(&pts))
        return IDLE_US;
    if (ps.prerolling)
        return preroll(pts);
    now = video_clock_us();
    if (pts > now)
        return pts - now;
    if (!ps.vdec->take(&f))
        return 0;
    /* Over a frame late, with a later one due already: skipped. */
    if (now - pts > ps.frame_us && ps.vdec->peek(&next) && next <= now)
        ps.vdec->release(&f);
    else
        show(&f);
    return 0;
}

/* ---- the player thread ------------------------------------------------- */

/* What's queued goes; the picture showing stays up until the next one. */
static void restart(int64_t target_us)
{
    if (ps.have_pkt)
        av_packet_unref(ps.pkt);
    ps.have_pkt = ps.eof = ps.eos_sent = false;
    ps.vdec->flush();
    if (ps.actx)
        avcodec_flush_buffers(ps.actx);
    swr_free(&ps.swr);
    video_audio_flush(target_us);
    ps.target_us = target_us;
    ps.audio_frames = 0;
    ps.prerolling = true;
    ps.preroll_ready_us = 0;
}

static void seek_to(int64_t target_us)
{
    int64_t ts = target_us + ps.start_us;

    if (avformat_seek_file(ps.fmt, -1, INT64_MIN, ts, ts, 0) < 0)
        fprintf(stderr, "video: can't seek to %lld s\n", (long long)(target_us / 1000000));
    restart(target_us);
}

static void to_us(AVPacket *pkt)
{
    av_packet_rescale_ts(pkt, ps.fmt->streams[pkt->stream_index]->time_base,
                         AV_TIME_BASE_Q);
    if (pkt->pts != AV_NOPTS_VALUE)
        pkt->pts -= ps.start_us;
    if (pkt->dts != AV_NOPTS_VALUE)
        pkt->dts -= ps.start_us;
}

/* False: no room for it yet. */
static bool route(AVPacket *pkt)
{
    if (pkt->stream_index == ps.vi)
        return ps.vdec->push(pkt);
    if (pkt->stream_index == ps.ai)
    {
        if (video_audio_space() >= AUDIO_OUT_FRAMES)
            audio_decode(pkt);
        else if (!ps.prerolling)
            return false;
        /* else the sound is far ahead of the pictures in the file, and waiting
         * for room would wait forever: dropped. */
    }
    return true;
}

/* When the chip turns out not to manage a stream after all. */
static bool fall_back_to_software(void)
{
    int64_t at = ps.prerolling ? ps.target_us : video_clock_us();

    if (ps.soft)
        return false;
    fprintf(stderr, "video: the hardware decoder failed; decoding in software\n");
    video_display_drop_frame();
    release_held();
    ps.vdec->close();
    ps.soft = true;
    if (!(ps.vdec = video_soft_open(ps.fmt->streams[ps.vi])))
        return false;
    seek_to(at);
    return true;
}

static bool player_open(void)
{
    const AVStream *vst;
    const AVCodecParameters *par;
    AVRational rate;
    bool hd;

    if (!(ps.fmt = open_input(pl.path)) || !(ps.pkt = av_packet_alloc()))
        return false;
    ps.vi = av_find_best_stream(ps.fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
    if (ps.vi < 0)
        return false;
    ps.ai = av_find_best_stream(ps.fmt, AVMEDIA_TYPE_AUDIO, -1, ps.vi, NULL, 0);
    if (ps.ai >= 0 && !open_audio(ps.fmt->streams[ps.ai]))
        ps.ai = -1;
    for (unsigned int i = 0; i < ps.fmt->nb_streams; i++)
        if ((int)i != ps.vi && (int)i != ps.ai)
            ps.fmt->streams[i]->discard = AVDISCARD_ALL;
    ps.start_us = start_us(ps.fmt);

    vst = ps.fmt->streams[ps.vi];
    par = vst->codecpar;
    rate = av_guess_frame_rate(ps.fmt, (AVStream *)vst, NULL);
    ps.frame_us = rate.num > 0 && rate.den > 0 ? av_rescale(1000000, rate.den, rate.num)
                                               : DEFAULT_FRAME_US;
    if (ps.frame_us <= 0)
        ps.frame_us = DEFAULT_FRAME_US;
    if (!(ps.vdec = video_cedar_open(vst, ps.frame_us)))
    {
        ps.soft = true;
        if (!(ps.vdec = video_soft_open(vst)))
            return false;
    }
    fprintf(stderr, "video: %s %dx%d, %s decoder\n", avcodec_get_name(par->codec_id),
            par->width, par->height, ps.vdec->name);

    hd = par->color_space == AVCOL_SPC_BT709 ||
         (par->color_space != AVCOL_SPC_BT470BG && par->color_space != AVCOL_SPC_SMPTE170M &&
          par->color_space != AVCOL_SPC_FCC && par->height >= 720);
    if (!video_display_open(hd, par->color_range == AVCOL_RANGE_JPEG))
        return false;

    pthread_mutex_lock(&pl.lock);
    pl.duration_ms = (int)(duration_us(ps.fmt) / 1000);
    pthread_mutex_unlock(&pl.lock);
    return true;
}

static void player_close(void)
{
    video_display_close();              /* before any picture is let go */
    if (ps.vdec)
    {
        release_held();
        ps.vdec->close();
    }
    avcodec_free_context(&ps.actx);
    av_frame_free(&ps.aframe);
    swr_free(&ps.swr);
    av_channel_layout_uninit(&ps.swr_layout);
    av_packet_free(&ps.pkt);
    avformat_close_input(&ps.fmt);
}

static void run(void)
{
    for (;;)
    {
        bool stop, busy = false;
        int seek_ms;
        int64_t wait;

        pthread_mutex_lock(&pl.lock);
        stop = pl.stop;
        seek_ms = pl.seek_ms;
        pl.seek_ms = -1;
        pthread_mutex_unlock(&pl.lock);
        if (stop)
            return;
        if (seek_ms >= 0)
            seek_to(seek_ms * 1000LL);

        if (!ps.have_pkt && !ps.eof)
        {
            if (av_read_frame(ps.fmt, ps.pkt) >= 0)
            {
                to_us(ps.pkt);
                ps.have_pkt = true;
            }
            else
                ps.eof = true;
            busy = true;
        }
        if (ps.have_pkt && route(ps.pkt))
        {
            av_packet_unref(ps.pkt);
            ps.have_pkt = false;
            busy = true;
        }
        if (ps.eof && !ps.eos_sent && ps.vdec->push(NULL))
        {
            ps.eos_sent = true;
            if (ps.actx)
                audio_decode(NULL);
        }

        switch (ps.vdec->decode())
        {
            case 0:
                break;
            case 1:
                busy = true;
                break;
            default:
                if (!fall_back_to_software())
                    return;
                busy = true;
                break;
        }
        wait = present();

        /* Over once the pictures are, and the sound has played out. */
        if (ps.eos_sent && ps.vdec->drained() && (ps.prerolling || !video_audio_queued()))
            return;
        if (!busy && wait > 0)
            usleep(wait < IDLE_US ? wait : IDLE_US);
    }
}

static void *player_main(void *arg)
{
    (void)arg;
    memset(&ps, 0, sizeof ps);
    if (player_open())
    {
        if (pl.start_ms > 0)
            seek_to(pl.start_ms * 1000LL);
        else
            restart(0);
        run();
    }
    player_close();
    pthread_mutex_lock(&pl.lock);
    pl.alive = false;
    pthread_mutex_unlock(&pl.lock);
    return NULL;
}

/* ---- the UI's controls ------------------------------------------------- */

bool retrohh_video_start(const char *path, int start_ms)
{
    retrohh_video_stop();
    snprintf(pl.path, sizeof pl.path, "%s", path);
    pl.start_ms = start_ms;
    pl.stop = false;
    pl.seek_ms = -1;
    pl.alive = true;
    pl.started = false;
    pl.duration_ms = 0;
    video_audio_open();
    if (pthread_create(&pl.thread, NULL, player_main, NULL) != 0)
    {
        pl.alive = false;
        video_audio_close();
        return false;
    }
    pl.joinable = true;
    return true;
}

void retrohh_video_stop(void)
{
    if (!pl.joinable)
        return;
    pthread_mutex_lock(&pl.lock);
    pl.stop = true;
    pthread_mutex_unlock(&pl.lock);
    pthread_join(pl.thread, NULL);
    pl.joinable = false;
    video_audio_close();
}

bool retrohh_video_running(void)
{
    bool alive;

    pthread_mutex_lock(&pl.lock);
    alive = pl.alive;
    pthread_mutex_unlock(&pl.lock);
    return alive;
}

bool retrohh_video_status(int *position_ms, int *duration_ms, bool *playing)
{
    bool started;
    int64_t position;

    pthread_mutex_lock(&pl.lock);
    started = pl.started;
    *duration_ms = pl.duration_ms;
    *playing = pl.alive;
    pthread_mutex_unlock(&pl.lock);
    if (!started)
        return false;
    position = video_clock_us() / 1000;
    if (position < 0)
        position = 0;
    if (*duration_ms > 0 && position > *duration_ms)
        position = *duration_ms;
    *position_ms = (int)position;
    return true;
}

void retrohh_video_pause(bool paused)
{
    video_clock_pause(paused);
}

void retrohh_video_seek(int position_ms)
{
    pthread_mutex_lock(&pl.lock);
    pl.seek_ms = position_ms;
    pthread_mutex_unlock(&pl.lock);
}

void retrohh_video_set_aspect(const struct retrohh_video_info *info,
                              enum retrohh_video_aspect aspect)
{
    video_display_set_aspect(info->ratio_num, info->ratio_den,
                             aspect == RETROHH_VIDEO_STRETCH);
}

void retrohh_video_set_overlay(bool video_visible, int overlay_rows)
{
    video_display_set_visible(video_visible, overlay_rows);
}
