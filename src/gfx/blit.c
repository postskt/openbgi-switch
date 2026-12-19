#ifdef __aarch64__
#include <arm_neon.h>
#endif
#ifdef __SWITCH__
typedef void (*OsParallelFn)(int start, int end, void* ctx);
extern void OsSwitch_ParallelFor(int count, OsParallelFn fn, void* ctx);
#define BLIT_PARALLEL(h, w, fn, ctx) \
	do { \
		if((h) >= 120 && (w) >= 256) OsSwitch_ParallelFor((h), (fn), (ctx)); \
		else (fn)(0, (h), (ctx)); \
	} while(0)
#else
#define BLIT_PARALLEL(h, w, fn, ctx) ((fn)(0, (h), (ctx)))
#endif
/*
 * This file is part of OpenBGI (https://openbgi.net).
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * blit.c - the effect routines of Bmp_BlitEffect (inc/bgi/gfx/bitmap.h):
 * copies, alpha blending, cross fades, additive drawing, punch-through,
 * dimming and tinting.  The arithmetic blend modes (subtract, multiply,
 * screen, overlay ...) are in blit_modes.c; the filters, gray conversions
 * and the blit through a gray map in blit_filter.c; the displacement and
 * blur in blit_displace.c; the ripples in blit_ripple.c; the rotation,
 * scaled copy and mosaic in blit_rotate.c; the masks, wipes, transforms
 * and skew in blit_xform.c; the whole-picture scalers in blit_scale.c.
 *
 * Reading guide for the pixel formats
 *   RGB16   : 16-bit words, R = bits 10..14, G = 5..9, B = 0..4
 *   RGB32   : bytes B, G, R, x
 *   ARGB32  : bytes B, G, R, A
 * "level" is 0..0x100; the MMX code of the original scales through
 * tables that hold level >> 1 or (i * level) >> 8 in 16-bit lanes and then
 * shifts by 7 or 8; the C code below repeats those exact steps.
 *
 * All multiplies that the original performs with pmullw/psraw (signed
 * 16-bit lanes) are done here in int with an arithmetic shift right, which
 * yields the same floor division for negative intermediates.
 *
 * None of the routines clips or checks sizes: the caller hands them two
 * views of the same size (Bmp_Blit does that for a positioned blit).  A
 * routine given a mode combination it does not implement draws nothing.
 */
#include "bgi/gfx/bitmap.h"

// pack a lane to a byte with unsigned saturation (packuswb)
static inline uint8_t Sat8(int v)
{
	return (uint8_t)(v < 0 ? 0 : v > 255 ? 255
										 : v);
}

#define ROW(b, y) ((b)->pixels + (size_t)(y) * (size_t)(b)->pitch)

// ========================================================================
// 0x80 raw copy and 0x00 alpha copy
// ========================================================================

// ARGB32 <- RGB32: the colour bytes with the alpha forced to 0xff
static void Copy32_SetAlpha(Bmp_t* dst, const Bmp_t* src)
{
	int y, x;
	for(y = 0; y < src->h; y++)
	{
		const uint32_t* s = (const uint32_t*)ROW(src, y);
		uint32_t* d = (uint32_t*)ROW(dst, y);
		for(x = 0; x < src->w; x++)
			d[x] = s[x] | 0xff000000u;
	}
}

// RGB32 <- ARGB32: every colour byte * (alpha >> 1) >> 7, the top byte -> 0
static void Copy32_Premultiply(Bmp_t* dst, const Bmp_t* src)
{
	int y, x;
	for(y = 0; y < src->h; y++)
	{
		const uint32_t* s = (const uint32_t*)ROW(src, y);
		uint32_t* d = (uint32_t*)ROW(dst, y);
		for(x = 0; x < src->w; x++)
		{
			uint32_t v = s[x];
			int a = (int)(v >> 25);
			d[x] = (uint32_t)(((v & 0xff) * a) >> 7) | (uint32_t)((((v >> 8) & 0xff) * a) >> 7) << 8 | (uint32_t)((((v >> 16) & 0xff) * a) >> 7) << 16;
		}
	}
}

#ifdef __aarch64__
#include <arm_neon.h>
#endif

/* Effect 0x80: a raw copy between equal modes; between the two 32-bit
 * modes the alpha is added (0xff) or multiplied into the colour. */
void Blit_Copy(Bmp_t* dst, const Bmp_t* src)
{
	if(dst->mode == src->mode)
		Bmp_CopyRect(dst, src);
	else if(src->mode == PM_RGB32)
		Copy32_SetAlpha(dst, src); // ARGB32 <- RGB32
	else if(src->mode == PM_ARGB32)
		Copy32_Premultiply(dst, src); // RGB32 <- ARGB32
}

// RGB16 <- RGB16: copy the non-zero pixels (0 is the colour key)
static void AlphaCopy16(Bmp_t* dst, const Bmp_t* src)
{
	int y, x;
	for(y = 0; y < src->h; y++)
	{
		const uint16_t* s = (const uint16_t*)ROW(src, y);
		uint16_t* d = (uint16_t*)ROW(dst, y);
		for(x = src->w - 1; x >= 0; x--)
			if(s[x])
				d[x] = s[x];
	}
}

#ifdef __aarch64__
#include <arm_neon.h>
#endif

typedef struct
{
	Bmp_t* dst;
	const Bmp_t* src;
	int w;
	int level;
} BlitStripeCtx_t;

static void AlphaCopy32_To1_Stripe(int y0, int y1, void* pctx)
{
	const BlitStripeCtx_t* c = (const BlitStripeCtx_t*)pctx;
	Bmp_t* dst = c->dst;
	const Bmp_t* src = c->src;
	int w = c->w;
	int y, x;
	for(y = y0; y < y1; y++)
	{
		const uint32_t* s = (const uint32_t*)ROW(src, y);
		uint32_t* d = (uint32_t*)ROW(dst, y);
		x = 0;
#ifdef __aarch64__
		{
			uint32x4_t vopaqueMask = vdupq_n_u32(0x00ffffffu);
			uint32x4_t valphaByte  = vdupq_n_u32(0xff000000u);
			uint32x4_t v256        = vdupq_n_u32(256u);
			for(; x + 4 <= w; x += 4)
			{
				uint32x4_t sv = vld1q_u32(s + x);
				uint32x4_t sa = vshrq_n_u32(sv, 24);
				uint32x4_t nonZero = vcgtq_u32(sa, vdupq_n_u32(1u));
				if(vmaxvq_u32(nonZero) == 0)
					continue;
				uint32x4_t dv = vld1q_u32(d + x);
				uint32x4_t allOpaque = vcgeq_u32(sa, vdupq_n_u32(0xfeu));
				if(vminvq_u32(allOpaque) != 0)
				{
					uint32x4_t out = vorrq_u32(vandq_u32(dv, valphaByte), vandq_u32(sv, vopaqueMask));
					vst1q_u32(d + x, out);
					continue;
				}
				/* Per-lane NEON blend on 16-bit lanes for 4 pixels */
				uint16x8_t sa16 = vreinterpretq_u16_u8(vqtbl1q_u8(vreinterpretq_u8_u32(sv),
					(uint8x16_t){3,255,3,255, 7,255,7,255, 11,255,11,255, 15,255,15,255}));
				/* Note: RGB only; preserve d's alpha byte. Split lo/hi 2 pixels: */
				uint8x8_t slo = vget_low_u8(vreinterpretq_u8_u32(sv));
				uint8x8_t shi = vget_high_u8(vreinterpretq_u8_u32(sv));
				uint8x8_t dlo = vget_low_u8(vreinterpretq_u8_u32(dv));
				uint8x8_t dhi = vget_high_u8(vreinterpretq_u8_u32(dv));
				uint8x8_t alo = vtbl1_u8(slo, (uint8x8_t){3,3,3,3, 7,7,7,7});
				uint8x8_t ahi = vtbl1_u8(shi, (uint8x8_t){3,3,3,3, 7,7,7,7});
				uint16x8_t ilo = vsubq_u16(vdupq_n_u16(256), vmovl_u8(alo));
				uint16x8_t ihi = vsubq_u16(vdupq_n_u16(256), vmovl_u8(ahi));
				uint16x8_t rlo = vmlaq_u16(vmull_u8(slo, alo), vmovl_u8(dlo), ilo);
				uint16x8_t rhi = vmlaq_u16(vmull_u8(shi, ahi), vmovl_u8(dhi), ihi);
				uint32x4_t blended = vreinterpretq_u32_u8(vcombine_u8(vshrn_n_u16(rlo, 8), vshrn_n_u16(rhi, 8)));
				blended = vorrq_u32(vandq_u32(dv, valphaByte), vandq_u32(blended, vopaqueMask));
				uint32x4_t opaque=vorrq_u32(vandq_u32(dv,valphaByte),vandq_u32(sv,vopaqueMask));
                uint32x4_t out = vbslq_u32(allOpaque,opaque,vbslq_u32(nonZero, blended, dv));
				(void)sa16; (void)v256;
				vst1q_u32(d + x, out);
			}
		}
#endif
		for(; x < w; x++)
		{
			uint32_t sv = s[x];
			if(!(sv & 0xfe000000u))
				continue;
			uint32_t dv = d[x];
			unsigned sa = sv >> 24;
			if(sa >= 0xfeu)
			{
				d[x] = (dv & 0xff000000u) | (sv & 0x00ffffffu);
				continue;
			}
			unsigned inv = 256u - sa;
			uint32_t rb = (((sv & 0x00ff00ffu) * sa + (dv & 0x00ff00ffu) * inv) >> 8) & 0x00ff00ffu;
			uint32_t g  = (((sv & 0x0000ff00u) * sa + (dv & 0x0000ff00u) * inv) >> 8) & 0x0000ff00u;
			d[x] = (dv & 0xff000000u) | rb | g;
		}
	}
}

static void AlphaCopy32_To1(Bmp_t* dst, const Bmp_t* src)
{
	int h = src->h < dst->h ? src->h : dst->h;
	int w = src->w < dst->w ? src->w : dst->w;
	if(h <= 0 || w <= 0)
		return;
	BlitStripeCtx_t ctx = {dst, src, w, 0};
	BLIT_PARALLEL(h, w, AlphaCopy32_To1_Stripe, &ctx);
}

#ifdef __aarch64__
#include <arm_neon.h>
#endif

static uint32_t s_acInv256[256];
static int s_acInvInit = 0;

void Blit_InitInvTables(void)
{
	if(!s_acInvInit)
	{
		s_acInv256[0] = 0;
		for(int i = 1; i < 256; i++)
			s_acInv256[i] = (1u << 16) / (unsigned)i;
		s_acInvInit = 1;
	}
}

static void AlphaCopy32_To2_Stripe(int y0, int y1, void* pctx)
{
	const BlitStripeCtx_t* c = (const BlitStripeCtx_t*)pctx;
	Bmp_t* dst = c->dst;
	const Bmp_t* src = c->src;
	int w = c->w;
	int y, x;
	for(y = y0; y < y1; y++)
	{
		const uint32_t* s = (const uint32_t*)ROW(src, y);
		uint32_t* d = (uint32_t*)ROW(dst, y);
		for(x = 0; x < w; x++)
		{
			uint32_t sv = s[x];
			unsigned sa = sv >> 24;
			if(sa == 0)
				continue;
			if(sa == 0xffu)
			{
				d[x] = sv;
				continue;
			}
			uint32_t dv = d[x];
			unsigned da = dv >> 24;
			if(da == 0)
			{
				d[x] = sv;
				continue;
			}
			if(da == 0xffu)
			{
				unsigned inv = 256u - sa;
				uint32_t rb = (((sv & 0x00ff00ffu) * sa + (dv & 0x00ff00ffu) * inv) >> 8) & 0x00ff00ffu;
				uint32_t g  = (((sv & 0x0000ff00u) * sa + (dv & 0x0000ff00u) * inv) >> 8) & 0x0000ff00u;
				d[x] = 0xff000000u | rb | g;
				continue;
			}
			unsigned t = ((256u - sa) * da) >> 8;
			unsigned ra = t + sa;
			unsigned inv_ra = s_acInv256[ra];
			unsigned fs = (sa * inv_ra) >> 8;
			unsigned fd = (t * inv_ra) >> 8;
			uint32_t rb = (((sv & 0x00ff00ffu) * fs + (dv & 0x00ff00ffu) * fd) >> 8) & 0x00ff00ffu;
			uint32_t g  = (((sv & 0x0000ff00u) * fs + (dv & 0x0000ff00u) * fd) >> 8) & 0x0000ff00u;
			d[x] = (ra << 24) | rb | g;
		}
	}
}

static void AlphaCopy32_To2(Bmp_t* dst, const Bmp_t* src)
{
	int y;
	int h = src->h < dst->h ? src->h : dst->h;
	int w = src->w < dst->w ? src->w : dst->w;
	if(h <= 0 || w <= 0)
		return;
	if(!s_acInvInit)
	{
		s_acInv256[0] = 0;
		for(y = 1; y < 256; y++)
			s_acInv256[y] = (1u << 16) / (unsigned)y;
		s_acInvInit = 1;
	}
	BlitStripeCtx_t ctx = {dst, src, w, 0};
	BLIT_PARALLEL(h, w, AlphaCopy32_To2_Stripe, &ctx);
}

#ifdef __aarch64__
#include <arm_neon.h>
#endif

/* Effect 0x00: the copy that honours transparency - the colour key 0 of
 * RGB16 and the alpha of ARGB32.  RGB16 <- RGB16, RGB32 <- RGB32 (a plain
 * copy), ARGB32 <- RGB32 (alpha 0xff), RGB32 <- ARGB32 and ARGB32 <-
 * ARGB32 (composited). */
void Blit_AlphaCopy(Bmp_t* dst, const Bmp_t* src)
{
	switch(src->mode)
	{
		case PM_RGB16:
			AlphaCopy16(dst, src);
			break;
		case PM_RGB32:
			if(dst->mode == PM_RGB32)
				Bmp_CopyRect(dst, src);
			else if(dst->mode == PM_ARGB32)
				Copy32_SetAlpha(dst, src);
			break;
		case PM_ARGB32:
			if(dst->mode == PM_RGB32)
				AlphaCopy32_To1(dst, src);
			else if(dst->mode == PM_ARGB32)
				AlphaCopy32_To2(dst, src);
			break;
		default:
			break;
	}
}

// ========================================================================
// 0x01 / 0x20 blend (level = transparency) and 0xF0 over
// ========================================================================

#ifdef __aarch64__
#include <arm_neon.h>
#endif

/* RGB16 <- RGB16 blend: (s * inv + d * level) >> 8 per channel,
 * computed on the masked channel bits; skipZero skips source pixels that
 * are 0 (effect 0x01), 0xF0 draws them too */
static void Blend16(Bmp_t* dst, const Bmp_t* src, int level, int skipZero)
{
	int inv = 0x100 - level, y, x;
	for(y = 0; y < src->h; y++)
	{
		const uint16_t* s = (const uint16_t*)ROW(src, y);
		uint16_t* d = (uint16_t*)ROW(dst, y);
		for(x = src->w - 1; x >= 0; x--)
		{
			unsigned sv = s[x], dv = d[x], g, r, b;
			if(skipZero && sv == 0)
				continue;
			g = ((((sv & 0x3e0) * inv) + ((dv & 0x3e0) * level)) >> 8) & 0x3e0;
			r = ((((sv & 0x7c00) * inv) + ((dv & 0x7c00) * level)) >> 8) & 0x7c00;
			b = (((sv & 0x1f) * inv) + ((dv & 0x1f) * level)) >> 8;
			d[x] = (uint16_t)(g + r + b);
		}
	}
}

#ifdef __aarch64__
#include <arm_neon.h>
#endif

/* 32-bit <- 32-bit blend ignoring alpha: every byte becomes
 * s + ((d - s) * (level >> 1) >> 7); the top byte of the destination is
 * replaced by the source's (its lane multiplies by 0) */
static void Blend32_Plain_Stripe(int y0, int y1, void* pctx)
{
	const BlitStripeCtx_t* c = (const BlitStripeCtx_t*)pctx;
	Bmp_t* dst = c->dst;
	const Bmp_t* src = c->src;
	int w = c->w;
	int l2 = c->level >> 1, y, x;
	for(y = y0; y < y1; y++)
	{
		const uint32_t* s = (const uint32_t*)ROW(src, y);
		uint32_t* d = (uint32_t*)ROW(dst, y);
		x = 0;
#ifdef __aarch64__
		{
			uint8x8_t vl2 = vdup_n_u8((uint8_t)l2);
			uint8x8_t vinv = vdup_n_u8((uint8_t)(128 - l2));
			uint8x16_t valphaMask = vreinterpretq_u8_u32(vdupq_n_u32(0xff000000u));
			uint8x16_t vrgbMask = vreinterpretq_u8_u32(vdupq_n_u32(0x00ffffffu));
			for(; x + 4 <= w; x += 4)
			{
				uint8x16_t vs = vld1q_u8((const uint8_t*)(s + x));
				uint8x16_t vd = vld1q_u8((const uint8_t*)(d + x));
				uint16x8_t lo = vmlal_u8(vmull_u8(vget_low_u8(vd), vl2), vget_low_u8(vs), vinv);
				uint16x8_t hi = vmlal_u8(vmull_u8(vget_high_u8(vd), vl2), vget_high_u8(vs), vinv);
				uint8x16_t res = vcombine_u8(vshrn_n_u16(lo, 7), vshrn_n_u16(hi, 7));
				res = vorrq_u8(vandq_u8(res, vrgbMask), vandq_u8(vs, valphaMask));
				vst1q_u8((uint8_t*)(d + x), res);
			}
		}
#endif
		for(; x < w; x++)
		{
			uint32_t sv = s[x], dv = d[x];
			int i, out = (int)(sv & 0xff000000u);
			for(i = 0; i < 24; i += 8)
			{
				int sc = (int)((sv >> i) & 0xff), dc = (int)((dv >> i) & 0xff);
				out |= Sat8((((dc - sc) * l2) >> 7) + sc) << i;
			}
			d[x] = (uint32_t)out;
		}
	}
}

static void Blend32_Plain(Bmp_t* dst, const Bmp_t* src, int level)
{
	int h = src->h < dst->h ? src->h : dst->h;
	int w = src->w < dst->w ? src->w : dst->w;
	if(h <= 0 || w <= 0)
		return;
	BlitStripeCtx_t ctx = {dst, src, w, level};
	BLIT_PARALLEL(h, w, Blend32_Plain_Stripe, &ctx);
}

#ifdef __aarch64__
#include <arm_neon.h>
#endif

/* ARGB32 <- RGB32 blend: the source is opaque with weight
 * inv = 0x100 - level; the destination alpha takes part as in
 * AlphaCopy32_To2, with 16-bit fractions */
static void Blend32_1to2(Bmp_t* dst, const Bmp_t* src, int level)
{
	Blit_InitInvTables();
    unsigned inv = (unsigned)(0x100 - level), sw = inv * 255; // source weight, 8.8
	int y, x;
	for(y = 0; y < src->h; y++)
	{
		const uint32_t* s = (const uint32_t*)ROW(src, y);
		uint32_t* d = (uint32_t*)ROW(dst, y);
		for(x = 0; x < src->w; x++)
		{
			uint32_t sv = s[x], dv = d[x];
			unsigned da = dv >> 24;
			if(da == 0)
			{
				d[x] = (sv & 0x00ffffffu) | ((sw >> 8) << 24);
				continue;
			}
			unsigned dw = ((0x10000 - sw) * da) >> 8;
			unsigned total = dw + sw;
			unsigned tot8 = total >> 8;
			if(tot8 < 1) tot8 = 1;
			if(tot8 > 255) tot8 = 255;
			unsigned invTot = s_acInv256[tot8];
			unsigned fs = ((sw >> 8) * invTot) >> 8;
			unsigned fd = ((dw >> 8) * invTot) >> 8;
			uint32_t rb = (((sv & 0x00ff00ffu) * fs + (dv & 0x00ff00ffu) * fd) >> 8) & 0x00ff00ffu;
			uint32_t g  = (((sv & 0x0000ff00u) * fs + (dv & 0x0000ff00u) * fd) >> 8) & 0x0000ff00u;
			d[x] = rb | g | (tot8 << 24);
		}
	}
}

// RGB32 <- ARGB32 blend: d += (s - d) * w >> 7 with w = ((a >> 1) * inv) >> 8, alpha >= 2 only
static void Blend32_2to1Rows(int y0,int y1,void* user)
{
    const BlitStripeCtx_t* c=user;
    Bmp_t* dst=c->dst;
    const Bmp_t* src=c->src;
    int level=c->level;
	int inv = 0x100 - level, y, x;
	for(y = y0; y < y1; y++)
	{
		const uint32_t* s = (const uint32_t*)ROW(src, y);
		uint32_t* d = (uint32_t*)ROW(dst, y);
		for(x = 0; x < c->w; x++)
		{
			#ifdef __aarch64__
            if(!(x&7) && x+8<=c->w) {
                uint32x4_t a=vld1q_u32(s+x),b=vld1q_u32(s+x+4);
                if(vmaxvq_u32(vorrq_u32(a,b))<0x01000000u){x+=7;continue;}
            }
#endif
            uint32_t sv = s[x];
			if(!(sv & 0xfe000000u))
				continue;
			unsigned w = ((sv >> 24) * (unsigned)inv) >> 8;
			if(w >= 255)
			{
				d[x] = (sv & 0x00ffffffu) | (d[x] & 0xff000000u);
				continue;
			}
			uint32_t dv = d[x];
			unsigned iw = 256 - w;
			uint32_t rb = (((sv & 0x00ff00ffu) * w + (dv & 0x00ff00ffu) * iw) >> 8) & 0x00ff00ffu;
			uint32_t g  = (((sv & 0x0000ff00u) * w + (dv & 0x0000ff00u) * iw) >> 8) & 0x0000ff00u;
			d[x] = rb | g | (dv & 0xff000000u);
		}
	}
}
static void Blend32_2to1(Bmp_t* dst,const Bmp_t* src,int level)
{
    int w=src->w<dst->w?src->w:dst->w;
    int h=src->h<dst->h?src->h:dst->h;
    if(w<=0 || h<=0) return;
    Blit_InitInvTables();
    BlitStripeCtx_t ctx={dst,src,w,level};
    uintptr_t a=(uintptr_t)src->pixels,b=(uintptr_t)dst->pixels;
    if(a+(size_t)src->pitch*h<=b || b+(size_t)dst->pitch*h<=a)
        BLIT_PARALLEL(h,w,Blend32_2to1Rows,&ctx);
    else
        Blend32_2to1Rows(0,h,&ctx);
}
static void Blend32_2to2Rows(int y0,int y1,void* user)
{
    const BlitStripeCtx_t* c=user;
    Bmp_t* dst=c->dst;
    const Bmp_t* src=c->src;
    int level=c->level;
	unsigned inv = (unsigned)(0x100 - level);
	int y, x;
	for(y = y0; y < y1; y++)
	{
		const uint32_t* s = (const uint32_t*)ROW(src, y);
		uint32_t* d = (uint32_t*)ROW(dst, y);
		x = 0;
        for(; x < c->w; x++)
		{
			#ifdef __aarch64__
            if(!(x&7) && x+8<=c->w) {
                uint32x4_t a=vld1q_u32(s+x),b=vld1q_u32(s+x+4);
                if(vmaxvq_u32(vorrq_u32(a,b))<0x01000000u){x+=7;continue;}
            }
#endif
            uint32_t sv = s[x];
			if(!(sv & 0xff000000u))
				continue;
			unsigned sa = (unsigned)(((sv >> 24) * inv) >> 8);
			if(sa == 0)
				continue;
			if(sa >= 255)
			{
				d[x] = (sv & 0x00ffffffu) | 0xff000000u;
				continue;
			}
			uint32_t dv = d[x];
			unsigned da = dv >> 24;
			if(da == 0)
			{
				d[x] = (sv & 0x00ffffffu) | (sa << 24);
				continue;
			}
			if(da == 255)
			{
				unsigned fd = 256 - sa;
				uint32_t rb = (((sv & 0x00ff00ffu) * sa + (dv & 0x00ff00ffu) * fd) >> 8) & 0x00ff00ffu;
				uint32_t g  = (((sv & 0x0000ff00u) * sa + (dv & 0x0000ff00u) * fd) >> 8) & 0x0000ff00u;
				d[x] = rb | g | 0xff000000u;
				continue;
			}
			unsigned t = ((0x100 - sa) * da) >> 8;
			unsigned ra = t + sa;
			if(ra < 1) ra = 1;
			if(ra > 255) ra = 255;
			unsigned invRa = s_acInv256[ra];
			unsigned fs = (sa * invRa) >> 8;
			unsigned fd = (t * invRa) >> 8;
			uint32_t rb = (((sv & 0x00ff00ffu) * fs + (dv & 0x00ff00ffu) * fd) >> 8) & 0x00ff00ffu;
			uint32_t g  = (((sv & 0x0000ff00u) * fs + (dv & 0x0000ff00u) * fd) >> 8) & 0x0000ff00u;
			d[x] = rb | g | ((uint32_t)(ra > 255 ? 255 : ra) << 24);
		}
	}
}
static void Blend32_2to2(Bmp_t* dst,const Bmp_t* src,int level)
{
    int w=src->w<dst->w?src->w:dst->w;
    int h=src->h<dst->h?src->h:dst->h;
    if(w<=0 || h<=0) return;
    Blit_InitInvTables();
    BlitStripeCtx_t ctx={dst,src,w,level};
    uintptr_t a=(uintptr_t)src->pixels,b=(uintptr_t)dst->pixels;
    if(a+(size_t)src->pitch*h<=b || b+(size_t)dst->pitch*h<=a)
        BLIT_PARALLEL(h,w,Blend32_2to2Rows,&ctx);
    else
        Blend32_2to2Rows(0,h,&ctx);
}


#ifdef __aarch64__
#include <arm_neon.h>
#endif

/* Effects 0x01 / 0x20: src over dst at transparency `level` (0 opaque:
 * Blit_AlphaCopy; 0x100 and above: nothing).  RGB16 <- RGB16 (colour key
 * 0), RGB32 <- RGB32, ARGB32 <- RGB32, RGB32 <- ARGB32, ARGB32 <-
 * ARGB32. */
void Blit_Blend(Bmp_t* dst, const Bmp_t* src, int level)
{
#if 0
	{
		static int s_fx01Args = 0;
		if(s_fx01Args < 5)
		{
			s_fx01Args++;
			FILE* fp = ((FILE*)0);
			if(fp)
			{
				fprintf(fp, "[Fx01Args] src_mode=%d dst_mode=%d w=%d h=%d level=%d\n",
					(int)src->mode, (int)dst->mode, src->w, src->h, level);
				fflush(fp);
				fclose(fp);
			}
		}
	}
#endif
	if(level <= 0)
	{
		Blit_AlphaCopy(dst, src);
		return;
	}
	if(level >= 0x100)
		return;
	switch(src->mode)
	{
		case PM_RGB16:
			if(dst->mode == PM_RGB16)
				Blend16(dst, src, level, 1);
			break;
		case PM_RGB32:
			if(dst->mode == PM_RGB32)
				Blend32_Plain(dst, src, level);
			else if(dst->mode == PM_ARGB32)
				Blend32_1to2(dst, src, level);
			break;
		case PM_ARGB32:
			if(dst->mode == PM_RGB32)
				Blend32_2to1(dst, src, level);
			else if(dst->mode == PM_ARGB32)
				Blend32_2to2(dst, src, level);
			break;
		default:
			break;
	}
}

#ifdef __aarch64__
#include <arm_neon.h>
#endif

/* Effect 0xF0: the blend without the colour key / alpha - every pixel is
 * mixed by `level` (0: Blit_Copy; 0x100 and above: nothing).  RGB16 and
 * the two 32-bit modes (Blend32_Plain, whatever the destination mode). */
void Blit_Over(Bmp_t* dst, const Bmp_t* src, int level)
{
	if(level <= 0)
	{
		Blit_Copy(dst, src);
		return;
	}
	if(level >= 0x100)
		return;
	if(src->mode == PM_RGB16)
		Blend16(dst, src, level, 0);
	else if(src->mode == PM_RGB32 || src->mode == PM_ARGB32)
		Blend32_Plain(dst, src, level);
}

// ========================================================================
// cross fades (sprite drawing mode 1)
// ========================================================================

#ifdef __aarch64__
#include <arm_neon.h>
#endif

/* dst (RGB32) = lerp(a * alpha_a, b * alpha_b, ratio) over dst,
 * with both alphas scaled by inv = 0x100 - level: with va, vb the scaled
 * alphas and ra their lerp, the colour is lerp(a * va, b * vb, ratio) +
 * d * (256 - ra) / 256 */
typedef struct {Bmp_t* dst; const Bmp_t *a,*b; int ratio,level;} DrawFade;
static void CrossfadeRows(int first,int last,void* arg)
{
    DrawFade* f=arg;
    Bmp_t* dst=f->dst;
    const Bmp_t *a=f->a,*b=f->b;
    int ratio=f->ratio,level=f->level;
	int inv = 0x100 - level, y, x;
	for(y = first; y < last; y++)
	{
		const uint32_t* pa = (const uint32_t*)ROW(a, y);
		const uint32_t* pb = (const uint32_t*)ROW(b, y);
		uint32_t* d = (uint32_t*)ROW(dst, y);
		for(x = 0; x < a->w; x++)
		{
			uint32_t av = pa[x], bv = pb[x], dv = d[x];
			int va = ((int)(av >> 24) * inv) >> 8; // table 1: (alpha * inv) >> 8
			int vb = ((int)(bv >> 24) * inv) >> 8;
			int ra = va + (((vb - va) * ratio) >> 8); // alpha lane of the lerp
			int i, out, wd;
			if(ra == 0)
				continue;
			wd = 0x100 - ra;
			out = 0;
			for(i = 0; i < 24; i += 8)
			{
				int ac = (int)((av >> i) & 0xff), bc = (int)((bv >> i) & 0xff);
				int dc = (int)((dv >> i) & 0xff);
				int a1 = (ac * va) >> 8, b1 = (bc * vb) >> 8;
				int c = a1 + (((b1 - a1) * ratio) >> 8);
				c += (dc * wd) >> 8;
				out |= Sat8(c) << i;
			}
			d[x] = (uint32_t)out;
		}
	}
}

#ifdef __aarch64__
#include <arm_neon.h>
#endif

/* Draw the cross fade of two ARGB32 pictures (ratio 0 = a, 0x100 = b) over
 * an RGB32 destination at transparency `level`; a level of 0x100 or more
 * draws nothing.  0 ok, 9 a or b is not ARGB32, 0xa dst is not RGB32. */
int Blit_Crossfade(Bmp_t* dst, const Bmp_t* a, const Bmp_t* b, int ratio, int level)
{
	if(dst->mode != PM_RGB32)
		return 0xa;
	if(a->mode != PM_ARGB32 || b->mode != PM_ARGB32)
		return 9;
	if((unsigned)level < 0x100u)
		{
            DrawFade f={dst,a,b,ratio,level};
            if(dst->pixels==a->pixels || dst->pixels==b->pixels) CrossfadeRows(0,a->h,&f);
            else BLIT_PARALLEL(a->h,a->w,CrossfadeRows,&f);
        }
	return 0;
}

// RGB32: tmp = a + ((b - a) * ratio >> 8), all four bytes
typedef struct {
    Bmp_t *dst;
    const Bmp_t *a,*b;
    unsigned ratio;
} FadeCtx;

#include "fade.h"
static void FadeRows(int y0,int y1,void* arg)
{
    const FadeCtx* c=arg;
    unsigned ratio=c->ratio,inv=256-ratio;
    for(int y=y0;y<y1;y++) {
        const uint32_t* a=(const uint32_t*)ROW(c->a,y);
        const uint32_t* b=(const uint32_t*)ROW(c->b,y);
        uint32_t* d=(uint32_t*)ROW(c->dst,y);
        if(c->dst->mode==PM_RGB32) {
            for(int x=0;x<c->a->w;x++) d[x]=FadeLanes(a[x],b[x],inv);
            continue;
        }
        for(int x=0;x<c->a->w;x++) {
            d[x]=FadePixel(a[x],b[x],ratio,1);
        }
    }
}

/* Write the cross fade of a and b (ratio 0 = a, 0x100 = b) into tmp; all
 * three must share one mode, RGB32 (a plain lerp) or ARGB32 (weighted by
 * the alphas).  0 ok, 9 the modes differ, 0xa tmp is not 32-bit. */
int Blit_CrossfadeTo(Bmp_t* tmp, const Bmp_t* a, const Bmp_t* b, int ratio)
{
	if(tmp->mode != PM_RGB32 && tmp->mode != PM_ARGB32)
		return 0xa;
	if(a->mode != b->mode || a->mode != tmp->mode)
		return 9;
	if(!tmp->pixels || !a->pixels || !b->pixels || tmp->w<a->w || tmp->h<a->h ||
        b->w<a->w || b->h<a->h) return 9;
    FadeCtx ctx={tmp,a,b,ratio<0?0:ratio>256?256:(unsigned)ratio};
    if(tmp->pixels==a->pixels || tmp->pixels==b->pixels) FadeRows(0,a->h,&ctx);
    else BLIT_PARALLEL(a->h,a->w,FadeRows,&ctx);
    return 0;
}

// ========================================================================
// 0x02 / 0x21 additive
// ========================================================================

#ifdef __aarch64__
#include <arm_neon.h>
#endif

/* RGB16 <- RGB16: d += (s * level) >> 8 per channel, saturated, skipping
 * zero source pixels */
static void Add16(Bmp_t* dst, const Bmp_t* src, int level)
{
	int y, x;
	for(y = 0; y < src->h; y++)
	{
		const uint16_t* s = (const uint16_t*)ROW(src, y);
		uint16_t* d = (uint16_t*)ROW(dst, y);
		for(x = src->w - 1; x >= 0; x--)
		{
			unsigned sv = s[x], dv = d[x], b, g, r;
			if(sv == 0)
				continue;
			b = (((sv & 0x1f) * level) >> 8) + (dv & 0x1f);
			if(b >= 0x20)
				b = 0x1f;
			g = (((sv & 0x3e0) * level) >> 8) + (dv & 0x3e0);
			g = g >= 0x400 ? 0x3e0 : (g & 0x3e0);
			r = (((sv & 0x7c00) * level) >> 8) + (dv & 0x7c00);
			r = r >= 0x8000 ? 0x7c00 : (r & 0x7c00);
			d[x] = (uint16_t)(b + g + r);
		}
	}
}

#ifdef __aarch64__
#include <arm_neon.h>
#endif

/* 32-bit <- RGB32: bytes B G R += (s * level) >> 8
 * (saturated) when the source is not black; ARGB32 destinations also add
 * level to the alpha byte */
static void Add32_From1(Bmp_t* dst, const Bmp_t* src, int level, int withAlpha)
{
	int y, x;
	for(y = 0; y < src->h; y++)
	{
		const uint8_t* s = ROW(src, y);
		uint8_t* d = ROW(dst, y);
		for(x = 0; x < src->w; x++, s += 4, d += 4)
		{
			if((s[0] | s[1] | s[2]) == 0)
				continue;
			int b = ((s[0] * level) >> 8) + d[0];
			int g = ((s[1] * level) >> 8) + d[1];
			int r = ((s[2] * level) >> 8) + d[2];
			d[0] = (uint8_t)(b >= 0x100 ? 0xff : b);
			d[1] = (uint8_t)(g >= 0x100 ? 0xff : g);
			d[2] = (uint8_t)(r >= 0x100 ? 0xff : r);
			if(withAlpha)
			{
				int a = d[3] + level;
				d[3] = (uint8_t)(a >= 0x100 ? 0xff : a);
			}
		}
	}
}

static void Add32_From2(Bmp_t* dst, const Bmp_t* src, int level, int withAlpha)
{
	int y, x;
	for(y = 0; y < src->h; y++)
	{
		const uint32_t* s = (const uint32_t*)ROW(src, y);
		uint32_t* d = (uint32_t*)ROW(dst, y);
		for(x = 0; x < src->w; x++)
		{
			uint32_t sv = s[x];
			if(!(sv & 0xfe000000u))
				continue;
			uint32_t dv = d[x];
			int a = (int)(sv >> 25);
			int w = level >= 0x100 ? a : (a * level) >> 8;
			int b = (int)(dv & 0xff) + (((int)(sv & 0xff) * w) >> 7);
			int g = (int)((dv >> 8) & 0xff) + (((int)((sv >> 8) & 0xff) * w) >> 7);
			int r = (int)((dv >> 16) & 0xff) + (((int)((sv >> 16) & 0xff) * w) >> 7);
			uint32_t out = (uint32_t)(b > 255 ? 255 : b)
				| ((uint32_t)(g > 255 ? 255 : g) << 8)
				| ((uint32_t)(r > 255 ? 255 : r) << 16);
			if(withAlpha)
			{
				int da = (int)(dv >> 24) + (w << 1);
				out |= (uint32_t)(da > 255 ? 255 : da) << 24;
			}
			else
				out |= dv & 0xff000000u;
			d[x] = out;
		}
	}
}

#ifdef __aarch64__
#include <arm_neon.h>
#endif

/* Effects 0x02 / 0x21: add src scaled by `level` / 256 to dst with
 * saturation (level 0: nothing).  RGB16 <- RGB16 and every 32-bit
 * combination; an ARGB32 source is weighted by its alpha. */
void Blit_Add(Bmp_t* dst, const Bmp_t* src, int level)
{
	if(level <= 0)
		return;
	switch(src->mode)
	{
		case PM_RGB16:
			Add16(dst, src, level);
			break;
		case PM_RGB32:
			if(dst->mode == PM_RGB32)
				Add32_From1(dst, src, level, 0);
			else if(dst->mode == PM_ARGB32)
				Add32_From1(dst, src, level, 1);
			break;
		case PM_ARGB32:
			if(dst->mode == PM_RGB32)
				Add32_From2(dst, src, level, 0);
			else if(dst->mode == PM_ARGB32)
				Add32_From2(dst, src, level, 1);
			break;
		default:
			break;
	}
}

// ========================================================================
// 0x40 punch, 0x41 clear
// ========================================================================

#ifdef __aarch64__
#include <arm_neon.h>
#endif

/* Effect 0x40: clear the destination (to 0) where the source is set -
 * non-zero for RGB16, not black for RGB32.  For ARGB32 sources `level`
 * selects the test: non-zero alpha (level != 0) or alpha == 0xff (level
 * == 0).  32-bit sources need a 32-bit destination. */
void Blit_Punch(Bmp_t* dst, const Bmp_t* src, int level)
{
	int y, x;
	switch(src->mode)
	{
		case PM_RGB16:
			for(y = 0; y < src->h; y++)
			{
				const uint16_t* s = (const uint16_t*)ROW(src, y);
				uint16_t* d = (uint16_t*)ROW(dst, y);
				for(x = src->w - 1; x >= 0; x--)
					if(s[x])
						d[x] = 0;
			}
			break;
		case PM_RGB32:
			if(dst->mode != PM_RGB32 && dst->mode != PM_ARGB32)
				return;
			for(y = 0; y < src->h; y++)
			{
				const uint8_t* s = ROW(src, y);
				uint32_t* d = (uint32_t*)ROW(dst, y);
				for(x = 0; x < src->w; x++, s += 4)
					if(s[0] + s[1] + s[2] > 0)
						d[x] = 0;
			}
			break;
		case PM_ARGB32:
			if(dst->mode != PM_RGB32 && dst->mode != PM_ARGB32)
				return;
			for(y = 0; y < src->h; y++)
			{
				const uint32_t* s = (const uint32_t*)ROW(src, y);
				uint32_t* d = (uint32_t*)ROW(dst, y);
				for(x = 0; x < src->w; x++)
				{
					int hit = level ? (s[x] & 0xff000000u) != 0 : (s[x] >> 24) == 0xff;
					if(hit)
						d[x] = 0;
				}
			}
			break;
		default:
			break;
	}
}

// effect 0x41: zero the destination over the rectangle common to the two views (any mode)
void Blit_Fx41(Bmp_t* dst, const Bmp_t* src)
{
	Rect_t a, b;
	Rect_FromBmp(&a, dst);
	Rect_FromBmp(&b, src);
	if(Rect_Clip(&a, &b))
		Bmp_Clear(dst, &a);
}

// ========================================================================
// 0x05 / 0xC0 dim and 0xC1 tint
// ========================================================================

// RGB32 <- RGB32: d = (s * inv) >> 8 per colour byte with inv = 0x100 - level, top byte -> 0
static void Dim32(Bmp_t* dst, const Bmp_t* src, int level)
{
	int inv = 0x100 - level, y, x;
	for(y = 0; y < src->h; y++)
	{
		const uint32_t* s = (const uint32_t*)ROW(src, y);
		uint32_t* d = (uint32_t*)ROW(dst, y);
		x = 0;
#ifdef __aarch64__
		{
			uint8x8_t vinv = vdup_n_u8((uint8_t)(inv > 255 ? 255 : inv));
			uint8x16_t vrgbMask = vreinterpretq_u8_u32(vdupq_n_u32(0x00ffffffu));
			for(; x + 4 <= src->w; x += 4)
			{
				uint8x16_t vs = vld1q_u8((const uint8_t*)(s + x));
				uint16x8_t lo = vmull_u8(vget_low_u8(vs), vinv);
				uint16x8_t hi = vmull_u8(vget_high_u8(vs), vinv);
				uint8x16_t res = vcombine_u8(vshrn_n_u16(lo, 8), vshrn_n_u16(hi, 8));
				vst1q_u8((uint8_t*)(d + x), vandq_u8(res, vrgbMask));
			}
		}
#endif
		for(; x < src->w; x++)
		{
			uint32_t sv = s[x];
			d[x] = (uint32_t)(((sv & 0xff) * inv) >> 8) | (uint32_t)((((sv >> 8) & 0xff) * inv) >> 8) << 8 | (uint32_t)((((sv >> 16) & 0xff) * inv) >> 8) << 16;
		}
	}
}

// RGB32 <- ARGB32: d += ((s * inv >> 8) - d) * (a >> 1) >> 7 for alpha >= 2; the top byte keeps d's value
static void Dim32_2to1(Bmp_t* dst, const Bmp_t* src, int level)
{
	int inv = 0x100 - level, y, x;
	for(y = 0; y < src->h; y++)
	{
		const uint32_t* s = (const uint32_t*)ROW(src, y);
		uint32_t* d = (uint32_t*)ROW(dst, y);
		for(x = 0; x < src->w; x++)
		{
			uint32_t sv = s[x], dv = d[x];
			int a = (int)(sv >> 25), i, out = (int)(dv & 0xff000000u);
			if(!(sv & 0xfe000000u))
				continue;
			for(i = 0; i < 24; i += 8)
			{
				int sc = (int)((sv >> i) & 0xff), dc = (int)((dv >> i) & 0xff);
				int sd = (sc * inv) >> 8;
				out |= Sat8((((sd - dc) * a) >> 7) + dc) << i;
			}
			d[x] = (uint32_t)out;
		}
	}
}

#ifdef __aarch64__
#include <arm_neon.h>
#endif

/* ARGB32 <- ARGB32 dim: "over" compositing (the alphas as in
 * AlphaCopy32_To2) with the source's colour weight reduced by inv =
 * 0x100 - level; pixels with alpha 0 are skipped */
static void Dim32_2to2(Bmp_t* dst, const Bmp_t* src, int level)
{
	unsigned inv = (unsigned)(0x100 - level);
	int y, x;
	for(y = 0; y < src->h; y++)
	{
		const uint8_t* s = ROW(src, y);
		uint8_t* d = ROW(dst, y);
		for(x = 0; x < src->w; x++, s += 4, d += 4)
		{
			unsigned sa, da, ws, wd, total, fs, fd;
			int i;
			if(!(s[3]))
				continue;
			sa = s[3];
			da = d[3];
			ws = sa * inv;          // source weight * 256
			wd = (0x100 - sa) * da; // destination weight * 256
			total = (sa << 8) + wd;
			fs = (ws << 16) / total;
			fd = (wd << 16) / total;
			for(i = 0; i < 3; i++)
				d[i] = (uint8_t)((s[i] * fs + d[i] * fd) >> 16);
			d[3] = (uint8_t)(total >> 8);
		}
	}
}

#ifdef __aarch64__
#include <arm_neon.h>
#endif

/* Effects 0x05 / 0xC0: src darkened toward black by `level` / 256 (0:
 * Blit_Copy).  RGB16 <- RGB16 (Blit_Tint with black), RGB32 <- RGB32
 * (level 0x100 clears), RGB32 <- ARGB32 and ARGB32 <- ARGB32 (composited
 * with the alpha). */
void Blit_Dim(Bmp_t* dst, const Bmp_t* src, int level)
{
	if(level <= 0)
	{
		Blit_Copy(dst, src);
		return;
	}
	switch(src->mode)
	{
		case PM_RGB16:
			if(dst->mode == PM_RGB16)
				Blit_Tint(dst, src, 0, level); // Blit_Tint16 with black
			break;
		case PM_RGB32:
			if(dst->mode != PM_RGB32)
				return;
			if(level >= 0x100)
				Bmp_Clear(dst, NULL);
			else
				Dim32(dst, src, level);
			break;
		case PM_ARGB32:
			if(dst->mode == PM_RGB32)
				Dim32_2to1(dst, src, level);
			else if(dst->mode == PM_ARGB32)
				Dim32_2to2(dst, src, level);
			break;
		default:
			break;
	}
}

// RGB16 <- RGB16: (s * inv + colour * level) >> 8 per channel, the colour packed to 5-5-5
static void Tint16(Bmp_t* dst, const Bmp_t* src, uint32_t colour, int level)
{
	int inv = 0x100 - level, y, x;
	unsigned cb = ((colour >> 3) & 0x1f) * (unsigned)level;
	unsigned cg = ((colour >> 6) & 0x3e0) * (unsigned)level;
	unsigned cr = ((colour >> 9) & 0x7c00) * (unsigned)level;
	for(y = 0; y < src->h; y++)
	{
		const uint16_t* s = (const uint16_t*)ROW(src, y);
		uint16_t* d = (uint16_t*)ROW(dst, y);
		for(x = src->w - 1; x >= 0; x--)
		{
			unsigned sv = s[x];
			unsigned g = (((sv & 0x3e0) * inv + cg) >> 8) & 0x3e0;
			unsigned r = (((sv & 0x7c00) * inv + cr) >> 8) & 0x7c00;
			unsigned b = ((sv & 0x1f) * inv + cb) >> 8;
			d[x] = (uint16_t)(g + r + b);
		}
	}
}

#ifdef __aarch64__
#include <arm_neon.h>
#endif

/* RGB32 <- RGB32: ((s * inv) >> 8) + ((colour * level) >> 8)
 * per colour byte (saturated), top byte -> 0 */
static void Tint32(Bmp_t* dst, const Bmp_t* src, uint32_t colour, int level)
{
	int inv = 0x100 - level, y, x;
	int cb = (int)((colour & 0xff) * (unsigned)level) >> 8;
	int cg = (int)(((colour >> 8) & 0xff) * (unsigned)level) >> 8;
	int cr = (int)(((colour >> 16) & 0xff) * (unsigned)level) >> 8;
	for(y = 0; y < src->h; y++)
	{
		const uint32_t* s = (const uint32_t*)ROW(src, y);
		uint32_t* d = (uint32_t*)ROW(dst, y);
		for(x = 0; x < src->w; x++)
		{
			uint32_t sv = s[x];
			d[x] = (uint32_t)Sat8((int)(((sv & 0xff) * (unsigned)inv) >> 8) + cb) | (uint32_t)Sat8((int)((((sv >> 8) & 0xff) * (unsigned)inv) >> 8) + cg) << 8 | (uint32_t)Sat8((int)((((sv >> 16) & 0xff) * (unsigned)inv) >> 8) + cr) << 16;
		}
	}
}

#ifdef __aarch64__
#include <arm_neon.h>
#endif

/* Effect 0xC1 (with colour 0xFFFFFF) and filter kind 0: dst = src blended
 * toward `colour` (0x00RRGGBB) by `level` / 256.  RGB16 <- RGB16 and
 * RGB32 <- RGB32 only; a black colour is the plain dim. */
void Blit_Tint(Bmp_t* dst, const Bmp_t* src, uint32_t colour, int level)
{
	if(src->mode == PM_RGB16)
	{
		if(dst->mode == PM_RGB16)
			Tint16(dst, src, colour, level);
	}
	else if(src->mode == PM_RGB32 && dst->mode == PM_RGB32)
	{
		if(colour == 0)
			Dim32(dst, src, level);
		else
			Tint32(dst, src, colour, level);
	}
}
