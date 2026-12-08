#include <stdio.h>
#include <string.h>
#include <assert.h>
#include "SDL_sparcfb_scale2.h"
int main(void){
 unsigned char src[2600] __attribute__((aligned(8))),dst[6000] __attribute__((aligned(8))),want[6000];
 const int widths[]={1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,24,28,31,32,33,63,64,65,127,128,129,255,256,257,316,319,320};
 unsigned cases=0;
 for(unsigned v=0;v<65536;v++){
  uint16_t h=v;uint32_t out=sst_index8_double_half(h);unsigned char b[2],got[4];memcpy(b,&h,2);memcpy(got,&out,4);
  assert(got[0]==b[0] && got[1]==b[0] && got[2]==b[1] && got[3]==b[1]);
 }
 for(int i=0;i<2600;i++)src[i]=(i*37+11)&255;
 for(unsigned wi=0;wi<sizeof(widths)/sizeof(widths[0]);wi++)for(int h=1;h<=3;h++)for(int sa=0;sa<4;sa++)for(int da=0;da<8;da++){
  int w=widths[wi],sp=(w+9)&~1,dp=(w*2+31)&~7;
  int eligible=!(sa&1)&&da==0&&!(w&3);
  memset(dst,0x5a,sizeof(dst));memset(want,0x5a,sizeof(want));
  if(eligible)for(int y=0;y<h;y++)for(int x=0;x<w;x++)for(int yy=0;yy<2;yy++)for(int xx=0;xx<2;xx++)want[16+da+(y*2+yy)*dp+x*2+xx]=src[16+sa+y*sp+x];
  int ok=sst_index8_scale2_upload(dst+16+da,dp,src+16+sa,sp,w,h);
  assert(ok==eligible);assert(!memcmp(dst,want,sizeof(dst)));cases++;
 }
 printf("INDEX8 direct2: 65536 halfwords and %u 2D alignment/tail/guard cases passed\n",cases);return 0;
}
