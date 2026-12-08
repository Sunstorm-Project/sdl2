#ifndef SDL_SPARCFB_INPUT_GEOMETRY_H
#define SDL_SPARCFB_INPUT_GEOMETRY_H
/* Pure geometry selection, shared with regression tests. */
typedef struct SparcFbInputGeometry {int w,h,scale;} SparcFbInputGeometry;
static SparcFbInputGeometry sparcfb_input_geometry(int vw,int vh,int scale,
    int ww,int wh,int supervised,int native_mode,int gw,int gh)
{
    SparcFbInputGeometry result;
    result.w=vw;result.h=vh;result.scale=scale;
    if (supervised) {
        result.scale=1;
        if (ww>0 && ww<=1152 && wh>0 && wh<=900) {result.w=ww;result.h=wh;}
        if (native_mode && gw>0 && gw<=1152 && gh>0 && gh<=900) {result.w=gw;result.h=gh;}
    }
    return result;
}
#endif
