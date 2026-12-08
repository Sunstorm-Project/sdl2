#include <stdio.h>
#include <string.h>
#include <assert.h>
#include "SDL_sparcfb_scale2.h"
int main(void){unsigned char s[328] __attribute__((aligned(8))),d[664] __attribute__((aligned(8))),w[664];unsigned cases=0;
 for(int k=0;k<256;k++)for(int a=0;a<4;a++)for(int b=0;b<4;b++)for(int n=0;n<=320;n+=n<8?1:13){
  for(int i=0;i<328;i++)s[i]=(i*37+k)&255;
  memset(d,0x5a,sizeof(d));memset(w,0x5a,sizeof(w));
  for(int i=0;i<n;i++)w[b+i*2]=w[b+i*2+1]=s[a+i];
  sst_index8_scale2(d+b,s+a,n);assert(!memcmp(d,w,sizeof(d)));cases++;
 }printf("INDEX8 scale2: %u alignment/tail/palette cases passed\n",cases);return 0;}
