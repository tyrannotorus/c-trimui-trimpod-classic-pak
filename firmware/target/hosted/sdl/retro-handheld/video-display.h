/* Trimpod: shows decoded pictures on a display-engine layer over the app window. */
#ifndef _VIDEO_DISPLAY_H_
#define _VIDEO_DISPLAY_H_

#include <stdbool.h>
#include <stdint.h>

/* Display-engine pixel formats (sunxi_display2.h). */
#define VIDEO_FORMAT_YUV420_P    0x48   /* Y, U and V planes */
#define VIDEO_FORMAT_YUV420_VUVU 0x4d   /* Y plane, then V/U pairs: NV21 */

/* A picture stays readable until this many newer ones have gone up: the engine
 * swaps layers at a vsync, not when told. */
#define VIDEO_HELD_FRAMES 3

struct video_frame
{
    int      format;
    uint64_t addr[3];           /* plane addresses as the display engine sees them */
    int      stride;            /* luma pixels per row */
    int      rows;              /* luma rows */
    int      crop_x, crop_y, crop_w, crop_h;
    int64_t  pts_us;
    void    *owner;             /* the decoder's handle */
};

/* False if there's no display engine. */
bool video_display_open(bool hd_colors, bool full_range);
/* Takes the layer down; returns once no frame is read any more. */
void video_display_close(void);
/* Takes the layer down until the next show, as close. */
void video_display_drop_frame(void);
void video_display_show(const struct video_frame *frame);

/* Kept between videos.  ratio 0:0 = the picture's own shape. */
void video_display_set_aspect(int ratio_num, int ratio_den, bool stretch);
/* The bottom overlay_rows LCD rows stay clear of the picture. */
void video_display_set_visible(bool visible, int overlay_rows);

#endif /* _VIDEO_DISPLAY_H_ */
