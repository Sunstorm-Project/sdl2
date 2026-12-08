/*
  Simple DirectMedia Layer
  Copyright (C) 1997-2025 Sam Lantinga <slouken@libsdl.org>

  This software is provided 'as-is', without any express or implied
  warranty.  In no event will the authors be held liable for any damages
  arising from the use of this software.

  Permission is granted to anyone to use this software for any purpose,
  including commercial applications, and to alter it and redistribute it
  freely, subject to the following restrictions:

  1. The origin of this software must not be misrepresented; you must not
     claim that you wrote the original software. If you use this software
     in a product, an acknowledgment in the product documentation would be
     appreciated but is not required.
  2. Altered source versions must be plainly marked as such, and must not be
     misrepresented as being the original software.
  3. This notice may not be removed or altered from any source distribution.
*/
#include "../../SDL_internal.h"

#ifdef SDL_AUDIO_DRIVER_SUNAUDIO

/* Allow access to a raw mixing buffer */

#include <sys/types.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <sys/audioio.h>
#include <sys/time.h>
#include <unistd.h>

#include <sys/priocntl.h>
#include <sys/rtpriocntl.h>
#include <sys/tspriocntl.h>
#include <sys/lwp.h>

#include "SDL_timer.h"
#include "SDL_audio.h"
#include "../../core/unix/SDL_poll.h"
#include "../SDL_audio_c.h"
#include "../SDL_audiodev_c.h"
#include "SDL_sunaudio.h"

/* Open the audio device for playback, and don't block if busy */

#if defined(AUDIO_GETINFO) && !defined(AUDIO_GETBUFINFO)
#define AUDIO_GETBUFINFO AUDIO_GETINFO
#endif

/* Audio driver functions */
static Uint8 snd2au(int sample);

/* Audio driver bootstrap functions */
static void SUNAUDIO_DetectDevices(void)
{
    SDL_EnumUnixAudioDevices(1, (int (*)(int)) NULL);
}

#ifdef DEBUG_AUDIO
void CheckUnderflow(_THIS)
{
#ifdef AUDIO_GETBUFINFO
    audio_info_t info;
    int left;

    ioctl(this->hidden->audio_fd, AUDIO_GETBUFINFO, &info);
    left = (this->hidden->written - info.play.samples);
    if (this->hidden->written && (left == 0)) {
        fprintf(stderr, "audio underflow!\n");
    }
#endif
}
#endif

static void SUNAUDIO_WaitDevice(_THIS)
{
#ifdef AUDIO_GETBUFINFO
    audio_info_t info;
    Uint32 rate = this->hidden->ulaw_only ? 8000 : this->spec.freq;
    Uint32 fragment = this->hidden->fragsize;
    Uint32 lead = fragment * this->hidden->queue_fragments;
    Uint32 fragment_ms = (fragment * 1000 + rate - 1) / rate;
    for (;;) {
        Uint32 now, played, advance, delay;
        Sint32 pending;
        if (SDL_AtomicGet(&this->shutdown)) return;
        if (ioctl(this->hidden->audio_fd, AUDIO_GETBUFINFO, &info) < 0) {
            SDL_Delay(fragment_ms);
            return;
        }
        now = SDL_GetTicks();
        played = info.play.samples;
        advance = played - this->hidden->last_played;
        if ((Sint32)advance < 0 ||
            (advance > rate * 4 && (Uint32)(now - this->hidden->last_progress) < 1000)) {
            /* Counter reset/jump: never wait for a stale cumulative total. */
            this->hidden->written = played;
            this->hidden->last_played = played;
            this->hidden->last_progress = now;
            this->hidden->pacing_fallback = 0;
            return;
        }
        if (advance) {
            this->hidden->last_played = played;
            this->hidden->last_progress = now;
            if (this->hidden->pacing_fallback) {
                this->hidden->written = played;
                this->hidden->pacing_fallback = 0;
                return;
            }
        }
        if (this->hidden->pacing_fallback ||
            (Uint32)(now - this->hidden->last_progress) >= 250) {
            /* A stuck counter must not deadlock playback. Clock-pace until
             * the device reports progress again. */
            this->hidden->pacing_fallback = 1;
            this->hidden->written = played;
            SDL_Delay(fragment_ms);
            return;
        }
        pending = (Sint32)(this->hidden->written - played);
        if (pending <= (Sint32)lead) {
            if (pending < 0) this->hidden->written = played;
            return;
        }
        /* Blocking STREAMS writes can accept seconds of audio. Keep only
         * a bounded number of fragments outstanding before mixing the next one. */
        delay = ((Uint32)(pending - lead) * 1000 + rate - 1) / rate;
        if (delay > 20) delay = 20;
        if (!delay) delay = 1;
        SDL_Delay(delay);
    }
#else
    SDL_IOReady(this->hidden->audio_fd, SDL_IOR_WRITE, -1);
#endif
}

static int SUNAUDIO_WriteAll(_THIS, const Uint8 *data, size_t bytes)
{
    size_t done = 0;
    while (done < bytes) {
        ssize_t count = write(this->hidden->audio_fd, data + done, bytes - done);
        if (count > 0) {
            done += (size_t)count;
        } else if (count < 0 && errno == EINTR) {
            continue;
        } else {
            SDL_OpenedAudioDeviceDisconnected(this);
            return 0;
        }
    }
    return 1;
}

static void SUNAUDIO_PlayDevice(_THIS)
{
    /* Write the audio data */
    if (this->hidden->ulaw_only) {
        /* Assuming that this->spec.freq >= 8000 Hz */
        int accum, incr, pos;
        Uint8 *aubuf;

        accum = 0;
        incr = this->spec.freq / 8;
        aubuf = this->hidden->ulaw_buf;
        switch (this->hidden->audio_fmt & 0xFF) {
        case 8:
            {
                Uint8 *sndbuf;

                sndbuf = this->hidden->mixbuf;
                for (pos = 0; pos < this->hidden->fragsize; ++pos) {
                    *aubuf = snd2au((0x80 - *sndbuf) * 64);
                    accum += incr;
                    while (accum > 0) {
                        accum -= 1000;
                        sndbuf += 1;
                    }
                    aubuf += 1;
                }
            }
            break;
        case 16:
            {
                Sint16 *sndbuf;

                sndbuf = (Sint16 *) this->hidden->mixbuf;
                for (pos = 0; pos < this->hidden->fragsize; ++pos) {
                    *aubuf = snd2au(*sndbuf / 4);
                    accum += incr;
                    while (accum > 0) {
                        accum -= 1000;
                        sndbuf += 1;
                    }
                    aubuf += 1;
                }
            }
            break;
        }
#ifdef DEBUG_AUDIO
        CheckUnderflow(this);
#endif
        if (!SUNAUDIO_WriteAll(this, this->hidden->ulaw_buf,
                              this->hidden->fragsize)) return;
        this->hidden->written += this->hidden->fragsize;
    } else {
#ifdef DEBUG_AUDIO
        CheckUnderflow(this);
#endif
        if (!SUNAUDIO_WriteAll(this, this->hidden->mixbuf,
                              this->spec.size)) return;
        this->hidden->written += this->hidden->fragsize;
    }
}

static Uint8 *SUNAUDIO_GetDeviceBuf(_THIS)
{
    return (this->hidden->mixbuf);
}

static void SUNAUDIO_CloseDevice(_THIS)
{
    SDL_free(this->hidden->ulaw_buf);
    if (this->hidden->audio_fd >= 0) {
        close(this->hidden->audio_fd);
    }
    SDL_free(this->hidden->mixbuf);
    SDL_free(this->hidden);
}

static int SUNAUDIO_OpenDevice(_THIS, const char *devname)
{
#ifdef AUDIO_SETINFO
    int enc;
#endif
    SDL_bool iscapture = this->iscapture;
    int desired_freq = 0;
    const int flags = ((iscapture) ? OPEN_FLAGS_INPUT : OPEN_FLAGS_OUTPUT);
    SDL_AudioFormat format = 0;
    audio_info_t info;

    /* We don't care what the devname is...we'll try to open anything. */
    /*  ...but default to first name in the list... */
    if (!devname) {
        devname = SDL_GetAudioDeviceName(0, iscapture);
        if (!devname) {
            return SDL_SetError("No such audio device");
        }
    }

    /* Initialize all variables that we clean on shutdown */
    this->hidden = (struct SDL_PrivateAudioData *)SDL_malloc(sizeof(*this->hidden));
    if (!this->hidden) {
        return SDL_OutOfMemory();
    }
    SDL_zerop(this->hidden);

    /* Open the audio device */
    this->hidden->audio_fd = open(devname, flags, 0);
    if (this->hidden->audio_fd < 0) {
        return SDL_SetError("Couldn't open %s: %s", devname, strerror(errno));
    }

    desired_freq = this->spec.freq;

    /* Determine the audio parameters from the AudioSpec */
    switch (SDL_AUDIO_BITSIZE(this->spec.format)) {

    case 8:
        {                       /* Unsigned 8 bit audio data */
            this->spec.format = AUDIO_U8;
#ifdef AUDIO_SETINFO
            enc = AUDIO_ENCODING_LINEAR8;
#endif
        }
        break;

    case 16:
        {                       /* Signed 16 bit audio data */
            this->spec.format = AUDIO_S16SYS;
#ifdef AUDIO_SETINFO
            enc = AUDIO_ENCODING_LINEAR;
#endif
        }
        break;

    default:
        {
            /* !!! FIXME: fallback to conversion on unsupported types! */
            return SDL_SetError("Unsupported audio format");
        }
    }
    this->hidden->audio_fmt = this->spec.format;

    this->hidden->ulaw_only = 0;    /* modern Suns do support linear audio */
#ifdef AUDIO_SETINFO
    for (;;) {
        audio_info_t info;
        AUDIO_INITINFO(&info);  /* init all fields to "no change" */

        /* Try to set the requested settings */
        info.play.sample_rate = this->spec.freq;
        info.play.channels = this->spec.channels;
        info.play.precision = (enc == AUDIO_ENCODING_ULAW)
            ? 8 : this->spec.format & 0xff;
        info.play.encoding = enc;
        if (ioctl(this->hidden->audio_fd, AUDIO_SETINFO, &info) == 0) {

            /* Check to be sure we got what we wanted */
            if (ioctl(this->hidden->audio_fd, AUDIO_GETINFO, &info) < 0) {
                return SDL_SetError("Error getting audio parameters: %s",
                                    strerror(errno));
            }
            if (info.play.encoding == enc
                && info.play.precision == (this->spec.format & 0xff)
                && info.play.channels == this->spec.channels) {
                /* Yow! All seems to be well! */
                this->spec.freq = info.play.sample_rate;
                break;
            }
        }

        switch (enc) {
        case AUDIO_ENCODING_LINEAR8:
            /* unsigned 8bit apparently not supported here */
            enc = AUDIO_ENCODING_LINEAR;
            this->spec.format = AUDIO_S16SYS;
            break;              /* try again */

        case AUDIO_ENCODING_LINEAR:
            /* linear 16bit didn't work either, resort to �-law */
            enc = AUDIO_ENCODING_ULAW;
            this->spec.channels = 1;
            this->spec.freq = 8000;
            this->spec.format = AUDIO_U8;
            this->hidden->ulaw_only = 1;
            break;

        default:
            /* oh well... */
            return SDL_SetError("Error setting audio parameters: %s",
                                strerror(errno));
        }
    }
#endif /* AUDIO_SETINFO */
    {
        const char *requested = SDL_getenv("SDL_AUDIO_SUN_QUEUE_FRAGMENTS");
        int fragments = requested ? SDL_atoi(requested) : 2;
        if (fragments < 2) fragments = 2;
        if (fragments > 64) fragments = 64;
        this->hidden->queue_fragments = (Uint32)fragments;
    }
    this->hidden->written = 0;
    this->hidden->last_played = 0;
    this->hidden->last_progress = SDL_GetTicks();
    this->hidden->pacing_fallback = 0;
    if (ioctl(this->hidden->audio_fd, AUDIO_GETBUFINFO, &info) == 0) {
        this->hidden->written = info.play.samples;
        this->hidden->last_played = info.play.samples;
    }

    /* We can actually convert on-the-fly to U-Law */
    if (this->hidden->ulaw_only) {
        this->spec.freq = desired_freq;
        this->hidden->fragsize = (this->spec.samples * 1000) /
            (this->spec.freq / 8);
        this->hidden->frequency = 8;
        this->hidden->ulaw_buf = (Uint8 *) SDL_malloc(this->hidden->fragsize);
        if (!this->hidden->ulaw_buf) {
            return SDL_OutOfMemory();
        }
        this->spec.channels = 1;
    } else {
        this->hidden->fragsize = this->spec.samples;
        this->hidden->frequency = this->spec.freq / 1000;
    }
#ifdef DEBUG_AUDIO
    fprintf(stderr, "Audio device %s U-Law only\n",
            this->hidden->ulaw_only ? "is" : "is not");
    fprintf(stderr, "format=0x%x chan=%d freq=%d\n",
            this->spec.format, this->spec.channels, this->spec.freq);
#endif

    /* Update the fragment size as size in bytes */
    SDL_CalculateAudioSpec(&this->spec);

    /* Allocate mixing buffer */
    this->hidden->mixbuf = (Uint8 *) SDL_malloc(this->spec.size);
    if (!this->hidden->mixbuf) {
        return SDL_OutOfMemory();
    }
    SDL_memset(this->hidden->mixbuf, this->spec.silence, this->spec.size);

    /* We're ready to rock and roll. :-) */
    return 0;
}

/************************************************************************/
/* This function (snd2au()) copyrighted:                                */
/************************************************************************/
/*      Copyright 1989 by Rich Gopstein and Harris Corporation          */
/*                                                                      */
/*      Permission to use, copy, modify, and distribute this software   */
/*      and its documentation for any purpose and without fee is        */
/*      hereby granted, provided that the above copyright notice        */
/*      appears in all copies and that both that copyright notice and   */
/*      this permission notice appear in supporting documentation, and  */
/*      that the name of Rich Gopstein and Harris Corporation not be    */
/*      used in advertising or publicity pertaining to distribution     */
/*      of the software without specific, written prior permission.     */
/*      Rich Gopstein and Harris Corporation make no representations    */
/*      about the suitability of this software for any purpose.  It     */
/*      provided "as is" without express or implied warranty.           */
/************************************************************************/

static Uint8 snd2au(int sample)
{

    int mask;

    if (sample < 0) {
        sample = -sample;
        mask = 0x7f;
    } else {
        mask = 0xff;
    }

    if (sample < 32) {
        sample = 0xF0 | (15 - sample / 2);
    } else if (sample < 96) {
        sample = 0xE0 | (15 - (sample - 32) / 4);
    } else if (sample < 224) {
        sample = 0xD0 | (15 - (sample - 96) / 8);
    } else if (sample < 480) {
        sample = 0xC0 | (15 - (sample - 224) / 16);
    } else if (sample < 992) {
        sample = 0xB0 | (15 - (sample - 480) / 32);
    } else if (sample < 2016) {
        sample = 0xA0 | (15 - (sample - 992) / 64);
    } else if (sample < 4064) {
        sample = 0x90 | (15 - (sample - 2016) / 128);
    } else if (sample < 8160) {
        sample = 0x80 | (15 - (sample - 4064) / 256);
    } else {
        sample = 0x80;
    }
    return (mask & sample);
}

/* SST: Bump audio LWP priority on Solaris so the mixer callback can
 * preempt the main thread when the buffer needs refilling.  Default
 * OFF — opt in via SDL_AUDIO_PRIOCNTL=ts (TS upri-max, gentle) or
 * SDL_AUDIO_PRIOCNTL=rt (RT class, instant preempt).  RT on a
 * single-CPU box wedged the test machine even at rt_pri=30, so
 * neither setting is the default — the user has to ask for it
 * explicitly per run.  No env, no priocntl call. */
static void
SUNAUDIO_ThreadInit(_THIS)
{
    const char *mode = SDL_getenv("SDL_AUDIO_PRIOCNTL");
    pcinfo_t info;
    pcparms_t parms;

    if (mode == NULL || *mode == '\0' || SDL_strcasecmp(mode, "off") == 0) {
        return;  /* default: leave audio thread at inherited TS priority */
    }

    if (SDL_strcasecmp(mode, "rt") == 0) {
        fprintf(stderr, "SDL_sunaudio: SDL_AUDIO_PRIOCNTL=rt — trying RT class on LWP %d\n",
                (int)_lwp_self());
        SDL_memset(&info, 0, sizeof(info));
        SDL_strlcpy(info.pc_clname, "RT", sizeof(info.pc_clname));
        if (priocntl(0, 0, PC_GETCID, (caddr_t)&info) != -1) {
            rtparms_t *rtparms = (rtparms_t *)parms.pc_clparms;
            SDL_memset(&parms, 0, sizeof(parms));
            parms.pc_cid = info.pc_cid;
            rtparms->rt_pri = 10;          /* low RT — leaves room for kernel + sys */
            rtparms->rt_tqsecs = 0;
            rtparms->rt_tqnsecs = RT_TQDEF;
            if (priocntl(P_LWPID, _lwp_self(), PC_SETPARMS, (caddr_t)&parms) != -1) {
                fprintf(stderr, "SDL_sunaudio: RT class engaged, rt_pri=10\n");
                return;
            }
            fprintf(stderr, "SDL_sunaudio: RT PC_SETPARMS failed errno=%d (no privilege?)\n", errno);
        } else {
            fprintf(stderr, "SDL_sunaudio: RT PC_GETCID failed errno=%d\n", errno);
        }
        return;  /* don't silently fall through to TS — user asked for RT */
    }

    if (SDL_strcasecmp(mode, "ts") == 0) {
        fprintf(stderr, "SDL_sunaudio: SDL_AUDIO_PRIOCNTL=ts — raising TS upri on LWP %d\n",
                (int)_lwp_self());
        SDL_memset(&info, 0, sizeof(info));
        SDL_strlcpy(info.pc_clname, "TS", sizeof(info.pc_clname));
        if (priocntl(0, 0, PC_GETCID, (caddr_t)&info) != -1) {
            tsparms_t *tsparms = (tsparms_t *)parms.pc_clparms;
            SDL_memset(&parms, 0, sizeof(parms));
            parms.pc_cid = info.pc_cid;
            tsparms->ts_upri = 60;
            tsparms->ts_uprilim = TS_NOCHANGE;
            if (priocntl(P_LWPID, _lwp_self(), PC_SETPARMS, (caddr_t)&parms) != -1) {
                fprintf(stderr, "SDL_sunaudio: TS class set with ts_upri=60\n");
            } else {
                fprintf(stderr, "SDL_sunaudio: TS PC_SETPARMS failed errno=%d\n", errno);
            }
        }
        return;
    }

    fprintf(stderr, "SDL_sunaudio: SDL_AUDIO_PRIOCNTL=%s not recognized (use off|ts|rt)\n", mode);
}

static SDL_bool SUNAUDIO_Init(SDL_AudioDriverImpl * impl)
{
    /* Set the function pointers */
    impl->DetectDevices = SUNAUDIO_DetectDevices;
    impl->OpenDevice = SUNAUDIO_OpenDevice;
    impl->PlayDevice = SUNAUDIO_PlayDevice;
    impl->WaitDevice = SUNAUDIO_WaitDevice;
    impl->GetDeviceBuf = SUNAUDIO_GetDeviceBuf;
    impl->CloseDevice = SUNAUDIO_CloseDevice;
    impl->ThreadInit  = SUNAUDIO_ThreadInit;

    impl->AllowsArbitraryDeviceNames = SDL_TRUE;

    return SDL_TRUE; /* this audio target is available. */
}

AudioBootStrap SUNAUDIO_bootstrap = {
    "audio", "UNIX /dev/audio interface", SUNAUDIO_Init, SDL_FALSE
};

#endif /* SDL_AUDIO_DRIVER_SUNAUDIO */

/* vi: set ts=4 sw=4 expandtab: */
