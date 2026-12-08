/* Optional EGA two-nibble presentation. No VRAM reads or plane-mask assumptions. */
#ifndef SDL_SPARCFB_NIBBLE_H
#define SDL_SPARCFB_NIBBLE_H
#include <string.h>
#include <stdint.h>
static const unsigned char sst_ega[16][3] = {
 {0,0,0},{0,0,170},{0,170,0},{0,170,170},
 {170,0,0},{170,0,170},{170,85,0},{170,170,170},
 {85,85,85},{85,85,255},{85,255,85},{85,255,255},
 {255,85,85},{255,85,255},{255,255,85},{255,255,255}
};
static void sst_ega_lut(unsigned char *lut) {
 unsigned int i; memset(lut,255,65536);
 for(i=0;i<16;i++) {
  unsigned int v=((sst_ega[i][0]>>3)<<11)|((sst_ega[i][1]>>2)<<5)|(sst_ega[i][2]>>3);
  lut[v]=(unsigned char)i;
 }
}
static unsigned char sst_nibble_merge(unsigned char old,unsigned char index,int high) {
 return high ? (old&15)|(index<<4) : (old&240)|index;
}
/* Native INDEX8 helpers; no RGB565 lookup and no framebuffer reads. */
static int sst_nibble_indices_valid(const unsigned char *src,int width){
 int x=0;
#if defined(__GNUC__)
 if(((uintptr_t)src&3)==0){typedef uint32_t aliasword __attribute__((__may_alias__));const aliasword *p=__builtin_assume_aligned(src,4);for(;x+4<=width;x+=4)if(p[x/4]&0xf0f0f0f0U)return 0;}
 else
#endif
 for(;x+4<=width;x+=4){uint32_t v;memcpy(&v,src+x,4);if(v&0xf0f0f0f0U)return 0;}
 for(;x<width;x++)if(src[x]>15)return 0;return 1;
}
static int sst_nibble_row8(unsigned char *dst,const unsigned char *src,int scale,int high){
 static uint32_t pairs[256];static int ready;uint32_t desired[4],old[4];int words=scale*2,i,changed=0;
 if(!ready){for(i=0;i<256;i++){unsigned char bytes[4]={(unsigned char)(i>>4),(unsigned char)(i>>4),(unsigned char)(i&15),(unsigned char)(i&15)};memcpy(pairs+i,bytes,4);}ready=1;}
 if(scale==1){
#if defined(__GNUC__)
  if(((uintptr_t)src&3)==0){typedef uint32_t aliasword __attribute__((__may_alias__));const aliasword *p=__builtin_assume_aligned(src,4);desired[0]=p[0];desired[1]=p[1];}
  else
#endif
  memcpy(desired,src,8);
 }
 else for(i=0;i<4;i++)desired[i]=pairs[(src[i*2]<<4)|src[i*2+1]];
#if defined(__GNUC__)
 if(((uintptr_t)dst&3)==0){typedef uint32_t aliasword __attribute__((__may_alias__));const aliasword *d=__builtin_assume_aligned(dst,4);for(i=0;i<words;i++)old[i]=d[i];}
 else
#endif
 memcpy(old,dst,words*4);
 for(i=0;i<words;i++){desired[i]=(old[i]&(high?0x0f0f0f0fU:0xf0f0f0f0U))|(desired[i]<<(high?4:0));changed|=desired[i]!=old[i];}
 if(changed){
#if defined(__GNUC__)
  if(((uintptr_t)dst&3)==0){typedef uint32_t aliasword __attribute__((__may_alias__));aliasword *d=__builtin_assume_aligned(dst,4);for(i=0;i<words;i++)d[i]=desired[i];}
  else
#endif
  memcpy(dst,desired,words*4);
 }
 return changed;
}
#endif
