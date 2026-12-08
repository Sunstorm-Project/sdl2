#ifndef SDL_SPARCFB_DIRTY_H
#define SDL_SPARCFB_DIRTY_H
/* Clip dirty GUI rectangles, expand horizontally for aligned TCX copies,
 * and quantize only those rows. Caller owns presentation and fixed cube LUT. */
static int sparcfb_convert_dirty_rgb565(const unsigned char *src, int src_pitch,
        unsigned char *dst, int dst_pitch, int width, int height,
        int x, int y, int w, int h, const unsigned char *lut,
        int *out_x, int *out_y, int *out_w, int *out_h) {
    int end, row, col;
    if (width <= 0 || height <= 0 || w <= 0 || h <= 0 || x >= width || y >= height) return 0;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (w <= 0 || h <= 0) return 0;
    if (w > width - x) w = width - x;
    if (h > height - y) h = height - y;
    end = x + w;
    x &= ~7;
    end = (end + 7) & ~7;
    if (end > width) end = width;
    for (row = y; row < y + h; ++row) {
        const unsigned short *s = (const unsigned short *)(src + row * src_pitch);
        unsigned char *d = dst + row * dst_pitch;
        for (col = x; col < end; ++col) d[col] = lut[s[col]];
    }
    *out_x = x; *out_y = y; *out_w = end - x; *out_h = h;
    return 1;
}
#endif
