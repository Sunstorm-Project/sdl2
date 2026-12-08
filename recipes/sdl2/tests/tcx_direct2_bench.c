#define __EXTENSIONS__ 1
#include <sys/types.h>
#include <sys/time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sparc_fb.h"
#include "SDL_sparcfb_scale2.h"
int main(void){
 sparc_fb_context c;unsigned char *src,*scaled,*want;unsigned bad=0;int w=320,h=199;
 const int rects[][4]={{0,0,320,200},{4,1,316,199},{8,3,16,8},{12,10,4,1},{16,12,28,7},{0,0,128,100},{4,0,256,50},{0,1,320,199}};
 unsigned long long elapsed[3]={0,0,0};
 if(!getenv("SPARCFB_MODE_FD")){fprintf(stderr,"Run only under the TCX mode guardian.\n");return 90;}
 if(sparc_fb_init(&c) || sparc_fb_set_mode(&c,320,200))return 2;
 if(c.fb_width!=800 || c.fb_height!=600 || c.fb_linebytes!=800)return 3;
 src=memalign(8,320*200);scaled=memalign(8,640*400);want=memalign(8,800*600);if(!src||!scaled||!want)return 4;
 for(int y=0;y<200;y++)for(int x=0;x<320;x++)src[y*320+x]=(x*37+y*13)&255;
 for(int mode=0;mode<2;mode++)for(unsigned r=0;r<sizeof(rects)/sizeof(rects[0]);r++){
  int sx=rects[r][0],sy=rects[r][1],rw=rects[r][2],rh=rects[r][3];
  memset(want,0xa7,800*600);sparc_fb_ldd_copy(c.fb_memory,800,want,800,800,600);
  __asm__ __volatile__("stbar":::"memory");
  unsigned offset=(100+sy*2)*800+80+sx*2;
  int ok=mode?sst_index8_scale2_upload_blit(c.fb_memory+offset,800,(volatile unsigned char*)c.blit_base,offset,src+sy*320+sx,320,rw,rh):sst_index8_scale2_upload(c.fb_memory+offset,800,src+sy*320+sx,320,rw,rh);
  if(!ok)return 5;
  for(int y=0;y<rh*2;y++)for(int x=0;x<rw*2;x++)want[(100+sy*2+y)*800+80+sx*2+x]=src[(sy+y/2)*320+sx+x/2];
  for(int y=0;y<600;y++)for(int x=0;x<800;x++)if(c.fb_memory[y*800+x]!=want[y*800+x])bad++;
 }
 printf("TCX_DIRECT2 physical rectangles=16 full-frame/guard mismatches=%u\n",bad);if(bad)return 6;
 for(int round=0;round<20;round++)for(int pass=0;pass<3;pass++){
  int which=(round+pass)%3,phase=round&1;unsigned spins=0;
  unsigned char expected=src[(h-1+phase)*w+w-1];
  volatile unsigned char *last=c.fb_memory+(100+h*2-1)*800+80+w*2-1;
  *last=expected^255;__asm__ __volatile__("stbar":::"memory");
  unsigned long long begin=gethrtime();
  if(which==2){if(!sst_index8_scale2_upload_blit(c.fb_memory+100*800+80,800,(volatile unsigned char*)c.blit_base,100*800+80,src+phase*320,320,w,h))return 7;}
  else if(which==1){if(!sst_index8_scale2_upload(c.fb_memory+100*800+80,800,src+phase*320,320,w,h))return 7;}
  else{
   for(int y=0;y<h;y++){
    sst_index8_scale2(scaled+y*2*640,src+(y+phase)*320,w);
    memcpy(scaled+(y*2+1)*640,scaled+y*2*640,640);
   }
   sparc_fb_ldd_copy(c.fb_memory+100*800+80,800,scaled,640,w*2,h*2);
  }
  __asm__ __volatile__("stbar":::"memory");
  while(*last!=expected && ++spins<1000000){}
  elapsed[which]+=gethrtime()-begin;if(*last!=expected)return 8;
 }
 for(int which=0;which<3;which++)printf("TCX_DIRECT2 %s full640x398=%.2f ms/frame physical=%.2f MB/s\n",which==2?"direct-plus-TCX-row-copy":which==1?"direct":"RAM-scale-plus-ldd",elapsed[which]/20000000.0,20.0*w*h*4/(elapsed[which]/1000.0));
 free(src);free(scaled);free(want);sparc_fb_shutdown(&c);return 0;
}
