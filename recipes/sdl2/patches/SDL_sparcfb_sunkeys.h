/* Sun Type 4/5 key stations, not PC set-1 scan codes.
 * Corrections checked against the physical Solaris KIOCGKEY table on
 * 2026-11-03 (KIOCTYPE=4, KIOCLAYOUT=0x22). See Type 5 regression fixture. */
#ifndef SDL_SPARCFB_SUNKEYS_H
#define SDL_SPARCFB_SUNKEYS_H
#include "SDL_scancode.h"
static void sparcfb_fill_sun_keymap(SDL_Scancode sun_to_sdl[128])
{
    int i;
    for (i = 0; i < 128; i++) sun_to_sdl[i] = SDL_SCANCODE_UNKNOWN;

    /* Top row — F-keys (left bank) */
    sun_to_sdl[0x05] = SDL_SCANCODE_F1;
    sun_to_sdl[0x06] = SDL_SCANCODE_F2;
    sun_to_sdl[0x08] = SDL_SCANCODE_F3;
    sun_to_sdl[0x0A] = SDL_SCANCODE_F4;
    sun_to_sdl[0x0C] = SDL_SCANCODE_F5;
    sun_to_sdl[0x0E] = SDL_SCANCODE_F6;
    sun_to_sdl[0x10] = SDL_SCANCODE_F7;
    sun_to_sdl[0x11] = SDL_SCANCODE_F8;
    sun_to_sdl[0x12] = SDL_SCANCODE_F9;
    sun_to_sdl[0x07] = SDL_SCANCODE_F10;

    /* Number row */
    sun_to_sdl[0x1D] = SDL_SCANCODE_ESCAPE;
    sun_to_sdl[0x1E] = SDL_SCANCODE_1;
    sun_to_sdl[0x1F] = SDL_SCANCODE_2;
    sun_to_sdl[0x20] = SDL_SCANCODE_3;
    sun_to_sdl[0x21] = SDL_SCANCODE_4;
    sun_to_sdl[0x22] = SDL_SCANCODE_5;
    sun_to_sdl[0x23] = SDL_SCANCODE_6;
    sun_to_sdl[0x24] = SDL_SCANCODE_7;
    sun_to_sdl[0x25] = SDL_SCANCODE_8;
    sun_to_sdl[0x26] = SDL_SCANCODE_9;
    sun_to_sdl[0x27] = SDL_SCANCODE_0;
    sun_to_sdl[0x28] = SDL_SCANCODE_MINUS;
    sun_to_sdl[0x29] = SDL_SCANCODE_EQUALS;
    sun_to_sdl[0x2A] = SDL_SCANCODE_GRAVE;
    sun_to_sdl[0x2B] = SDL_SCANCODE_BACKSPACE;

    /* QWERTY row */
    sun_to_sdl[0x35] = SDL_SCANCODE_TAB;
    sun_to_sdl[0x36] = SDL_SCANCODE_Q;
    sun_to_sdl[0x37] = SDL_SCANCODE_W;
    sun_to_sdl[0x38] = SDL_SCANCODE_E;
    sun_to_sdl[0x39] = SDL_SCANCODE_R;
    sun_to_sdl[0x3A] = SDL_SCANCODE_T;
    sun_to_sdl[0x3B] = SDL_SCANCODE_Y;
    sun_to_sdl[0x3C] = SDL_SCANCODE_U;
    sun_to_sdl[0x3D] = SDL_SCANCODE_I;
    sun_to_sdl[0x3E] = SDL_SCANCODE_O;
    sun_to_sdl[0x3F] = SDL_SCANCODE_P;
    sun_to_sdl[0x40] = SDL_SCANCODE_LEFTBRACKET;
    sun_to_sdl[0x41] = SDL_SCANCODE_RIGHTBRACKET;

    /* The current Solaris table identifies 0x4c as LEFTCTRL. */
    sun_to_sdl[0x4C] = SDL_SCANCODE_LCTRL;
    sun_to_sdl[0x4D] = SDL_SCANCODE_A;
    sun_to_sdl[0x4E] = SDL_SCANCODE_S;
    sun_to_sdl[0x4F] = SDL_SCANCODE_D;
    sun_to_sdl[0x50] = SDL_SCANCODE_F;
    sun_to_sdl[0x51] = SDL_SCANCODE_G;
    sun_to_sdl[0x52] = SDL_SCANCODE_H;
    sun_to_sdl[0x53] = SDL_SCANCODE_J;
    sun_to_sdl[0x54] = SDL_SCANCODE_K;
    sun_to_sdl[0x55] = SDL_SCANCODE_L;
    sun_to_sdl[0x56] = SDL_SCANCODE_SEMICOLON;
    sun_to_sdl[0x57] = SDL_SCANCODE_APOSTROPHE;
    sun_to_sdl[0x58] = SDL_SCANCODE_BACKSLASH;
    sun_to_sdl[0x59] = SDL_SCANCODE_RETURN;

    /* Bottom row */
    sun_to_sdl[0x63] = SDL_SCANCODE_LSHIFT;
    sun_to_sdl[0x64] = SDL_SCANCODE_Z;
    sun_to_sdl[0x65] = SDL_SCANCODE_X;
    sun_to_sdl[0x66] = SDL_SCANCODE_C;
    sun_to_sdl[0x67] = SDL_SCANCODE_V;
    sun_to_sdl[0x68] = SDL_SCANCODE_B;
    sun_to_sdl[0x69] = SDL_SCANCODE_N;
    sun_to_sdl[0x6A] = SDL_SCANCODE_M;
    sun_to_sdl[0x6B] = SDL_SCANCODE_COMMA;
    sun_to_sdl[0x6C] = SDL_SCANCODE_PERIOD;
    sun_to_sdl[0x6D] = SDL_SCANCODE_SLASH;
    /* ALT and the remaining modifiers below are identified by the
     * attached keyboard's Solaris table, not by PC physical positions. */
    sun_to_sdl[0x13] = SDL_SCANCODE_LALT;
    sun_to_sdl[0x79] = SDL_SCANCODE_SPACE;
    /* Solaris KIOCGKEY on the attached Type 5 (type=4, layout=0x22):
     * dedicated arrows are separate from the keypad. */
    sun_to_sdl[0x14] = SDL_SCANCODE_UP;
    sun_to_sdl[0x18] = SDL_SCANCODE_LEFT;
    sun_to_sdl[0x1b] = SDL_SCANCODE_DOWN;
    sun_to_sdl[0x1c] = SDL_SCANCODE_RIGHT;
    sun_to_sdl[0x0d] = SDL_SCANCODE_RALT;  /* AltGraph, SHIFTKEYS+9 */
    sun_to_sdl[0x6e] = SDL_SCANCODE_RSHIFT;/* SHIFTKEYS+3 */
    sun_to_sdl[0x77] = SDL_SCANCODE_CAPSLOCK;
    sun_to_sdl[0x78] = SDL_SCANCODE_LGUI;  /* Sun Meta */
    sun_to_sdl[0x7a] = SDL_SCANCODE_RGUI;  /* Sun Meta, not Alt */
    sun_to_sdl[0x09] = SDL_SCANCODE_F11;
    sun_to_sdl[0x0b] = SDL_SCANCODE_F12;
    /* Numeric keypad — captured from real Sun Type 5 keyboard on the
     * SS-4 via SPARCFB_DEBUG_KEYS=1 logging (2026-04-28).  Indy3's
     * fist-fight UI uses the keypad for direction punches, so these
     * are required for gameplay. */
    sun_to_sdl[0x70] = SDL_SCANCODE_KP_1;
    sun_to_sdl[0x71] = SDL_SCANCODE_KP_2;
    sun_to_sdl[0x72] = SDL_SCANCODE_KP_3;
    sun_to_sdl[0x5b] = SDL_SCANCODE_KP_4;
    sun_to_sdl[0x5c] = SDL_SCANCODE_KP_5;
    sun_to_sdl[0x5d] = SDL_SCANCODE_KP_6;
    sun_to_sdl[0x44] = SDL_SCANCODE_KP_7;
    sun_to_sdl[0x45] = SDL_SCANCODE_KP_8;
    sun_to_sdl[0x46] = SDL_SCANCODE_KP_9;
    sun_to_sdl[0x5e] = SDL_SCANCODE_KP_0;
    sun_to_sdl[0x32] = SDL_SCANCODE_KP_PERIOD;
    sun_to_sdl[0x7d] = SDL_SCANCODE_KP_PLUS;
    sun_to_sdl[0x47] = SDL_SCANCODE_KP_MINUS;
    sun_to_sdl[0x2f] = SDL_SCANCODE_KP_MULTIPLY;
    sun_to_sdl[0x2e] = SDL_SCANCODE_KP_DIVIDE;
    sun_to_sdl[0x5a] = SDL_SCANCODE_KP_ENTER;
    sun_to_sdl[0x62] = SDL_SCANCODE_NUMLOCKCLEAR;

    /* Remaining navigation cluster (Home/End/Insert/etc.)
     * still unmapped — capture on-hardware via SPARCFB_DEBUG_KEYS=1 if
     * a game needs them. */

}
#endif
