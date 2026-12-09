PKG_CODE="SSTsdl2"
VERSION="2.32.10"
URL="https://github.com/libsdl-org/SDL/releases/download/release-2.32.10/SDL2-2.32.10.tar.gz"
SHA256="5f5993c530f084535c65a6879e9b26ad441169b3e25d789d83287040a9ca5165"

# Build an SDL tree without installing it into the shared sysroot.
# ScummVM uses the same recipe with its own driver source and staging directory.
build_sdl2_tree() {
    local staging_destination="$1"
    local work_directory="$2"
    local video_driver="$3"
    local source_directory="${work_directory}/SDL2-${VERSION}"
    banner "Building: SDL2 ${VERSION}"
    rm -rf "$staging_destination" "${source_directory}"

    ensure_deps sdl2 || return 1
    download "${URL}" "${SOURCES}/SDL2-${VERSION}.tar.gz" || return 1
    verify_sha256 "${SOURCES}/SDL2-${VERSION}.tar.gz" "${SHA256}" || return 1
    mkdir -p "${work_directory}" || return 1
    tar xf "${SOURCES}/SDL2-${VERSION}.tar.gz" -C "${work_directory}" || return 1

    cd "${source_directory}" || return 1

    # SDL2 dropped official Solaris support ~2.0.20 but all Solaris code paths
    # are still intact in 2.30.x (Sun audio, X11 video, pthreads, filesystem).
    #
    # Solaris 7 needs one patch to the shipped configure script:
    #   The catch-all solaris* pthread case assumes Solaris 11+ where pthreads
    #   live in libc.  Solaris 7 needs -lpthread -lposix4.
    #
    # clock_gettime lives in libposix4 (not librt, which didn't exist until
    # Solaris 9).  Rather than patching the configure check, we pass -lposix4
    # in LIBS so the link test finds clock_gettime naturally.

    # Patch the shipped configure directly — autoreconf fails due to missing
    # AM_PATH_ALSA/AM_PATH_ESD macros, but the shipped configure is fine.
    # Insert Solaris 7-8 pthread case before the solaris2.9 case.
    log "  Patching SDL2 configure for Solaris 7..."
    if grep -q 'solaris2\.9' configure; then
        sed -i '/\*-\*-solaris2\.9)/i\
        *-*-solaris2.[78]*)\
            pthread_cflags="-D_REENTRANT"\
            pthread_lib="-lpthread -lposix4"\
            ;;' configure
    fi

    # Patch 2: REMOVED — XKBstr.h and XKB.h now provided by libx11compat.
    #          XKBlib.h include chain resolves cleanly. XKB is auto-enabled
    #          by configure (XkbKeycodeToKeysym is in Solaris 7's libX11.so).

    # Patch 3: SDL_x11messagebox.c references SDL_X11_HAVE_UTF8 which is only
    #          declared when X_HAVE_UTF8_STRING is defined (Solaris 7 lacks it).
    #          Replace with compile-time zero when the macro isn't defined.
    sed -i '1i\
#ifndef X_HAVE_UTF8_STRING\
#define SDL_X11_HAVE_UTF8 0\
#endif' src/video/x11/SDL_x11messagebox.c

    # Patch 4: 8-bit DirectColor display support (SS4 TCX).
    #          Three sub-patches needed:
    #
    #  4a. X11_GetPixelFormatFromVisualInfo checks DirectColor/TrueColor first
    #      and tries to extract RGB masks, which returns UNKNOWN for 8-bit.
    #      Intercept 8-bit DirectColor before that block and return INDEX8.
    #
    #  4b. SDL2 rejects indexed pixel formats in two places in SDL_x11modes.c.
    #      Remove both rejections so 8-bit displays are accepted.
    #
    #  4c. SDL_CreateWindowFramebuffer calls SDL_PixelFormatEnumToMasks which
    #      fails for INDEX8 (no RGB masks).  Insert early return using
    #      SDL_CreateRGBSurfaceWithFormatFrom for indexed formats.
    log "  Patching SDL2 for 8-bit DirectColor display support..."

    # 4a: Return INDEX8 for 8-bit DirectColor before the TrueColor block
    sed -i '/if (vinfo->class == DirectColor || vinfo->class == TrueColor)/i\
    /* SST: 8-bit DirectColor (TCX) is really indexed */\
    if (vinfo->class == DirectColor \&\& vinfo->depth == 8) {\
        return SDL_PIXELFORMAT_INDEX8;\
    }' src/video/x11/SDL_x11modes.c

    # 4b: Remove indexed format rejection in both XRandR and StdXlib paths
    sed -i '/SDL_ISPIXELFORMAT_INDEXED(pixelformat)/,/^[[:space:]]*}/{
        s/.*/\/\* SST: removed indexed rejection \*\//;
    }' src/video/x11/SDL_x11modes.c

    # 4c: Handle INDEX8 in SDL_CreateWindowFramebuffer (SDL_video.c)
    sed -i '/SDL_PixelFormatEnumToMasks(format, &bpp, &Rmask, &Gmask, &Bmask, &Amask)/,/return SDL_CreateRGBSurfaceFrom/{
        s/.*SDL_PixelFormatEnumToMasks.*/    if (SDL_ISPIXELFORMAT_INDEXED(format)) { return SDL_CreateRGBSurfaceWithFormatFrom(pixels, w, h, SDL_BITSPERPIXEL(format), pitch, format); }\n    if (!SDL_PixelFormatEnumToMasks(format, \&bpp, \&Rmask, \&Gmask, \&Bmask, \&Amask)) {/
    }' src/video/SDL_video.c

    # Patch 4d: Force-install the DirectColor colormap after window creation.
    #           SDL2 creates and programs the colormap but relies on the window
    #           manager to install it.  On Solaris 7's dtwm/olwm the colormap
    #           may not be installed until the window gets focus.  Add an explicit
    #           XInstallColormap call after XStoreColors.
    sed -i '/X11_XStoreColors(display, xattr.colormap, colorcells, ncolors);/a\
        X11_XInstallColormap(display, xattr.colormap);' src/video/x11/SDL_x11window.c

    # Patch 5: Fix fullscreen on Solaris 7.
    #          SDL_WINDOW_FULLSCREEN_DESKTOP relies on _NET_WM protocols that
    #          Solaris 7's CDE window manager doesn't support.  Ensure
    #          override_redirect is set for fullscreen windows.
    sed -i 's/xattr.override_redirect = ((window->flags & SDL_WINDOW_TOOLTIP) || (window->flags & SDL_WINDOW_POPUP_MENU) || force_override_redirect)/xattr.override_redirect = ((window->flags \& SDL_WINDOW_TOOLTIP) || (window->flags \& SDL_WINDOW_POPUP_MENU) || (window->flags \& SDL_WINDOW_FULLSCREEN_DESKTOP) || (window->flags \& SDL_WINDOW_FULLSCREEN) || force_override_redirect)/' src/video/x11/SDL_x11window.c

    # Defensive sun-audio patches: enable USE_BLOCKING_WRITES so the
    # sun-audio backend uses kernel-paced O_WRONLY (without O_NONBLOCK
    # SDL would log EAGAIN-spam under scummvm's high-throughput mixer)
    # and retry the write() loop on EINTR (scummvm raises SIGALRM from
    # its game timer; an interrupted write was previously treated as
    # fatal and permanently disconnected /dev/audio).
    log "  Applying sun-audio defensive patches..."
    patch -p1 < "${PACKAGES_DIR}/sdl2/patches/sdl-sunaudio-blocking-writes.patch" \
        > "${LOGS}/sdl2-blocking-writes.patch.log" 2>&1 \
        || { log "    Patch failed:"; tail -5 "${LOGS}/sdl2-blocking-writes.patch.log"; return 1; }
    patch -p1 < "${PACKAGES_DIR}/sdl2/patches/sdl-sunaudio-eintr-retry.patch" \
        > "${LOGS}/sdl2-eintr-retry.patch.log" 2>&1 \
        || { log "    Patch failed:"; tail -5 "${LOGS}/sdl2-eintr-retry.patch.log"; return 1; }
    # priocntl(2) the audio LWP into RT class (or TS upri-max as fallback)
    # so the mixer callback can preempt the main thread when the buffer
    # needs refilling.  RT requires PRIV_PROC_PRIOCNTL — without it the
    # patch silently falls back to TS, which is still a slight win.
    patch -p1 < "${PACKAGES_DIR}/sdl2/patches/sdl-sunaudio-priocntl.patch" \
        > "${LOGS}/sdl2-sunaudio-priocntl.patch.log" 2>&1 \
        || { log "    Patch failed:"; tail -5 "${LOGS}/sdl2-sunaudio-priocntl.patch.log"; return 1; }
    # Optional callback timing — SDL_AUDIO_CALLBACK_PROFILE=1 logs avg/max
    # callback duration so we can see whether the mixer is the bottleneck.
    patch -p1 < "${PACKAGES_DIR}/sdl2/patches/sdl-audio-callback-profile.patch" \
        > "${LOGS}/sdl2-audio-callback-profile.patch.log" 2>&1 \
        || { log "    Patch failed:"; tail -5 "${LOGS}/sdl2-audio-callback-profile.patch.log"; return 1; }

    # Solaris 7 libthread T1's pthread_cond_timedwait wedges re-acquiring
    # the cond's internal mutex on wake (lost wakeup / corrupted owner state
    # under contention).  SDL_OpenAudio's startup-handshake SemWait then
    # never returns on real SS-4 silicon; QEMU TCG hides the bug.  We build
    # SDL2 with --disable-pthread-sem (sem_t on Solaris 7 is also broken),
    # so the impl that wedges is src/thread/generic/SDL_syssem.c.
    # Patch turns its SDL_CondWaitTimeout retry into a 1 ms SemTryWait poll.
    log "  Applying Solaris generic-syssem polling patch..."
    patch -p1 < "${PACKAGES_DIR}/sdl2/patches/sdl-solaris-generic-syssem.patch" \
        > "${LOGS}/sdl2-generic-syssem.patch.log" 2>&1 \
        || { log "    Patch failed:"; tail -5 "${LOGS}/sdl2-generic-syssem.patch.log"; return 1; }

    # Install the hardware-tested bounded audio pacing and Solaris mutex
    # workaround used by the native AGS build. Keep these package-local so
    # SDL's package fingerprint includes the actual runtime source inputs.
    cp "${PACKAGES_DIR}/sdl2/patches/SDL_sunaudio.c" src/audio/sun/
    cp "${PACKAGES_DIR}/sdl2/patches/SDL_sunaudio.h" src/audio/sun/
    cp "${PACKAGES_DIR}/sdl2/patches/SDL_sysmutex.c" src/thread/pthread/

    # Patch 6: Integrate SPARC framebuffer video backend.
    #          Copy driver sources into SDL2 tree.  Post-configure patches
    #          below wire it into the build (SDL_config.h, bootstrap, Makefile).
    log "  Copying SPARC framebuffer video backend sources..."
    mkdir -p src/video/sparcfb
    cp "${PACKAGES_DIR}/sdl2/patches/SDL_sparcfb_video.h" src/video/sparcfb/
    cp "${video_driver}" src/video/sparcfb/SDL_sparcfb_video.c || return 1
    cp "${PACKAGES_DIR}/sdl2/patches/SDL_sparcfb_input_geometry.h" src/video/sparcfb/
    cp "${PACKAGES_DIR}/sdl2/patches/SDL_sparcfb_dirty.h" src/video/sparcfb/
    cp "${PACKAGES_DIR}/sdl2/patches/SDL_sparcfb_nibble.h" src/video/sparcfb/
    cp "${PACKAGES_DIR}/sdl2/patches/SDL_sparcfb_scale2.h" "${PACKAGES_DIR}/sdl2/patches/SDL_sparcfb_text.h" src/video/sparcfb/
    cp "${PACKAGES_DIR}/sdl2/patches/SDL_sparcfb_sunkeys.h" src/video/sparcfb/
    cp "${PACKAGES_DIR}/sparchw/source/tcx_mode_client.h" src/video/sparcfb/
    # sparc_fb header — installed to sysroot by SSTsphw package, or
    # fallback to source package dir.
    cp "${SYSROOT}${PREFIX}/include/sparc_fb.h" src/video/sparcfb/ 2>/dev/null \
        || cp "${PACKAGES_DIR}/sparchw/source/sparc_fb.h" src/video/sparcfb/ \
        || { log "  ERROR: sparc_fb.h not found"; return 1; }
    # sparc_input.h — installed to sysroot by SSTsphw, or fallback to source
    cp "${SYSROOT}${PREFIX}/include/sparc_input.h" src/video/sparcfb/ 2>/dev/null \
        || cp "${PACKAGES_DIR}/sparchw/source/sparc_input.h" src/video/sparcfb/ \
        || { log "  ERROR: sparc_input.h not found"; return 1; }
    log "  Installed sparc_fb.h + sparc_input.h to sparcfb driver"

    # Note: Solaris 10+ atomic convenience functions (atomic_cas_uint,
    # atomic_swap_uint, atomic_add_int, atomic_or_uint, atomic_swap_ptr,
    # atomic_cas_ptr) are provided by libsolcompat's atomic_ops.c.
    # SDL2 links -lsolcompat via EXTRA_LDFLAGS to resolve these.

    # Sun audio (/dev/audio) is auto-enabled via platform case match on
    # --host=sparc-sun-solaris2.7 → $ARCH=solaris.  No explicit flag needed.
    # Requires sys/audioio.h in sysroot (ships with Solaris 7 base).
    # All Linux/BSD audio backends are explicitly disabled below.
    #
    # XKB is now auto-detected — libx11compat provides XKBstr.h/XKB.h
    # and XkbKeycodeToKeysym is in Solaris 7's libX11.so natively.
    log "  Configuring SDL2..."
    source_sst_cache
    ./configure \
        --host="${TARGET}" \
        --build="${BUILD}" \
        --prefix="${PREFIX}" \
        --x-includes="${X11_INCLUDE}" \
        --x-libraries="${X11_LIB}" \
        --enable-video-x11 \
        --disable-x11-shared \
        --disable-video-wayland \
        --disable-video-kmsdrm \
        --disable-video-opengl \
        --disable-video-opengles \
        --disable-video-opengles2 \
        --disable-video-vulkan \
        --disable-video-offscreen \
        --enable-audio \
        --disable-pulseaudio \
        --disable-esd \
        --disable-arts \
        --disable-jack \
        --disable-pipewire \
        --disable-sndio \
        --disable-diskaudio \
        --disable-alsa \
        --disable-oss \
        --enable-pthreads \
        --disable-pthread-sem \
        --disable-haptic \
        --disable-sensor \
        --disable-power \
        --disable-locale \
        --disable-dbus \
        --disable-ibus \
        --disable-fcitx \
        --disable-ime \
        --disable-hidapi \
        CC="${CC}" \
        CXX="${CXX}" \
        AR="${AR}" \
        RANLIB="${RANLIB}" \
        NM="${NM}" \
        STRIP="${STRIP}" \
        CFLAGS="${COMMON_CFLAGS} ${COMMON_CPPFLAGS} ${COMMON_X11_CFLAGS} -I${source_directory}/src/video/sparcfb" \
        LDFLAGS="${COMMON_LDFLAGS} ${COMMON_X11_LDFLAGS}" \
        LIBS="${COMMON_LIBS} -lposix4 -lpthread" \
        > "${LOGS}/sdl2-configure.log" 2>&1 \
    || { log "  SDL2 configure FAILED:"; tail -50 "${LOGS}/sdl2-configure.log"; return 1; }

    # Post-configure: wire SPARC framebuffer backend into the build.
    # 6a. Add #define to SDL_config.h
    log "  Wiring sparcfb backend into build..."
    sed -i '/#endif.*SDL_config_h_/i\
#define SDL_VIDEO_DRIVER_SPARCFB 1' include/SDL_config.h

    # 6b. Register bootstrap in SDL_sysvideo.h
    sed -i '/extern VideoBootStrap DUMMY_bootstrap;/a\
extern VideoBootStrap SPARCFB_bootstrap;' src/video/SDL_sysvideo.h

    # 6c. Add to bootstrap array in SDL_video.c (before DUMMY which is the fallback)
    sed -i '/#ifdef SDL_VIDEO_DRIVER_DUMMY/i\
#ifdef SDL_VIDEO_DRIVER_SPARCFB\
    \&SPARCFB_bootstrap,\
#endif' src/video/SDL_video.c

    # 6d. Add sparcfb object to OBJECTS, link libsparc_fb, add include paths,
    #     and add explicit compile rule.
    sed -i 's|^OBJECTS =|OBJECTS = $(objects)/SDL_sparcfb_video.lo|' Makefile
    sed -i '/^EXTRA_LDFLAGS/s|$| -lsparc_fb -lsparc_input -lsolcompat -lm -ldl -lposix4 -lpthread -lsocket -lnsl|' Makefile
    # libtool uses LIBS (not LDFLAGS/EXTRA_LDFLAGS) for the final shared library link
    sed -i '/^LIBS/s|$| -lsparc_fb -lsparc_input -lsolcompat -lsocket -lnsl|' Makefile
    sed -i '/^EXTRA_CFLAGS/s|$| -I'"${source_directory}"'/src/video/sparcfb|' Makefile

    # Add explicit compile rule at end of Makefile
    cat >> Makefile << SSTRULES

# SPARC framebuffer video backend (SST)
\$(objects)/SDL_sparcfb_video.lo: ${source_directory}/src/video/sparcfb/SDL_sparcfb_video.c \$(objects)/.created
	\$(RUN_CMD_CC)\$(LIBTOOL) --tag=CC --mode=compile \$(CC) \$(CFLAGS) \$(EXTRA_CFLAGS) -I${source_directory}/src/video/sparcfb -MMD -MT \$@ -c \$< -o \$@
SSTRULES

    # configure's X11 detection can embed the build SDK as a runtime path.
    # Keep cross-link search paths, but use the real target X11 runtime path.
    sed -i "s|-R${SYSROOT}/usr/openwin/lib|-R/usr/openwin/lib|g" Makefile
    # Pass libiconv straight to the linker. The staged .la file would
    # make libtool add the build sysroot to the target runtime path.
    sed -i 's| -liconv| -Wl,-liconv|g' Makefile

    log "  Building SDL2..."
    logged_make "${LOGS}/sdl2-make.log" -j"${NPROC}" || return 1

    log "  Installing SDL2 to staging..."
    logged_make "${LOGS}/sdl2-install.log" install DESTDIR="${staging_destination}" || return 1
}

build_sdl2() {
    local staging_destination="${STAGING}/sdl2"
    build_sdl2_tree "${staging_destination}" "${WORK}" \
        "${PACKAGES_DIR}/sdl2/patches/SDL_sparcfb_video.c" || return 1

    # Stage headers, libs, and pkgconfig for downstream SDL2 satellite libraries
    cp -rP "${staging_destination}${PREFIX}/lib"/libSDL2*.so* "${SYSROOT}${PREFIX}/lib/" 2>/dev/null || true
    cp -rP "${staging_destination}${PREFIX}/lib"/libSDL2*.a   "${SYSROOT}${PREFIX}/lib/" 2>/dev/null || true
    cp -rP "${staging_destination}${PREFIX}/lib"/libSDL2*.la  "${SYSROOT}${PREFIX}/lib/" 2>/dev/null || true
    cp -r  "${staging_destination}${PREFIX}/include"/* "${SYSROOT}${PREFIX}/include/" 2>/dev/null || true
    mkdir -p "${SYSROOT}${PREFIX}/lib/pkgconfig"
    cp "${staging_destination}${PREFIX}/lib/pkgconfig"/sdl2.pc \
        "${SYSROOT}${PREFIX}/lib/pkgconfig/" 2>/dev/null || true

    # sdl2.m4 provides AM_PATH_SDL2 — needed by downstream autoreconf
    # (e.g. sdl2-mixer's configure.ac).
    mkdir -p "${SYSROOT}${PREFIX}/share/aclocal"
    cp "${staging_destination}${PREFIX}/share/aclocal"/sdl2.m4 \
        "${SYSROOT}${PREFIX}/share/aclocal/" 2>/dev/null || true

    # Stage and fix up sdl2-config script so downstream can find SDL2
    mkdir -p "${SYSROOT}${PREFIX}/bin"
    if [ -f "${staging_destination}${PREFIX}/bin/sdl2-config" ]; then
        cp "${staging_destination}${PREFIX}/bin/sdl2-config" "${SYSROOT}${PREFIX}/bin/"
        # Rewrite the prefix path so sdl2-config points at the sysroot
        sed -i "s|^prefix=.*|prefix=${SYSROOT}${PREFIX}|" "${SYSROOT}${PREFIX}/bin/sdl2-config"
        chmod +x "${SYSROOT}${PREFIX}/bin/sdl2-config"
    fi

    find "${staging_destination}" -type d -exec chmod 0755 {} +
    find "${staging_destination}" -type f -exec chmod go-w {} +

    pkg_staging "${PKG_CODE}" "${VERSION}" "${staging_destination}" "${PACKAGES_DIR}/sdl2"
}
# session 2026-04-27: SDL_sparcfb + sun-audio defensive patches
# session 2026-04-27 f mouse motion debug + priocntl audio thread (RT/TS)
# rebuild 1777258709 priocntl-verbose
# rebuild 1777263579 priocntl-gated
# rebuild 1777266586 audio-cb-profile
# rebuild 1777266765 cb-profile-c90
# rebuild 1777266871 cb-profile-clean
# rebuild 1777395748 display-mode-viewport-size-fix
# rebuild 1777396960 keypad-mappings
# rebuild 1777398144 log-mapped-keys-too
# rebuild 1777403284 ctrl-key-remap-and-lalt-0x13
# rebuild 1777660100 sparcfb-quant-tile-cached
