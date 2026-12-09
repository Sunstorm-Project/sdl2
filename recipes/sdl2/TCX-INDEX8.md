# TCX INDEX8 presentation

`SPARCFB_INDEX8_DIRECT2=1` enables direct nearest-neighbor 2x upload
for aligned INDEX8 rectangles. Set `SPARCFB_INDEX8_BLIT2=1` with
`DIRECT2` to duplicate the first physical row through the TCX.
The CPU writer handles rectangles outside the TCX fast path.

A supervised no-X application can query `SST_TCX_SOURCE_CAPABLE`
with `SDL_GetWindowData`. When present, the application can submit an
INDEX8 `SDL_Surface` through the `SST_TCX_SOURCE` window-data key.
Match the logical viewport dimensions and keep the descriptor and
pixels valid until replaced or cleared. The backend reads synchronously.
Clear the key before freeing its data. The window surface owns the
displayed palette. Submit a full viewport redraw after panning unless
the application can supply valid damage rectangles.
