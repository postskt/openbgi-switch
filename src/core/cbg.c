/*
 * This file is part of OpenBGI (https://openbgi.net).
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * cbg.c - "CompressedBG___" image decoder; interface in codec.h
 *
 * The compressed image format of the game data (backgrounds, sprites, ...).
 * BGI_CbgDecode runs the stages in order:
 *
 *   * decrypt the weight table with the hash generator (CbgDecrypt)
 *   * verify the sum / xor checks of the decrypted table (CbgCheck)
 *   * read 256 variable-length (7 bits per byte) leaf weights (CbgReadWeights)
 *   * build the Huffman tree from the weights (CbgBuildTree)
 *   * Huffman-decode the bit stream (CbgHuffDecode)
 *   * expand the zero-run RLE (CbgUnrle)
 *   * undo the per-channel delta filter, average of left and up (CbgUnfilter)
 *
 * The decoded result is a RawImageHeader followed by tightly packed pixel
 * rows, which is what the bitmap manager expects from a loaded image file.
 * A version 2 file (the DCT codec of 1.573 on) is handed to cbg2.c.
 * The decoder trusts the header like the original does: there are no bounds
 * checks against a malformed file beyond the checksum of the weight table.
 */
#include "bgi/codec.h"
#include <stdlib.h>
#ifdef __aarch64__
#include <arm_neon.h>
#endif

int BGI_IsCbgMt(const void* data)
{
	return memcmp(data, CBG_MT_MAGIC, 16) == 0;
}

int BGI_IsCbg(const void* data)
{
	return memcmp(data, CBG_MAGIC, 16) == 0 || memcmp(data, CBG_MT_MAGIC, 16) == 0;
}

void BGI_CbgGetInfo(const void* src, uint32_t* w, uint32_t* h, uint32_t* bpp)
{
	if(BGI_IsCbgMt(src))
	{
		const CbgMtHeader_t* mh = (const CbgMtHeader_t*)src;
		if(w) *w = mh->width;
		if(h) *h = mh->height;
		if(bpp) *bpp = mh->bpp;
	}
	else
	{
		const CbgHeader_t* ch = (const CbgHeader_t*)src;
		if(w) *w = ch->width;
		if(h) *h = ch->height;
		if(bpp) *bpp = ch->bpp;
	}
}

// buf[i] -= next hash value, for len bytes, with the generator seeded by key
void CbgDecrypt(uint8_t* buf, uint32_t len, uint32_t key)
{
	uint32_t i;
	for(i = 0; i < len; i++)
		buf[i] = (uint8_t)(buf[i] - (uint8_t)BGI_HashUpdate(&key));
}

// 1 when the byte sum and the byte xor of buf match the header's values
int CbgCheck(const uint8_t* buf, uint32_t len, uint8_t sum, uint8_t xr)
{
	uint8_t s = 0, x = 0;
	uint32_t i;
	for(i = 0; i < len; i++)
	{
		s = (uint8_t)(s + buf[i]);
		x ^= buf[i];
	}
	return s == sum && x == xr;
}

/* Variable-length unsigned integer: 7 bits per byte, LSB group first,
 * high bit set means "more bytes follow".  Advances *pp past it. */
static int CbgReadWeights(uint32_t* weights,const uint8_t** cursor,const uint8_t* end)
{
    const uint8_t* p=*cursor;
    for(int i=0;i<256;i++) {
        unsigned value=0;
        for(unsigned shift=0;;shift+=7) {
            if(p>=end || shift>28 || (shift==28 && *p>15)) return 0;
            unsigned b=*p++;
            value|=(b&127u)<<shift;
            if(!(b&128)) break;
        }
        weights[i]=value;
    }
    *cursor=p;
    return 1;
}

// a node of the Huffman tree, 24 bytes

/*
 * Classic Huffman construction: repeatedly take the two valid nodes with the
 * smallest weights (the lower index on a tie) and join them under the next
 * free parent.  Nodes 0 .. leaves-1 are the leaves, the parents follow
 * (2 * leaves - 1 nodes in all).  Returns the root index, or -1 when all
 * weights are zero.  The version 2 codec (cbg2.c) builds its 16- and
 * 176-symbol trees with it.
 */
int CbgBuildTree(CbgNode_t* nodes, const uint32_t* weights, uint32_t leaves)
{
	uint32_t sum = 0, i, n, total = 2 * leaves - 1;

	for(i = 0; i < leaves; i++)
	{
		nodes[i].valid = weights[i] != 0;
		nodes[i].weight = weights[i];
		nodes[i].isParent = 0;
		nodes[i].parent = 0xffffffffu;
		nodes[i].left = i;
		nodes[i].right = i;
		sum += weights[i];
	}
	if(sum == 0)
		return -1;
	for(i = leaves; i < total; i++)
	{
		nodes[i].valid = 0;
		nodes[i].weight = 0;
		nodes[i].isParent = 1;
		nodes[i].parent = nodes[i].left = nodes[i].right = 0xffffffffu;
	}

	n = leaves;
	for(;;)
	{
		uint32_t idx[2], k;
		for(k = 0; k < 2; k++)
		{
			uint32_t best = 0xffffffffu, bestW = 0xffffffffu, j;
			for(j = 0; j < n; j++)
				if(nodes[j].valid && nodes[j].weight < bestW)
				{
					bestW = nodes[j].weight;
					best = j;
				}
			idx[k] = best;
			if(best != 0xffffffffu)
			{
				nodes[best].valid = 0;
				nodes[best].parent = n;
			}
		}
		nodes[n].valid = 1;
		if(idx[0] == 0xffffffffu) return -1;
        // a single valid node left over has no partner
		nodes[n].weight = nodes[idx[0]].weight +
			(idx[1] != 0xffffffffu ? nodes[idx[1]].weight : 0);
		nodes[n].isParent = 1;
		nodes[n].parent = 0xffffffffu;
		nodes[n].left = idx[0];
		nodes[n].right = idx[1];
		if(nodes[n].weight == sum) // the node that carries every weight is the root
			return (int)n;
		n++;
	}
}

/* Build an 8-bit prefix lookup table for fast Huffman decoding.
 * Entry layout (uint16_t):
 *   len > 0 (bits 9..12): symbol decoded in `len` (1..8) bits, value = bits 0..8 (0..255)
 *   len == 0            : unresolved after 8 bits, value = next tree node index (0..510) */
static void CbgBuildLut8(uint16_t lut[256], const CbgNode_t* nodes, uint32_t node, uint32_t prefix, int depth)
{
	if(nodes[node].isParent == 0)
	{
		int shift = 8 - depth;
		uint32_t start = prefix << shift;
		uint32_t end = (prefix + 1u) << shift;
		uint16_t val = (uint16_t)(((uint32_t)depth << 9) | node);
		for(uint32_t i = start; i < end; i++)
			lut[i] = val;
		return;
	}
	if(depth == 8)
	{
		lut[prefix] = (uint16_t)node;
		return;
	}
	CbgBuildLut8(lut, nodes, nodes[node].left, prefix << 1, depth + 1);
	CbgBuildLut8(lut, nodes, nodes[node].right, (prefix << 1) | 1u, depth + 1);
}

/* decode `count` symbols from the bit stream at src into dst, bits taken MSB
 * first; a symbol is the index of the leaf reached, i.e. the byte value */
// Decode up to four short codes per lookup. A long code resumes its
// tree walk from the node reached after twelve bits. No sentinel reads.
typedef struct { uint32_t bytes; uint16_t node; uint8_t bits,n; } CbgPrefix;
static int CbgHuffLarge(uint8_t *dst,const uint8_t *src,const CbgNode_t *nodes,
                        uint32_t root,uint32_t count,const uint8_t *end,CbgPrefix *lut)
{
    for(unsigned key=0;key<4096;key++) {
        CbgPrefix e={0};
        unsigned node=root;
        for(unsigned bit=0;bit<12;bit++) {
            node=((key>>(11-bit))&1)?nodes[node].right:nodes[node].left;
            if(node<256) {
                e.bytes|=node<<(8*e.n);
                e.bits=bit+1;
                node=root;
                if(++e.n==4) break;
            }
        }
        if(!e.n) { e.node=node; e.bits=12; }
        lut[key]=e;
    }
    uint64_t bits=0;
    int avail=0;
    while(count) {
        if(avail<12) {
            if(end-src>=4) {
                uint32_t x;
                memcpy(&x,src,4);src+=4;
                bits=(bits<<32)|__builtin_bswap32(x);avail+=32;
            } else while(avail<12 && src<end) {bits=(bits<<8)|*src++;avail+=8;}
        }
        if(avail<12 || count<4) {
            unsigned node=root;
            while(node>=256) {
                if(!avail) {
                    if(src==end) return 0;
                    bits=*src++;avail=8;
                }
                node=((bits>>--avail)&1)?nodes[node].right:nodes[node].left;
            }
            *dst++=(uint8_t)node;--count;continue;
        }
        CbgPrefix e=lut[(bits>>(avail-12))&4095];
        avail-=e.bits;
        if(e.n) {
            // The following iteration overwrites surplus bytes, always in bounds.
            memcpy(dst,&e.bytes,4);dst+=e.n;count-=e.n;
        } else {
            unsigned node=e.node;
            while(node>=256) {
                if(!avail) {
                    if(src==end) return 0;
                    bits=*src++;avail=8;
                }
                node=((bits>>--avail)&1)?nodes[node].right:nodes[node].left;
            }
            *dst++=(uint8_t)node;--count;
        }
    }
    return 1;
}

static int CbgHuffDecode(uint8_t* dst, const uint8_t* src, const CbgNode_t* nodes,
	uint32_t root, uint32_t count, const uint8_t* end)
{
	if(count == 0)
		return 1;
	if(nodes[root].right >= CBG_NODES && nodes[root].left < 256u) { memset(dst,(int)nodes[root].left,count); return 1; }
    if(nodes[root].isParent == 0)
	{
		memset(dst, (uint8_t)root, count);
		return 1;
	}

	if(count>=262144) {
        CbgPrefix* prefix=malloc(4096*sizeof(*prefix));
        if(prefix) {
            int ok=CbgHuffLarge(dst,src,nodes,root,count,end,prefix);
            free(prefix);
            return ok;
        }
    }
    uint16_t lut[256];
	CbgBuildLut8(lut, nodes, root, 0, 0);

	uint32_t bitbuf = 0; // next unread bits sit in bits [7..0] shifted up to [15..8]
	int nbits = 0;
	for(uint32_t i = 0; i < count; i++)
	{
		if(nbits < 8 && src<end)
		{
			bitbuf = (bitbuf << 8) | *src++;
			nbits += 8;
		}
		uint8_t idx = (uint8_t)(nbits<8 ? bitbuf<<(8-nbits) : bitbuf>>(nbits-8));
		uint16_t ent = lut[idx];
		int len = ent >> 9;
		if(nbits<(len ? len : 8)) return 0;
        if(len > 0)
		{
			nbits -= len;
			dst[i] = (uint8_t)(ent & 0xff);
			continue;
		}
		// symbol is > 8 bits: consume the 8 bits and walk the remaining tree depth
		nbits -= 8;
		uint32_t node = ent & 0x1ffu;
		while(nodes[node].isParent == 1)
		{
			if(nbits == 0 && src==end) return 0;
            if(nbits == 0)
			{
				bitbuf = (bitbuf << 8) | *src++;
				nbits = 8;
			}
			nbits--;
			uint32_t bit = (bitbuf >> nbits) & 1u;
			node = bit ? nodes[node].right : nodes[node].left;
		}
		dst[i] = (uint8_t)node;
	}
    return 1;
}

/* expand the zero-run RLE: alternating runs - a literal copy first, then
 * zeros, then a copy again ... - each preceded by its varint length.
 * Returns the number of bytes produced. */
static uint32_t CbgUnrle(uint8_t* dst, const uint8_t* src, uint32_t srcLen, uint32_t capacity)
{
	const uint8_t *p = src, *end = src + srcLen;
	uint8_t* out = dst;
	int copy = 1;
	while(p < end)
	{
		// CBG1 sprites commonly alternate short literals with one zero.
        // Decode pairs without a call to libc for each individual run.
        if(copy && capacity>=32 && end-p>=18 && p[0]<=16 && p[1+p[0]]<=16) {
            unsigned a=p[0],b=p[1+a];
            memcpy(out,p+1,16);
            memset(out+a,0,16);
            out+=a+b;capacity-=a+b;p+=a+2;
            continue;
        }
        uint32_t len=0, shift=0;
        for(;;) {
            if(p==end || shift>28 || (shift==28 && *p>15)) return UINT32_MAX;
            unsigned byte=*p++;
            len|=(byte&127u)<<shift;
            if(!(byte&128)) break;
            shift+=7;
        }
        if(len>capacity || (copy && len>(uint32_t)(end-p))) return UINT32_MAX;
        capacity-=len;
		if(copy)
		{
			if(len<32 && capacity>=32 && end-p>=32) memcpy(out,p,32);
            else memcpy(out,p,len);
			p += len;
		}
		else
		{
			if(len<32 && capacity>=32) memset(out,0,32);
            else memset(out,0,len);
		}
		out += len;
		copy = !copy;
	}
	return (uint32_t)(out - dst);
}

/* undo the delta filter in place: each byte stores the difference to the
 * rounded-down average of its left and upper neighbour (same channel); the
 * first row and the first column use the single available neighbour, the
 * first pixel none */
static void CbgUnfilter(uint8_t* pix, const RawImageHeader_t* h)
{
	uint32_t w = h->width, hgt = h->height;
	uint32_t bpp = (h->bpp & 0xffff) >> 3; // bytes per pixel
	uint32_t stride = w * bpp;
	uint32_t x, y, c;

	if(w == 0 || hgt == 0 || bpp == 0)
		return;

	// First row: y == 0 (no up neighbour; x == 0 keeps original value)
#ifdef __aarch64__
	if(bpp == 4)
	{
		uint8_t* d = pix + 4;
		uint8x8_t acc = vreinterpret_u8_u32(vld1_dup_u32((const uint32_t*)pix));
		for(x = 1; x < w; x++, d += 4)
		{
			uint8x8_t cur = vreinterpret_u8_u32(vld1_dup_u32((const uint32_t*)d));
			acc = vadd_u8(cur, acc);
			vst1_lane_u32((uint32_t*)d, vreinterpret_u32_u8(acc), 0);
		}
	}
	else
#endif
	for(x = 1; x < w; x++)
	{
		uint8_t* d = pix + x * bpp;
		for(c = 0; c < bpp; c++)
			d[c] = (uint8_t)(d[c] + *(d + c - bpp));
	}

	// Remaining rows: y > 0
	for(y = 1; y < hgt; y++)
	{
		uint8_t* row = pix + y * stride;
		// First pixel x == 0 (up only)
		for(c = 0; c < bpp; c++)
			row[c] = (uint8_t)(row[c] + *(row + c - stride));

		if(bpp == 4)
		{
#ifdef __aarch64__
			uint8_t* d = row + 4;
			const uint8_t* u = d - stride;
			uint8x8_t acc = vreinterpret_u8_u32(vld1_dup_u32((const uint32_t*)row));
			for(x = 1; x < w; x++, d += 4, u += 4)
			{
				uint8x8_t up = vreinterpret_u8_u32(vld1_dup_u32((const uint32_t*)u));
				uint8x8_t cur = vreinterpret_u8_u32(vld1_dup_u32((const uint32_t*)d));
				acc = vadd_u8(cur, vhadd_u8(acc, up));
				vst1_lane_u32((uint32_t*)d, vreinterpret_u32_u8(acc), 0);
			}
#else
			uint8_t* d = row + 4;
			for(x = 1; x < w; x++, d += 4)
			{
				const uint8_t* u = d - stride;
				d[0] = (uint8_t)(d[0] + ((d[-4] + u[0]) >> 1));
				d[1] = (uint8_t)(d[1] + ((d[-3] + u[1]) >> 1));
				d[2] = (uint8_t)(d[2] + ((d[-2] + u[2]) >> 1));
				d[3] = (uint8_t)(d[3] + ((d[-1] + u[3]) >> 1));
			}
#endif
		}
		else if(bpp == 3)
		{
			uint8_t* d = row + 3;
			for(x = 1; x < w; x++, d += 3)
			{
				const uint8_t* u = d - stride;
				d[0] = (uint8_t)(d[0] + ((d[-3] + u[0]) >> 1));
				d[1] = (uint8_t)(d[1] + ((d[-2] + u[1]) >> 1));
				d[2] = (uint8_t)(d[2] + ((d[-1] + u[2]) >> 1));
			}
		}
		else if(bpp == 1)
		{
			uint8_t* d = row + 1;
			for(x = 1; x < w; x++, d++)
				d[0] = (uint8_t)(d[0] + ((d[-1] + *(d - stride)) >> 1));
		}
		else
		{
			for(x = 1; x < w; x++)
			{
				uint8_t* d = row + x * bpp;
				for(c = 0; c < bpp; c++)
					d[c] = (uint8_t)(d[c] + ((*(d + c - bpp) + *(d + c - stride)) >> 1));
			}
		}
	}
}

/* Build an 8-bit LSB-first prefix lookup table for CompressedBG_MT Huffman decoding.
 * Entry layout (uint16_t):
 *   len > 0 (bits 9..12): symbol decoded in `len` (1..8) bits, value = bits 0..8 (0..255)
 *   len == 0            : unresolved after 8 bits, value = next tree node index (0..510) */
static void CbgMtBuildLut8(uint16_t lut[256], const CbgNode_t* nodes, uint32_t node, uint32_t prefix, int depth)
{
	if(node >= CBG_NODES)
		return;
	if(nodes[node].isParent == 0)
	{
		uint32_t step = 1u << depth;
		uint16_t val = (uint16_t)(((uint32_t)depth << 9) | node);
		for(uint32_t i = prefix; i < 256u; i += step)
			lut[i] = val;
		return;
	}
	if(depth == 8)
	{
		lut[prefix] = (uint16_t)node;
		return;
	}
	if(nodes[node].left < CBG_NODES)
		CbgMtBuildLut8(lut, nodes, nodes[node].left, prefix, depth + 1);
	if(nodes[node].right < CBG_NODES)
		CbgMtBuildLut8(lut, nodes, nodes[node].right, prefix | (1u << depth), depth + 1);
}

/* decode `count` symbols from the LSB-first bit stream at src into dst */
static int CbgMtHuffDecode(uint8_t* dst, const uint8_t* src, const CbgNode_t* nodes,
	uint32_t root, uint32_t count, const uint8_t* end)
{
	if(count == 0)
		return 1;
	if(nodes[root].right >= CBG_NODES && nodes[root].left < 256u) { memset(dst,(int)nodes[root].left,count); return 1; }
    if(nodes[root].isParent == 0)
	{
		memset(dst, (uint8_t)root, count);
		return 1;
	}
	uint16_t lut[256];
	memset(lut, 0, sizeof(lut));
	CbgMtBuildLut8(lut, nodes, root, 0, 0);

	uint32_t bitbuf = 0;
	int nbits = 0;
	for(uint32_t i = 0; i < count; i++)
	{
		if(nbits < 8 && src<end)
		{
			bitbuf |= (uint32_t)(*src++) << nbits;
			nbits += 8;
		}
		uint16_t ent = lut[bitbuf & 0xffu];
		int len = ent >> 9;
		if(nbits<(len ? len : 8)) return 0;
        if(len > 0)
		{
			bitbuf >>= len;
			nbits -= len;
			dst[i] = (uint8_t)(ent & 0xffu);
			continue;
		}
		bitbuf >>= 8;
		nbits -= 8;
		uint32_t node = ent & 0x1ffu;
		while(nodes[node].isParent == 1)
		{
			if(nbits == 0 && src==end) return 0;
            if(nbits == 0)
			{
				bitbuf = *src++;
				nbits = 8;
			}
			uint32_t bit = bitbuf & 1u;
			bitbuf >>= 1;
			nbits--;
			node = bit ? nodes[node].right : nodes[node].left;
		}
		dst[i] = (uint8_t)node;
	}
    return 1;
}

typedef struct CbgMtCtx
{
	const uint8_t* s;
	const uint32_t* offsets;
    const uint8_t* end;
	uint8_t* dstPix;
	uint32_t w;
	uint32_t h;
	uint32_t stripH;
	uint32_t bpp;
	uint32_t stride;
    int failed,nextStrip,stripCount;
} CbgMtCtx_t;

static void CbgMtStripWorker(int start, int end, void* arg)
{
	const CbgMtCtx_t* ctx = (const CbgMtCtx_t*)arg;
	CbgNode_t* nodes = (CbgNode_t*)BGI_Alloc(sizeof(CbgNode_t) * CBG_NODES);
	uint8_t* inter = NULL;
	uint32_t interCap = 0;
	uint32_t weights[256];

	// Strip complexity varies sharply between the face and empty canvas.
    (void)start;(void)end;
    for(;;) {
        int bi=__atomic_fetch_add(&((CbgMtCtx_t*)arg)->nextStrip,1,__ATOMIC_RELAXED);
        if(bi>=ctx->stripCount) break;
		uint32_t y0 = (uint32_t)bi * ctx->stripH;
		uint32_t curH = (ctx->h - y0 < ctx->stripH) ? (ctx->h - y0) : ctx->stripH;
		uint8_t* stripDst = ctx->dstPix + (size_t)y0 * ctx->stride;
		if(ctx->offsets[bi]>(uint32_t)(ctx->end-ctx->s)-4) {
            __atomic_store_n(&((CbgMtCtx_t*)arg)->failed,__LINE__,__ATOMIC_RELAXED); break;
        }
        const uint8_t* p=ctx->s+ctx->offsets[bi];
        uint32_t rleSize;
        memcpy(&rleSize,p,4); p+=4;
        if(!CbgReadWeights(weights,&p,ctx->end)) {
            __atomic_store_n(&((CbgMtCtx_t*)arg)->failed,__LINE__,__ATOMIC_RELAXED); break;
        }
        int root = CbgBuildTree(nodes, weights, 256);
		if(root < 0 || rleSize == 0)
		{
			memset(stripDst, 0, (size_t)curH * ctx->stride);
			continue;
		}
		if(rleSize>0x10000000u) {
            __atomic_store_n(&((CbgMtCtx_t*)arg)->failed,__LINE__,__ATOMIC_RELAXED);
            break;
        }
        if(rleSize > interCap)
		{
			BGI_Free(inter);
			interCap = rleSize;
			inter = (uint8_t*)BGI_Alloc(interCap);
		}
		if(!CbgMtHuffDecode(inter,p,nodes,(uint32_t)root,rleSize,ctx->end)) { __atomic_store_n(&((CbgMtCtx_t*)arg)->failed,__LINE__,__ATOMIC_RELAXED); break; }
		uint32_t expected=curH*ctx->stride;
        if(CbgUnrle(stripDst,inter,rleSize,expected)!=expected) {
            __atomic_store_n(&((CbgMtCtx_t*)arg)->failed,__LINE__,__ATOMIC_RELAXED);
            break;
        }
		// A zero-length literal followed by a single zero run has no deltas.
        if(rleSize>=2 && rleSize<=6 && !inter[0]) {
            unsigned k=1;
            while(k<rleSize && (inter[k]&128)) k++;
            if(k+1==rleSize) continue;
        }
        RawImageHeader_t stripHdr;
		memset(&stripHdr, 0, sizeof(stripHdr));
		stripHdr.width = (uint16_t)ctx->w;
		stripHdr.height = (uint16_t)curH;
		stripHdr.bpp = ctx->bpp;
		CbgUnfilter(stripDst, &stripHdr);
	}
	BGI_Free(inter);
	BGI_Free(nodes);
}

static uint32_t DecodeFailure(uint32_t code,uint32_t size,int line);
static uint32_t CbgMtDecode(const void* src, void* dst, uint32_t srcSize)
{
	const CbgMtHeader_t* mh = (const CbgMtHeader_t*)src;
	const uint8_t* s = (const uint8_t*)src;
	uint8_t* d = (uint8_t*)dst;
	uint32_t w = mh->width, h = mh->height;
	uint32_t bpp = mh->bpp & 0xffffu;
	uint32_t stripH = mh->stripHeight ? mh->stripHeight : h;
	if(!h || !stripH) return 0x80000004u;
    uint32_t nBlocks = 1+(h-1)/stripH;
    if(nBlocks>(srcSize-48)/4) return 0x80000004u;
	uint32_t ch = bpp >> 3;
	RawImageHeader_t* outHdr = (RawImageHeader_t*)d;

	if(w == 0 || h == 0 || ch == 0)
		return 0x80000004u;

	memset(outHdr, 0, sizeof(*outHdr));
	outHdr->width = (uint16_t)w;
	outHdr->height = (uint16_t)h;
	outHdr->bpp = bpp;

	CbgMtCtx_t ctx;
	ctx.failed=0;ctx.nextStrip=0;ctx.stripCount=(int)nBlocks;
    ctx.s = s; ctx.end=s+srcSize;
	ctx.offsets = (const uint32_t*)(s + 0x30);
	ctx.dstPix = d + 0x10;
	ctx.w = w;
	ctx.h = h;
	ctx.stripH = stripH;
	ctx.bpp = bpp;
	ctx.stride = w * ch;

#ifdef __SWITCH__
	if(nBlocks >= 3 && (uint64_t)w*h>=262144)
	{
		extern void OsSwitch_ParallelBands(int count, void (*fn)(int, int, void*), void* ctx);
		OsSwitch_ParallelBands((int)nBlocks, CbgMtStripWorker, &ctx);
	}
	else
#endif
	{
		CbgMtStripWorker(0, (int)nBlocks, &ctx);
	}
	return ctx.failed?DecodeFailure(0x80000004u,srcSize,ctx.failed):0;
}

#ifdef __SWITCH__
#include <stdlib.h>
extern uint32_t OS_TicksMs(void);
// Keep two expensive 32-bit CBG3 layers during short expression changes.
// Full packed bytes are the key. No references to mutable bitmap slots.
typedef struct {uint8_t *data; uint32_t size,tick;} LayerEntry;
static LayerEntry layers[2];
static unsigned char layerLock;

void Cbg_ExpireLayers(uint32_t now)
{
    if(__atomic_test_and_set(&layerLock,__ATOMIC_ACQUIRE)) return;
    for(int i=0;i<2;i++) if(layers[i].data && (int32_t)(now-layers[i].tick)>=12000) {
        free(layers[i].data); layers[i].data=NULL;
    }
    __atomic_clear(&layerLock,__ATOMIC_RELEASE);
}

static uint32_t DecodeLayer(const void* src, void* dst, uint32_t size)
{
    const CbgMtHeader_t *h=src;
    uint64_t bytes=16ull+4ull*h->width*h->height;
    if((h->bpp&65535)!=32 || size<1048576 || bytes<8388608 || bytes+size>16777216 ||
       __atomic_test_and_set(&layerLock,__ATOMIC_ACQUIRE))
        return CbgMtDecode(src,dst,size);
    uint32_t now=OS_TicksMs();
    for(int i=0;i<2;i++) {
        LayerEntry *e=&layers[i];
        if(e->data && e->size==size && !memcmp(e->data,src,size)) {
            memcpy(dst,e->data+size,(size_t)bytes);
            e->tick=now;
            __atomic_clear(&layerLock,__ATOMIC_RELEASE);
            return 0;
        }
    }
    __atomic_clear(&layerLock,__ATOMIC_RELEASE);
    uint32_t rc=CbgMtDecode(src,dst,size);
    if(rc || __atomic_test_and_set(&layerLock,__ATOMIC_ACQUIRE)) return rc;
    now=OS_TicksMs();
    int slot=!layers[0].data?0:!layers[1].data?1:(now-layers[1].tick>now-layers[0].tick);
    LayerEntry *e=&layers[slot];
    free(e->data);
    e->data=malloc(size+(size_t)bytes);
    if(e->data) {
        memcpy(e->data,src,size);
        memcpy(e->data+size,dst,(size_t)bytes);
        e->size=size; e->tick=now;
    }
    __atomic_clear(&layerLock,__ATOMIC_RELEASE);
    return 0;
}
#else
#define DecodeLayer CbgMtDecode
#endif

/* decode the CompressedBG file at src into dst (BGI_CbgOutSize(src) bytes:
 * RawImageHeader + pixels).  0 on success, 0x80000003 when the magic is
 * wrong, 0x80000004 when the checksum of the weight table fails. */
#include <stdio.h>
static uint32_t DecodeFailure(uint32_t code,uint32_t size,int line)
{
#ifdef __SWITCH__
    FILE* fp=fopen("sdmc:/bgi_loaderr.log","a");
    if(fp) {
        fprintf(fp,"cbg line=%d stored=%u rc=%08x\n",line,size,code);
        fclose(fp);
    }
#endif
    return code;
}

uint32_t BGI_CbgDecode(const void* src, void* dst, uint32_t srcSize)
{
	const CbgHeader_t* h = (const CbgHeader_t*)src;
	const uint8_t* s = (const uint8_t*)src;
	uint8_t* d = (uint8_t*)dst;
	uint8_t *table, *inter;
	uint32_t weights[256];
	CbgNode_t* nodes;
	int root;

	if(!src || !dst || srcSize<48 || !BGI_IsCbg(src))
        return DecodeFailure(0x80000003u,srcSize,__LINE__);
#ifdef __SWITCH__
	extern uint64_t OsSwitch_BootNowTick(void);
	extern void OsSwitch_BootProfAddCbg(uint64_t dt, uint64_t pixels);
	extern void OsSwitch_CpuBoostPulse(void);
	OsSwitch_CpuBoostPulse();
	uint64_t cbgT0 = OsSwitch_BootNowTick();
	uint32_t cbgW = 0, cbgH = 0;
	BGI_CbgGetInfo(src, &cbgW, &cbgH, NULL);
	uint64_t cbgPix = (uint64_t)cbgW * (uint64_t)cbgH;
#endif
	if(BGI_IsCbgMt(src))
	{
		uint32_t rc = DecodeLayer(src, dst, srcSize);
        if(rc) DecodeFailure(rc,srcSize,__LINE__);
#ifdef __SWITCH__
		OsSwitch_BootProfAddCbg(OsSwitch_BootNowTick() - cbgT0, cbgPix);
#endif
		return rc;
	}
	if(h->encLen>srcSize-48) return DecodeFailure(0x80000003u,srcSize,__LINE__);
    if(h->version == 2)
	{
		uint32_t rc = Cbg2_Decode(src, dst, srcSize);
#ifdef __SWITCH__
		OsSwitch_BootProfAddCbg(OsSwitch_BootNowTick() - cbgT0, cbgPix);
#endif
		return rc;
	}

	table = (uint8_t*)BGI_Alloc(h->encLen);
	memcpy(table, s + 0x30, h->encLen);
	CbgDecrypt(table, h->encLen, h->key);
	if(!CbgCheck(table, h->encLen, h->sum, h->xor))
	{
		BGI_Free(table);
		return DecodeFailure(0x80000004u,srcSize,__LINE__);
	}

	// the 16 bytes at file offset 0x10 (width .. unused1c) become the
	// in-memory image header
	memcpy(d, s + 0x10, 0x10);

	const uint8_t* cursor=table;
    if(!CbgReadWeights(weights,&cursor,table+h->encLen) || !h->interLen || h->interLen>0x10000000u) {
        BGI_Free(table); return DecodeFailure(0x80000004u,srcSize,__LINE__);
    }
	nodes = (CbgNode_t*)BGI_Alloc(sizeof(CbgNode_t) * CBG_NODES);
	root = CbgBuildTree(nodes, weights, 256);

	if(root < 0) { BGI_Free(nodes); BGI_Free(table); return DecodeFailure(0x80000004u,srcSize,__LINE__); }
    // the bit stream follows the weight table; it decodes to interLen bytes of
	// RLE data, which expand to the pixel rows
	inter = (uint8_t*)BGI_Alloc(h->interLen);
	#ifdef __SWITCH__
    extern int bgiTrace;
    extern void BgiReport(const char*);
    uint64_t h0=OsSwitch_BootNowTick();
#endif
    if(!CbgHuffDecode(inter,s+48+h->encLen,nodes,(uint32_t)root,h->interLen,s+srcSize)) { BGI_Free(inter); BGI_Free(nodes); BGI_Free(table); return DecodeFailure(0x80000004u,srcSize,__LINE__); }
	#ifdef __SWITCH__
    uint64_t h1=OsSwitch_BootNowTick();
#endif
    uint32_t expected=BGI_CbgOutSize(src)-16;
    if(CbgUnrle(d+16,inter,h->interLen,expected)!=expected) {
        BGI_Free(inter); BGI_Free(nodes); BGI_Free(table);
        return DecodeFailure(0x80000004u,srcSize,__LINE__);
    }
	BGI_Free(inter);
	BGI_Free(nodes);

	#ifdef __SWITCH__
    uint64_t h2=OsSwitch_BootNowTick();
#endif
    CbgUnfilter(d + 0x10, (const RawImageHeader_t*)d);
	BGI_Free(table);
#ifdef __SWITCH__
	if(bgiTrace && expected>=16777216u) {
        char msg[160];
        uint64_t h3=OsSwitch_BootNowTick();
        snprintf(msg,sizeof msg,"CBG1 %ux%u intermediate=%u ticks huff=%llu rle=%llu filter=%llu",
            cbgW,cbgH,h->interLen,(unsigned long long)(h1-h0),(unsigned long long)(h2-h1),(unsigned long long)(h3-h2));
        BgiReport(msg);
    }
    OsSwitch_BootProfAddCbg(OsSwitch_BootNowTick() - cbgT0, cbgPix);
#endif
	return 0;
}
