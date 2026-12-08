#ifndef SDL_SPARCFB_TEXT_H
#define SDL_SPARCFB_TEXT_H
#include "SDL_keyboard.h"
#include <string.h>
/* Printable ASCII for the current US QWERTY station map. Physical key
 * events remain independent of text input, including shortcuts and arrows. */
static int sparcfb_ascii_text(SDL_Scancode sc, SDL_Keycode key, SDL_Keymod mod)
{
 int shift=(mod&KMOD_SHIFT)!=0;
 const char *plain="`1234567890-=[]\\;',./";
 const char *upper="~!@#$%^&*()_+{}|:\"<>?";
 const char *p;
 if(mod&(KMOD_CTRL|KMOD_ALT|KMOD_GUI))return 0;
 if(sc>=SDL_SCANCODE_KP_1 && sc<=SDL_SCANCODE_KP_9)
  return (mod&KMOD_NUM) && !shift ? '1'+sc-SDL_SCANCODE_KP_1 : 0;
 switch(sc){
 case SDL_SCANCODE_KP_0:return (mod&KMOD_NUM)&&!shift?'0':0;
 case SDL_SCANCODE_KP_PERIOD:return (mod&KMOD_NUM)&&!shift?'.':0;
 case SDL_SCANCODE_KP_PLUS:return '+';
 case SDL_SCANCODE_KP_MINUS:return '-';
 case SDL_SCANCODE_KP_MULTIPLY:return '*';
 case SDL_SCANCODE_KP_DIVIDE:return '/';
 default:break;
 }
 if(key<' ' || key>126)return 0;
 if(key>='a' && key<='z')return shift!=((mod&KMOD_CAPS)!=0)?key-'a'+'A':key;
 p=strchr(plain,(int)key);
 return shift && p ? upper[p-plain] : key;
}
#endif
