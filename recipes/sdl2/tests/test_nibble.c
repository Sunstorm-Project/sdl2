#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "SDL_sparcfb_nibble.h"
int main(void){unsigned char lut[65536];int a,b,i,valid=0;sst_ega_lut(lut);
 for(i=0;i<65536;i++)valid+=lut[i]!=255;assert(valid==16);
 for(a=0;a<256;a++)for(b=0;b<16;b++){
  unsigned char lo=sst_nibble_merge(a,b,0),hi=sst_nibble_merge(a,b,1);
  assert((lo&15)==b && (lo&240)==(a&240));
  assert((hi>>4)==b && (hi&15)==(a&15));
 }
 {unsigned char src[32],got[32],want[32];int scale,high,align,seed,j;
 for(scale=1;scale<=2;scale++)for(high=0;high<2;high++)for(align=0;align<4;align++)for(seed=0;seed<256;seed++){
  for(j=0;j<32;j++){src[j]=(seed+j*7)&15;got[j]=want[j]=(seed*13+j*19)&255;}
  for(j=0;j<8*scale;j++)want[align+j]=(want[align+j]&(high?15:240))|(src[j/scale]<<(high?4:0));
  sst_nibble_row8(got+align,src,scale,high);assert(!memcmp(got,want,sizeof(got)));
  assert(!sst_nibble_row8(got+align,src,scale,high));
 }
 for(align=0;align<4;align++){memset(src,15,sizeof(src));assert(sst_nibble_indices_valid(src+align,29));for(j=0;j<29;j++){src[align+j]=255;assert(!sst_nibble_indices_valid(src+align,29));src[align+j]=15;}}
 memset(src,15,sizeof(src));assert(sst_nibble_indices_valid(src,32));
 for(j=0;j<32;j++){src[j]=16;assert(!sst_nibble_indices_valid(src,32));src[j]=15;}
 }
 puts("PASS: all 8192 hidden-nibble updates, 4096 indexed row updates, guards/alignment/scaling, and 16-color validation");return 0;}
