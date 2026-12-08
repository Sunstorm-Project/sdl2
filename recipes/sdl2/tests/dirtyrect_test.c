#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "../patches/SDL_sparcfb_dirty.h"
int main(void) {
    enum { W=64, H=17, SP=144, DP=80 };
    unsigned short source[SP/2*H];
    unsigned char dest[DP*H], lut[65536];
    int i, n;
    for(i=0;i<65536;i++)lut[i]=(unsigned char)((i*13)^(i>>8));
    for(i=0;i<SP/2*H;i++)source[i]=(unsigned short)(i*197);
    srand(1);
    for(n=0;n<12000;n++) {
        int x=rand()%192-64,y=rand()%51-17,w=rand()%150-10,h=rand()%50-10;
        int a=-1,b=-1,c=-1,d=-1,row,col,ok;
        int visible_w=(n&1)?60:W;
        memset(dest,165,sizeof dest);
        ok=sparcfb_convert_dirty_rgb565((const unsigned char*)source,SP,dest,DP,visible_w,H,x,y,w,h,lut,&a,&b,&c,&d);
        if(ok){assert(a>=0&&b>=0&&c>0&&d>0&&a+c<=visible_w&&b+d<=H);assert(!(a&7));assert(!(c&7)||a+c==visible_w);}
        for(row=0;row<H;row++)for(col=0;col<DP;col++) {
            int changed=ok&&row>=b&&row<b+d&&col>=a&&col<a+c;
            assert(dest[row*DP+col]==(changed?lut[source[row*SP/2+col]]:165));
        }
        /* Every visible requested pixel must be converted; alignment may
         * add neighbouring pixels, but never omit dirty content. */
        if(w>0&&h>0)for(row=0;row<H;row++)for(col=0;col<visible_w;col++)
            if(col>=x&&col<x+w&&row>=y&&row<y+h)
                assert(ok&&dest[row*DP+col]==lut[source[row*SP/2+col]]);
    }
    puts("PASS: 12000 clipped/offscreen rectangles, aligned and non-aligned widths; padding preserved");
    return 0;
}
