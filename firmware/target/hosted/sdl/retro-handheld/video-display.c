/***************************************************************************
 * Trimpod: shows decoded pictures on a display-engine layer.
 *
 * The layer is channel 0 (the one that scales YUV), stacked above the app
 * window's layer, so the window needs no transparency.  The Now Playing strip
 * stays visible because the picture's window is cut short above it.
 ****************************************************************************/
#include <sys/ioctl.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "config.h"
#include "video-display.h"

/* The 4.9 BSP's sunxi_display2.h (A133, H616/H700): the layout is kernel ABI. */
#define DISP_DEV              "/dev/disp"
#define DISP_GET_SCN_WIDTH    0x07
#define DISP_GET_SCN_HEIGHT   0x08
#define DISP_LAYER_SET_CONFIG 0x47
#define DISP_LAYER_GET_CONFIG 0x48
#define DISP_BT709            0x101
#define DISP_BT601            0x104
#define DISP_BT709_F          0x201
#define DISP_BT601_F          0x204
#define DISP_CHANNELS         4
#define DISP_LAYERS           4

struct disp_rect   { int x, y; unsigned int width, height; };
struct disp_rectsz { unsigned int width, height; };
struct disp_rect64 { long long x, y, width, height; };

struct disp_fb_info
{
    unsigned long long addr[3];
    struct disp_rectsz size[3];
    unsigned int align[3];
    int format;
    int color_space;
    unsigned int trd_right_addr[3];
    bool pre_multiply;
    struct disp_rect64 crop;    /* 32.32 fixed point */
    int flags;
    int scan;
};

struct disp_layer_info
{
    int mode;                   /* 0: buffer */
    unsigned char zorder;
    unsigned char alpha_mode;   /* 1: global alpha */
    unsigned char alpha_value;
    struct disp_rect screen_win;
    bool b_trd_out;
    int out_trd_mode;
    union
    {
        unsigned int color;
        struct disp_fb_info fb;
    };
    unsigned int id;
};

struct disp_layer_config
{
    struct disp_layer_info info;
    bool enable;
    unsigned int channel;
    unsigned int layer_id;
};

#define VIDEO_CHANNEL 0
/* A config applies at the next vsync. */
#define DISP_LATCH_US 50000

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int disp_fd = -1;
static int screen_w, screen_h, color_space;
static unsigned char zorder;

static struct video_frame frame;
static bool have_frame;
static int  ratio_num, ratio_den;
static bool stretch, visible;
static int  overlay_rows;

static int disp_ioctl(unsigned long cmd, void *arg)
{
    unsigned long args[4] = { 0, (unsigned long)arg, 1, 0 };

    return ioctl(disp_fd, cmd, args);
}

/* Above every other layer that's up: the app window's. */
static void find_zorder(void)
{
    int top = -1;

    for (unsigned int ch = 0; ch < DISP_CHANNELS; ch++)
        for (unsigned int l = 0; l < DISP_LAYERS; l++)
        {
            struct disp_layer_config c;

            if (ch == VIDEO_CHANNEL)
                continue;
            memset(&c, 0, sizeof c);
            c.channel = ch;
            c.layer_id = l;
            if (disp_ioctl(DISP_LAYER_GET_CONFIG, &c) == 0 && c.enable &&
                c.info.zorder > top)
                top = c.info.zorder;
        }
    zorder = top + 1;
}

/* The picture's window: the limiting edge matches the screen.  A layer that
 * runs past an edge shows nothing, so the window stays on it. */
static bool layout(struct disp_layer_config *c)
{
    long num = ratio_num > 0 ? ratio_num : frame.crop_w;
    long den = ratio_den > 0 ? ratio_den : frame.crop_h;
    long w = screen_w, h = screen_h, limit;
    long long crop_h = (long long)frame.crop_h << 32;

    if (!stretch && num > 0 && den > 0)
    {
        if (num * screen_h > den * screen_w)
            h = w * den / num;
        else
            w = h * num / den;
    }
    w &= ~1;
    h &= ~1;
    c->info.screen_win.x = (screen_w - w) / 2;
    c->info.screen_win.y = (screen_h - h) / 2;

    /* Cut at the strip, cropping the picture to match. */
    limit = screen_h - overlay_rows * screen_h / LCD_HEIGHT;
    if (c->info.screen_win.y + h > limit)
    {
        long cut = (limit - c->info.screen_win.y) & ~1;

        if (cut <= 0)
            return false;
        crop_h = crop_h / h * cut;
        h = cut;
    }
    c->info.screen_win.width = w;
    c->info.screen_win.height = h;
    c->info.fb.crop.x = (long long)frame.crop_x << 32;
    c->info.fb.crop.y = (long long)frame.crop_y << 32;
    c->info.fb.crop.width = (long long)frame.crop_w << 32;
    c->info.fb.crop.height = crop_h;
    return true;
}

static void apply(void)
{
    struct disp_layer_config c;
    struct disp_fb_info *fb = &c.info.fb;

    if (disp_fd < 0)
        return;
    memset(&c, 0, sizeof c);
    c.channel = VIDEO_CHANNEL;
    if (visible && have_frame && layout(&c))
    {
        bool planar = frame.format == VIDEO_FORMAT_YUV420_P;

        c.enable = true;
        c.info.zorder = zorder;
        c.info.alpha_mode = 1;
        c.info.alpha_value = 0xff;
        fb->format = frame.format;
        fb->color_space = color_space;
        for (int i = 0; i < 3; i++)
            fb->addr[i] = frame.addr[i];
        fb->size[0].width = frame.stride;
        fb->size[0].height = frame.rows;
        fb->size[1].width = fb->size[2].width = frame.stride / 2;
        fb->size[1].height = fb->size[2].height = frame.rows / 2;
        if (!planar)
            fb->size[2].width = fb->size[2].height = 0;
    }
    if (disp_ioctl(DISP_LAYER_SET_CONFIG, &c) < 0)
        fprintf(stderr, "video: display layer: %s\n", strerror(errno));
}

bool video_display_open(bool hd_colors, bool full_range)
{
    pthread_mutex_lock(&lock);
    disp_fd = open(DISP_DEV, O_RDWR | O_CLOEXEC);
    if (disp_fd >= 0)
    {
        screen_w = disp_ioctl(DISP_GET_SCN_WIDTH, NULL);
        screen_h = disp_ioctl(DISP_GET_SCN_HEIGHT, NULL);
        if (screen_w <= 0 || screen_h <= 0)
        {
            close(disp_fd);
            disp_fd = -1;
        }
    }
    if (disp_fd >= 0)
    {
        color_space = hd_colors ? (full_range ? DISP_BT709_F : DISP_BT709)
                                : (full_range ? DISP_BT601_F : DISP_BT601);
        find_zorder();
        have_frame = false;
    }
    pthread_mutex_unlock(&lock);
    if (disp_fd < 0)
        fprintf(stderr, "video: no display engine\n");
    return disp_fd >= 0;
}

void video_display_drop_frame(void)
{
    pthread_mutex_lock(&lock);
    have_frame = false;
    apply();
    pthread_mutex_unlock(&lock);
    usleep(DISP_LATCH_US);
}

void video_display_close(void)
{
    if (disp_fd < 0)
        return;
    video_display_drop_frame();
    pthread_mutex_lock(&lock);
    close(disp_fd);
    disp_fd = -1;
    pthread_mutex_unlock(&lock);
}

void video_display_show(const struct video_frame *f)
{
    pthread_mutex_lock(&lock);
    frame = *f;
    have_frame = true;
    apply();
    pthread_mutex_unlock(&lock);
}

void video_display_set_aspect(int num, int den, bool fill)
{
    pthread_mutex_lock(&lock);
    ratio_num = num;
    ratio_den = den;
    stretch = fill;
    apply();
    pthread_mutex_unlock(&lock);
}

void video_display_set_visible(bool on, int rows)
{
    pthread_mutex_lock(&lock);
    visible = on;
    overlay_rows = rows;
    apply();
    pthread_mutex_unlock(&lock);
}
