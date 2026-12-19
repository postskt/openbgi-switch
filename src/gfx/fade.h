// SPDX-License-Identifier: GPL-2.0-only
#pragma once
// Average two packed pairs without a carry between colour channels.
static inline uint32_t FadeLanes(uint32_t a,uint32_t b,unsigned w)
{
    unsigned v=256-w;
    uint32_t even=((a&0x00ff00ffu)*w+(b&0x00ff00ffu)*v)>>8;
    uint32_t odd=((a>>8)&0x00ff00ffu)*w+((b>>8)&0x00ff00ffu)*v;
    return (even&0x00ff00ffu)|(odd&0xff00ff00u);
}
static inline uint32_t FadePixel(uint32_t a,uint32_t b,unsigned ratio,int alpha)
{
    unsigned inv=256-ratio;
    if(!alpha) return FadeLanes(a,b,inv);
    unsigned aa=a>>24, ab=b>>24, wa=aa*inv, sum=wa+ab*ratio;
    if(!sum) return 0;
    unsigned weight=aa==ab ? inv>>1 : (wa<<7)/sum;
    return ((sum>>8)<<24)|(FadeLanes(a,b,weight*2)&0x00ffffffu);
}
