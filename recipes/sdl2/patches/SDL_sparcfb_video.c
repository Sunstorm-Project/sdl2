/*
 * SDL_sparcfb_video.c — SPARC framebuffer video driver for SDL2
 *
 * Two runtime paths selected at VideoInit by $DISPLAY:
 *   • X11-coupled (DISPLAY set): legacy DGA/XShm through an X window.
 *     Windowing + input go through Xlib; sparc_fb does the fast blit.
 *   • Direct framebuffer (DISPLAY unset): no X server needed.
 *     sparc_fb opens /dev/fb + mmaps TCX; sparc_input owns /dev/kbd +
 *     /dev/mouse; palette goes straight to the BT458 DAC.
 *
 * Part of the Sunstorm Project — SDL2 for Solaris 7 SPARC
 */
#include "../../SDL_internal.h"

#ifdef SDL_VIDEO_DRIVER_SPARCFB

#include "SDL_sparcfb_video.h"
#include "SDL_sparcfb_input_geometry.h"
#include "SDL_sparcfb_dirty.h"
#include "SDL_sparcfb_nibble.h"
#include "SDL_sparcfb_scale2.h"
#include "SDL_sparcfb_text.h"
#include "tcx_mode_client.h"
#include "SDL_timer.h"
#include "SDL_hints.h"
#include "../SDL_sysvideo.h"
#include "../SDL_pixels_c.h"
#include "../../events/SDL_events_c.h"
#include "../../events/SDL_keyboard_c.h"
#include "../../events/SDL_mouse_c.h"

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/time.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <poll.h>

/* ================================================================
 * Pixel format selection (SPARCFB_INDEX8 env)
 *
 * Default: RGB565 surface + 6×6×6 cube quantization in driver.
 *   216 cube colors (indices 0..215) + 40 unused entries zeroed.
 *     cube index = r*36 + g*6 + b,  r,g,b ∈ [0..5]
 *     DAC level  = {0, 51, 102, 153, 204, 255} per channel
 *   Beats 3-3-2 because all three channels reach 255.
 *
 * SPARCFB_INDEX8=1: advertise INDEX8 so SDL/scummvm hand us 8-bit
 *   indices directly.  The window surface owns a 256-entry SDL_Palette
 *   that scummvm syncs from the game palette every frame.  We push that
 *   palette to the BT458 DAC and skip the LUT pass entirely.  Avoids
 *   the cube quantization for engines whose _screen surface is INDEX8;
 *   for RGB565-engine games (FM-TOWNS sky gradients etc.) SDL's blit
 *   will color-match against whatever palette scummvm pushed.
 * ================================================================ */
static int sparcfb_use_index8 = -1;
static int sparcfb_use_index8_get(void)
{
    if (sparcfb_use_index8 < 0) {
        const char *env_val = getenv("SPARCFB_INDEX8");
        sparcfb_use_index8 = (env_val && env_val[0] && env_val[0] != '0') ? 1 : 0;
    }
    return sparcfb_use_index8;
}

static unsigned char rgb565_to_pal_lut[65536];
static int lut_initialized = 0;

static const unsigned char cube_level_to_8bit[6] = { 0, 51, 102, 153, 204, 255 };

static void build_rgb565_to_pal_lut(void)
{
    int pixel_value;
    for (pixel_value = 0; pixel_value < 65536; pixel_value++) {
        unsigned int r5 = (pixel_value >> 11) & 0x1F;
        unsigned int g6 = (pixel_value >> 5)  & 0x3F;
        unsigned int b5 = pixel_value & 0x1F;
        /* Nearest-neighbor quantize 5-bit/6-bit channel to 0..5. */
        unsigned int r_cube = (r5 * 5 + 15) / 31;
        unsigned int g_cube = (g6 * 5 + 31) / 63;
        unsigned int b_cube = (b5 * 5 + 15) / 31;
        rgb565_to_pal_lut[pixel_value] =
            (unsigned char)(r_cube * 36 + g_cube * 6 + b_cube);
    }
    lut_initialized = 1;
}

/* Fill a 256×3 R,G,B table with the cube palette.  Indices 216..255
 * are zeroed so stray writes to unassigned slots render as black. */
static void fill_cube_palette_rgb(unsigned char *rgb256x3)
{
    int idx;
    for (idx = 0; idx < 216; idx++) {
        int r = idx / 36;
        int g = (idx / 6) % 6;
        int b = idx % 6;
        rgb256x3[idx * 3 + 0] = cube_level_to_8bit[r];
        rgb256x3[idx * 3 + 1] = cube_level_to_8bit[g];
        rgb256x3[idx * 3 + 2] = cube_level_to_8bit[b];
    }
    for (idx = 216; idx < 256; idx++) {
        rgb256x3[idx * 3 + 0] = 0;
        rgb256x3[idx * 3 + 1] = 0;
        rgb256x3[idx * 3 + 2] = 0;
    }
}

/* ================================================================
 * Tile-cached re-quantization (SPARCFB_QUANT=tile)
 *
 * Default present path is full-screen RGB565→cube LUT every frame
 * (~110 ms/frame for 320×200×3 on 110 MHz SPARC v8).  Tile mode
 * partitions the source surface into 32×32 source-pixel tiles, hashes
 * each tile, and skips both the LUT pass and the /dev/fb blit when the
 * hash hasn't changed.  Big win for engines whose backgrounds are
 * static across frames (AGS adventure games, scummvm overlays):
 * 85-95% of tiles typically skip per frame.
 *
 * Mode selected once at first call by env SPARCFB_QUANT:
 *   "tile" → tile-cached path  (sparcfb_quant_mode = 1)
 *   anything else / unset → full-screen LUT (sparcfb_quant_mode = 0)
 *
 * Cache invalidates automatically on viewport resize, scale change, or
 * INDEX8↔RGB565 mode switch.  Disabled (falls through to LUT path)
 * when viewport_width is not a multiple of 32 (avoids partial-tile
 * alignment headaches with sparc_fb_ldd_copy's 8-byte-aligned fast
 * path) and on the X11 path (X11 path goes through sparc_fb_window_put
 * with its own internal blit; tile mode only knows how to drive
 * sparc_fb_ldd_copy directly).
 * ================================================================ */
#define SPARCFB_TILE_W 32
#define SPARCFB_TILE_H 32
#define SPARCFB_MAX_TILES 1024  /* up to 32×32 = 1024×1024 source */

static int sparcfb_quant_mode = -1;
static unsigned int sparcfb_tile_hash[SPARCFB_MAX_TILES];
static int sparcfb_tile_cache_w = 0;
static int sparcfb_tile_cache_h = 0;
static int sparcfb_tile_cache_index8 = -1;
static int sparcfb_tile_cache_scale = -1;

static int sparcfb_quant_get(void)
{
    if (sparcfb_quant_mode < 0) {
        const char *env_val = getenv("SPARCFB_QUANT");
        sparcfb_quant_mode =
            (env_val && (env_val[0] == 't' || env_val[0] == 'T')) ? 1 : 0;
    }
    return sparcfb_quant_mode;
}

static void sparcfb_tile_cache_invalidate(int viewport_w, int viewport_h,
                                          int index8, int scale)
{
    int tiles_x = (viewport_w + SPARCFB_TILE_W - 1) / SPARCFB_TILE_W;
    int tiles_y = (viewport_h + SPARCFB_TILE_H - 1) / SPARCFB_TILE_H;
    int n = tiles_x * tiles_y;
    int i;
    if (n > SPARCFB_MAX_TILES) n = SPARCFB_MAX_TILES;
    /* Sentinel that real hash-rotates won't reach with our 0xdeadbeef seed. */
    for (i = 0; i < n; i++) sparcfb_tile_hash[i] = 0xfffffffeu;
    sparcfb_tile_cache_w = viewport_w;
    sparcfb_tile_cache_h = viewport_h;
    sparcfb_tile_cache_index8 = index8;
    sparcfb_tile_cache_scale = scale;
}

/* Rolling 32-bit XOR-rotate hash.  Per word: load + 5-shift + 27-shift +
 * OR + XOR (~5 ops on SPARC v8).  Per 32×32×2-byte RGB565 tile = 512
 * words = ~2500 cycles ≈ 23 µs at 110 MHz; ×70 tiles ≈ 1.6 ms/frame
 * total hashing.  Negligible vs ~110 ms LUT cost we save. */
static unsigned int sparcfb_tile_hash_calc(const unsigned char *p,
                                           int pitch,
                                           int width_bytes,
                                           int height)
{
    unsigned int h = 0xdeadbeefu;
    int y, n;
    for (y = 0; y < height; y++) {
        const unsigned int *row = (const unsigned int *)(p + y * pitch);
        n = width_bytes >> 2;
        while (n--) {
            unsigned int w = *row++;
            h = ((h << 5) | (h >> 27)) ^ w;
        }
    }
    return h;
}

/* ================================================================
 * Sun keystation → SDL_Scancode (no-X11 path)
 *
 * sparc_input passes `fe.id` from /dev/kbd in TR_UNTRANS_EVENT mode —
 * these are Sun Type 4/5 keystation numbers (layout-independent).
 * Table is a partial subset: covers SCUMM-era adventure game needs
 * (arrows, letters, digits, ESC, Enter, Space, F1-F10). Unmapped
 * codes fall through to SDL_SCANCODE_UNKNOWN and drop silently.
 * ================================================================ */

#include "SDL_sparcfb_sunkeys.h"
#define SUN_SCANCODE_MAX 128
static SDL_Scancode sun_to_sdl[SUN_SCANCODE_MAX];
static int sun_map_initialized = 0;

static void build_sun_keymap(void)
{
    sparcfb_fill_sun_keymap(sun_to_sdl);
    sun_map_initialized=1;
}

/* ================================================================
 * Bootstrap
 * ================================================================ */

static void SPARCFB_DeleteDevice(SDL_VideoDevice *device)
{
    if (device->driverdata) SDL_free(device->driverdata);
    SDL_free(device);
}

static int SPARCFB_VideoInit(_THIS);
static void SPARCFB_VideoQuit(_THIS);
static void SPARCFB_GetDisplayModes(_THIS, SDL_VideoDisplay *display);
static int SPARCFB_SetDisplayMode(_THIS, SDL_VideoDisplay *display, SDL_DisplayMode *mode);
static int SPARCFB_CreateSDLWindow(_THIS, SDL_Window *window);
static void SPARCFB_SetWindowSize(_THIS, SDL_Window *window);
static void SPARCFB_DestroyWindow(_THIS, SDL_Window *window);
static int SPARCFB_CreateWindowFramebuffer(_THIS, SDL_Window *window,
                                          Uint32 *format, void **pixels, int *pitch);
static int SPARCFB_UpdateWindowFramebuffer(_THIS, SDL_Window *window,
                                          const SDL_Rect *rects, int numrects);
static void SPARCFB_DestroyWindowFramebuffer(_THIS, SDL_Window *window);
static void SPARCFB_PumpEvents(_THIS);
static void SPARCFB_GetWindowSizeInPixels(_THIS, SDL_Window *window, int *w, int *h);

/* Per-step timing accumulators (reset every 100 frames) */
static long total_lut_us = 0;
static long total_scale_us = 0;
static long total_blit_us = 0;

/* Default viewport dimensions.  Override at runtime via environment:
 *   SPARCFB_VIEWPORT_W=320  SPARCFB_VIEWPORT_H=200  SPARCFB_SCALE=2
 * The viewport is what SDL/apps render into.  Our driver does the NxN
 * nearest-neighbor scale after LUT conversion.
 * Default: 320x200 at 2x = 640x400 centered on 1152x900 framebuffer. */
#define DEFAULT_sparcfb_viewport_w  320
#define DEFAULT_sparcfb_viewport_h  200
#define DEFAULT_sparcfb_display_scale 3   /* 960x600 centered on 1152x900 */

static int sparcfb_viewport_w = 0;
static int sparcfb_viewport_h = 0;
static int sparcfb_display_scale = 0;
static int sparcfb_show_fps = 0;

static void sparcfb_read_config(void)
{
    const char *env_val;
    if (sparcfb_viewport_w > 0) return;  /* already configured */

    env_val = getenv("SPARCFB_VIEWPORT_W");
    sparcfb_viewport_w = env_val ? atoi(env_val) : DEFAULT_sparcfb_viewport_w;
    env_val = getenv("SPARCFB_VIEWPORT_H");
    sparcfb_viewport_h = env_val ? atoi(env_val) : DEFAULT_sparcfb_viewport_h;
    env_val = getenv("SPARCFB_SCALE");
    sparcfb_display_scale = env_val ? atoi(env_val) : DEFAULT_sparcfb_display_scale;

    env_val = getenv("SPARCFB_FPS");
    sparcfb_show_fps = env_val && !strcmp(env_val, "1");  /* opt-in only */

    if (sparcfb_viewport_w < 64) sparcfb_viewport_w = 64;
    if (sparcfb_viewport_h < 48) sparcfb_viewport_h = 48;
    if (sparcfb_display_scale < 1) sparcfb_display_scale = 1;
    if (sparcfb_display_scale > 4) sparcfb_display_scale = 4;
}

static SDL_VideoDevice *SPARCFB_CreateDevice(void)
{
    SDL_VideoDevice *device;
    SDL_SunDGA_VideoData *video_data;

    device = (SDL_VideoDevice *)SDL_calloc(1, sizeof(SDL_VideoDevice));
    if (!device) { SDL_OutOfMemory(); return NULL; }

    video_data = (SDL_SunDGA_VideoData *)SDL_calloc(1, sizeof(SDL_SunDGA_VideoData));
    if (!video_data) { SDL_free(device); SDL_OutOfMemory(); return NULL; }
    device->driverdata = video_data;

    device->VideoInit = SPARCFB_VideoInit;
    device->VideoQuit = SPARCFB_VideoQuit;
    device->GetDisplayModes = SPARCFB_GetDisplayModes;
    device->SetDisplayMode = SPARCFB_SetDisplayMode;
    device->CreateSDLWindow = SPARCFB_CreateSDLWindow;
    device->SetWindowSize = SPARCFB_SetWindowSize;
    device->GetWindowSizeInPixels = SPARCFB_GetWindowSizeInPixels;
    device->DestroyWindow = SPARCFB_DestroyWindow;
    device->CreateWindowFramebuffer = SPARCFB_CreateWindowFramebuffer;
    device->UpdateWindowFramebuffer = SPARCFB_UpdateWindowFramebuffer;
    device->DestroyWindowFramebuffer = SPARCFB_DestroyWindowFramebuffer;
    device->PumpEvents = SPARCFB_PumpEvents;
    device->free = SPARCFB_DeleteDevice;

    return device;
}

VideoBootStrap SPARCFB_bootstrap = {
    "sparcfb", "SPARC framebuffer",
    SPARCFB_CreateDevice, NULL
};

/* ================================================================
 * Video init/quit — delegates framebuffer to sparc_fb
 * ================================================================ */

static int SPARCFB_VideoInit(_THIS)
{
    SDL_SunDGA_VideoData *video_data = _this->driverdata;
    SDL_DisplayMode display_mode;
    const char *display_env = getenv("DISPLAY");

    video_data->no_x11 = (display_env == NULL || display_env[0] == '\0');

    if (!video_data->no_x11) {
        video_data->display = XOpenDisplay(NULL);
        if (!video_data->display)
            return SDL_SetError("Cannot open X display");

        video_data->screen = DefaultScreen(video_data->display);
        video_data->visual = DefaultVisual(video_data->display, video_data->screen);
        video_data->depth = DefaultDepth(video_data->display, video_data->screen);
    }

    /* Initialize sparc_fb — opens /dev/fb, mmaps FB + STIP + BLIT.
     * In the no_x11 path this is the ONLY thing that touches the FB. */
    if (sparc_fb_init(&video_data->blit_ctx) < 0) {
        if (!video_data->no_x11) XCloseDisplay(video_data->display);
        return SDL_SetError("sparc_fb_init failed (cannot open /dev/fb?)");
    }

    /* Establish Keen's supervised canvas before opening the audio device.
     * This reuses the early-mode ordering validated in the ScummVM work. */
    if (video_data->no_x11 && getenv("SPARCFB_EARLY_MODE")) {
        if (strcmp(getenv("SPARCFB_EARLY_MODE"), "640x480") ||
            !getenv("SPARCFB_MODE_FD") ||
            sparc_fb_set_mode(&video_data->blit_ctx, 640, 480) < 0) {
            sparc_fb_shutdown(&video_data->blit_ctx);
            return SDL_SetError("Supervised early 640x480 mode request failed");
        }
    }

    if (video_data->no_x11) {
        /* Open /dev/kbd + /dev/mouse (serial gamepad is silently skipped
         * if no SPARCFB_GAMEPAD_TTY is set — fine for scummvm). */
        if (sparc_input_init(&video_data->input_ctx,
                SPARC_INPUT_OPEN_KEYBOARD | SPARC_INPUT_OPEN_MOUSE) != 0) {
            sparc_fb_shutdown(&video_data->blit_ctx);
            return SDL_SetError("sparc_input_init failed");
        }
        if (!sun_map_initialized) build_sun_keymap();
    }

    /* Legacy fixed-mode operation advertises a virtual viewport. Supervised
     * mode switching instead advertises the real desktop captured at startup.
     * Read viewport config so we can advertise the display mode at the
     * size scummvm-and-friends actually render into.  Previously we used
     * fb_width × fb_height (e.g. 1152×900), which propagated through to
     * scummvm's `_windowWidth` when it asked for a fullscreen window —
     * scummvm's drawRect then got computed for 1152×900 while we send
     * SDL_SendMouseMotion in 320×200 viewport coords, breaking the
     * mouse coord-space mapping.  The actual /dev/fb is still fb_width
     * × fb_height; we just lie about the display mode to keep all the
     * SDL-consumer math in viewport space. */
    sparcfb_read_config();

    SDL_zero(display_mode);
    display_mode.w = getenv("SPARCFB_MODE_FD") ? video_data->blit_ctx.fb_width : sparcfb_viewport_w;
    display_mode.h = getenv("SPARCFB_MODE_FD") ? video_data->blit_ctx.fb_height : sparcfb_viewport_h;
    display_mode.format = SDL_PIXELFORMAT_RGB565;
    display_mode.refresh_rate = 66;

    if (SDL_AddBasicVideoDisplay(&display_mode) < 0) {
        if (video_data->no_x11) {
            sparc_input_shutdown(video_data->input_ctx);
            video_data->input_ctx = NULL;
        } else {
            XCloseDisplay(video_data->display);
        }
        sparc_fb_shutdown(&video_data->blit_ctx);
        return -1;
    }

    return 0;
}

static void SPARCFB_VideoQuit(_THIS)
{
    SDL_SunDGA_VideoData *video_data = _this->driverdata;
    sparc_fb_shutdown(&video_data->blit_ctx);
    if (video_data->no_x11) {
        sparc_input_shutdown(video_data->input_ctx);
        video_data->input_ctx = NULL;
    } else if (video_data->display) {
        XCloseDisplay(video_data->display);
    }
}

static void SPARCFB_GetDisplayModes(_THIS, SDL_VideoDisplay *display)
{
    SDL_AddDisplayMode(display, &display->current_mode);
    if (getenv("SPARCFB_MODE_FD")) {
        const int sizes[4][3] = {{640,480,75},{800,600,60},{1024,768,60},{1152,900,66}};
        int i;
        for (i = 0; i < 4; i++) {
            SDL_DisplayMode mode = display->current_mode;
            mode.w = sizes[i][0]; mode.h = sizes[i][1]; mode.refresh_rate = sizes[i][2];
            SDL_AddDisplayMode(display, &mode);
        }
    }
}

static int SPARCFB_SetDisplayMode(_THIS, SDL_VideoDisplay *display, SDL_DisplayMode *mode)
{
    SDL_SunDGA_VideoData *video_data = _this->driverdata;
    if (video_data->no_x11 && getenv("SPARCFB_MODE_FD") &&
        sparc_fb_set_mode(&video_data->blit_ctx, mode->w, mode->h) < 0)
        return SDL_SetError("TCX display mode request failed");
    return 0;
}

/* ================================================================
 * Window management — sparc_fb handles DGA/XShm
 * ================================================================ */

static int SPARCFB_CreateSDLWindow(_THIS, SDL_Window *window)
{
    SDL_SunDGA_VideoData *video_data = _this->driverdata;
    SDL_SunDGA_WindowData *window_data;
    XSetWindowAttributes xattr;
    unsigned long xattr_mask;
    XEvent event;
    int is_fullscreen;
    int window_x, window_y, window_w, window_h;
    int fb_width = sparc_fb_fb_width(&video_data->blit_ctx);
    int fb_height = sparc_fb_fb_height(&video_data->blit_ctx);
    sparc_fb_mode attached_mode;

    window_data = (SDL_SunDGA_WindowData *)SDL_calloc(1, sizeof(SDL_SunDGA_WindowData));
    if (!window_data) return SDL_OutOfMemory();

    /* ── No-X11 path ──
     * Whole framebuffer IS the window. sparc_fb is already in
     * SPARC_FB_MODE_NONE (sparc_fb_init doesn't pick a mode); we do the
     * blit by writing directly to ctx->fb_memory in UpdateWindowFramebuffer.
     * No X window/colormap/grabs.  No palette push yet — we do that in
     * UpdateWindowFramebuffer via sparc_fb_set_palette (BT458 DAC). */
    if (video_data->no_x11) {
        sparcfb_read_config();
        window_data->window_width = fb_width;
        window_data->window_height = fb_height;
        if (!getenv("SPARCFB_MODE_FD")) {
            window->w = sparcfb_viewport_w;
            window->h = sparcfb_viewport_h;
        }
        window->driverdata = window_data;
        SDL_SetKeyboardFocus(window);
        SDL_SetMouseFocus(window);
        return 0;
    }

    is_fullscreen = (window->flags & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_FULLSCREEN_DESKTOP)) != 0;
    if (!is_fullscreen && window->w >= fb_width && window->h >= fb_height)
        is_fullscreen = 1;

    /* Create private colormap — 8-bit PseudoColor needs our own palette
     * so we can XStoreColors freely without conflicting with CDE.
     * Initialize to a red gradient so unset palette is visible (not white). */
    window_data->colormap = XCreateColormap(video_data->display,
        RootWindow(video_data->display, video_data->screen),
        video_data->visual, AllocAll);
    {
        int init_color;
        XColor init_colors[256];
        for (init_color = 0; init_color < 256; init_color++) {
            init_colors[init_color].pixel = init_color;
            init_colors[init_color].red   = init_color << 8;
            init_colors[init_color].green = 0;
            init_colors[init_color].blue  = 0;
            init_colors[init_color].flags = DoRed | DoGreen | DoBlue;
        }
        XStoreColors(video_data->display, window_data->colormap,
                     init_colors, 256);
    }

    xattr.background_pixel = 0;
    xattr.border_pixel = 0;
    xattr.colormap = window_data->colormap;
    xattr.event_mask = ExposureMask | KeyPressMask | KeyReleaseMask |
                       ButtonPressMask | ButtonReleaseMask |
                       PointerMotionMask | StructureNotifyMask |
                       FocusChangeMask | EnterWindowMask | LeaveWindowMask;
    xattr_mask = CWBackPixel | CWBorderPixel | CWEventMask | CWColormap;

    if (is_fullscreen) {
        xattr.override_redirect = True;
        xattr_mask |= CWOverrideRedirect;
        window_x = 0;
        window_y = 0;
        window_w = fb_width;
        window_h = fb_height;
    } else {
        window_x = window->x;
        window_y = window->y;
        window_w = window->w;
        window_h = window->h;
    }

    window_data->xwindow = XCreateWindow(
        video_data->display, RootWindow(video_data->display, video_data->screen),
        window_x, window_y, window_w, window_h,
        0, video_data->depth, InputOutput, video_data->visual,
        xattr_mask, &xattr);

    if (is_fullscreen) {
        XMapRaised(video_data->display, window_data->xwindow);
        XGrabKeyboard(video_data->display, window_data->xwindow,
                      True, GrabModeAsync, GrabModeAsync, CurrentTime);
        XGrabPointer(video_data->display, window_data->xwindow, True,
                     ButtonPressMask | ButtonReleaseMask | PointerMotionMask,
                     GrabModeAsync, GrabModeAsync,
                     window_data->xwindow, None, CurrentTime);
    } else {
        XMapWindow(video_data->display, window_data->xwindow);
    }
    XSync(video_data->display, False);

    { int timeout = 100;
      while (timeout-- > 0) {
          if (XPending(video_data->display)) {
              XNextEvent(video_data->display, &event);
              if (event.type == MapNotify) break;
          }
          usleep(10000);
      }
    }
    usleep(100000);
    XSync(video_data->display, False);

    /* Attach sparc_fb to this window — tries DGA first, falls back to XShm */
    attached_mode = sparc_fb_attach_window(&video_data->blit_ctx,
                                           video_data->display,
                                           window_data->xwindow);
    if (attached_mode == SPARC_FB_MODE_NONE) {
        XDestroyWindow(video_data->display, window_data->xwindow);
        SDL_free(window_data);
        return SDL_SetError("sparc_fb_attach_window failed (no DGA or XShm)");
    }

    sparcfb_read_config();
    window->w = sparcfb_viewport_w;
    window->h = sparcfb_viewport_h;

    window->driverdata = window_data;
    return 0;
}

static void SPARCFB_SetWindowSize(_THIS, SDL_Window *window)
{
    SDL_SunDGA_VideoData *video_data = _this->driverdata;
    SDL_SunDGA_WindowData *window_data = window->driverdata;
    if (!window_data) return;

    /* No-X11: viewport is resizable but framebuffer dims are fixed.
     * SDL's advertised window size stays at sparcfb_viewport_w/h. */
    if (video_data->no_x11) return;

    XResizeWindow(video_data->display, window_data->xwindow, window->w, window->h);
    XSync(video_data->display, False);

    /* Re-attach after resize */
    sparc_fb_detach_window(&video_data->blit_ctx);
    usleep(50000);
    sparc_fb_attach_window(&video_data->blit_ctx,
                           video_data->display, window_data->xwindow);
}

static void SPARCFB_DestroyWindow(_THIS, SDL_Window *window)
{
    SDL_SunDGA_VideoData *video_data = _this->driverdata;
    SDL_SunDGA_WindowData *window_data = window->driverdata;
    if (!window_data) return;

    if (video_data->no_x11) {
        if (SDL_GetKeyboardFocus() == window) SDL_SetKeyboardFocus(NULL);
        if (SDL_GetMouseFocus() == window) SDL_SetMouseFocus(NULL);
        SDL_free(window_data);
        window->driverdata = NULL;
        return;
    }

    sparc_fb_detach_window(&video_data->blit_ctx);

    XUngrabPointer(video_data->display, CurrentTime);
    XUngrabKeyboard(video_data->display, CurrentTime);
    if (window_data->xwindow)
        XDestroyWindow(video_data->display, window_data->xwindow);
    SDL_free(window_data);
    window->driverdata = NULL;
}

/* ================================================================
 * Viewport size override — SDL sees 960x600, X window stays 1152x900
 * ================================================================ */

static void SPARCFB_GetWindowSizeInPixels(_THIS, SDL_Window *window, int *w, int *h)
{
    if (getenv("SPARCFB_MODE_FD")) {
        /* These are physical-size windows. Re-reading the legacy viewport
         * config here restores the game's Nx scale and breaks GUI sizing. */
        *w = window->w;
        *h = window->h;
    } else {
        sparcfb_read_config();
        *w = sparcfb_viewport_w;
        *h = sparcfb_viewport_h;
    }
}

/* ================================================================
 * Framebuffer — shadow buffer + sparc_fb_window_put to screen
 * ================================================================ */

/* Return 1 when presented, 0 for ordinary RGB565 output, -1 on failure.
 * The RAM mirror keeps the visible nibble intact during the full upload.
 * This costs a framebuffer write per frame; it is not a speedup claim. */
/* Native EGA indices: retain two frame images in the low/high DAC nibbles. */
static int __attribute__((noinline)) SPARCFB_Index8NibblePresent(SDL_SunDGA_VideoData *vd, SDL_SunDGA_WindowData *wd, SDL_Window *window)
{
    const char *opt=getenv("SPARCFB_NIBBLE");
    SDL_Palette *live;
    unsigned char palette[768],*fb;
    int x,y,dup,ow,oh,high,scale=sparcfb_display_scale,dx,dy;
    size_t size;
    Uint32 stamp0=SDL_GetTicks(),stamp1,stamp2,stamp3,stamp4;int uploaded=0;
    if(!opt || strcmp(opt,"1") || !vd->no_x11 || !sparcfb_use_index8_get())return 0;
    if(!getenv("SPARCFB_MODE_FD"))return SDL_SetError("Indexed nibble output requires the guardian");
    live=window->surface?window->surface->format->palette:NULL;
    if(!live || live->ncolors<16)return SDL_SetError("Indexed nibble palette unavailable");
    for(y=0;y<wd->shadow_height;y++){
        const unsigned char *row=wd->shadow_pixels+y*wd->shadow_pitch;
        if(!sst_nibble_indices_valid(row,wd->shadow_width)){
            if(!wd->nibble_active)return 0;
            if(sst_tcx_request_mode(0xffffffffU,255,&ow,&oh))return SDL_SetError("Indexed nibble fallback failed");
            wd->nibble_active=0;wd->last_palette_version=0;return -2;
        }
    }
    stamp1=SDL_GetTicks();
    if(scale<1 || wd->shadow_width*scale>vd->blit_ctx.fb_width || wd->shadow_height*scale>vd->blit_ctx.fb_height)return SDL_SetError("Indexed nibble geometry exceeds mode");
    size=(size_t)vd->blit_ctx.fb_linebytes*vd->blit_ctx.fb_height;
    if(size>(size_t)vd->blit_ctx.fb_size)return SDL_SetError("Indexed nibble output exceeds framebuffer");
    if(wd->nibble_size!=size){SDL_free(wd->nibble_pixels);wd->nibble_pixels=SDL_calloc(1,size);wd->nibble_size=wd->nibble_pixels?size:0;wd->nibble_active=0;wd->last_palette_version=0;}
    if(!wd->nibble_pixels)return SDL_OutOfMemory();
    fb=sparc_fb_fb_ptr(&vd->blit_ctx);
    if(!fb)return SDL_SetError("Indexed nibble framebuffer unavailable");
    if(!wd->nibble_active){
        if(sst_tcx_request_mode(0xffffffffU,255,&ow,&oh))return SDL_SetError("Indexed nibble initialization failed");
        memset(wd->nibble_pixels,0,size);
        sparc_fb_ldd_copy(fb,vd->blit_ctx.fb_linebytes,wd->nibble_pixels,vd->blit_ctx.fb_linebytes,vd->blit_ctx.fb_width,vd->blit_ctx.fb_height);
        wd->nibble_high=1;wd->last_palette_version=0;
        if(sparcfb_show_fps)fprintf(stderr,"sparcfb: native INDEX8 two-nibble buffering active, mask=%s\n",getenv("SPARCFB_DIRECT_MASK")&&!strcmp(getenv("SPARCFB_DIRECT_MASK"),"1")?"supervised direct":"guardian");
    }
    if(!wd->nibble_active || wd->last_palette_version!=live->version){
        uploaded=1;
        memset(palette,0,sizeof(palette));
        for(x=0;x<16;x++){
            palette[3*x]=palette[3*(x<<4)]=live->colors[x].r;
            palette[3*x+1]=palette[3*(x<<4)+1]=live->colors[x].g;
            palette[3*x+2]=palette[3*(x<<4)+2]=live->colors[x].b;
        }
        if(sparc_fb_set_palette(&vd->blit_ctx,0,256,palette))return SDL_SetError("Indexed nibble palette failed");
        wd->last_palette_version=live->version;
    }
    stamp2=SDL_GetTicks();
    high=!wd->nibble_high;
    dx=(vd->blit_ctx.fb_width-wd->shadow_width*scale)/2;
    dy=(vd->blit_ctx.fb_height-wd->shadow_height*scale)/2;
    for(y=0;y<wd->shadow_height;y++){
        const unsigned char *src=wd->shadow_pixels+y*wd->shadow_pitch;
        unsigned char *dst=wd->nibble_pixels+(dy+y*scale)*vd->blit_ctx.fb_linebytes+dx;
        int run=-1;
        for(x=0;x<=wd->shadow_width;x+=8){
            int changed=0,sx,p,n=wd->shadow_width-x;
            if(n>8)n=8;
            if(n==8 && scale<=2){
                changed=sst_nibble_row8(dst+x*scale,src+x,scale,high);

            }else for(p=0;p<n;p++){
                unsigned char next=sst_nibble_merge(dst[(x+p)*scale],src[x+p],high);
                if(next!=dst[(x+p)*scale]){changed=1;for(dup=0;dup<scale;dup++)for(sx=0;sx<scale;sx++)dst[dup*vd->blit_ctx.fb_linebytes+(x+p)*scale+sx]=next;}
            }
            if(changed && run<0)run=x;
            if((!changed || x+n==wd->shadow_width) && run>=0){
                int stop=changed?x+n:x;
                for(dup=1;dup<scale;dup++)memcpy(dst+dup*vd->blit_ctx.fb_linebytes+run*scale,dst+run*scale,(stop-run)*scale);
                sparc_fb_ldd_copy(fb+(dy+y*scale)*vd->blit_ctx.fb_linebytes+dx+run*scale,vd->blit_ctx.fb_linebytes,dst+run*scale,vd->blit_ctx.fb_linebytes,(stop-run)*scale,scale);
                run=-1;
            }
        }
    }
#if defined(__sparc__)
    __asm__ __volatile__("stbar" ::: "memory");
#endif
    stamp3=SDL_GetTicks();
    {
        if(getenv("SPARCFB_DIRECT_MASK") && vd->blit_ctx.have_dac){
            volatile unsigned int *dac=vd->blit_ctx.dac_base;
            unsigned int address=dac[0]&0xff000000U,check,mask=high?240:15;
            dac[0]=4U<<24;
#if defined(__sparc__)
            __asm__ __volatile__("stbar" ::: "memory");
#endif
            dac[2]=mask<<24;
#if defined(__sparc__)
            __asm__ __volatile__("stbar" ::: "memory");
#endif
            check=dac[2]>>24;dac[0]=address;
            if(check!=mask)return SDL_SetError("Indexed nibble direct-mask readback failed");
        }else if(sst_tcx_request_mode(0xffffffffU,high?240:15,&ow,&oh))return SDL_SetError("Indexed nibble swap failed");
    }
    stamp4=SDL_GetTicks();
    if(getenv("SST_KEEN_PROFILE")){
        static Uint32 start,validate,pal,build,flip,frames,uploads;
        if(!start)start=stamp0;validate+=stamp1-stamp0;pal+=stamp2-stamp1;build+=stamp3-stamp2;flip+=stamp4-stamp3;frames++;uploads+=uploaded;
        if(stamp4-start>=3000){fprintf(stderr,"nibble-cost: frames=%u validate=%u palette=%u build-upload=%u flip=%u palette-uploads=%u\n",frames,validate,pal,build,flip,uploads);start=stamp4;validate=pal=build=flip=frames=uploads=0;}
    }
    wd->nibble_high=high;wd->nibble_active=1;
    {
        static int captured;
        const char *path=getenv("SPARCFB_NIBBLE_CAPTURE");
        if(path && !captured && SDL_GetTicks()>=25000){
            SDL_Surface *image=SDL_CreateRGBSurface(0,vd->blit_ctx.fb_width,vd->blit_ctx.fb_height,8,0,0,0,0);
            unsigned int mismatch=0;SDL_Color colors[256];int mask=high?240:15;
            captured=1;
            for(y=0;y<wd->shadow_height;y++)for(x=0;x<wd->shadow_width;x++)for(dup=0;dup<scale;dup++){
                int sx;for(sx=0;sx<scale;sx++)if((fb[(dy+y*scale+dup)*vd->blit_ctx.fb_linebytes+dx+x*scale+sx]&mask)!=(wd->shadow_pixels[y*wd->shadow_pitch+x]<<(high?4:0)))mismatch++;
            }
            if(image){
                for(x=0;x<256;x++){colors[x]=live->colors[(x&mask)>>(high?4:0)];colors[x].a=255;}
                SDL_SetPaletteColors(image->format->palette,colors,0,256);
                for(y=0;y<image->h;y++)memcpy((unsigned char*)image->pixels+y*image->pitch,fb+y*vd->blit_ctx.fb_linebytes,image->w);
                if(SDL_SaveBMP(image,path))fprintf(stderr,"sparcfb: nibble readback save failed: %s\n",SDL_GetError());
                SDL_FreeSurface(image);
            }
            fprintf(stderr,"sparcfb: native nibble physical readback mask=%02x mismatches=%u\n",mask,mismatch);
        }
    }
    return 1;
}

static int SPARCFB_NibblePresent(SDL_SunDGA_VideoData *vd, SDL_SunDGA_WindowData *wd)
{
    static unsigned char lut[65536]; static int initialized;
    const char *opt = getenv("SPARCFB_NIBBLE");
    int x,y,dx,dy,sx,sy,ow,oh,high,scale=sparcfb_display_scale;
    size_t size;
    unsigned char palette[768], *fb;
    if (!opt || strcmp(opt,"1") || !vd->no_x11 || sparcfb_use_index8_get()) return 0;
    if (!getenv("SPARCFB_MODE_FD")) return SDL_SetError("Nibble output requires the Keen guardian");
    if (!initialized) { sst_ega_lut(lut); initialized=1; }
    /* Validate the entire frame before touching palette or framebuffer. */
    for(y=0;y<wd->shadow_height;y++) {
        const unsigned short *row=(const unsigned short *)(wd->shadow_pixels+y*wd->shadow_pitch);
        for(x=0;x<wd->shadow_width;x++) if(lut[row[x]]==255) {
            if(wd->nibble_active) {
                if(sst_tcx_request_mode(0xffffffffU,255,&ow,&oh)) return SDL_SetError("Nibble fallback failed");
                wd->nibble_active=0;
            }
            return 0;
        }
    }
    if(scale<1 || wd->shadow_width*scale>vd->blit_ctx.fb_width || wd->shadow_height*scale>vd->blit_ctx.fb_height) return SDL_SetError("Nibble geometry exceeds selected mode");
    size=(size_t)vd->blit_ctx.fb_linebytes*vd->blit_ctx.fb_height;
    if(size>(size_t)vd->blit_ctx.fb_size) return SDL_SetError("Nibble output exceeds framebuffer");
    if(wd->nibble_size!=size) {
        SDL_free(wd->nibble_pixels); wd->nibble_pixels=SDL_calloc(1,size);
        wd->nibble_size=wd->nibble_pixels?size:0; wd->nibble_active=0;
    }
    if(!wd->nibble_pixels) return SDL_OutOfMemory();
    fb=sparc_fb_fb_ptr(&vd->blit_ctx);
    if(!wd->nibble_active) {
        /* Initial/fallback transitions are ordinary presentation, not atomic. */
        if(sst_tcx_request_mode(0xffffffffU,255,&ow,&oh)) return SDL_SetError("Nibble initialization failed");
        memset(wd->nibble_pixels,0,size);
        memset(palette,0,sizeof(palette));
        for(x=0;x<16;x++) {
            memcpy(palette+3*x,sst_ega[x],3);
            memcpy(palette+3*(x<<4),sst_ega[x],3);
        }
        sparc_fb_ldd_copy(fb,vd->blit_ctx.fb_linebytes,wd->nibble_pixels,vd->blit_ctx.fb_linebytes,vd->blit_ctx.fb_width,vd->blit_ctx.fb_height);
        if(sparc_fb_set_palette(&vd->blit_ctx,0,256,palette)) return SDL_SetError("Nibble palette failed");
        if(sst_tcx_request_mode(0xffffffffU,15,&ow,&oh)) return SDL_SetError("Nibble selection failed");
        wd->nibble_high=0; wd->nibble_active=1;
        if(sparcfb_show_fps)fprintf(stderr,"sparcfb: experimental EGA nibble buffering active\n");
    }
    high=!wd->nibble_high;
    dx=(vd->blit_ctx.fb_width-wd->shadow_width*scale)/2;
    dy=(vd->blit_ctx.fb_height-wd->shadow_height*scale)/2;
    for(y=0;y<wd->shadow_height;y++) {
        const unsigned short *row=(const unsigned short *)(wd->shadow_pixels+y*wd->shadow_pitch);
        for(sy=0;sy<scale;sy++) {
            unsigned char *dst=wd->nibble_pixels+(dy+y*scale+sy)*vd->blit_ctx.fb_linebytes+dx;
            for(x=0;x<wd->shadow_width;x++) for(sx=0;sx<scale;sx++) {
                *dst=sst_nibble_merge(*dst,lut[row[x]],high); dst++;
            }
        }
    }
    sparc_fb_ldd_copy(fb,vd->blit_ctx.fb_linebytes,wd->nibble_pixels,vd->blit_ctx.fb_linebytes,vd->blit_ctx.fb_width,vd->blit_ctx.fb_height);
#if defined(__sparc__)
    __asm__ __volatile__("stbar" ::: "memory");
#endif
    if(sst_tcx_request_mode(0xffffffffU,high?240:15,&ow,&oh)) return SDL_SetError("Nibble swap failed");
    wd->nibble_high=high;
    return 1;
}

static int SPARCFB_CreateWindowFramebuffer(_THIS, SDL_Window *window,
                                          Uint32 *format, void **pixels, int *pitch)
{
    SDL_SunDGA_VideoData *video_data = _this->driverdata;
    SDL_SunDGA_WindowData *window_data = window->driverdata;
    int viewport_width, viewport_height;

    SDL_GetWindowSizeInPixels(window, &viewport_width, &viewport_height);

    if (video_data->no_x11 && getenv("SPARCFB_MODE_FD")) {
        if (sparc_fb_set_mode(&video_data->blit_ctx, viewport_width, viewport_height) < 0)
            return SDL_SetError("TCX supervised mode request failed");
        sparcfb_display_scale = 1;
        if(sparcfb_use_index8_get() && getenv("SPARCFB_INDEX8_DIRTY")){
            int sx=video_data->blit_ctx.fb_width/viewport_width;
            int sy=video_data->blit_ctx.fb_height/viewport_height;
            sparcfb_display_scale=sx<sy?sx:sy;if(sparcfb_display_scale<1)sparcfb_display_scale=1;
        }
        sparcfb_viewport_w = viewport_width;
        sparcfb_viewport_h = viewport_height;
    }

    /* Store real FB dimensions for centering the blit */
    window_data->window_width = sparc_fb_fb_width(&video_data->blit_ctx);
    window_data->window_height = sparc_fb_fb_height(&video_data->blit_ctx);

    /* Pixel format depends on SPARCFB_INDEX8 env.
     * Default: RGB565 (driver does cube LUT).
     * INDEX8: bytes are already palette indices; window surface owns the
     *         palette, scummvm patches sync the game palette into it. */
    if (sparcfb_use_index8_get()) {
        *format = SDL_PIXELFORMAT_INDEX8;
        *pitch = viewport_width;
    } else {
        *format = SDL_PIXELFORMAT_RGB565;
        *pitch = viewport_width * 2;
    }

    if (window_data->shadow_pixels)
        SDL_free(window_data->shadow_pixels);

    window_data->shadow_pixels = (unsigned char *)memalign(8, (*pitch) * viewport_height);
    if (!window_data->shadow_pixels)
        return SDL_OutOfMemory();

    window_data->shadow_alloc_size = (size_t)(*pitch) * (size_t)viewport_height;
    memset(window_data->shadow_pixels, 0, window_data->shadow_alloc_size);
    window_data->shadow_pitch = *pitch;
    window_data->shadow_width = viewport_width;
    window_data->shadow_height = viewport_height;
    window_data->last_palette_version = 0;
    window_data->nibble_active = 0;

    /* Blank the entire framebuffer once.  We only ever write a centered
     * viewport region per frame, so anything outside (left/right/top/bottom
     * letterbox) keeps whatever was there when we attached — typically
     * residual CDE/Xsun content or kernel-console text.  Clearing once at
     * window creation gives clean black borders for the rest of the run. */
    if (video_data->no_x11) {
        unsigned char *fb_base = sparc_fb_fb_ptr(&video_data->blit_ctx);
        if (fb_base) {
            memset(fb_base, 0,
                   (size_t)window_data->window_width *
                   (size_t)window_data->window_height);
        }
    }

    {
        const char *nibble=getenv("SPARCFB_NIBBLE");
        int capable=video_data->no_x11 && sparcfb_use_index8_get() && video_data->blit_ctx.have_blit &&
            (!nibble || strcmp(nibble,"1"));
        SDL_SetWindowData(window,"SST_TCX_SCROLL_CAPABLE",capable?(void*)1:NULL);
        SDL_SetWindowData(window,"SST_TCX_SOURCE_CAPABLE",
            video_data->no_x11 && sparcfb_use_index8_get() && getenv("SPARCFB_MODE_FD") &&
            (!nibble || strcmp(nibble,"1")) ? (void*)1:NULL);
    }
    *pixels = window_data->shadow_pixels;
    return 0;
}

/* Shared with synthetic tests so returning to physical input never jumps
 * from an obsolete pre-test cursor position. */
static int no_x_cursor_x = -1, no_x_cursor_y = -1;

static int SPARCFB_UpdateWindowFramebuffer(_THIS, SDL_Window *window,
                                          const SDL_Rect *rects, int numrects)
{
    SDL_SunDGA_VideoData *video_data = _this->driverdata;
    SDL_SunDGA_WindowData *window_data = window->driverdata;
    int viewport_width, viewport_height;
    int dest_x, dest_y;
    int row_index;
    SDL_Rect nibble_fallback;
    struct timeval t_lut_start, t_lut_end, t_scale_end, t_blit_end;

    if (!window_data || !window_data->shadow_pixels)
        return 0;

    /* SPARCFB_NATIVE: if a graphics manager subclass owns /dev/fb writes
     * (e.g. scummvm's SparcFbGraphicsManager), it sets this hint so this
     * driver returns immediately — input still flows through SDL events,
     * but no double-write to the framebuffer. */
    {
        const char *native_hint = SDL_GetHint("SDL_SPARCFB_NATIVE");
        if (native_hint && native_hint[0] == '1')
            return 0;
    }

    /* SPARCFB_MIN_FRAME_US (env): minimum microseconds between frame
     * presents.  Caps the framerate so the QEMU iothread can keep the
     * audio backend fed under TCG load — without this, scummvm renders
     * at the host's TCG speed (e.g. 60+ fps), and audio_run_out can't
     * acquire the BQL often enough, producing audible gaps in
     * /dev/audio output.  Default 33333 (= 30 fps cap, fine for SCUMM
     * adventure games which logic-tick at 60Hz max).  Set to 0 to
     * disable the cap entirely. */
    {
        static struct timeval last_present = {0, 0};
        static int min_frame_us = -1;
        if (min_frame_us < 0) {
            const char *env_val = getenv("SPARCFB_MIN_FRAME_US");
            min_frame_us = env_val ? atoi(env_val) : 33333;
            if (min_frame_us < 0) min_frame_us = 0;
        }
        if (min_frame_us > 0 && last_present.tv_sec != 0) {
            struct timeval now;
            long elapsed_us;
            gettimeofday(&now, NULL);
            elapsed_us = (now.tv_sec - last_present.tv_sec) * 1000000L
                       + (now.tv_usec - last_present.tv_usec);
            if (elapsed_us < min_frame_us) {
                /* SST: nanosleep, NOT usleep.  Solaris 7's _usleep is
                 * implemented as setitimer(SIGALRM) + sigsuspend; in a
                 * multithreaded SDL app a background thread can eat the
                 * SIGALRM and the main thread's sigsuspend hangs forever.
                 * nanosleep doesn't go through signal-delivery. */
                long sleep_us = min_frame_us - elapsed_us;
                struct timespec ts;
                ts.tv_sec  = sleep_us / 1000000L;
                ts.tv_nsec = (sleep_us % 1000000L) * 1000L;
                nanosleep(&ts, NULL);
            }
        }
        gettimeofday(&last_present, NULL);
    }

    /* FPS counter + per-step timing (enable with SPARCFB_FPS=1) */
    if (sparcfb_show_fps) {
        static int frame_count = 0;
        static struct timeval last_report;
        struct timeval now;
        long elapsed_microseconds;
        if (++frame_count == 1)
            gettimeofday(&last_report, NULL);
        if ((frame_count % 100) == 0) {
            gettimeofday(&now, NULL);
            elapsed_microseconds = (now.tv_sec - last_report.tv_sec) * 1000000L
                                 + (now.tv_usec - last_report.tv_usec);
            if (elapsed_microseconds > 0)
                fprintf(stderr, "sparcfb: %.1f fps | lut=%ldms scale=%ldms blit=%ldms driver=%ldms scummvm=%ldms\n",
                        100.0 * 1000000.0 / (double)elapsed_microseconds,
                        total_lut_us / 1000L,
                        total_scale_us / 1000L,
                        total_blit_us / 1000L,
                        (total_lut_us + total_scale_us + total_blit_us) / 1000L,
                        (elapsed_microseconds - total_lut_us - total_scale_us - total_blit_us) / 1000L);
            last_report = now;
            total_lut_us = 0;
            total_scale_us = 0;
            total_blit_us = 0;
        }
    }

    if (!lut_initialized)
        build_rgb565_to_pal_lut();

    viewport_width = window_data->shadow_width;
    viewport_height = window_data->shadow_height;

    /* SPARCFB_TEST=1: overwrite shadow with a known test pattern.
     *   • horizontal: cols 0/7/8/311/312/319 at rows 100-109
     *   • vertical:   rows 0/7/8/231/232/239 at cols 100-109
     * After blit, read back /dev/fb at the corresponding scaled positions
     * and print to stderr.  Any shift in either axis would show up.
     * Disabled in INDEX8 mode — pattern + readback assumes RGB565+cube. */
    {
        static int test_done = 0;
        const char *test_env = getenv("SPARCFB_TEST");
        /* TEST=1: one-shot at frame 0.  TEST=2: override every frame. */
        int test_active = test_env && *test_env != '0' && !sparcfb_use_index8_get() &&
                          (test_env[0] == '2' || !test_done);
        if (test_active) {
            /* Cube palette indices used as markers:
             *   Red    (5,0,0) = idx 180  RGB565 0xf800
             *   Green  (0,5,0) = idx  30  RGB565 0x07e0
             *   Blue   (0,0,5) = idx   5  RGB565 0x001f
             *   Yellow (5,5,0) = idx 210  RGB565 0xffe0
             *   Cyan   (0,5,5) = idx  35  RGB565 0x07ff
             *   White  (5,5,5) = idx 215  RGB565 0xffff
             */
            int row, col;
            /* Clear the rows + cols of interest first (everything else stays). */
            for (row = 0; row < viewport_height; row++) {
                unsigned short *p = (unsigned short *)
                    (window_data->shadow_pixels + row * window_data->shadow_pitch);
                for (col = 0; col < viewport_width; col++) p[col] = 0;
            }
            /* Horizontal markers in rows 100-109 */
            for (row = 100; row < 110; row++) {
                unsigned short *p = (unsigned short *)
                    (window_data->shadow_pixels + row * window_data->shadow_pitch);
                p[0]   = 0xf800;
                p[7]   = 0x07e0;
                p[8]   = 0x001f;
                p[311] = 0xffe0;
                p[312] = 0x07ff;
                p[319] = 0xffff;
            }
            /* Vertical markers in cols 100-109, with row-distinguishing colors */
            {
                int v_rows[6] = {0, 7, 8, 231, 232, 239};
                unsigned short v_colors[6] = {
                    0xf800,  /* row 0    -> red    */
                    0x07e0,  /* row 7    -> green  */
                    0x001f,  /* row 8    -> blue   */
                    0xffe0,  /* row 231  -> yellow */
                    0x07ff,  /* row 232  -> cyan   */
                    0xffff   /* row 239  -> white  */
                };
                int vi;
                for (vi = 0; vi < 6; vi++) {
                    unsigned short *p = (unsigned short *)
                        (window_data->shadow_pixels + v_rows[vi] * window_data->shadow_pitch);
                    for (col = 100; col < 110; col++) p[col] = v_colors[vi];
                }
            }
        }
    }

    /* SPARCFB_SHADOW_SAVE=N: every N frames, write the raw shadow buffer
     * to /var/tmp/shadow-NNNN.raw (RGB565 or INDEX8 depending on driver
     * mode).  In INDEX8 mode also writes /var/tmp/palette-NNNN.raw
     * (256×3 RGB) so off-VM tooling can reconstruct true colors. */
    {
        const char *save_env = getenv("SPARCFB_SHADOW_SAVE");
        static int save_frame = 0;
        static int save_seq = 0;
        if (save_env && *save_env != '0') {
            int interval = atoi(save_env);
            if (interval < 1) interval = 100;
            save_frame++;
            if ((save_frame % interval) == 0 && save_seq < 64) {
                char path[128];
                int fd;
                snprintf(path, sizeof(path),
                         "/var/tmp/shadow-%04d.raw", save_seq);
                fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
                if (fd >= 0) {
                    int rc = write(fd, window_data->shadow_pixels,
                                   window_data->shadow_alloc_size);
                    close(fd);
                    fprintf(stderr,
                            "SPARCFB_SHADOW_SAVE seq=%d frame=%d wrote=%d to %s\n",
                            save_seq, save_frame, rc, path);
                }
                if (sparcfb_use_index8_get() && window->surface &&
                    window->surface->format && window->surface->format->palette) {
                    SDL_Palette *p = window->surface->format->palette;
                    int idx, n = p->ncolors > 256 ? 256 : p->ncolors;
                    unsigned char buf[256 * 3];
                    for (idx = 0; idx < n; idx++) {
                        buf[idx * 3 + 0] = p->colors[idx].r;
                        buf[idx * 3 + 1] = p->colors[idx].g;
                        buf[idx * 3 + 2] = p->colors[idx].b;
                    }
                    for (; idx < 256; idx++) {
                        buf[idx * 3 + 0] = buf[idx * 3 + 1] = buf[idx * 3 + 2] = 0;
                    }
                    snprintf(path, sizeof(path),
                             "/var/tmp/palette-%04d.raw", save_seq);
                    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
                    if (fd >= 0) {
                        write(fd, buf, sizeof(buf));
                        close(fd);
                    }
                }
                save_seq++;
            }
        }
    }

    {
        int result=SPARCFB_Index8NibblePresent(video_data,window_data,window);
        if(result==-2){nibble_fallback.x=nibble_fallback.y=0;nibble_fallback.w=window_data->shadow_width;nibble_fallback.h=window_data->shadow_height;rects=&nibble_fallback;numrects=1;}
        else if(result)return result<0?-1:0;
        result=SPARCFB_NibblePresent(video_data,window_data);
        if(result) return result<0?-1:0;
    }

    /* Push palette to BT458 DAC (no-X11) or X colormap (X11 path).
     *
     * RGB565 mode: 6×6×6 cube; static, but reprogram every frame because
     *   /dev/console + kernel-fb can clobber the DAC under us.
     * INDEX8 mode: pull live palette from the SDL window surface (scummvm
     *   syncs the game palette into it via SetPaletteColors).  Falls back
     *   to the cube if the surface palette isn't allocated yet. */
    {
        if (video_data->no_x11) {
            SDL_Palette *live_palette=(sparcfb_use_index8_get() && window->surface && window->surface->format)?window->surface->format->palette:NULL;
            int cached_palette=getenv("SPARCFB_INDEX8_DIRTY") && live_palette &&
                window_data->last_palette_version==live_palette->version;
            if(!cached_palette){
            unsigned char palette_table[256 * 3];
            int got_window_palette = 0;
            if (sparcfb_use_index8_get() && window->surface &&
                window->surface->format && window->surface->format->palette) {
                SDL_Palette *p = window->surface->format->palette;
                int idx;
                int ncolors = p->ncolors > 256 ? 256 : p->ncolors;
                for (idx = 0; idx < ncolors; idx++) {
                    palette_table[idx * 3 + 0] = p->colors[idx].r;
                    palette_table[idx * 3 + 1] = p->colors[idx].g;
                    palette_table[idx * 3 + 2] = p->colors[idx].b;
                }
                for (; idx < 256; idx++) {
                    palette_table[idx * 3 + 0] = 0;
                    palette_table[idx * 3 + 1] = 0;
                    palette_table[idx * 3 + 2] = 0;
                }
                got_window_palette = 1;
            }
            if (!got_window_palette)
                fill_cube_palette_rgb(palette_table);
            if(sparc_fb_set_palette(&video_data->blit_ctx, 0, 256, palette_table))return SDL_SetError("TCX palette upload failed");
            if(live_palette)window_data->last_palette_version=live_palette->version;
            }
        } else {
            /* X11 path: colormap is owned by X, program once — X manages
             * restore on focus change. */
            static int x11_palette_set = 0;
            if (!x11_palette_set && window_data->colormap) {
                unsigned char cube_table[256 * 3];
                int palette_index;
                XColor xcolors[256];
                fill_cube_palette_rgb(cube_table);
                for (palette_index = 0; palette_index < 256; palette_index++) {
                    xcolors[palette_index].pixel = palette_index;
                    xcolors[palette_index].red   = cube_table[palette_index * 3 + 0] << 8;
                    xcolors[palette_index].green = cube_table[palette_index * 3 + 1] << 8;
                    xcolors[palette_index].blue  = cube_table[palette_index * 3 + 2] << 8;
                    xcolors[palette_index].flags = DoRed | DoGreen | DoBlue;
                }
                XStoreColors(video_data->display, window_data->colormap,
                             xcolors, 256);
                XInstallColormap(video_data->display, window_data->colormap);
                XFlush(video_data->display);
                x11_palette_set = 1;
            }
        }
    }

    /* LUT-convert RGB565 → 8-bit indexed + Nx nearest-neighbor scale.
     * Output is centered on the framebuffer.
     *
     * Two paths:
     *   • DEFAULT: full-screen LUT + single big blit (simple, correct).
     *   • SPARCFB_QUANT=tile: per-tile hash, skip LUT+blit on unchanged
     *     tiles.  Wins when most of the screen is static between frames
     *     (AGS adventure games, scummvm overlay, U8 quiet scenes). */
    {
        static unsigned char *scaled_buffer = NULL;
        static int scaled_pitch = 0;
        static int scaled_alloc_height = 0;
        int scale = (getenv("SPARCFB_MODE_FD") && !(sparcfb_use_index8_get() && getenv("SPARCFB_INDEX8_DIRTY"))) ? 1 : sparcfb_display_scale;
        int scaled_width = viewport_width * scale;
        int scaled_height = viewport_height * scale;
        int scaled_needed_pitch = (scaled_width + 7) & ~7;
        int index8_mode = sparcfb_use_index8_get();
        int quant_mode = sparcfb_quant_get();
        int tile_path_active;
        static int bottom_clip = -1;
        int last_lit_row;

        if (video_data->no_x11 && getenv("SPARCFB_MODE_FD") &&
            (scaled_width > video_data->blit_ctx.fb_width || scaled_height > video_data->blit_ctx.fb_height))
            return SDL_SetError("Supervised framebuffer surface exceeds selected mode");

        if (!scaled_buffer || scaled_pitch != scaled_needed_pitch || scaled_alloc_height != scaled_height) {
            if (scaled_buffer) free(scaled_buffer);
            scaled_pitch = scaled_needed_pitch;
            scaled_alloc_height = scaled_height;
            scaled_buffer = (unsigned char *)memalign(8,
                scaled_pitch * scaled_height);
            if (scaled_buffer)
                memset(scaled_buffer, 0, scaled_pitch * scaled_height);
            sparcfb_tile_cache_invalidate(viewport_width, viewport_height,
                                          index8_mode, scale);
        }

        /* Center on framebuffer */
        dest_x = (window_data->window_width - scaled_width) / 2;
        dest_y = (window_data->window_height - scaled_height) / 2;
        if (dest_x < 0) dest_x = 0;
        if (dest_y < 0) dest_y = 0;

        /* SPARCFB_BOTTOM_CLIP=N (env): force the bottom N source rows to
         * palette index 0 (black) instead of LUT-converting them.  Workaround
         * for an Indy3-FM-TOWNS bug where scummvm leaves the bottom ~6 source
         * rows of its 320x240 surface filled with junk RGB565 bytes that look
         * like multicolored noise after our LUT pass.  Default 0 (no clip).
         * Read once, applies to both LUT and tile paths. */
        if (bottom_clip < 0) {
            const char *env_val = getenv("SPARCFB_BOTTOM_CLIP");
            bottom_clip = env_val ? atoi(env_val) : 0;
            if (bottom_clip < 0) bottom_clip = 0;
            if (bottom_clip > viewport_height) bottom_clip = viewport_height;
        }
        last_lit_row = viewport_height - bottom_clip;

        gettimeofday(&t_lut_start, NULL);

        if (sparcfb_show_fps) {
            static int reported_dirty_geometry;
            if (!reported_dirty_geometry && (reported_dirty_geometry = 1))
                fprintf(stderr, "sparcfb GUI eligibility: noX=%d supervised=%d scale=%d index8=%d clip=%d rects=%d viewport=%dx%d\n",
                    video_data->no_x11, getenv("SPARCFB_MODE_FD") != NULL,
                    scale, index8_mode, bottom_clip, numrects, viewport_width, viewport_height);
        }

        /* Native Keen indices follow the same dirty upload contract as
         * ScummVM: no color conversion, hashing or full-frame copy. */
        if(video_data->no_x11 && getenv("SPARCFB_MODE_FD") && index8_mode &&
           getenv("SPARCFB_INDEX8_DIRTY") && bottom_clip==0 && rects && numrects>0){
            unsigned char *fb=sparc_fb_fb_ptr(&video_data->blit_ctx);int i;
            SDL_Rect bounds={0,0,viewport_width,viewport_height};
            const unsigned char *indexPixels=window_data->shadow_pixels;
            int indexPitch=window_data->shadow_pitch;
            SDL_Surface *sourceFrame=SDL_GetWindowData(window,"SST_TCX_SOURCE");
            int externalSource=sourceFrame && sourceFrame->pixels;

            static int direct2=-1,directBlit2=-1;
            static int costTrace=-1;static Uint64 scrollCost,scaleCost,writeCost;static Uint32 costFrames,costStart;
            Uint64 phaseStart;
            if(direct2<0){const char *v=getenv("SPARCFB_INDEX8_DIRECT2");direct2=v && !strcmp(v,"1");}
            if(directBlit2<0){const char *v=getenv("SPARCFB_INDEX8_BLIT2");directBlit2=v && !strcmp(v,"1");}
            if(costTrace<0)costTrace=getenv("SPARCFB_COST_TRACE")!=NULL;
            phaseStart=costTrace?SDL_GetPerformanceCounter():0;

            if(!fb)return SDL_SetError("TCX framebuffer unavailable");
            if(externalSource){
                if(sourceFrame->w!=viewport_width || sourceFrame->h!=viewport_height ||
                   !sourceFrame->format || sourceFrame->format->BytesPerPixel!=1 || sourceFrame->pitch<viewport_width)
                    return SDL_SetError("Invalid external INDEX8 frame");
                indexPixels=sourceFrame->pixels;indexPitch=sourceFrame->pitch;
            }

            {
                int *delta=SDL_GetWindowData(window,"SST_TCX_SCROLL");
                if(delta && (delta[0] || delta[1])){
                    int mx=delta[0],my=delta[1];
                    delta[0]=delta[1]=0;
                    if(externalSource){nibble_fallback=bounds;rects=&nibble_fallback;numrects=1;}
                    else if(SDL_GetWindowData(window,"SST_TCX_SCROLL_CAPABLE") && mx>-viewport_width && mx<viewport_width && my>-viewport_height && my<viewport_height){
                        mx*=scale;my*=scale;
                        sparc_fb_fb_copy(&video_data->blit_ctx,
                            dest_x+(mx<0?-mx:0),dest_y+(my<0?-my:0),
                            dest_x+(mx>0?mx:0),dest_y+(my>0?my:0),
                            scaled_width-abs(mx),scaled_height-abs(my));
#if defined(__sparc__)
                        __asm__ __volatile__("stbar" ::: "memory");
#endif
                    }else{nibble_fallback=bounds;rects=&nibble_fallback;numrects=1;}
                }
            }
            if(costTrace)scrollCost+=SDL_GetPerformanceCounter()-phaseStart;
            for(i=0;i<numrects;i++){SDL_Rect r;if(!SDL_IntersectRect(&bounds,&rects[i],&r))continue;
                if(scale==1){
                    sparc_fb_ldd_copy(fb+(dest_y+r.y)*video_data->blit_ctx.fb_linebytes+dest_x+r.x,
                        video_data->blit_ctx.fb_linebytes,indexPixels+r.y*indexPitch+r.x,
                        indexPitch,r.w,r.h);
                }else{
                    int y,x,dup;
                    if(costTrace)phaseStart=SDL_GetPerformanceCounter();
                    if(scale==2 && direct2){
                        unsigned offset=(dest_y+r.y*2)*video_data->blit_ctx.fb_linebytes+dest_x+r.x*2;
                        int uploaded=0;
                        if(directBlit2 && video_data->blit_ctx.have_blit)
                            uploaded=sst_index8_scale2_upload_blit(fb+offset,video_data->blit_ctx.fb_linebytes,
                                (volatile unsigned char*)video_data->blit_ctx.blit_base,offset,indexPixels+r.y*indexPitch+r.x,indexPitch,r.w,r.h);
                        if(!uploaded)uploaded=sst_index8_scale2_upload(fb+offset,video_data->blit_ctx.fb_linebytes,
                            indexPixels+r.y*indexPitch+r.x,indexPitch,r.w,r.h);
                        if(uploaded){
                            if(costTrace)writeCost+=SDL_GetPerformanceCounter()-phaseStart;
                            continue;
                        }
                    }
                    /* Reuse ScummVM sparcfb-graphics-noX's dirty-span
                     * scale-in-RAM, duplicate-row, then ldd-copy pipeline. */
                    for(y=r.y;y<r.y+r.h;y++){
                        const unsigned char *src=indexPixels+y*indexPitch+r.x;
                        unsigned char *dst=scaled_buffer+y*scale*scaled_pitch+r.x*scale;
                        if(scale==2){sst_index8_scale2(dst,src,r.w);}
                        else{for(x=0;x<r.w;x++){unsigned char v=*src++;for(dup=0;dup<scale;dup++)*dst++=v;}}
                        for(dup=1;dup<scale;dup++)memcpy(scaled_buffer+(y*scale+dup)*scaled_pitch+r.x*scale,
                            scaled_buffer+y*scale*scaled_pitch+r.x*scale,r.w*scale);
                    }
                    if(costTrace){Uint64 now=SDL_GetPerformanceCounter();scaleCost+=now-phaseStart;phaseStart=now;}
                    sparc_fb_ldd_copy(fb+(dest_y+r.y*scale)*video_data->blit_ctx.fb_linebytes+dest_x+r.x*scale,
                        video_data->blit_ctx.fb_linebytes,scaled_buffer+r.y*scale*scaled_pitch+r.x*scale,
                        scaled_pitch,r.w*scale,r.h*scale);
                    if(costTrace)writeCost+=SDL_GetPerformanceCounter()-phaseStart;
                }
            }
            if(costTrace){Uint32 now=SDL_GetTicks();if(!costStart)costStart=now;costFrames++;
                if(now-costStart>=3000){double ms=1000.0/SDL_GetPerformanceFrequency();
                    fprintf(stderr,"sparcfb-present-cost: scroll=%.2f scale=%.2f upload=%.2f ms/update (%u updates)\n",scrollCost*ms/costFrames,scaleCost*ms/costFrames,writeCost*ms/costFrames,costFrames);
                    scrollCost=scaleCost=writeCost=0;costFrames=0;costStart=now;
                }
            }
            {
                static int captured;const char *path=getenv("SPARCFB_INDEX8_VERIFY");
                if(path && !captured && SDL_GetTicks()>=25000){
                    SDL_Surface *image=SDL_CreateRGBSurface(0,video_data->blit_ctx.fb_width,video_data->blit_ctx.fb_height,8,0,0,0,0);
                    unsigned int mismatch=0;int y,x,sy,sx;captured=1;
                    for(y=0;y<viewport_height;y++)for(x=0;x<viewport_width;x++)for(sy=0;sy<scale;sy++)for(sx=0;sx<scale;sx++)
                        if(fb[(dest_y+y*scale+sy)*video_data->blit_ctx.fb_linebytes+dest_x+x*scale+sx]!=indexPixels[y*indexPitch+x])mismatch++;
                    if(image){SDL_Palette *p=window->surface->format->palette;SDL_SetPaletteColors(image->format->palette,p->colors,0,p->ncolors);
                        for(y=0;y<image->h;y++)memcpy((unsigned char*)image->pixels+y*image->pitch,fb+y*video_data->blit_ctx.fb_linebytes,image->w);
                        SDL_SaveBMP(image,path);SDL_FreeSurface(image);}
                    fprintf(stderr,"sparcfb: INDEX8 physical readback mismatches=%u BLIT-scroll=%d\n",mismatch,SDL_GetWindowData(window,"SST_TCX_SCROLL_CAPABLE")!=NULL);
                }
            }
            gettimeofday(&t_blit_end,NULL);t_lut_end=t_scale_end=t_lut_start;goto present_done;
        }

        /* SDL's rects include the old and new cursor bounds. At1x in a
         * supervised GUI, quantize and copy only these changed rows rather
         * than processing the whole desktop for every mouse movement. */
        if (video_data->no_x11 && getenv("SPARCFB_MODE_FD") && scale == 1 &&
            !index8_mode && bottom_clip == 0 && rects && numrects > 0 &&
            scaled_buffer && !getenv("SPARCFB_GUI_FULL_UPDATE")) {
            unsigned char *fb = sparc_fb_fb_ptr(&video_data->blit_ctx);
            if (fb) {
                int i;
                for (i = 0; i < numrects; ++i) {
                    int x, y, w, h;
                    if (sparcfb_convert_dirty_rgb565(window_data->shadow_pixels,
                            window_data->shadow_pitch, scaled_buffer, scaled_pitch,
                            viewport_width, viewport_height, rects[i].x, rects[i].y,
                            rects[i].w, rects[i].h, rgb565_to_pal_lut, &x, &y, &w, &h))
                        sparc_fb_ldd_copy(fb + (dest_y + y) * video_data->blit_ctx.fb_linebytes + dest_x + x,
                            video_data->blit_ctx.fb_linebytes,
                            scaled_buffer + y * scaled_pitch + x, scaled_pitch, w, h);
                }
                gettimeofday(&t_blit_end, NULL);
                t_lut_end = t_scale_end = t_lut_start;
                goto present_done;
            }
        }

        /* Tile path eligibility: needs no_x11 (we drive sparc_fb_ldd_copy
         * directly) and viewport_width multiple of TILE_W (avoids partial-
         * tile alignment issues with the ldd fast path). */
        tile_path_active = (quant_mode == 1)
                        && video_data->no_x11
                        && ((viewport_width % SPARCFB_TILE_W) == 0);


        if (tile_path_active) {
            unsigned char *fb_base = sparc_fb_fb_ptr(&video_data->blit_ctx);
            int fb_linebytes = window_data->window_width;
            int tiles_x = viewport_width / SPARCFB_TILE_W;
            int tiles_y = (viewport_height + SPARCFB_TILE_H - 1) / SPARCFB_TILE_H;
            int src_pixel_bytes = index8_mode ? 1 : 2;
            int tx, ty;

            if (sparcfb_tile_cache_w != viewport_width ||
                sparcfb_tile_cache_h != viewport_height ||
                sparcfb_tile_cache_index8 != index8_mode ||
                sparcfb_tile_cache_scale != scale) {
                sparcfb_tile_cache_invalidate(viewport_width, viewport_height,
                                              index8_mode, scale);
            }

            for (ty = 0; ty < tiles_y; ty++) {
                int src_y0 = ty * SPARCFB_TILE_H;
                int src_y1 = src_y0 + SPARCFB_TILE_H;
                int tile_h;
                if (src_y1 > viewport_height) src_y1 = viewport_height;
                tile_h = src_y1 - src_y0;

                for (tx = 0; tx < tiles_x; tx++) {
                    int src_x0 = tx * SPARCFB_TILE_W;
                    int tile_w_pixels = SPARCFB_TILE_W;
                    int tile_w_bytes = tile_w_pixels * src_pixel_bytes;
                    int tile_idx = ty * tiles_x + tx;
                    int dst_tile_left = src_x0 * scale;
                    int dst_tile_top = src_y0 * scale;
                    int dst_tile_w = tile_w_pixels * scale;
                    int dst_tile_h = tile_h * scale;
                    int sy, dup;
                    unsigned int hash;
                    int tile_clipped = (src_y0 >= last_lit_row);

                    if (tile_clipped) {
                        hash = 0xc0ffeefeu;
                    } else {
                        const unsigned char *src_tile_origin =
                            window_data->shadow_pixels
                            + src_y0 * window_data->shadow_pitch
                            + src_x0 * src_pixel_bytes;
                        hash = sparcfb_tile_hash_calc(src_tile_origin,
                                                      window_data->shadow_pitch,
                                                      tile_w_bytes, tile_h);
                    }

                    if (hash == sparcfb_tile_hash[tile_idx])
                        continue;
                    sparcfb_tile_hash[tile_idx] = hash;

                    for (sy = 0; sy < tile_h; sy++) {
                        int src_y_real = src_y0 + sy;
                        unsigned char *dst_row_first =
                            scaled_buffer
                            + (src_y_real * scale) * scaled_pitch
                            + dst_tile_left;

                        if (tile_clipped) {
                            memset(dst_row_first, 0, dst_tile_w);
                        } else if (index8_mode) {
                            const unsigned char *sp =
                                window_data->shadow_pixels
                                + src_y_real * window_data->shadow_pitch
                                + src_x0;
                            unsigned char *dp = dst_row_first;
                            int sx, dx;
                            for (sx = 0; sx < tile_w_pixels; sx++) {
                                unsigned char val = *sp++;
                                for (dx = 0; dx < scale; dx++)
                                    *dp++ = val;
                            }
                        } else {
                            const unsigned short *sp = (const unsigned short *)
                                (window_data->shadow_pixels
                                 + src_y_real * window_data->shadow_pitch
                                 + src_x0 * 2);
                            unsigned char *dp = dst_row_first;
                            int sx, dx;
                            for (sx = 0; sx < tile_w_pixels; sx++) {
                                unsigned char val = rgb565_to_pal_lut[*sp++];
                                for (dx = 0; dx < scale; dx++)
                                    *dp++ = val;
                            }
                        }

                        for (dup = 1; dup < scale; dup++) {
                            memcpy(scaled_buffer
                                   + (src_y_real * scale + dup) * scaled_pitch
                                   + dst_tile_left,
                                   dst_row_first, dst_tile_w);
                        }
                    }

                    if (fb_base) {
                        sparc_fb_ldd_copy(
                            fb_base + (dest_y + dst_tile_top) * fb_linebytes
                                    + (dest_x + dst_tile_left),
                            fb_linebytes,
                            scaled_buffer + dst_tile_top * scaled_pitch
                                          + dst_tile_left,
                            scaled_pitch,
                            dst_tile_w, dst_tile_h);
                    }
                }
            }

            gettimeofday(&t_blit_end, NULL);
            t_lut_end = t_blit_end;
            t_scale_end = t_blit_end;
            goto present_done;
        }

        /* LUT-convert + Nx scale.  Full surface every frame (simple, correct). */
        {
            int src_y;

            for (src_y = 0; src_y < viewport_height; src_y++) {
                const unsigned char *src_row_bytes =
                    window_data->shadow_pixels + src_y * window_data->shadow_pitch;
                unsigned char *dst_row_first =
                    scaled_buffer + (src_y * scale) * scaled_pitch;
                int src_x;
                int dup_row;

                if (src_y >= last_lit_row) {
                    /* Bottom-clip: write palette index 0 (black) for the entire row. */
                    memset(dst_row_first, 0, scaled_width);
                } else if (index8_mode) {
                    /* Shadow already holds palette indices — just horizontal expand. */
                    if (scale == 1) {
                        memcpy(dst_row_first, src_row_bytes, viewport_width);
                    } else if (scale == 3 && (viewport_width & 3) == 0) {
                        /* Hot path: 4 src pixels → 12 dst bytes = 3 32-bit
                         * stores. dst_row_first is 8-byte aligned via
                         * scaled_pitch rounding. SPARC is big-endian. */
                        const unsigned char *sp = src_row_bytes;
                        unsigned int *dst32 = (unsigned int *)dst_row_first;
                        int n = viewport_width >> 2;
                        while (n--) {
                            unsigned int a = sp[0], b = sp[1],
                                         c = sp[2], d = sp[3];
                            sp += 4;
                            *dst32++ = (a << 24) | (a << 16) | (a << 8) | b;
                            *dst32++ = (b << 24) | (b << 16) | (c << 8) | c;
                            *dst32++ = (c << 24) | (d << 16) | (d << 8) | d;
                        }
                    } else if (scale == 2) {
                        const unsigned char *sp = src_row_bytes;
                        unsigned char *dp = dst_row_first;
                        for (src_x = 0; src_x < viewport_width; src_x++) {
                            unsigned char val = *sp++;
                            *dp++ = val;
                            *dp++ = val;
                        }
                    } else {
                        /* Generic fallback */
                        unsigned char *dp = dst_row_first;
                        for (src_x = 0; src_x < viewport_width; src_x++) {
                            unsigned char val = src_row_bytes[src_x];
                            int dx;
                            for (dx = 0; dx < scale; dx++)
                                *dp++ = val;
                        }
                    }
                } else {
                    /* LUT-convert RGB565 + horizontal expand */
                    const unsigned short *source_pixels =
                        (const unsigned short *)src_row_bytes;
                    if (scale == 3 && (viewport_width & 3) == 0) {
                        /* Hot path: 4 src pixels → 12 dst bytes = 3 32-bit
                         * stores. SPARC big-endian. */
                        unsigned int *dst32 = (unsigned int *)dst_row_first;
                        int n = viewport_width >> 2;
                        while (n--) {
                            unsigned int a = rgb565_to_pal_lut[source_pixels[0]];
                            unsigned int b = rgb565_to_pal_lut[source_pixels[1]];
                            unsigned int c = rgb565_to_pal_lut[source_pixels[2]];
                            unsigned int d = rgb565_to_pal_lut[source_pixels[3]];
                            source_pixels += 4;
                            *dst32++ = (a << 24) | (a << 16) | (a << 8) | b;
                            *dst32++ = (b << 24) | (b << 16) | (c << 8) | c;
                            *dst32++ = (c << 24) | (d << 16) | (d << 8) | d;
                        }
                    } else if (scale == 1) {
                        unsigned char *dp = dst_row_first;
                        for (src_x = 0; src_x < viewport_width; src_x++)
                            *dp++ = rgb565_to_pal_lut[source_pixels[src_x]];
                    } else if (scale == 2) {
                        unsigned char *dp = dst_row_first;
                        for (src_x = 0; src_x < viewport_width; src_x++) {
                            unsigned char val =
                                rgb565_to_pal_lut[source_pixels[src_x]];
                            *dp++ = val;
                            *dp++ = val;
                        }
                    } else {
                        /* Generic fallback */
                        unsigned char *dp = dst_row_first;
                        for (src_x = 0; src_x < viewport_width; src_x++) {
                            unsigned char val =
                                rgb565_to_pal_lut[source_pixels[src_x]];
                            int dx;
                            for (dx = 0; dx < scale; dx++)
                                *dp++ = val;
                        }
                    }
                }

                /* Duplicate row for vertical scaling */
                for (dup_row = 1; dup_row < scale; dup_row++)
                    memcpy(scaled_buffer + (src_y * scale + dup_row) * scaled_pitch,
                           dst_row_first, scaled_width);
            }
        }

        /* t_lut_end now covers the entire fused LUT+scale pass */
        gettimeofday(&t_lut_end, NULL);
        t_scale_end = t_lut_end;  /* no separate scale step */

        /* Blit the scaled output, centered on framebuffer.
         * X11 path: sparc_fb_window_put handles DGA/XShm.
         * No-X path: hand-tuned 64-bit ldd/std copy via libsparc_fb's
         * sparc_fb_ldd_copy. libc memcpy() to the mmapped TCX FB landed
         * at ~3.8 MB/s on a real 85 MHz SS-4 (180 ms for a 960×720 frame);
         * the ldd/std-pair routine in libsparc_fb is what the X11/DGA
         * path already uses and is several times faster on TCX MMIO. */
        if (video_data->no_x11) {
            unsigned char *fb_base = sparc_fb_fb_ptr(&video_data->blit_ctx);
            int fb_linebytes = window_data->window_width; /* 8bpp, linebytes == width */
            if (fb_base) {
                sparc_fb_ldd_copy(
                    fb_base + dest_y * fb_linebytes + dest_x,
                    fb_linebytes,
                    scaled_buffer, scaled_pitch,
                    scaled_width, scaled_height);
            }
        } else {
            sparc_fb_window_put(&video_data->blit_ctx,
                                scaled_buffer, scaled_pitch,
                                0, 0,
                                dest_x, dest_y,
                                scaled_width, scaled_height);
        }

        gettimeofday(&t_blit_end, NULL);

    present_done:
        ;

        /* SPARCFB_TEST readback: dump /dev/fb at fb (col,row) corresponding
         * to the shadow markers we wrote.  shadow (x,y) -> fb (dest_x + x*scale,
         * dest_y + y*scale).  Verify both axes.  Anything off shows shift. */
        {
            static int test_readback_done = 0;
            static int test_readback_frame = 0;
            const char *test_env = getenv("SPARCFB_TEST");
            int test_print = test_env && *test_env != '0' && video_data->no_x11 &&
                             !sparcfb_use_index8_get() && (
                (!test_readback_done && test_env[0] != '2') ||
                (test_env[0] == '2' && (++test_readback_frame % 200) == 0));
            if (test_print) {
                unsigned char *fb_base = sparc_fb_fb_ptr(&video_data->blit_ctx);
                int fb_linebytes = window_data->window_width;
                int h_markers[6] = {0, 7, 8, 311, 312, 319};
                int v_markers[6] = {0, 7, 8, 231, 232, 239};
                unsigned char expected_pal[6] = {180, 30, 5, 210, 35, 215};
                int mi;
                if (fb_base) {
                    int fb_row_h = dest_y + 100 * sparcfb_display_scale;
                    fprintf(stderr, "\nSPARCFB_TEST readback dest_x=%d dest_y=%d scale=%d\n",
                            dest_x, dest_y, sparcfb_display_scale);
                    /* HORIZONTAL: row 100, expected fb_row_h */
                    fprintf(stderr, "-- horizontal (shadow row 100 -> fb row %d) --\n", fb_row_h);
                    for (mi = 0; mi < 6; mi++) {
                        int fb_col = dest_x + h_markers[mi] * sparcfb_display_scale;
                        unsigned char fb_pal = fb_base[fb_row_h * fb_linebytes + fb_col];
                        fprintf(stderr, "  shadow_col=%3d -> fb_col=%4d expected_pal=%3u actual_pal=%3u  %s\n",
                                h_markers[mi], fb_col, expected_pal[mi], fb_pal,
                                fb_pal == expected_pal[mi] ? "OK" : "MISMATCH");
                    }
                    /* VERTICAL: col 100, scan fb rows for marker values */
                    {
                        int fb_col_v = dest_x + 100 * sparcfb_display_scale;
                        fprintf(stderr, "-- vertical (shadow col 100 -> fb col %d) --\n", fb_col_v);
                        for (mi = 0; mi < 6; mi++) {
                            int fb_row = dest_y + v_markers[mi] * sparcfb_display_scale;
                            unsigned char fb_pal = fb_base[fb_row * fb_linebytes + fb_col_v];
                            fprintf(stderr, "  shadow_row=%3d -> fb_row=%4d expected_pal=%3u actual_pal=%3u  %s\n",
                                    v_markers[mi], fb_row, expected_pal[mi], fb_pal,
                                    fb_pal == expected_pal[mi] ? "OK" : "MISMATCH");
                        }
                    }
                    /* HORIZONTAL scan: ±16 cols around expected, look for misplaced markers */
                    fprintf(stderr, "-- horizontal scan (any unexpected match within +/-16 cols) --\n");
                    for (mi = 0; mi < 6; mi++) {
                        int center = dest_x + h_markers[mi] * sparcfb_display_scale;
                        int low = center - 16 * sparcfb_display_scale;
                        int high = center + 16 * sparcfb_display_scale;
                        int scan_col;
                        if (low < 0) low = 0;
                        if (high > fb_linebytes) high = fb_linebytes;
                        fprintf(stderr, "  pal=%3u around fb_col=%4d:", expected_pal[mi], center);
                        for (scan_col = low; scan_col < high; scan_col += sparcfb_display_scale) {
                            if (fb_base[fb_row_h * fb_linebytes + scan_col] == expected_pal[mi]) {
                                fprintf(stderr, " %d(d=%+d)", scan_col, scan_col - center);
                            }
                        }
                        fprintf(stderr, "\n");
                    }
                    /* VERTICAL scan: ±16 rows around expected */
                    {
                        int fb_col_v = dest_x + 100 * sparcfb_display_scale;
                        fprintf(stderr, "-- vertical scan (any unexpected match within +/-16 rows) --\n");
                        for (mi = 0; mi < 6; mi++) {
                            int center = dest_y + v_markers[mi] * sparcfb_display_scale;
                            int low = center - 16 * sparcfb_display_scale;
                            int high = center + 16 * sparcfb_display_scale;
                            int scan_row;
                            if (low < 0) low = 0;
                            fprintf(stderr, "  pal=%3u around fb_row=%4d:", expected_pal[mi], center);
                            for (scan_row = low; scan_row < high; scan_row += sparcfb_display_scale) {
                                if (fb_base[scan_row * fb_linebytes + fb_col_v] == expected_pal[mi]) {
                                    fprintf(stderr, " %d(d=%+d)", scan_row, scan_row - center);
                                }
                            }
                            fprintf(stderr, "\n");
                        }
                    }
                    test_readback_done = 1;
                }
            }
        }
    }

    /* Opt-in deterministic GUI benchmark: one motion per completed
     * presentation, no clicks, five warm-up updates then120 measured updates. Native games return
     * before this path, so it cannot steer a game character. */
    if (getenv("SPARCFB_GUI_BENCH") &&
        SDL_GetHintBoolean("SDL_SPARCFB_LAUNCHER", SDL_FALSE)) {
        static int benchmark_frame;
        static struct timeval benchmark_start;
        if (benchmark_frame < 125) {
            int step = benchmark_frame % 40;
            int x = viewport_width / 2 + ((step < 20 ? step : 40 - step) - 10) * 8;
            int y = viewport_height / 2 + ((benchmark_frame / 20) % 2 ? 40 : -40);
            if (benchmark_frame == 5) gettimeofday(&benchmark_start, NULL);
            if (x < 0) x = 0; if (x >= viewport_width) x = viewport_width - 1;
            if (y < 0) y = 0; if (y >= viewport_height) y = viewport_height - 1;
            no_x_cursor_x = x; no_x_cursor_y = y;
            SDL_SendMouseMotion(window, 0, 0, x, y);
            ++benchmark_frame;
        } else if (benchmark_frame == 125) {
            struct timeval now;
            long us;
            gettimeofday(&now, NULL);
            us = (now.tv_sec - benchmark_start.tv_sec) * 1000000L + now.tv_usec - benchmark_start.tv_usec;
            fprintf(stderr, "sparcfb GUI benchmark: updates=120 us=%ld fps=%.2f\n", us,
                us > 0 ? 120000000.0 / us : 0.0);
            ++benchmark_frame;
        }
    }

    /* Separate correctness test: Home/Down/Up changes list selection,
     * with cursor motion confined outside the sampled list region. No
     * Enter or button events are injected, so no game is launched. */
    if (getenv("SPARCFB_GUI_WIDGET_TEST") &&
        SDL_GetHintBoolean("SDL_SPARCFB_LAUNCHER", SDL_FALSE)) {
        static int stage;
        static Uint32 before, after;
        if (stage <= 20) {
            if (stage == 5 || stage == 10 || stage == 15) {
                SDL_Scancode key = stage == 5 ? SDL_SCANCODE_HOME :
                    (stage == 10 ? SDL_SCANCODE_DOWN : SDL_SCANCODE_UP);
                if (stage != 5) {
                    Uint32 hash = 2166136261U;
                    unsigned char *fb = sparc_fb_fb_ptr(&video_data->blit_ctx);
                    int row, col;
                    for (row = viewport_height / 8; row < viewport_height - 50; ++row)
                        for (col = viewport_width / 8; col < viewport_width * 7 / 8; ++col)
                            hash = (hash ^ fb[(dest_y + row) * video_data->blit_ctx.fb_linebytes + dest_x + col]) * 16777619U;
                    if (stage == 10) before = hash; else after = hash;
                }
                SDL_SendKeyboardKey(SDL_PRESSED, key);
                SDL_SendKeyboardKey(SDL_RELEASED, key);
            }
            if (stage == 20) {
                Uint32 hash = 2166136261U;
                unsigned char *fb = sparc_fb_fb_ptr(&video_data->blit_ctx);
                int row, col;
                for (row = viewport_height / 8; row < viewport_height - 50; ++row)
                    for (col = viewport_width / 8; col < viewport_width * 7 / 8; ++col)
                        hash = (hash ^ fb[(dest_y + row) * video_data->blit_ctx.fb_linebytes + dest_x + col]) * 16777619U;
                fprintf(stderr, "sparcfb GUI widget test: changed=%d restored=%d hashes=%08x,%08x,%08x\n",
                    before != after, before == hash, before, after, hash);
            } else {
                no_x_cursor_x = 20 + (stage & 1) * 8; no_x_cursor_y = 8;
                SDL_SendMouseMotion(window, 0, 0, no_x_cursor_x, no_x_cursor_y);
            }
            ++stage;
        }
    }

    /* Accumulate per-step timing for the FPS report */
    total_lut_us += (t_lut_end.tv_sec - t_lut_start.tv_sec) * 1000000L
                  + (t_lut_end.tv_usec - t_lut_start.tv_usec);
    total_scale_us += (t_scale_end.tv_sec - t_lut_end.tv_sec) * 1000000L
                    + (t_scale_end.tv_usec - t_lut_end.tv_usec);
    total_blit_us += (t_blit_end.tv_sec - t_scale_end.tv_sec) * 1000000L
                   + (t_blit_end.tv_usec - t_scale_end.tv_usec);

    return 0;
}

static void SPARCFB_DestroyWindowFramebuffer(_THIS, SDL_Window *window)
{
    SDL_SunDGA_WindowData *window_data = window->driverdata;
    if (window_data && window_data->nibble_pixels) {
        SDL_free(window_data->nibble_pixels); window_data->nibble_pixels=NULL;
        window_data->nibble_size=0; window_data->nibble_active=0;
    }
    if (window_data && window_data->shadow_pixels) {
        SDL_free(window_data->shadow_pixels);
        window_data->shadow_pixels = NULL;
    }
}

/* ================================================================
 * Events — X coords (1152x900) scaled to viewport (960x600)
 * ================================================================ */

static void SPARCFB_PumpEvents(_THIS)
{
    SDL_SunDGA_VideoData *video_data = _this->driverdata;
    int fb_width = sparc_fb_fb_width(&video_data->blit_ctx);
    int fb_height = sparc_fb_fb_height(&video_data->blit_ctx);
    /* Mouse coordinate mapping: host coords → viewport coords.
     * The game displays at (offset_x, offset_y) on the 1152x900 FB
     * at scale*viewport size.  Subtract offset, divide by scale. */
    int input_width = sparcfb_viewport_w;
    int input_height = sparcfb_viewport_h;
    int input_scale = sparcfb_display_scale;
    int scaled_area_w = input_width * input_scale;
    int scaled_area_h = input_height * input_scale;
    int mouse_offset_x = (fb_width - scaled_area_w) / 2;
    int mouse_offset_y = (fb_height - scaled_area_h) / 2;
    XEvent xevent;

    if (video_data->no_x11 && getenv("SPARCFB_MODE_FD")) {
        SDL_Window *input_window = SDL_GetKeyboardFocus();
        const char *gw = SDL_GetHint("SDL_SPARCFB_GAME_WIDTH");
        const char *gh = SDL_GetHint("SDL_SPARCFB_GAME_HEIGHT");
        SparcFbInputGeometry geometry;
        if (!input_window) input_window = _this->windows;
        geometry = sparcfb_input_geometry(sparcfb_viewport_w, sparcfb_viewport_h,
            sparcfb_display_scale, input_window ? input_window->w : 0,
            input_window ? input_window->h : 0, 1,
            SDL_GetHintBoolean("SDL_SPARCFB_NATIVE", SDL_FALSE),
            gw ? atoi(gw) : 0, gh ? atoi(gh) : 0);
        input_width = geometry.w;
        input_height = geometry.h;
        input_scale = geometry.scale;
        scaled_area_w = input_width * input_scale;
        scaled_area_h = input_height * input_scale;
    }

    /* ── No-X11 path ──
     * Drain sparc_input events (non-blocking poll loop). Mouse motion is
     * absolute from /dev/mouse so we track a running (mx,my) here. */
    if (video_data->no_x11) {
        /* AGS polls input repeatedly within one update. Drain the devices
         * at most every 5 ms; queued SDL events remain available between
         * pumps. This avoids repeated empty Solaris device reads. */
        static Uint32 last_input_poll;
        static int input_poll_started;
        Uint32 input_now;
        /* Cursor initialized at viewport center on first call so games
         * that warpMouse to (W/2, H/2) on startup don't have their warp
         * clobbered by the next pump's absolute (0,0) send. The first
         * sparc_input mouse_motion adjusts from this baseline. */
        /* /dev/mouse mickey rate is ~2× pixels at our viewport sizes —
         * accumulate the residual so a stream of dx=1 events doesn't
         * vanish into integer division. */
        static int mickey_x_residual = 0, mickey_y_residual = 0;
        static int debug_keys = -1;
        sparc_input_event ev;
        input_now = SDL_GetTicks();
        if (input_poll_started && (Uint32)(input_now - last_input_poll) < 5)
            return;
        last_input_poll = input_now;
        input_poll_started = 1;
        if (no_x_cursor_x < 0) {
            no_x_cursor_x = scaled_area_w / 2;
            no_x_cursor_y = scaled_area_h / 2;
        }

        if (debug_keys < 0) {
            const char *e = getenv("SPARCFB_DEBUG_KEYS");
            debug_keys = (e && !strcmp(e, "1")) ? 1 : 0;
        }

        if (!video_data->input_ctx) return;

        while (sparc_input_poll(video_data->input_ctx, &ev) == 1) {
            switch (ev.type) {
            case SPARC_INPUT_EV_KEY_DOWN:
            case SPARC_INPUT_EV_KEY_UP: {
                int code = ev.u.key.sun_keycode;
                SDL_Scancode sc = (code >= 0 && code < SUN_SCANCODE_MAX)
                                  ? sun_to_sdl[code] : SDL_SCANCODE_UNKNOWN;
                if (sc != SDL_SCANCODE_UNKNOWN) {
                    SDL_SendKeyboardKey(
                        ev.type == SPARC_INPUT_EV_KEY_DOWN ? SDL_PRESSED : SDL_RELEASED, sc);
                    if (ev.type == SPARC_INPUT_EV_KEY_DOWN && SDL_IsTextInputActive()) {
                        int c=sparcfb_ascii_text(sc,SDL_GetKeyFromScancode(sc),SDL_GetModState());
                        if(c){char text[2];text[0]=(char)c;text[1]=0;SDL_SendKeyboardText(text);}
                    }
                    if (debug_keys) {
                        fprintf(stderr, "sparcfb: mapped sun_keycode=0x%02x -> SDL_Scancode=%d (%s)\n",
                                code, (int)sc,
                                ev.type == SPARC_INPUT_EV_KEY_DOWN ? "down" : "up");
                    }
                } else if (debug_keys) {
                    fprintf(stderr, "sparcfb: unmapped sun_keycode=0x%02x (%s)\n",
                            code,
                            ev.type == SPARC_INPUT_EV_KEY_DOWN ? "down" : "up");
                }
                break;
            }
            case SPARC_INPUT_EV_MOUSE_MOTION: {
                int mx, my;
                int dx_full, dy_full;
                {
                    static int sm_debug = -1;
                    if (sm_debug < 0) {
                        const char *e = getenv("SPARCFB_DEBUG_MOUSE");
                        sm_debug = (e && !strcmp(e, "1")) ? 1 : 0;
                    }
                    if (sm_debug) {
                        static int sm_n = 0;
                        if (sm_n < 30 || (sm_n % 50) == 0)
                            fprintf(stderr, "SDL_sparcfb mouse_motion #%d: dx=%d dy=%d\n",
                                    sm_n, ev.u.motion.dx, ev.u.motion.dy);
                        sm_n++;
                    }
                }
                mickey_x_residual += ev.u.motion.dx;
                mickey_y_residual += ev.u.motion.dy;
                /* Truncate toward zero so positive and negative residuals
                 * survive across events, not just one direction. */
                dx_full = mickey_x_residual / 2;
                dy_full = mickey_y_residual / 2;
                mickey_x_residual -= dx_full * 2;
                mickey_y_residual -= dy_full * 2;
                no_x_cursor_x += dx_full;
                no_x_cursor_y += dy_full;
                if (no_x_cursor_x < 0) no_x_cursor_x = 0;
                if (no_x_cursor_y < 0) no_x_cursor_y = 0;
                if (no_x_cursor_x >= scaled_area_w) no_x_cursor_x = scaled_area_w - 1;
                if (no_x_cursor_y >= scaled_area_h) no_x_cursor_y = scaled_area_h - 1;
                mx = no_x_cursor_x / input_scale;
                my = no_x_cursor_y / input_scale;
                if (mx >= input_width) mx = input_width - 1;
                if (my >= input_height) my = input_height - 1;
                SDL_SendMouseMotion(NULL, 0, 0, mx, my);
                break;
            }
            case SPARC_INPUT_EV_MOUSE_BUTTON: {
                Uint8 sb;
                switch (ev.u.button.button) {
                case 0: sb = SDL_BUTTON_LEFT; break;
                case 1: sb = SDL_BUTTON_MIDDLE; break;
                case 2: sb = SDL_BUTTON_RIGHT; break;
                default: sb = SDL_BUTTON_LEFT; break;
                }
                SDL_SendMouseButton(NULL, 0,
                    ev.u.button.pressed ? SDL_PRESSED : SDL_RELEASED, sb);
                break;
            }
            default:
                break;
            }
        }
        return;
    }

    if (!video_data->display) return;

    while (XPending(video_data->display)) {
        XNextEvent(video_data->display, &xevent);

        switch (xevent.type) {
        case KeyPress:
        case KeyRelease:
            {
                KeySym keysym = XLookupKeysym(&xevent.xkey, 0);
                SDL_Scancode scancode = SDL_SCANCODE_UNKNOWN;

                if (keysym == XK_Escape) scancode = SDL_SCANCODE_ESCAPE;
                else if (keysym == XK_Return) scancode = SDL_SCANCODE_RETURN;
                else if (keysym == XK_space) scancode = SDL_SCANCODE_SPACE;
                else if (keysym == XK_Left) scancode = SDL_SCANCODE_LEFT;
                else if (keysym == XK_Right) scancode = SDL_SCANCODE_RIGHT;
                else if (keysym == XK_Up) scancode = SDL_SCANCODE_UP;
                else if (keysym == XK_Down) scancode = SDL_SCANCODE_DOWN;
                else if (keysym == XK_Tab) scancode = SDL_SCANCODE_TAB;
                else if (keysym == XK_BackSpace) scancode = SDL_SCANCODE_BACKSPACE;
                else if (keysym == XK_Delete) scancode = SDL_SCANCODE_DELETE;
                else if (keysym >= XK_F1 && keysym <= XK_F12)
                    scancode = SDL_SCANCODE_F1 + (keysym - XK_F1);
                else if (keysym >= XK_a && keysym <= XK_z)
                    scancode = SDL_SCANCODE_A + (keysym - XK_a);
                else if (keysym >= XK_0 && keysym <= XK_9)
                    scancode = SDL_SCANCODE_0 + (keysym - XK_0);
                else if (keysym == XK_period) scancode = SDL_SCANCODE_PERIOD;
                else if (keysym == XK_comma) scancode = SDL_SCANCODE_COMMA;
                else if (keysym == XK_minus) scancode = SDL_SCANCODE_MINUS;

                if (scancode != SDL_SCANCODE_UNKNOWN)
                    SDL_SendKeyboardKey(xevent.type == KeyPress ?
                        SDL_PRESSED : SDL_RELEASED, scancode);
            }
            break;

        case ButtonPress:
        case ButtonRelease:
            {
                Uint8 sdl_button;
                switch (xevent.xbutton.button) {
                case 1: sdl_button = SDL_BUTTON_LEFT; break;
                case 2: sdl_button = SDL_BUTTON_MIDDLE; break;
                case 3: sdl_button = SDL_BUTTON_RIGHT; break;
                default: sdl_button = xevent.xbutton.button; break;
                }
                SDL_SendMouseButton(NULL, 0,
                    xevent.type == ButtonPress ? SDL_PRESSED : SDL_RELEASED,
                    sdl_button);
            }
            break;

        case MotionNotify:
            {
                /* X coords are in 1152x900 space, SDL expects viewport space.
                 * Subtract the centering offset, clamp to viewport bounds. */
            {
                int mouse_x = (xevent.xmotion.x - mouse_offset_x) / sparcfb_display_scale;
                int mouse_y = (xevent.xmotion.y - mouse_offset_y) / sparcfb_display_scale;
                if (mouse_x < 0) mouse_x = 0;
                if (mouse_y < 0) mouse_y = 0;
                if (mouse_x >= sparcfb_viewport_w) mouse_x = sparcfb_viewport_w - 1;
                if (mouse_y >= sparcfb_viewport_h) mouse_y = sparcfb_viewport_h - 1;
                SDL_SendMouseMotion(NULL, 0, 0, mouse_x, mouse_y);
            }
            }
            break;

        case FocusIn:
        case FocusOut:
        case EnterNotify:
        case LeaveNotify:
        case DestroyNotify:
            break;
        }
    }
}

#endif /* SDL_VIDEO_DRIVER_SPARCFB */
