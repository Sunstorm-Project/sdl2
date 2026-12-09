# SDL2 testing

## Host checks

Compile and run the dirty-rectangle boundary test from the SDL2 recipe
directory.

```sh
cc -std=c99 -Wall -Wextra -fsanitize=address,undefined \
    tests/dirtyrect_test.c -o /tmp/sparcfb-dirty-test
/tmp/sparcfb-dirty-test
```

The `tests/` directory also contains standalone checks for the packed
pixel path, 2x scaling and upload, and SDL text input.

## TCX hardware checks

Use a supervised ScummVM launcher on a TCX-equipped SPARC with a
dedicated configuration and save directory. Start without a game
target and set `SPARCFB_GUI_BENCH=1 SPARCFB_FPS=1`. The benchmark
performs five warm-up updates and times 120 presentations. For a
full-update comparison, repeat with `SPARCFB_GUI_FULL_UPDATE=1`.
Keep the video mode and frame cap fixed.

Set `SPARCFB_GUI_WIDGET_TEST=1 SPARCFB_FPS=1` to check the launcher
list. The test sends Home, Down and Up and checks that the framebuffer
region changes and returns to its initial contents. The expected
output includes `changed=1 restored=1`.

The SPARCstation 4 INDEX8 2x checks compared scaled framebuffer pixels
and untouched guard regions. The CPU writer and TCX row-duplication
path passed 16 rectangular cases. Gameplay input, audio and timing
results depend on the target and configuration.

## Solaris 7 package checks

Built SDL2 2.32.10 and its framebuffer, input and libiconv dependencies
with GCC 15.3 and the pinned libsolcompat. The SDL2 package passed
`pkgadd` and `pkgchk` on an emulated SPARCstation 4.

A linked target program used SDL's dummy video driver to create a
window, fill and update its software surface, and convert non-ASCII
UTF-8 text to ISO-8859-1. Solaris resolved the installed SDL2 and libiconv
libraries and reported no unresolved symbols. This test covers the
software surface path. The TCX checks above cover the hardware path.
