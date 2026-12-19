/*
 * This file is part of OpenBGI (https://openbgi.net).
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * blit_xform.c - masks, wipes and the geometric blitters of the sprite
 * object (inc/bgi/gfx/bitmap.h):
 *
 *   Blit_ApplyMask    copy a gray bitmap into the alpha channel
 *   Blit_GrayWipe     reveal through a gray pattern (sprite mode 3)
 *   Blit_GrayWipeTo   the same into a temporary ARGB32 picture
 *   Blit_Masked       alpha blend where a gray mask is non-zero
 *   Blit_MaskedTo     keep the pixels where the mask is non-zero
 *   Blit_Xform        rotate + scale, blended onto RGB32
 *   Blit_XformCopy    rotate + scale into a picture of equal mode
 *   Blit_XformVscale  vertical scale of an unchecked picture
 *   Blit_Skew         sine-wave horizontal displacement
 *
 * The transforms share one setup routine (Xform_Setup) that computes, in
 * double arithmetic in the order of the original's x87 code, the 16.16
 * source position of destination pixel (0, 0) and the per-column /
 * per-row increments.  Every destination pixel then maps to one source
 * position; the "smooth" variants sample four source pixels with 4-bit
 * fractions, the others take the nearest one.  As everywhere in this
 * renderer, the MMX arithmetic is repeated lane by lane in plain C with
 * identical shifts and saturation.
 */
#include <math.h>
#include "bgi/gfx/bitmap.h"
#if defined(__SWITCH__) && defined(__aarch64__)
#include <arm_neon.h>
#endif

// pack a lane to a byte with unsigned saturation (packuswb)
static inline uint8_t Sat8(int v)
{
	return (uint8_t)(v < 0 ? 0 : v > 255 ? 255
										 : v);
}

// pmullw + psraw 7 (products stay within 16 bits here)
static inline int Mul7(int a, int w)
{
	return (a * w) >> 7;
}

#define ROW(b, y)      ((b)->pixels + (size_t)(y) * (size_t)(b)->pitch)
#define PIX32(b, x, y) (*(const uint32_t*)(ROW(b, y) + (size_t)(x) * 4))

// ========================================================================
// masks
// ========================================================================

// the mask value at (x, y) of a GRAY8 map, or the alpha of an ARGB32 one (1.599 on: a sprite mask may be either)
static inline uint32_t MaskAt(const Bmp_t* m, const uint8_t* row, int x)
{
	return m->mode == PM_GRAY8 ? row[x] : ((const uint32_t*)row)[x] >> 24;
}

/* dst (ARGB32) = src colour with the mask bitmap (GRAY8, or the alpha of
 * an ARGB32 one) as alpha; an ARGB32 source multiplies its own alpha by
 * the mask value (an RGB32 one takes it as is).  dst and src may be the
 * same view; the mask must cover src.  7 when the mask is neither kind,
 * 0 otherwise (also when nothing was done: dst not ARGB32 or src not
 * 32-bit). */
int Blit_ApplyMask(Bmp_t* dst, const Bmp_t* src, const Bmp_t* gray)
{
	int y, x;
	if(gray->mode != PM_GRAY8 && gray->mode != PM_ARGB32)
		return 7;
	if(dst->mode != PM_ARGB32)
		return 0;
	if(src->mode == PM_RGB32)
	{
		for(y = 0; y < src->h; y++)
		{
			const uint32_t* s = (const uint32_t*)ROW(src, y);
			const uint8_t* g = ROW(gray, y);
			uint32_t* d = (uint32_t*)ROW(dst, y);
			for(x = 0; x < src->w; x++)
				d[x] = (s[x] & 0xffffffu) | MaskAt(gray, g, x) << 24;
		}
	}
	else if(src->mode == PM_ARGB32)
	{
		for(y = 0; y < src->h; y++)
		{
			const uint32_t* s = (const uint32_t*)ROW(src, y);
			const uint8_t* g = ROW(gray, y);
			uint32_t* d = (uint32_t*)ROW(dst, y);
			for(x = 0; x < src->w; x++)
				d[x] = (s[x] & 0xffffffu) | ((((s[x] >> 24) * MaskAt(gray, g, x)) << 16) & 0xff000000u);
		}
	}
	return 0;
}

// ========================================================================
// gray wipes (sprite mode 3)
// ========================================================================

/* threshold of the wipe: pixels whose pattern value g satisfies
 * (g << mode) < ((1 << mode) + 1) * progress are (partially) revealed; the
 * soft edge is min(thr - (g << mode), 0x100) / 0x100 wide. */
static inline int WipeThreshold(int mode, int progress)
{
	return ((1 << mode) + 1) * progress;
}

/* RGB32 <- ARGB32 through a GRAY8 pattern, level < 0x100: with v the
 * clamped distance below the threshold, the pixel is blended in with
 * weight ((v * alpha) >> 9) * inv >> 8 (B, G, R; the top byte keeps d's) */
static void GrayWipe32(Bmp_t* dst, const Bmp_t* src, const Bmp_t* gray, int mode, int progress, int level)
{
	int inv = 0x100 - level, thr = WipeThreshold(mode, progress), y, x, i;
	for(y = 0; y < src->h; y++)
	{
		const uint32_t* s = (const uint32_t*)ROW(src, y);
		const uint8_t* g = ROW(gray, y);
		uint32_t* d = (uint32_t*)ROW(dst, y);
		for(x = 0; x < src->w; x++)
		{
			int v = thr - (g[x] << mode), idx, w;
			uint32_t sv, dv, out;
			if(v <= 0)
				continue;
			if(v > 0x100)
				v = 0x100;
			sv = s[x];
			dv = d[x];
			idx = (v * (int)(sv >> 24)) >> 9; // 0 .. 0x7f
			w = (idx * inv) >> 8;
			out = dv & 0xff000000u;
			for(i = 0; i < 24; i += 8)
			{
				int sc = (int)((sv >> i) & 0xff), dc = (int)((dv >> i) & 0xff);
				out |= (uint32_t)Sat8(dc + Mul7(sc - dc, w)) << i;
			}
			d[x] = out;
		}
	}
}

/* Reveal src (ARGB32) over dst (RGB32) through the GRAY8 pattern `gray`:
 * `progress` runs from 0 (nothing) to 0x100 (a plain Blit_Blend), `mode`
 * (0 ..) widens the threshold, `level` is the transparency of the revealed
 * part (0x100 and above draws nothing).  Always 0; other modes draw
 * nothing. */
int Blit_GrayWipe(Bmp_t* dst, const Bmp_t* src, const Bmp_t* gray, int mode, int progress, int level)
{
	if(gray->mode != PM_GRAY8 || dst->mode != PM_RGB32 || src->mode != PM_ARGB32)
		return 0;
	if((uint32_t)level >= 0x100u)
		return 0;
	if((uint32_t)progress >= 0x100u)
		Blit_Blend(dst, src, level);
	else
		GrayWipe32(dst, src, gray, mode, progress, level);
	return 0;
}

// tmp (ARGB32) = src with alpha * clamp(thr - (g << mode), 0, 0x100) >> 8
static void GrayWipeTo32(Bmp_t* tmp, const Bmp_t* src, const Bmp_t* gray, int mode, int progress)
{
	int thr = WipeThreshold(mode, progress), y, x;
	for(y = 0; y < src->h; y++)
	{
		const uint32_t* s = (const uint32_t*)ROW(src, y);
		const uint8_t* g = ROW(gray, y);
		uint32_t* d = (uint32_t*)ROW(tmp, y);
		for(x = 0; x < src->w; x++)
		{
			int v = thr - (g[x] << mode);
			if(v < 0)
				v = 0;
			if(v > 0x100)
				v = 0x100;
			d[x] = (s[x] & 0xffffffu) | ((((s[x] >> 24) * (uint32_t)v) << 16) & 0xff000000u);
		}
	}
}

/* The wipe as a picture: tmp (ARGB32) = src (ARGB32) with its alpha scaled
 * by how far each pixel is revealed (progress 0 clears tmp, 0x100 and
 * above copies src).  Always 0; other modes draw nothing. */
int Blit_GrayWipeTo(Bmp_t* tmp, const Bmp_t* src, const Bmp_t* gray, int mode, int progress)
{
	if(gray->mode != PM_GRAY8 || tmp->mode != PM_ARGB32 || src->mode != PM_ARGB32)
		return 0;
	if(progress == 0)
		Bmp_Clear(tmp, NULL);
	else if((uint32_t)progress >= 0x100u)
		Blit_Copy(tmp, src);
	else
		GrayWipeTo32(tmp, src, gray, mode, progress);
	return 0;
}

// ========================================================================
// masked blends (rain screen)
// ========================================================================

/* RGB32 <- ARGB32 where the mask byte is non-zero, for alpha >= 2
 *   d + ((s - d) * ((a7 * inv) >> 8)) >> 7        (B, G, R; top byte -> d)
 * Always 0; a level of 0x100 or more, or other modes, draw nothing. */
int Blit_Masked(Bmp_t* dst, const Bmp_t* src, const Bmp_t* gray, int level)
{
	int inv = 0x100 - level, y, x, i;
	if(gray->mode != PM_GRAY8 || dst->mode != PM_RGB32 || src->mode != PM_ARGB32)
		return 0;
	if((uint32_t)level >= 0x100u)
		return 0;
	for(y = 0; y < src->h; y++)
	{
		const uint32_t* s = (const uint32_t*)ROW(src, y);
		const uint8_t* g = ROW(gray, y);
		uint32_t* d = (uint32_t*)ROW(dst, y);
		for(x = 0; x < src->w; x++)
		{
			uint32_t sv = s[x], dv, out;
			int w;
			if(!g[x] || !(sv & 0xfe000000u))
				continue;
			dv = d[x];
			w = ((int)(sv >> 25) * inv) >> 8;
			out = dv & 0xff000000u;
			for(i = 0; i < 24; i += 8)
			{
				int sc = (int)((sv >> i) & 0xff), dc = (int)((dv >> i) & 0xff);
				out |= (uint32_t)Sat8(dc + Mul7(sc - dc, w)) << i;
			}
			d[x] = out;
		}
	}
	return 0;
}

// tmp (ARGB32) = mask ? src (ARGB32) : 0; always 0, other modes draw nothing
int Blit_MaskedTo(Bmp_t* tmp, const Bmp_t* src, const Bmp_t* gray)
{
	int y, x;
	if(gray->mode != PM_GRAY8 || tmp->mode != PM_ARGB32 || src->mode != PM_ARGB32)
		return 0;
	for(y = 0; y < src->h; y++)
	{
		const uint32_t* s = (const uint32_t*)ROW(src, y);
		const uint8_t* g = ROW(gray, y);
		uint32_t* d = (uint32_t*)ROW(tmp, y);
		for(x = 0; x < src->w; x++)
			d[x] = g[x] ? s[x] : 0;
	}
	return 0;
}

// ========================================================================
// rotate + scale
// ========================================================================

#define DEG16_TO_RAD 2.663161090079238e-07 // 2*pi / (360 << 16)
#define INV_65536    1.52587890625e-05     // 1 / 65536
#define HALF_PI      1.5707963267948966    // pi / 2

/* The inverse mapping.  Destination pixel (i, j) samples the
 * source at  start + i * col + j * row  (all 16.16, wrapping adds).
 *
 * The original evaluates this on the x87 stack; the sequence of operations
 * is kept so that doubles truncate the same way (the scale factors are
 * loaded as *unsigned* 64-bit integers, which is why a negative scale
 * collapses the picture instead of mirroring it). */
typedef struct XformMap
{
	int32_t startX, startY, colX, colY, rowX, rowY; // 16.16
} XformMap_t;

// fill the map for the arguments of Blit_Xform (angle 16.16 degrees clockwise, sx / sy 16.16 scale)
static void Xform_Setup(XformMap_t* m, int32_t x16, int32_t y16, int32_t cx16, int32_t cy16,
	int32_t angle, int32_t sx, int32_t sy)
{
	double theta = -(angle * DEG16_TO_RAD);
	double c = cos(theta), s = sin(theta);
	double isx = 65536.0 / (double)(uint32_t)sx;
	double isy = 65536.0 / (double)(uint32_t)sy;
	double ax = -(x16 * INV_65536);
	double by = y16 * INV_65536;
	double cy = cy16 * INV_65536;
	double cx = cx16 * INV_65536;
	double t2 = theta + HALF_PI;

	m->startY = BGI_Ftol((cy - (ax * s + by * c) * isy) * 65536.0);
	m->startX = BGI_Ftol(((ax * c - by * s) * isx + cx) * 65536.0);
	m->colY = BGI_Ftol(isy * s * -65536.0);
	m->colX = BGI_Ftol(isx * c * 65536.0);
	m->rowY = BGI_Ftol(sin(t2) * isy * 65536.0);
	m->rowX = BGI_Ftol(cos(t2) * isx * -65536.0);
}

/* When the transform is a pure integer translation (no fraction,
 * angle a multiple of 360 degrees, unit scale) and the destination lies
 * completely inside the source, the blit degenerates to a plain copy of a
 * source sub-view.  Returns 1 and fills *view in that case. */
static int Xform_TrivialView(Bmp_t* view, const Bmp_t* dst, int32_t x16, int32_t y16, const Bmp_t* src,
	int32_t cx16, int32_t cy16, int32_t angle, int32_t sx, int32_t sy)
{
	Rect_t dr, sr;
	int32_t x, y, cx, cy;
	if((x16 & 0xffff) || (y16 & 0xffff) || (cx16 & 0xffff) || (cy16 & 0xffff))
		return 0;
	if(angle % (360 << 16) != 0)
		return 0;
	if(sx != 0x10000 || sy != 0x10000)
		return 0;
	x = x16 >> 16;
	y = y16 >> 16;
	cx = cx16 >> 16;
	cy = cy16 >> 16;
	Rect_FromBmp(&dr, dst);
	Rect_Offset(&dr, -x, -y); // destination relative to the origin
	Rect_FromBmp(&sr, src);
	Rect_Offset(&sr, -cx, -cy); // source relative to its centre
	if(!Rect_Inside(&dr, &sr))
		return 0;
	if(view)
	{
		Rect_Clip(&sr, &dr); // = dr, since dr is inside sr
		Rect_Offset(&sr, cx, cy);
		*view = *src;
		Bmp_Crop(view, &sr);
	}
	return 1;
}

// source position of destination pixel (i, j), 16.16
typedef struct XformPos
{
	int32_t x, y;
} XformPos_t;

/* 4-bit bilinear sample of a 32-bit picture at the 16.16 position; `lanes`
 * receives B, G, R, A (0 .. 255).  The neighbourhood is read with the
 * rules of the original's smooth samplers: integer parts of -2 and below,
 * or at or beyond the far edge, give a black/transparent sample; a part
 * of -1 or of w - 1 / h - 1 blends with black on that side. */
static void Xform_Sample(const Bmp_t* src, XformPos_t p, int lanes[4])
{
	int x = p.x >> 16, y = p.y >> 16;
	int fx = (p.x >> 12) & 15, fy = (p.y >> 12) & 15;
	int w = src->w, h = src->h, i;
	uint32_t p00 = 0, p01 = 0, p10 = 0, p11 = 0;

	lanes[0] = lanes[1] = lanes[2] = lanes[3] = 0;
	if(y <= -2 || x <= -2 || y >= h)
		return;
	if(y >= 0)
	{
		if(x >= w)
			return;
		if(x >= 0)
			p00 = PIX32(src, x, y);
		if(x + 1 < w)
			p01 = PIX32(src, x + 1, y);
	}
	if(y + 1 < h)
	{
		if(fy == 0)
		{ // one row is enough
			for(i = 0; i < 4; i++)
			{
				int a = (int)((p00 >> (8 * i)) & 0xff), b = (int)((p01 >> (8 * i)) & 0xff);
				lanes[i] = b + (((a - b) * (16 - fx)) >> 4);
			}
			return;
		}
		if(x >= w)
			return;
		if(x >= 0)
			p10 = PIX32(src, x, y + 1);
		if(x + 1 < w)
			p11 = PIX32(src, x + 1, y + 1);
	}
	for(i = 0; i < 4; i++)
	{
		int a = (int)((p00 >> (8 * i)) & 0xff), b = (int)((p01 >> (8 * i)) & 0xff);
		int c = (int)((p10 >> (8 * i)) & 0xff), d = (int)((p11 >> (8 * i)) & 0xff);
		int r0 = b + (((a - b) * (16 - fx)) >> 4);
		int r1 = d + (((c - d) * (16 - fx)) >> 4);
		lanes[i] = r1 + (((r0 - r1) * (16 - fy)) >> 4);
	}
}

// nearest sample; 0 when outside (unsigned compare, so negatives fall out)
static inline int Xform_Nearest(const Bmp_t* src, XformPos_t p, uint32_t* out)
{
	int x = p.x >> 16, y = p.y >> 16;
	if((uint32_t)y >= (uint32_t)src->h || (uint32_t)x >= (uint32_t)src->w)
	{
		*out = 0;
		return 0;
	}
	*out = PIX32(src, x, y);
	return 1;
}

// iterate the destination: for (j) { p = rowStart; for (i) { ...; p += col } rowStart += row }
#define XFORM_ROWS(m, dst)                                                     \
	for(rowStart.x = (m).startX, rowStart.y = (m).startY, j = 0; j < (dst)->h; \
		j++, rowStart.x += (m).rowX, rowStart.y += (m).rowY)
#define XFORM_COLS(m, dst) \
	for(p = rowStart, i = 0; i < (dst)->w; i++, p.x += (m).colX, p.y += (m).colY)

// the blend step of Xform_Blend1: d + ((s - d) * inv) >> 8 on B, G, R; the top byte keeps d's
static inline uint32_t BlendInv(uint32_t dv, const int s[4], int inv)
{
	uint32_t out = dv & 0xff000000u;
	int i;
	for(i = 0; i < 3; i++)
	{
		int dc = (int)((dv >> (8 * i)) & 0xff);
		out |= (uint32_t)Sat8(dc + (((s[i] - dc) * inv) >> 8)) << (8 * i);
	}
	return out;
}

// RGB32 <- RGB32, blended by level with smooth (bilinear) or nearest sampling
static void Xform_Blend1(Bmp_t* dst, const XformMap_t* m, const Bmp_t* src, int level, int smooth)
{
	int inv = 0x100 - level, i, j;
	XformPos_t rowStart, p;
	XFORM_ROWS(*m, dst)
	{
		uint32_t* d = (uint32_t*)ROW(dst, j);
		XFORM_COLS(*m, dst)
		{
			int s[4];
			if(smooth)
			{
				Xform_Sample(src, p, s);
			}
			else
			{
				uint32_t sv;
				Xform_Nearest(src, p, &sv);
				s[0] = (int)(sv & 0xff);
				s[1] = (int)((sv >> 8) & 0xff);
				s[2] = (int)((sv >> 16) & 0xff);
			}
			d[i] = BlendInv(d[i], s, inv);
		}
	}
}

/* RGB32 <- ARGB32 with smooth or nearest sampling: alpha blend with
 * weight ((a >> 1) * inv) >> 8; pixels with alpha < 2 (after filtering)
 * are left alone */
static void Xform_Blend2(Bmp_t* dst, const XformMap_t* m, const Bmp_t* src, int level, int smooth)
{
	int inv = 0x100 - level, i, j, k;
	XformPos_t rowStart, p;
	XFORM_ROWS(*m, dst)
	{
		uint32_t* d = (uint32_t*)ROW(dst, j);
		XFORM_COLS(*m, dst)
		{
			int s[4], a7, w;
			uint32_t dv, out;
			if(smooth)
			{
				Xform_Sample(src, p, s);
				a7 = Sat8(s[3]) >> 1; // packuswb, then alpha >> 1
			}
			else
			{
				uint32_t sv;
				if(!Xform_Nearest(src, p, &sv))
					continue;
				s[0] = (int)(sv & 0xff);
				s[1] = (int)((sv >> 8) & 0xff);
				s[2] = (int)((sv >> 16) & 0xff);
				a7 = (int)(sv >> 25);
			}
			if(!a7)
				continue;
			w = (a7 * inv) >> 8;
			dv = d[i];
			out = dv & 0xff000000u;
			for(k = 0; k < 3; k++)
			{
				int dc = (int)((dv >> (8 * k)) & 0xff);
				out |= (uint32_t)Sat8(dc + Mul7(s[k] - dc, w)) << (8 * k);
			}
			d[i] = out;
		}
	}
}

/* Draw src rotated and scaled onto an RGB32 destination (see bitmap.h for
 * the geometry).  A trivial transform (integer translation inside the
 * source) is a Blit_Blend of the matching sub-view in any mode; otherwise
 * RGB32 sources are blended by level (level 0 writes the transformed
 * picture outright, outside pixels black) and ARGB32 sources by their
 * alpha and level.  0 ok, 0x13 a zero scale; a level of 0x100 or more, or
 * other modes, draw nothing. */
#ifdef __SWITCH__
#include "fade.h"
// Intersect [lo,hi) with pixels for which 0 <= origin+i*step < limit.
static inline void ClipAxis(int64_t origin,int64_t step,int64_t limit,int* lo,int* hi)
{
    if(step<0) {origin=limit-1-origin;step=-step;}
    if(!step) {if(origin<0 || origin>=limit) *hi=0;return;}
    if(origin<0) {
        int64_t skip=(-origin+step-1)/step;
        if(skip>*lo) *lo=skip>*hi?*hi:(int)skip;
    }
    if(origin>=limit) {*hi=0;return;}
    if(origin+(*hi-1)*step>=limit) *hi=(int)((limit-1-origin)/step+1);
}

typedef struct {
    Bmp_t* dst;
    const Bmp_t *a,*b;
    XformMap_t map;
    unsigned ratio,level;
    int copy;
} SampleCtx;

static void SampleRows(int first,int last,void* arg)
{
    const SampleCtx* c=arg;
    const XformMap_t* m=&c->map;
    const Bmp_t *a=c->a,*b=c->b;
    int alpha=a->mode==PM_ARGB32, width=c->dst->w;
    unsigned inv=256-c->level;
    for(int j=first;j<last;j++) {
        int64_t x=(int64_t)m->startX+(int64_t)j*m->rowX;
        int64_t y=(int64_t)m->startY+(int64_t)j*m->rowY;
        uint32_t* d=(uint32_t*)ROW(c->dst,j);
        int lo=0,hi=width;
        ClipAxis(x,m->colX,(int64_t)a->w<<16,&lo,&hi);
        ClipAxis(y,m->colY,(int64_t)a->h<<16,&lo,&hi);
        if(lo>=hi) {lo=hi=width;}
        if(c->copy || (!alpha && !c->level)) {
            if(lo) memset(d,0,(size_t)lo*4);
            if(hi<width) memset(d+hi,0,(size_t)(width-hi)*4);
        } else if(!alpha) {
            for(int i=0;i<width;i++) {
                if(i>=lo && i<hi) continue;
                d[i]=(d[i]&0xff000000u)|(FadeLanes(0,d[i],inv)&0xffffff);
            }
        }
        x+=(int64_t)lo*m->colX;y+=(int64_t)lo*m->colY;
        for(int i=lo;i<hi;i++,x+=m->colX,y+=m->colY) {
            int sx=(int)(x>>16),sy=(int)(y>>16);
            uint32_t v=PIX32(a,sx,sy);
            if(b) {
                uint32_t v2=PIX32(b,sx,sy);
                if(alpha && !c->copy && !((v|v2)>>24)) continue;
                v=FadePixel(v,v2,c->ratio,alpha);
            }
            if(c->copy || (!alpha && !c->level)) {d[i]=v;continue;}
            unsigned weight=inv;
            if(alpha) {
                unsigned coverage=v>>25;
                if(!coverage) continue;
                weight=(!c->level && coverage==127)?256:((coverage*inv)>>8)*2;
            }
            d[i]=(d[i]&0xff000000u)|(FadeLanes(v,d[i],weight)&0xffffff);
        }
    }
}

void Blit_SamplePair(Bmp_t* dst,const Bmp_t* a,const Bmp_t* b,int ratio,
    int x,int y,int cx,int cy,int angle,int sx,int sy,int level,int copy)
{
    if(!sx || !sy || (unsigned)level>=256) {
        if(copy) Bmp_Clear(dst,NULL);
        return;
    }
    SampleCtx c={dst,a,b,{0},ratio<0?0:ratio>256?256:(unsigned)ratio,(unsigned)level,copy};
    Xform_Setup(&c.map,x,y,cx,cy,angle,sx,sy);
    extern void OsSwitch_ParallelFor(int,void (*)(int,int,void*),void*);
    if(dst->h>=96 && (int64_t)dst->w*dst->h>=65536)
        OsSwitch_ParallelFor(dst->h,SampleRows,&c);
    else SampleRows(0,dst->h,&c);
}

typedef struct XformParCtx
{
	Bmp_t* dst;
	const Bmp_t* src;
	const XformMap_t* m;
	int level;
	int kind; /* 0=RGB32_copy, 1=RGB32_blend, 2=ARGB32_blend, 3=XformCopy_nearest */
} XformParCtx_t;

#ifdef __aarch64__
static inline int Empty16(const uint32_t *p)
{
    uint32x4_t a=vorrq_u32(vld1q_u32(p),vld1q_u32(p+4));
    uint32x4_t b=vorrq_u32(vld1q_u32(p+8),vld1q_u32(p+12));
    return vmaxvq_u32(vorrq_u32(a,b))<0x02000000u;
}
#endif
static void Xform_RowWorker(int yStart, int yEnd, void* arg)
{
	const XformParCtx_t* c = (const XformParCtx_t*)arg;
	Bmp_t* dst = c->dst;
	const Bmp_t* src = c->src;
	const XformMap_t* m = c->m;
	int level = c->level;
	int inv = 0x100 - level;
	int sw = src->w, sh = src->h, dw = dst->w;
	int axisAligned = (m->colY == 0 && m->rowX == 0);

	if(!axisAligned) {
        SampleCtx sample={dst,src,NULL,*m,0,(unsigned)level,c->kind==3};
        SampleRows(yStart,yEnd,&sample);
        return;
    }
    for(int j = yStart; j < yEnd; j++)
	{
		uint32_t* d = (uint32_t*)ROW(dst, j);
		int32_t rx = (int32_t)((int64_t)m->startX + (int64_t)m->rowX * j);
		int64_t ry = (int64_t)m->startY + (int64_t)m->rowY * j;

		
		{
			int64_t sy = ry >> 16;
			if((uint32_t)sy >= (uint32_t)sh)
			{
				if(c->kind == 0 || c->kind == 3)
					memset(d, 0, (size_t)dw * 4);
				else if(c->kind == 1)
				{
					for(int i = 0; i < dw; i++)
					{
						uint32_t dv = d[i];
						uint32_t b = ((dv & 0xffu) * (uint32_t)level) >> 8;
						uint32_t g = (((dv >> 8) & 0xffu) * (uint32_t)level) >> 8;
						uint32_t r = (((dv >> 16) & 0xffu) * (uint32_t)level) >> 8;
						d[i] = (dv & 0xff000000u) | b | (g << 8) | (r << 16);
					}
				}
				continue;
			}
			const uint32_t* srow = (const uint32_t*)ROW(src, sy);
			int64_t px = rx;
			int32_t colX = m->colX;
			if(c->kind == 0 || c->kind == 3)
			{
				for(int i = 0; i < dw; i++, px += colX)
				{
					int64_t sx = px >> 16;
					d[i] = ((uint32_t)sx < (uint32_t)sw) ? srow[sx] : 0u;
				}
			}
			else if(c->kind == 1)
			{
				for(int i = 0; i < dw; i++, px += colX)
				{
					int64_t sx = px >> 16;
					uint32_t sv = ((uint32_t)sx < (uint32_t)sw) ? srow[sx] : 0u;
					uint32_t dv = d[i];
					int b = (int)(dv & 0xffu) + ((((int)(sv & 0xffu) - (int)(dv & 0xffu)) * inv) >> 8);
					int g = (int)((dv >> 8) & 0xffu) + ((((int)((sv >> 8) & 0xffu) - (int)((dv >> 8) & 0xffu)) * inv) >> 8);
					int r = (int)((dv >> 16) & 0xffu) + ((((int)((sv >> 16) & 0xffu) - (int)((dv >> 16) & 0xffu)) * inv) >> 8);
					d[i] = (dv & 0xff000000u) | (uint32_t)Sat8(b) | ((uint32_t)Sat8(g) << 8) | ((uint32_t)Sat8(r) << 16);
				}
			}
			else /* kind == 2: ARGB32_blend */
			{
				int iStart=0,iEnd=dw;
                ClipAxis(rx,colX,(int64_t)sw<<16,&iStart,&iEnd);
                if(iStart>=iEnd) continue;
                px=(int64_t)rx+(int64_t)iStart*colX;
#ifdef __aarch64__
                // Transparent margins are common on full-canvas expression layers.
                // Read only the source range touched by this clipped row.
                if(colX>0 && colX<=3*65536 && iEnd-iStart>=32) {
                    int left=px>>16,right=1+(((int64_t)rx+(int64_t)(iEnd-1)*colX)>>16);
                    while(right-left>=16 && Empty16(srow+left)) left+=16;
                    while(right-left>=16 && Empty16(srow+right-16)) right-=16;
                    ClipAxis((int64_t)rx-((int64_t)left<<16),colX,(int64_t)(right-left)<<16,&iStart,&iEnd);
                    if(iStart>=iEnd) continue;
                    px=(int64_t)rx+(int64_t)iStart*colX;
                }
#endif
#if defined(__aarch64__)
				if(colX == 0x10000 && iStart < iEnd)
				{
					int sx0 = px >> 16;
					int n = iEnd - iStart;
					if(sx0 >= 0 && sx0 + n <= sw)
					{
						const uint32_t* sp = srow + sx0;
						uint32_t* dp = d + iStart;
						int i = 0;
						uint32x4_t alphaMask = vdupq_n_u32(0xfe000000u);
						for(; i + 8 <= n; i += 8)
						{
							uint32x4_t sv4a = vld1q_u32(sp + i);
							uint32x4_t sv4b = vld1q_u32(sp + i + 4);
							uint32x4_t amA = vandq_u32(sv4a, alphaMask);
							uint32x4_t amB = vandq_u32(sv4b, alphaMask);
							if(vmaxvq_u32(vorrq_u32(amA, amB)) == 0)
								continue;
							if(level == 0 && vminvq_u32(vandq_u32(amA, amB)) == 0xfe000000u)
							{
								uint32x4_t dv4a = vld1q_u32(dp + i);
								uint32x4_t dv4b = vld1q_u32(dp + i + 4);
								vst1q_u32(dp + i, vorrq_u32(vandq_u32(dv4a, vdupq_n_u32(0xff000000u)), vandq_u32(sv4a, vdupq_n_u32(0x00ffffffu))));
								vst1q_u32(dp + i + 4, vorrq_u32(vandq_u32(dv4b, vdupq_n_u32(0xff000000u)), vandq_u32(sv4b, vdupq_n_u32(0x00ffffffu))));
								continue;
							}
							uint8x8x4_t s4 = vld4_u8((const uint8_t*)(sp + i));
							uint8x8x4_t d4 = vld4_u8((const uint8_t*)(dp + i));
							uint16x8_t a7 = vmovl_u8(vshr_n_u8(s4.val[3], 1));
							int16x8_t w = vreinterpretq_s16_u16(vshrq_n_u16(vmulq_n_u16(a7, (uint16_t)inv), 8));
							int16x8_t sb = vreinterpretq_s16_u16(vmovl_u8(s4.val[0]));
							int16x8_t sg = vreinterpretq_s16_u16(vmovl_u8(s4.val[1]));
							int16x8_t sr = vreinterpretq_s16_u16(vmovl_u8(s4.val[2]));
							int16x8_t db = vreinterpretq_s16_u16(vmovl_u8(d4.val[0]));
							int16x8_t dg = vreinterpretq_s16_u16(vmovl_u8(d4.val[1]));
							int16x8_t dr = vreinterpretq_s16_u16(vmovl_u8(d4.val[2]));
							int16x8_t ob = vaddq_s16(db, vshrq_n_s16(vmulq_s16(vsubq_s16(sb, db), w), 7));
							int16x8_t og = vaddq_s16(dg, vshrq_n_s16(vmulq_s16(vsubq_s16(sg, dg), w), 7));
							int16x8_t or_ = vaddq_s16(dr, vshrq_n_s16(vmulq_s16(vsubq_s16(sr, dr), w), 7));
							uint8x8x4_t out4;
							out4.val[0] = vqmovun_s16(ob);
							out4.val[1] = vqmovun_s16(og);
							out4.val[2] = vqmovun_s16(or_);
							if(level==0) {
                                uint8x8_t opaque=vcge_u8(s4.val[3],vdup_n_u8(254));
                                for(int lane=0;lane<3;lane++)
                                    out4.val[lane]=vbsl_u8(opaque,s4.val[lane],out4.val[lane]);
                            }
                            out4.val[3] = d4.val[3];
							vst4_u8((uint8_t*)(dp + i), out4);
						}
						for(; i < n; i++)
						{
							uint32_t sv = sp[i];
							int a7 = (int)(sv >> 25);
							if(!a7) continue;
							if(level == 0 && a7 >= 127)
							{
								dp[i] = (dp[i] & 0xff000000u) | (sv & 0x00ffffffu);
								continue;
							}
							int w = (a7 * inv) >> 8;
							uint32_t dv = dp[i];
							int b = (int)(dv & 0xffu) + (((int)(sv & 0xffu) - (int)(dv & 0xffu)) * w >> 7);
							int g = (int)((dv >> 8) & 0xffu) + (((int)((sv >> 8) & 0xffu) - (int)((dv >> 8) & 0xffu)) * w >> 7);
							int r = (int)((dv >> 16) & 0xffu) + (((int)((sv >> 16) & 0xffu) - (int)((dv >> 16) & 0xffu)) * w >> 7);
							dp[i] = (dv & 0xff000000u) | (uint32_t)(b & 0xff) | ((uint32_t)(g & 0xff) << 8) | ((uint32_t)(r & 0xff) << 16);
						}
						continue;
					}
				}
#endif
				// Gather four scaled pixels. Skip destination traffic for transparent
                // groups, and avoid interpolation for fully covered spans.
                if(colX!=65536 && !level) {
                    int64_t step=colX;
                    for(;iStart+4<=iEnd;iStart+=4,px+=step*4) {
                        uint32_t a=srow[px>>16],b=srow[(px+step)>>16],
                                 u=srow[(px+step*2)>>16],v=srow[(px+step*3)>>16];
                        if((a|b|u|v)<0x02000000u) continue;
                        uint32_t *out=d+iStart;
                        if((a&b&u&v)>=0xfe000000u) {
                            out[0]=(out[0]&0xff000000u)|(a&0xffffff);
                            out[1]=(out[1]&0xff000000u)|(b&0xffffff);
                            out[2]=(out[2]&0xff000000u)|(u&0xffffff);
                            out[3]=(out[3]&0xff000000u)|(v&0xffffff);
                        } else {
                            uint32_t group[4]={a,b,u,v};
                            for(int k=0;k<4;k++) {
                                unsigned w=group[k]>>25;
                                if(w) out[k]=(out[k]&0xff000000u)|(FadeLanes(group[k],out[k],w==127?256:w*2)&0xffffff);
                            }
                        }
                    }
                }
                for(int i = iStart; i < iEnd; i++, px += colX)
				{
					uint32_t sv=srow[px>>16];
                    unsigned a=sv>>25;
                    if(!a) continue;
                    unsigned weight=(!level && a==127)?256:((a*inv)>>8)*2;
                    uint32_t dv=d[i];
                    d[i]=(dv&0xff000000u)|(FadeLanes(sv,dv,weight)&0xffffff);
				}
			}
		}
	}
}
#endif

int Blit_Xform(Bmp_t* dst, int32_t x16, int32_t y16, const Bmp_t* src, int32_t cx16, int32_t cy16,
	int32_t angle, int32_t sx, int32_t sy, int level, int smooth)
{
#ifdef __SWITCH__
	smooth = 0;
#endif
	Bmp_t view;
	XformMap_t m;
	if(sx == 0 || sy == 0)
		return 0x13;
	if(Xform_TrivialView(&view, dst, x16, y16, src, cx16, cy16, angle, sx, sy))
	{
		Blit_Blend(dst, &view, level);
		return 0;
	}
	if(dst->mode != PM_RGB32)
		return 0;
	if((uint32_t)level >= 0x100u) // fully transparent: nothing
		return 0;
	Xform_Setup(&m, x16, y16, cx16, cy16, angle, sx, sy);
#ifdef __SWITCH__
	if(src->mode == PM_RGB32 || src->mode == PM_ARGB32)
	{
		XformParCtx_t ctx;
		ctx.dst = dst;
		ctx.src = src;
		ctx.m = &m;
		ctx.level = level;
		ctx.kind = (src->mode == PM_ARGB32) ? 2 : (level == 0 ? 0 : 1);
		if(dst->h >= 48)
		{
			extern void OsSwitch_ParallelFor(int count, void (*fn)(int, int, void*), void* ctx);
			OsSwitch_ParallelFor(dst->h, Xform_RowWorker, &ctx);
		}
		else
		{
			Xform_RowWorker(0, dst->h, &ctx);
		}
		return 0;
	}
#endif
	if(src->mode == PM_RGB32)
	{
		// level 0 is a plain (unblended) write of the transformed picture
		if(level == 0)
		{
			int i, j;
			XformPos_t rowStart, p;
			XFORM_ROWS(m, dst)
			{
				uint32_t* d = (uint32_t*)ROW(dst, j);
				XFORM_COLS(m, dst)
				{
					if(smooth)
					{
						int s[4];
						Xform_Sample(src, p, s);
						d[i] = (uint32_t)Sat8(s[0]) | (uint32_t)Sat8(s[1]) << 8 | (uint32_t)Sat8(s[2]) << 16 | (uint32_t)Sat8(s[3]) << 24;
					}
					else
					{
						Xform_Nearest(src, p, &d[i]);
					}
				}
			}
		}
		else
		{
			Xform_Blend1(dst, &m, src, level, smooth);
		}
	}
	else if(src->mode == PM_ARGB32)
	{
		Xform_Blend2(dst, &m, src, level, smooth);
	}
	return 0;
}

/* dst = src with the colour lanes scaled by (0x100 - level) / 256
 * (alpha kept); used by the trivial path of Blit_XformCopy */
static void Copy32_Dimmed(Bmp_t* dst, const Bmp_t* src, int level)
{
	int inv = 0x100 - level, y, x;
	for(y = 0; y < src->h; y++)
	{
		const uint32_t* s = (const uint32_t*)ROW(src, y);
		uint32_t* d = (uint32_t*)ROW(dst, y);
		for(x = 0; x < src->w; x++)
		{
			uint32_t sv = s[x];
			d[x] = (uint32_t)(((sv & 0xff) * inv) >> 8) | (uint32_t)((((sv >> 8) & 0xff) * inv) >> 8) << 8 | (uint32_t)((((sv >> 16) & 0xff) * inv) >> 8) << 16 | (sv & 0xff000000u);
		}
	}
}

// the trivial path of Blit_XformCopy: a Blit_Copy at level 0, else the dimmed copy of two equal 32-bit modes
static void Copy32_Level(Bmp_t* dst, const Bmp_t* src, int level)
{
	if(level == 0)
	{
		Blit_Copy(dst, src);
		return;
	}
	if(dst->mode == src->mode && (src->mode == PM_RGB32 || src->mode == PM_ARGB32))
		Copy32_Dimmed(dst, src, level);
}

/* Write src rotated and scaled into dst, which must be of the same mode
 * (RGB32 or ARGB32; the geometry as in Blit_Xform).  Every destination
 * pixel is replaced: the sample (black / transparent outside the source)
 * with its colour scaled by (0x100 - level) / 256 and its alpha kept; a
 * level of 0x100 or more clears dst.  0 ok, 0x13 a zero scale; nothing is
 * done when the modes differ or are not 32-bit. */
int Blit_XformCopy(Bmp_t* dst, int32_t x16, int32_t y16, const Bmp_t* src, int32_t cx16, int32_t cy16,
	int32_t angle, int32_t sx, int32_t sy, int level, int smooth)
{
#ifdef __SWITCH__
	smooth = 0;
#endif
	Bmp_t view;
	XformMap_t m;
	XformPos_t rowStart, p;
	int inv = 0x100 - level, i, j;

	if(sx == 0 || sy == 0)
		return 0x13;
	if(dst->mode != src->mode)
		return 0;
	if(Xform_TrivialView(&view, dst, x16, y16, src, cx16, cy16, angle, sx, sy))
	{
		Copy32_Level(dst, &view, level);
		return 0;
	}
	if(src->mode != PM_RGB32 && src->mode != PM_ARGB32)
		return 0;
	if((uint32_t)level >= 0x100u)
	{
		Bmp_Clear(dst, NULL);
		return 0;
	}
	Xform_Setup(&m, x16, y16, cx16, cy16, angle, sx, sy);
#ifdef __SWITCH__
	if(!level)
	{
		XformParCtx_t ctx;
		ctx.dst = dst;
		ctx.src = src;
		ctx.m = &m;
		ctx.level = 0;
		ctx.kind = 3;
		if(dst->h >= 48)
		{
			extern void OsSwitch_ParallelFor(int count, void (*fn)(int, int, void*), void* ctx);
			OsSwitch_ParallelFor(dst->h, Xform_RowWorker, &ctx);
		}
		else
		{
			Xform_RowWorker(0, dst->h, &ctx);
		}
		return 0;
	}
#endif
	if(!smooth && !level)
	{
		XFORM_ROWS(m, dst)
		{
			uint32_t* d = (uint32_t*)ROW(dst, j);
			XFORM_COLS(m, dst)
			{
				Xform_Nearest(src, p, &d[i]);
			}
		}
	}
	else
	{
		XFORM_ROWS(m, dst)
		{
			uint32_t* d = (uint32_t*)ROW(dst, j);
			XFORM_COLS(m, dst)
			{
				int s[4];
				if(smooth)
				{
					Xform_Sample(src, p, s);
				}
				else
				{
					uint32_t sv;
					Xform_Nearest(src, p, &sv);
					s[0] = (int)(sv & 0xff);
					s[1] = (int)((sv >> 8) & 0xff);
					s[2] = (int)((sv >> 16) & 0xff);
					s[3] = (int)(sv >> 24);
				}
				if(level)
				{ // colour * inv >> 8, alpha unchanged
					s[0] = (s[0] * inv) >> 8;
					s[1] = (s[1] * inv) >> 8;
					s[2] = (s[2] * inv) >> 8;
				}
				d[i] = (uint32_t)Sat8(s[0]) | (uint32_t)Sat8(s[1]) << 8 | (uint32_t)Sat8(s[2]) << 16 | (uint32_t)Sat8(s[3]) << 24;
			}
		}
	}
	return 0;
}

/* Vertical scale only (angle 0, sx = 1.0), always smooth, of a 32-bit
 * picture; two pixels per step over an even destination width.  The
 * original performs no bounds checks at all - the caller (the zoomed
 * presentation of a display object, frame.c) positions the destination
 * inside the source - and reads the row below the last one when the final
 * row has a zero fraction, which cannot change the result.  This version
 * keeps the arithmetic and clamps the row index instead of reading past
 * the picture; columns outside the source read as 0. */
void Blit_XformVscale(Bmp_t* dst, int32_t x16, int32_t y16, const Bmp_t* src, int32_t cx16, int32_t cy16, int32_t sy)
{
	XformMap_t m;
	XformPos_t rowStart, p;
	int i, j, k, pairs = dst->w >> 1;
	Xform_Setup(&m, x16, y16, cx16, cy16, 0, 0x10000, sy);
	XFORM_ROWS(m, dst)
	{
		uint32_t* d = (uint32_t*)ROW(dst, j);
		for(p = rowStart, i = 0; i < pairs; i++, p.x += 2 * m.colX, p.y += 2 * m.colY)
		{
			int x = p.x >> 16, y = p.y >> 16, fy = (p.y >> 12) & 15;
			int y0 = y < 0 ? 0 : y >= src->h ? src->h - 1
											 : y;
			int y1 = y + 1 >= src->h ? src->h - 1 : y + 1 < 0 ? 0
															  : y + 1;
			for(k = 0; k < 2; k++)
			{
				uint32_t a = 0, b = 0, out = 0;
				int l;
				if((uint32_t)(x + k) < (uint32_t)src->w)
				{
					a = PIX32(src, x + k, y0);
					b = PIX32(src, x + k, y1);
				}
				for(l = 0; l < 32; l += 8)
				{
					int pa = (int)((a >> l) & 0xff), pb = (int)((b >> l) & 0xff);
					out |= (uint32_t)Sat8(pb + (((pa - pb) * (16 - fy)) >> 4)) << l;
				}
				d[2 * i + k] = out;
			}
		}
	}
}

// ========================================================================
// skew (sprite mode 5 with setParam 0x60)
// ========================================================================

/* Every destination row is the source row shifted by a sine of
 * its index: offset(y) = (sin((y + phase) * 2pi / period) * src.w * amount
 * / 2) + (src.w - dst.w) / 2, in 16.16, sampled with 4-bit fractions.
 *
 * The source pointer of a row walks from column 0 and is advanced only for
 * columns inside the picture, while the bounds test uses the shifted column
 * index.  This is exact for offsets <= 0 - the only ones Sprite_RebuildSkew
 * produces, as it widens the destination by src.w * amount - and is kept
 * as is for positive offsets. */
static void Skew(Bmp_t* dst, const Bmp_t* src, int32_t period, int32_t phase, int32_t amount)
{
	int32_t* offs = (int32_t*)BGI_Alloc((size_t)dst->h * sizeof(int32_t));
	int32_t base = (int32_t)((uint32_t)(src->w - dst->w) << 15); // half the width difference, 16.16
	double fperiod = (double)(uint32_t)period;
	double amp = (double)((uint32_t)src->w * (uint32_t)amount); // 32-bit product
	int y, i, k;

	for(y = 0; y < dst->h; y++)
	{
		double ang = (double)((uint32_t)y + (uint32_t)phase) * 6.283185307179586 / fperiod;
		offs[y] = (BGI_Ftol(sin(ang) * amp) >> 1) + base;
	}
	for(y = 0; y < dst->h; y++)
	{
		int32_t off = offs[y];
		int col = off >> 16, fx = (off & 0xf000) >> 12;
		const uint32_t* sp = (const uint32_t*)ROW(src, y);
		uint32_t* d = (uint32_t*)ROW(dst, y);
		uint32_t prev = 0, cur;
		if((uint32_t)col < (uint32_t)src->w)
			prev = *sp++;
		col++;
		for(i = 0; i < dst->w; i++, col++)
		{
			uint32_t out = 0;
			cur = 0;
			if((uint32_t)col < (uint32_t)src->w)
				cur = *sp++;
			for(k = 0; k < 32; k += 8)
			{
				int a = (int)((prev >> k) & 0xff), b = (int)((cur >> k) & 0xff);
				out |= (uint32_t)Sat8(b + (((a - b) * (16 - fx)) >> 4)) << k;
			}
			d[i] = out;
			prev = cur;
		}
	}
	BGI_Free(offs);
}

/* The skew of two pictures of one 32-bit mode and the same height:
 * `period` (rows) and `phase` (rows) place the sine wave, `amount` (16.16)
 * scales it - a row is shifted by sin * src.w * amount / 2 pixels.  Always
 * 0; nothing is drawn for other modes. */
int Blit_Skew(Bmp_t* dst, const Bmp_t* src, int32_t period, int32_t phase, int32_t amount)
{
	if(dst->mode != src->mode)
		return 0;
	if(src->mode != PM_RGB32 && src->mode != PM_ARGB32)
		return 0;
	Skew(dst, src, period, phase, amount);
	return 0;
}
