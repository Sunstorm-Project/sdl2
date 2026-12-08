#include <SDL.h>
#include <stdio.h>
#include <string.h>
#include "sparc_input.h"
static struct {int station,down;} keys[400];static int count,next,armed;
static void key(int station,int down){keys[count].station=station;keys[count++].down=down;}
static void tap(int station){key(station,1);key(station,0);}
/* Feed Sun station events below the SDL backend, not SDL key/text events. */
int sparc_input_poll(sparc_input_context *ctx,sparc_input_event *ev){
 if(!armed||next==count)return 0;memset(ev,0,sizeof(*ev));ev->type=keys[next].down?SPARC_INPUT_EV_KEY_DOWN:SPARC_INPUT_EV_KEY_UP;ev->u.key.sun_keycode=keys[next++].station;return 1;
}
int main(void){
 const int letters[]={0x4d,0x68,0x66,0x4f,0x38,0x50,0x51,0x52,0x3d,0x53,0x54,0x55,0x6a,0x69,0x3e,0x3f,0x36,0x39,0x4e,0x3a,0x3c,0x67,0x37,0x65,0x3b,0x64};
 const char *want="abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz1234567890!@#$%^&*()";
 char got[300]={0};int n=0,downs=0,ups=0,bad=0;SDL_Window *w;SDL_Event ev;Uint32 start;
 if(SDL_Init(SDL_INIT_VIDEO))return 2;w=SDL_CreateWindow("Sun raw text check",0,0,320,200,0);if(!w){fprintf(stderr,"%s\n",SDL_GetError());return 3;}
 if(SDL_GetKeyboardFocus()!=w){fprintf(stderr,"Missing keyboard focus\n");bad++;}
 SDL_StartTextInput();
 for(int phase=0;phase<4;phase++){
  if(phase==1||phase==3)key(0x63,1);if(phase==2)tap(0x77);
  for(int i=0;i<26;i++)tap(letters[i]);if(phase==1||phase==3)key(0x63,0);
 }
 tap(0x77);for(int i=0;i<10;i++)tap(0x1e + i);key(0x63,1);for(int i=0;i<10;i++)tap(0x1e + i);key(0x63,0);
 key(0x4c,1);tap(0x4d);key(0x4c,0);key(0x13,1);tap(0x69);key(0x13,0);
 armed=1;start=SDL_GetTicks();
 while(SDL_GetTicks()-start<1000){while(SDL_PollEvent(&ev)){
  if(ev.type==SDL_TEXTINPUT){int len=strlen(ev.text.text);if(n+len>=sizeof(got))return 4;memcpy(got+n,ev.text.text,len);n+=len;if(ev.text.windowID!=SDL_GetWindowID(w))bad++;}
  if(ev.type==SDL_KEYDOWN){if(downs<26 && ev.key.keysym.scancode!=SDL_SCANCODE_A+downs)bad++;downs++;}
  if(ev.type==SDL_KEYUP)ups++;
 }SDL_Delay(1);}
 if(strcmp(got,want)||downs!=ups){fprintf(stderr,"Text mismatch: got [%s], expected [%s], down=%d up=%d\n",got,want,downs,ups);bad++;}
 SDL_StopTextInput();SDL_DestroyWindow(w);SDL_Quit();printf("SUN_TEXT_RESULT errors=%d text=%d key_pairs=%d raw_events=%d/%d\n",bad,n,downs,next,count);return bad?1:0;
}
