#ifndef SDL_SPARCFB_SCALE2_H
#define SDL_SPARCFB_SCALE2_H
#include <stdint.h>
#include <string.h>
/* Duplicate both bytes of a native halfword, preserving host byte order. */
static uint32_t sst_index8_double_half(uint16_t half)
{
 uint32_t spread=half;
 spread=(spread|(spread<<8))&0x00ff00ffU;
 return spread|(spread<<8);
}
static uint64_t sst_index8_double_four(const unsigned char *src)
{
 union {uint64_t pair;uint32_t words[2];} out;
#if defined(__GNUC__)
 typedef uint16_t half __attribute__((__may_alias__));
 const half *s=__builtin_assume_aligned(src,2);
 out.words[0]=sst_index8_double_half(s[0]);
 out.words[1]=sst_index8_double_half(s[1]);
#else
 uint16_t s[2];memcpy(s,src,4);
 out.words[0]=sst_index8_double_half(s[0]);out.words[1]=sst_index8_double_half(s[1]);
#endif
 return out.pair;
}
/* Aligned spans use word stores; odd positions and tails use bytes. */
static void sst_index8_scale2(unsigned char *dst,const unsigned char *src,int n)
{
#if defined(__GNUC__)
 typedef uint16_t half __attribute__((__may_alias__));
 typedef uint32_t word __attribute__((__may_alias__));
 if(!(((uintptr_t)src&1)|((uintptr_t)dst&3))){
  while(n>=2){*(word*)dst=sst_index8_double_half(*(const half*)src);src+=2;dst+=4;n-=2;}
 }
#endif
 while(n-->0){unsigned char v=*src++;*dst++=v;*dst++=v;}
}
/* Caller clips both rectangles. Return zero to use the ordinary scaler when
 * alignment is unsuitable. No framebuffer reads or intermediate scaled RAM.
 * Keep this loop out of SDL's large presentation function. */
static int __attribute__((noinline)) sst_index8_scale2_upload(unsigned char *fb,int fbStride,
        const unsigned char *src,int srcStride,int width,int height)
{
 int y;
 if(!fb || !src || width<=0 || height<=0 || width>srcStride || width>fbStride/2 ||
    (width&3) || ((uintptr_t)fb&7) || (fbStride&7) || ((uintptr_t)src&1) || (srcStride&1))return 0;
 for(y=0;y<height;y++){
  const unsigned char *s=src+y*srcStride;
  unsigned char *d0=fb+y*2*fbStride,*d1=d0+fbStride;
  int x;
  for(x=0;x<width;x+=4){
   uint64_t pixels=sst_index8_double_four(s+x);
#if defined(__sparc__) || defined(__sparc)
   __asm__ __volatile__("std %0, [%1]\n\tstd %0, [%2]" : : "r"(pixels),"r"(d0+x*2),"r"(d1+x*2) : "memory");
#else
   memcpy(d0+x*2,&pixels,8);memcpy(d1+x*2,&pixels,8);
#endif
  }
 }
#if defined(__sparc__) || defined(__sparc)
 __asm__ __volatile__("stbar" ::: "memory");
#endif
 return 1;
}
/* Upload the expanded first rows, then duplicate them in one ordered BLIT batch.
 * firstOffset is fb's byte offset in the framebuffer; callers clip both rows. */
static int __attribute__((noinline)) sst_index8_scale2_upload_blit(unsigned char *fb,int fbStride,
        volatile unsigned char *blit,unsigned firstOffset,const unsigned char *src,int srcStride,int width,int height)
{
 int y;
 if(!fb || !src || !blit || width<=0 || height<=0 || width>srcStride || width>fbStride/2 ||
    (width&3) || ((uintptr_t)fb&7) || (fbStride&7) || ((uintptr_t)src&1) || (srcStride&1) ||
    ((uintptr_t)blit&7) || (firstOffset&7))return 0;
 for(y=0;y<height;y++){
  const unsigned char *s=src+y*srcStride;
  unsigned char *d=fb+y*2*fbStride;
  int x;
  for(x=0;x<width;x+=4){
   uint64_t pixels=sst_index8_double_four(s+x);
#if defined(__sparc__) || defined(__sparc)
   __asm__ __volatile__("std %0, [%1]" : : "r"(pixels),"r"(d+x*2) : "memory");
#else
   memcpy(d+x*2,&pixels,8);
#endif
  }
#if !defined(__sparc__) && !defined(__sparc)
  memcpy(d+fbStride,d,width*2);
#endif
 }
#if defined(__sparc__) || defined(__sparc)
 __asm__ __volatile__("stbar" ::: "memory");
 for(y=0;y<height;y++){
  int x;
  for(x=0;x<width*2;x+=32){
   unsigned from=firstOffset+y*2*fbStride+x,to=from+fbStride;
   int count=width*2-x;
   union {uint64_t pair;uint32_t words[2];} command;
   if(count>32)count=32;
   command.words[0]=0;command.words[1]=((count-1U)<<24)|(from&0xffffffU);
   __asm__ __volatile__("std %0, [%1]" : : "r"(command.pair),"r"(blit+to*8) : "memory");
  }
 }
 __asm__ __volatile__("stbar" ::: "memory");
#endif
 return 1;
}
#endif
