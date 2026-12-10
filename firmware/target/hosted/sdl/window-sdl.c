/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This software is distributed on an "AS IS" basis, WITHOUT WARRANTY OF ANY
 * KIND, either express or implied.
 *
 ****************************************************************************/

#include <SDL.h>
#include "sim-ui-defines.h"
#include "window-sdl.h"
#include "lcd-sdl.h"
#include "misc.h"
#include "lcd.h"        /* lcd_panel_is_dark: no presents while the panel is off */
#include "panic.h"

/* Trimpod renders through an OpenGL ES 2/3 context (not an SDL_Renderer) so the
 * Milkdrop visualizer (projectM) can draw into the same window. In normal UI
 * mode we upload the LCD surface to a texture and draw it as a full-window
 * quad (nearest-filtered upscale). */
#include <GLES2/gl2.h>

extern SDL_Surface *lcd_surface;

SDL_Surface  *sim_lcd_surface;

SDL_mutex *window_mutex;

SDL_Window   *sdlWindow;

static bool window_adjustment_needed;
int lcd_runtime_width = LCD_MIN_WIDTH;

/* When the Milkdrop visualizer is running it owns the GL context and the window;
 * suppress the normal LCD presentation so other Rockbox threads' lcd_update()
 * calls don't fight for the context. */
volatile bool trimpod_viz_active = false;

static SDL_GLContext gl_ctx = NULL;
static GLuint gl_lcd_tex = 0, gl_prog = 0, gl_vbo = 0;
static GLint  gl_u_fade = -1;
static int gl_tex_w = 0, gl_tex_h = 0; /* size gl_lcd_tex is currently allocated for */

static const char *gl_vs_src =
    "attribute vec2 a_pos;\n"
    "attribute vec2 a_uv;\n"
    "varying vec2 v_uv;\n"
    "void main(){ v_uv = a_uv; gl_Position = vec4(a_pos, 0.0, 1.0); }\n";
static const char *gl_fs_src =
    "precision mediump float;\n"
    "varying vec2 v_uv;\n"
    "uniform sampler2D u_tex;\n"
    "uniform float u_fade;\n"   /* 1 = normal, 0 = black (visualizer entry fade) */
    /* .bgr, not .rgb: the 24-bit Rockbox framebuffer stores blue first (lcd.h:
     * fb_data is {b, g, r}) and it is uploaded verbatim as GL_RGB, so the swizzle
     * here puts the channels back in order -- free, vs. a per-frame conversion. */
    "void main(){ gl_FragColor = vec4(texture2D(u_tex, v_uv).bgr * u_fade, 1.0); }\n";

static GLuint gl_compile(GLenum type, const char *src)
{
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok)
    {
        char log[512];
        glGetShaderInfoLog(s, sizeof(log), NULL, log);
        panicf("GL shader compile failed: %s", log);
    }
    return s;
}

static void gl_init_present(void)
{
    /* full-window quad: pos.xy, uv.xy; v flipped so texture row 0 is at top */
    static const GLfloat verts[] = {
        -1.f, -1.f, 0.f, 1.f,
         1.f, -1.f, 1.f, 1.f,
        -1.f,  1.f, 0.f, 0.f,
         1.f,  1.f, 1.f, 0.f,
    };
    GLuint vs = gl_compile(GL_VERTEX_SHADER, gl_vs_src);
    GLuint fs = gl_compile(GL_FRAGMENT_SHADER, gl_fs_src);
    gl_prog = glCreateProgram();
    glAttachShader(gl_prog, vs);
    glAttachShader(gl_prog, fs);
    glBindAttribLocation(gl_prog, 0, "a_pos");
    glBindAttribLocation(gl_prog, 1, "a_uv");
    glLinkProgram(gl_prog);
    gl_u_fade = glGetUniformLocation(gl_prog, "u_fade");

    glGenBuffers(1, &gl_vbo);
    glBindBuffer(GL_ARRAY_BUFFER, gl_vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);

    glGenTextures(1, &gl_lcd_tex);
    gl_tex_w = gl_tex_h = 0;   /* fresh texture: next present must allocate it */
    glBindTexture(GL_TEXTURE_2D, gl_lcd_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}

/* Ensure our GL context is current on the calling (Rockbox) thread. Rockbox sim
 * threads are serialized, but lcd_update() may run on different threads over
 * time, so re-bind defensively before issuing GL calls. */
void sdl_gl_make_current(void)
{
    if (gl_ctx)
        SDL_GL_MakeCurrent(sdlWindow, gl_ctx);
}

SDL_GLContext sdl_gl_get_context(void)
{
    return gl_ctx;
}

/* Upload an LCD surface and draw it to fill the window (fade 1=normal, 0=black),
 * then swap. */
static void gl_present_lcd_fade(SDL_Surface *src, float fade)
{
    int w, h;

    SDL_GL_GetDrawableSize(sdlWindow, &w, &h);
    glViewport(0, 0, w, h);
    glDisable(GL_DEPTH_TEST);   /* projectM may leave these on */
    glDisable(GL_BLEND);
    glClearColor(0.f, 0.f, 0.f, 1.f);
    glClear(GL_COLOR_BUFFER_BIT);

    glUseProgram(gl_prog);
    glUniform1f(gl_u_fade, fade);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, gl_lcd_tex);
    /* The LCD surface is 24bpp RGB888 -- byte order R,G,B, exactly what
     * GL_RGB/GL_UNSIGNED_BYTE expects -- so it uploads verbatim: no conversion
     * pass, and a quarter less data than RGBA.  SDL pads surface rows to 4 bytes
     * and GL's default unpack alignment is 4, so the strides agree for any width
     * (the alignment is left alone -- it is global state projectM shares).
     * Only a size change re-specifies the texture (that reallocates); otherwise
     * update in place. */
    if (src->w != gl_tex_w || src->h != gl_tex_h)
    {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, src->w, src->h, 0,
                     GL_RGB, GL_UNSIGNED_BYTE, src->pixels);
        gl_tex_w = src->w;
        gl_tex_h = src->h;
    }
    else
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, src->w, src->h,
                        GL_RGB, GL_UNSIGNED_BYTE, src->pixels);

    glBindBuffer(GL_ARRAY_BUFFER, gl_vbo);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), (void *)0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat),
                          (void *)(2 * sizeof(GLfloat)));
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

    SDL_GL_SwapWindow(sdlWindow);
}

/* Present the current LCD framebuffer faded toward black (1=normal, 0=black) and
 * swap.  Used for the visualizer entry fade-out (same fade technique as the
 * visualizer's own preset transitions, applied to the Now Playing image). */
void sdl_gl_present_lcd_fade(float fade)
{
    sdl_gl_make_current();
    gl_present_lcd_fade(sim_lcd_surface, fade);
}

static void get_window_dimensions(int *w, int *h)
{
    if (background)
    {
        *w = UI_WIDTH;
        *h = UI_HEIGHT;
    }
    else
    {
        {
            *w = SIM_LCD_WIDTH;
            *h = SIM_LCD_HEIGHT;
        }
    }
}


void sdl_window_render(void)
{
    if (trimpod_viz_active)
        return;   /* visualizer owns the GL context/window right now */
    if (lcd_panel_is_dark())
        return;   /* panel off: the surfaces stay current, the present is waste */
    sdl_gl_make_current();
    gl_present_lcd_fade(sim_lcd_surface, 1.0f);
}

bool sdl_window_adjust(void)
{
    if (!window_adjustment_needed)
        return false;
    window_adjustment_needed = false;
    sdl_window_render();
    return true;
}

void sdl_window_adjustment_needed(void)
{
    window_adjustment_needed = true;

    /* For MacOS and Windows, we're on a main or
    display thread already, and can immediately
    adjust the window.
    On Linux, we have to defer the update, until
    it is handled by the main thread later. */
}

void sdl_window_setup(void)
{
    int width, height;
    int depth = LCD_DEPTH < 8 ? 16 : LCD_DEPTH;
    Uint32 flags = SDL_WINDOW_ALLOW_HIGHDPI;
    SDL_DisplayMode mode;
    double zoom;

    /* No window-background bitmap on this target: the LCD fills the window.
     * (`background` defaults to true, so it must be cleared here.) */
    background = false;

    /* LCD_HEIGHT rows scaled to the panel's short side; the width follows
     * the panel's shape, so the picture fills it without stretching. */
    if (SDL_GetCurrentDisplayMode(0, &mode) != 0)
        panicf("%s", SDL_GetError());
    zoom = (double)MIN(mode.w, mode.h) / LCD_HEIGHT;
    lcd_runtime_width = MAX(LCD_MIN_WIDTH, MIN(LCD_MAX_WIDTH, (int)(mode.w / zoom)));
    printf("panel %dx%d: LCD %dx%d at zoom %.2f\n",
           mode.w, mode.h, LCD_WIDTH, LCD_HEIGHT, zoom);

    get_window_dimensions(&width, &height);

    /* GLES 3.0 context (projectM needs it); the LCD is presented via GL too. */
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    flags |= SDL_WINDOW_OPENGL;

    if ((sdlWindow = SDL_CreateWindow(UI_TITLE, SDL_WINDOWPOS_CENTERED,
                                   SDL_WINDOWPOS_CENTERED, width * zoom,
                                   height * zoom, flags)) == NULL)
        panicf("%s", SDL_GetError());
    if ((gl_ctx = SDL_GL_CreateContext(sdlWindow)) == NULL)
        panicf("SDL_GL_CreateContext: %s", SDL_GetError());
    SDL_GL_MakeCurrent(sdlWindow, gl_ctx);
    SDL_GL_SetSwapInterval(1);
    gl_init_present();

    /* Surface for LCD content only. Needs to fit largest LCD */
    if ((sim_lcd_surface = SDL_CreateRGBSurface(0,
                                                SIM_LCD_WIDTH, SIM_LCD_HEIGHT,
                                                depth, 0, 0, 0, 0)) == NULL)
        panicf("%s", SDL_GetError());

    window_mutex = SDL_CreateMutex();
}
