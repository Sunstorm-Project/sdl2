/*
 * SDL_sparcfb_video.h — SPARC framebuffer video driver for SDL2
 *
 * Uses X11 for window creation/events, sparc_fb for direct framebuffer
 * rendering (DGA or XShm, auto-selected by sparc_fb_attach_window).
 *
 * Selectable via SDL_VIDEODRIVER=sparcfb
 */
#ifndef SDL_SPARCFB_VIDEO_H
#define SDL_SPARCFB_VIDEO_H

#include "../../SDL_internal.h"
#include "../SDL_sysvideo.h"
#include "sparc_fb.h"
#include "sparc_input.h"

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>

typedef struct {
    /* no_x11=1 selects the direct /dev/fb + /dev/kbd path (DISPLAY unset);
     * no_x11=0 keeps the legacy DGA/XShm-through-X11 path. */
    int no_x11;

    Display *display;
    int screen;
    Visual *visual;
    int depth;

    /* Framebuffer + rendering via sparc_fb */
    sparc_fb_context blit_ctx;

    /* No-X11 path only: raw /dev/kbd + /dev/mouse + serial gamepad */
    sparc_input_context *input_ctx;
} SDL_SunDGA_VideoData;

typedef struct {
    Window xwindow;
    Colormap colormap;  /* private colormap for 8-bit palette */

    /* Actual X window / DGA blit target dimensions */
    int window_width;
    int window_height;

    /* Palette version tracking — push to X colormap only on change */
    unsigned int last_palette_version;

    /* Shadow buffer: app renders here at viewport size (may be smaller
     * than window — nearest-neighbor scaled up in UpdateWindowFramebuffer) */
    unsigned char *shadow_pixels;
    size_t shadow_alloc_size;  /* used by SPARCFB_SHADOW_SAVE diagnostic */
    int shadow_pitch;
    int shadow_width;
    int shadow_height;
    unsigned char *nibble_pixels;
    size_t nibble_size;
    int nibble_active, nibble_high;

} SDL_SunDGA_WindowData;

#endif /* SDL_SPARCFB_VIDEO_H */
