#include <stdlib.h>
/*
 * This file is part of OpenBGI (https://openbgi.net).
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * loadfile.c - the loader the engine reads its assets through, and the
 *              file queries of the scripts (inc/bgi/file.h)
 *
 * Everything the engine loads comes through LoadFile or one of its range
 * variants.  The search order: a loose file in the base directory; then
 * either a loose file in the alternative directory (no archive given) or
 * the archive in the base directory and then in the alternative
 * directory; when nothing is found the user is prompted for the disc and
 * the search starts over.  DSC-compressed and CompressedBG data is
 * decoded on the way, so the callers see the engine's own formats only.
 *
 * An archive argument of NULL (a null script pointer) means "a loose
 * file": the loose file is then also looked for in the alternative
 * directory.
 */
#include "bgi/file.h"
#include "bgi/codec.h"
#include "bgi/error.h"
#include "bgi/vm.h"
#include "bgi/sys.h"
#include "bgi/strutil.h"
#include "bgi/msg.h"
#include "bgi/engine.h"
#include "bgi/version.h"
#include "bgi/os.h"

/* Archive entry names are limited to 15 characters (the PackFile entry);
 * the builds with BURIKO ARC20 archives (1.573 on) allow 95.  A longer
 * name is a script error. */
static void CheckArcName(const char* name)
{
	int limit = gEngine->gen >= GEN_1_573 ? 0x5f : 15;
	char msg[0x100];
	if((int)strlen(name) > limit)
	{
		sprintf(msg, MSG_NAME_TOO_LONG, name, limit);
		ThrowScriptError(msg);
	}
}

// An archive entry into dst (NULL: its size only); the bytes, or an ARC_ERR_* code.
uint32_t Arc_Read(void* dst, const char* arcPath, const char* name)
{
	CheckArcName(name);
	return ArcMgr_Read(gArcMgr, dst, arcPath, name);
}

// A range of an archive entry (size 0: all of it); the bytes, or an ARC_ERR_* code.
static uint32_t Arc_ReadRange(void* dst, const char* arcPath, const char* name, uint32_t off, uint32_t size)
{
	CheckArcName(name);
	return ArcMgr_ReadRange(gArcMgr, dst, arcPath, name, off, size);
}

// 1 when the archive has the entry (0 also when the archive cannot be opened).
int Arc_Exists(const char* arcPath, const char* name)
{
	CheckArcName(name);
	return ArcMgr_Exists(gArcMgr, arcPath, name);
}

static uint32_t LoadFileDecoded(void* buf, const char* arc, const char* name);
static uint32_t GetFileSizeDecoded(const char* arc, const char* name);
static uint32_t DecodedLimit(void);

static void** gLoadGrowPtr = NULL;
static uint32_t gLoadGrowCap = 0;

uint32_t LoadFileCap(void** pBuf, uint32_t cap, const char* arc, const char* name)
{
	void** prevPtr = gLoadGrowPtr;
	uint32_t prevCap = gLoadGrowCap;
	uint32_t r;
	gLoadGrowPtr = pBuf;
	gLoadGrowCap = cap;
	BgiTryFrame_t frame;
    if(BGI_TRY(frame)) {
        r = LoadFile(pBuf ? *pBuf : NULL, arc, name);
        BGI_END_TRY(frame);
    } else {
        gLoadGrowPtr = prevPtr;
        gLoadGrowCap = prevCap;
        BGI_ThrowInt(frame.value);
    }
	gLoadGrowPtr = prevPtr;
	gLoadGrowCap = prevCap;
	return r;
}

/* Load a whole file into buf (which must be large enough: GetFileSize_
 * says how large), prompting for the disc until it is found, and decode
 * DSC / CompressedBG data in place - from 1.69 build 472 on through a
 * buffer of its own (LoadFileDecoded).  The bytes in buf.  Throws when the
 * file is missing and there is no disc to ask for, or the user aborts. */
static void LogLoadFail(const char* arc, const char* name, int r)
{
	static int s_loadFailLogs = 0;
	if(s_loadFailLogs >= 25 || !name)
		return;
	if(strstr(name, "BGIError.txt") || strstr(name, ".sud"))
		return;
	extern void OsSwitch_BootLog(const char* msg);
	char lbuf[160];
	snprintf(lbuf, sizeof(lbuf), "[LoadFail] arc=%s name=%s r=%d",
		arc ? arc : "(null)", name, r);
	OsSwitch_BootLog(lbuf);
	s_loadFailLogs++;
}

uint32_t LoadFile(void* buf, const char* arc, const char* name)
{
	uint32_t n;
	char msg[0x200];
	uint32_t* hdr = (uint32_t*)buf;

	if(gEngine->gen >= GEN_1_69_472)
	{
		n = LoadFileDecoded(buf, arc, name);
		if(n == 0 || n >= 0x80000000u)
			LogLoadFail(arc, name, (int)n);
		return n;
	}
	if(!buf) return GetFileSize_(arc,name);
    if(gLoadGrowPtr) {
        uint32_t stored=GetFileSizeFast(arc,name);
        if(stored>DecodedLimit() || stored>gLoadGrowCap) return 0;
    }
    hdr[0] = hdr[1] = hdr[2] = hdr[3] = 0; // so that the magic tests fail on an empty read
	n = ReadWholeFile(buf, gBaseDir, name);
	if(!arc)
	{
		while(!n)
		{
			n = ReadWholeFile(buf, gAltDir, name);
			if(n)
				break;
			sprintf(msg, MSG_FILE_NOT_FOUND, name);
			RetryPrompt(msg);
		}
	}
	else if(!n)
	{
		char path[0x104];
		if(name[0] == '.')
			return 0;
		PathJoin(path, gBaseDir, arc);
		n = Arc_Read(buf, path, name);
		while(n == ARC_ERR_OPEN || n == ARC_ERR_NOT_FOUND)
		{
			if(DriveReady(gAltDir))
			{
				PathJoin(path, gAltDir, arc);
				n = Arc_Read(buf, path, name);
			}
			if(n == ARC_ERR_OPEN || n == ARC_ERR_NOT_FOUND)
			{
				sprintf(msg, MSG_ARC_FILE_NOT_FOUND, arc, name);
				RetryPrompt(msg);
			}
		}
	}

	if(BGI_IsDsc(buf))
	{
		PixBuf_t tmp;
		uint8_t* out;
		uint32_t outSize = BGI_DscOutSize(buf);
		if(!outSize || outSize > DecodedLimit()) return 0;
        PixBuf_Ctor(&tmp);
		out = PixBuf_Alloc(&tmp, outSize);
		n = BGI_DscDecode(buf, out);
		if(gLoadGrowPtr && n > gLoadGrowCap && n <= DecodedLimit())
		{
			uint8_t* grown = (uint8_t*)BGI_Alloc(n);
			if(grown)
			{
				memcpy(grown, out, n);
				*gLoadGrowPtr = grown;
				gLoadGrowCap = n;
			}
		}
		else
			memcpy(buf, out, n);
		PixBuf_Dtor(&tmp);
	}
	else if(BGI_IsCbg(buf))
	{
		if(n<0x30) return 0;
        uint32_t w,h,bits;
        BGI_CbgGetInfo(buf,&w,&h,&bits);
        bits &= 65535;
        if(!w || !h || w>32768 || h>32768 || (bits!=8 && bits!=16 && bits!=24 && bits!=32)) return 0;
        uint32_t size = BGI_CbgOutSize(buf);
        if(16ull+(uint64_t)w*h*(bits/8)>DecodedLimit()) return 0;
		uint8_t* out = (uint8_t*)BGI_Alloc(size);
		if(BGI_CbgDecode(buf, out, n) == 0)
		{
			if(gLoadGrowPtr && size > gLoadGrowCap && size <= DecodedLimit())
			{
				uint8_t* grown = out;
				if(grown)
				{
					out = NULL;
					*gLoadGrowPtr = grown;
					gLoadGrowCap = size;
					n = size;
				}
			}
			else
			{
				memcpy(buf, out, size);
				n = size;
			}
		}
		BGI_Free(out); // a CompressedBG that does not decode is left as stored
	}
	return n;
}

/* "80 31" up to 1.69 build 444, "81 30" of 1.529 on: [off, off + size) of
 * a file as stored (no decoding, no prompt).  0 ok, 1 not found, 2 the
 * range reaches past the end, 3 the size exceeds the file, -1 short read. */
int LoadFileRange(void* buf, const char* arc, const char* name, uint32_t off, uint32_t size)
{
	int r = ReadFileEx(buf, NULL, gBaseDir, name, off, size);
	uint32_t a;
	char path[0x104];
	if(r != 1)
	{
		if(r != 0)
			LogLoadFail(arc, name, r);
		return r;
	}
	if(!arc)
	{
		r = ReadFileEx(buf, NULL, gAltDir, name, off, size);
		if(r != 0)
			LogLoadFail(arc, name, r);
		return r;
	}
	PathJoin(path, gBaseDir, arc);
	a = Arc_ReadRange(buf, path, name, off, size);
	if((a == ARC_ERR_OPEN || a == ARC_ERR_NOT_FOUND) && DriveReady(gAltDir))
	{
		PathJoin(path, gAltDir, arc);
		a = Arc_ReadRange(buf, path, name, off, size);
	}
	switch(a) // the archive codes mapped to those of ReadFileEx
	{
		case ARC_ERR_OPEN:
		case ARC_ERR_NOT_FOUND: r = 1; break;
		case ARC_ERR_RANGE: r = 2; break;
		case ARC_ERR_OFFSET: r = 3; break;
		default: r = 0; break;
	}
	if(r != 0)
		LogLoadFail(arc, name, r);
	return r;
}

/* ---- the decoded readers of 1.69 build 472 on ----
 *
 * From 1.69 build 472 the loader reads a file as stored into a buffer of
 * its own and hands the caller the decoded data only: LoadFile, the file
 * size query and "80 31" go through these. */

#define LOAD_ERR_DECODE    0x80000050u // the archive entry cannot be read whole, or its data does not decode
#define LOAD_ERR_TOO_LARGE 0x80000060u // the entry, as stored or as a decoded DSC stream, exceeds DecodedLimit()

// the largest file the decoded readers take, as stored and as a decoded DSC stream
static uint32_t DecodedLimit(void)
{
	return 0x10000000u; // 256 MB: safely accommodates 5K+ animation sheets while blocking corrupt headers
}

// n bytes for a file as stored, with a zeroed tail so that the header tests never read past the data
static uint8_t* RawAlloc(uint32_t n)
{
	uint8_t* raw = (uint8_t*)BGI_Alloc((size_t)n + 0x30);
	memset(raw + n, 0, 0x30);
	return raw;
}

/* A range of the decoded form of `src` (srcSize bytes as stored) into
 * dst, its size into *out (when not NULL); off = size = 0 asks for
 * everything, dst NULL for the size only.  A whole CompressedBG is decoded
 * straight into dst.  The decoded size of a CompressedBG counts 4 bytes a
 * pixel for a 24-bit picture: the original decoders widen those pixels to
 * 32 bits, this one keeps 3 bytes, so the end of that size is not written.
 * 0 ok, 2 the range reaches past the end, 3 a zero or too large size, 5
 * the data does not decode, 6 a DSC stream that decodes to more than the
 * limit. */
static int DecodeRange(void* dst, const uint8_t* src, uint32_t srcSize, uint32_t off, uint32_t size, uint32_t* out)
{
	uint8_t* tmp = NULL;
	const uint8_t* data = src;
	uint32_t total = srcSize;
	int direct = 0, r;
	if(BGI_IsDsc(src))
	{
		total = BGI_DscOutSize(src);
		if(total > DecodedLimit())
			return 6;
		if(!dst && off == 0 && size == 0)
		{
			if(out) *out = total;
			return 0;
		}
		tmp = (uint8_t*)BGI_Alloc(total);
		if(BGI_DscDecode(src, tmp) != total)
		{
			BGI_Free(tmp);
			return 5;
		}
		data = tmp;
	}
	else if(BGI_IsCbg(src))
	{
		uint32_t cw = 0, ch = 0, bpp = 0;
		if(srcSize<0x30) return 5;
        BGI_CbgGetInfo(src, &cw, &ch, &bpp);
		bpp &= 0xffffu;
        if(!cw || !ch || cw>32768 || ch>32768 || (bpp!=8 && bpp!=16 && bpp!=24 && bpp!=32)) return 6;
        if(BGI_IsCbgMt(src)) {
            const CbgMtHeader_t* mt=(const CbgMtHeader_t*)src;
            uint32_t rows=mt->stripHeight ? mt->stripHeight : ch;
            uint32_t count=1+(ch-1)/rows;
            if(count>(srcSize-48)/4) return 5;
            const uint32_t* offsets=(const uint32_t*)(src+48);
            for(uint32_t i=0;i<count;i++)
                if(offsets[i]>srcSize-4 || offsets[i]<48+count*4) return 5;
        } else {
            const CbgHeader_t* header=(const CbgHeader_t*)src;
            if(header->version!=2 && (header->encLen>srcSize-48 || header->interLen>DecodedLimit())) return 5;
        }
		uint64_t total64 = 0x10ull + (uint64_t)cw * (uint64_t)ch * (bpp == 24 ? 4ull : (uint64_t)(bpp >> 3));
		uint8_t* to;
		if(total64 == 0x10ull || total64 > DecodedLimit())
			return 6;
		total = (uint32_t)total64;
		if(!dst && off == 0 && size == 0)
		{
			if(out) *out = total;
			return 0;
		}
		if(dst && off == 0 && size == 0 && gLoadGrowPtr && total > gLoadGrowCap && total <= DecodedLimit())
		{
			void* grown = malloc((size_t)total+16);
            if(!grown) { BGI_Free(tmp); return 6; }
			if(grown)
			{
				dst = grown;
				*gLoadGrowPtr = grown;
				gLoadGrowCap = total;
			}
		}
		direct = dst && off == 0 && size == 0;
		to = direct ? (uint8_t*)dst : (tmp = (uint8_t*)BGI_Calloc(total));
		if(BGI_CbgDecode(src, to, srcSize) != 0)
		{
			BGI_Free(tmp);
			return 5;
		}
		data = to;
	}
	if(off == 0 && size == 0)
	{
		size = total;
		if(dst && gLoadGrowPtr && total > gLoadGrowCap && total <= DecodedLimit())
		{
			void* grown = malloc((size_t)total+16);
            if(!grown) { BGI_Free(tmp); return 6; }
			if(grown)
			{
				dst = grown;
				*gLoadGrowPtr = grown;
				gLoadGrowCap = total;
			}
		}
	}
	if(size == 0 || size > total)
		r = 3;
	else if(off > total - size)
		r = 2;
	else
	{
		if(dst && !direct)
			memcpy(dst, data + off, size);
		if(out)
			*out = size;
		r = 0;
	}
	BGI_Free(tmp);
	return r;
}

/* one loose file, read whole and decoded for the range; 1 when it cannot
 * be opened, 5 when it cannot be read whole, 6 when it is larger than
 * the limit as stored, else the codes of DecodeRange */
static int LoadLooseDecoded(void* buf, const char* path, uint32_t off, uint32_t size, uint32_t* out)
{
	File_t f;
	uint32_t total;
	uint8_t* raw;
	int r;
	File_Ctor(&f);
	if(!DriveReady(path) || !File_OpenRead(&f, path))
	{
		File_Dtor(&f);
		return 1;
	}
	total = File_Size(&f);
	if(total > DecodedLimit())
		r = 6;
	else
	{
		raw = RawAlloc(total);
		if(File_Read(&f, raw, total) != total)
			r = 5;
		else
			r = DecodeRange(buf, raw, total, off, size, out);
		BGI_Free(raw);
	}
	File_Close(&f);
	File_Dtor(&f);
	return r;
}

// the loose file of a directory, resolved as ReadFileEx does (absolute name, dir + name, the search list)
static int LoadDirDecoded(void* buf, const char* dir, const char* name, uint32_t off, uint32_t size, uint32_t* out)
{
	char path[0x104];
	int r;
	if(name[0] == '\\' || name[1] == ':')
		return LoadLooseDecoded(buf, name, off, size, out);
	sprintf(path, "%s%s", dir, name);
	r = LoadLooseDecoded(buf, path, off, size, out);
	if(gFileSearchOn)
	{
		SearchNode_t* n;
		for(n = gSearchList; n && r == 1; n = n->next)
		{
			sprintf(path, "%s%s\\%s", dir, n->name, name);
			r = LoadLooseDecoded(buf, path, off, size, out);
		}
	}
	return r;
}

// the decoded size of the loose file of a directory read into buf (NULL: the size only); 0 when it is missing or does not load
static uint32_t LoadDirWhole(void* buf, const char* dir, const char* name)
{
	uint32_t n = 0;
	return LoadDirDecoded(buf, dir, name, 0, 0, &n) == 0 ? n : 0;
}

/* An archive entry, read whole and decoded for the range (dst NULL: the
 * size only): the bytes of the range, or ARC_ERR_NOT_FOUND - also when the
 * archive cannot be opened, the original does not tell the two apart
 * here -, ARC_ERR_RANGE, ARC_ERR_OFFSET, LOAD_ERR_DECODE or
 * LOAD_ERR_TOO_LARGE. */
static uint32_t ArcReadDecoded(void* dst, const char* path, const char* name, uint32_t off, uint32_t size)
{
	static const uint32_t kCodes[7] = {0, 0, ARC_ERR_RANGE, ARC_ERR_OFFSET, 0, LOAD_ERR_DECODE, LOAD_ERR_TOO_LARGE};
	uint32_t n, out = 0;
	uint8_t* raw;
	int r;
	CheckArcName(name);
	n = ArcMgr_SizeOf(gArcMgr, path, name);
	if(n >= 0x80000000u)
		return ARC_ERR_NOT_FOUND;
	if(n > DecodedLimit())
		return LOAD_ERR_TOO_LARGE;
	raw = RawAlloc(n);
	r = ArcMgr_Read(gArcMgr, raw, path, name) == n ? DecodeRange(dst, raw, n, off, size, &out) : 5;
	BGI_Free(raw);
	return r == 0 ? out : kCodes[r];
}

/* LoadFile of 1.69 build 472 on: searched for in the same order, but
 * read through the decoded readers, so that buf receives the decoded data
 * only (GetFileSize_ gives its size).  A file that does not decode, or
 * that exceeds the limit, loads as 0 bytes; as a loose file it counts as
 * missing.  (The original also clears the first 16 bytes of buf first,
 * which nothing reads any more; buf may be smaller.) */
static uint32_t LoadFileDecoded(void* buf, const char* arc, const char* name)
{
	uint32_t n;
	char msg[0x200], path[0x104];

	n = LoadDirWhole(buf, gBaseDir, name);
	if(!arc)
	{
		while(!n)
		{
			n = LoadDirWhole(buf, gAltDir, name);
			if(n)
				break;
			sprintf(msg, MSG_FILE_NOT_FOUND, name);
			RetryPrompt(msg);
		}
		return n;
	}
	if(n)
		return n;
	if(name[0] == '.')
		return 0;
	PathJoin(path, gBaseDir, arc);
	n = ArcReadDecoded(buf, path, name, 0, 0);
	while(n == ARC_ERR_OPEN || n == ARC_ERR_NOT_FOUND)
	{
		if(DriveReady(gAltDir))
		{
			PathJoin(path, gAltDir, arc);
			n = ArcReadDecoded(buf, path, name, 0, 0);
		}
		if(n == ARC_ERR_OPEN || n == ARC_ERR_NOT_FOUND)
		{
			sprintf(msg, MSG_ARC_FILE_NOT_FOUND, arc, name);
			RetryPrompt(msg);
		}
	}
	return n >= 0x80000000u ? 0 : n;
}

/* GetFileSize_ of 1.69 build 472 on: the size LoadFile gives, found
 * through the same readers (without the disc prompt); 0 when the file is
 * not found or does not load.  For an archive entry the alternative
 * directory is never tried: the original tries it only on an archive
 * that cannot be opened, which its decoded reader does not report. */
static uint32_t GetFileSizeDecoded(const char* arc, const char* name)
{
	uint32_t n;
	char path[0x104];
	n = LoadDirWhole(NULL, gBaseDir, name);
	if(!arc)
	{
		if(!n)
			n = LoadDirWhole(NULL, gAltDir, name);
	}
	else if(!n)
	{
		PathJoin(path, gBaseDir, arc);
		n = ArcReadDecoded(NULL, path, name, 0, 0);
		if(n >= 0x80000000u)
			n = 0;
	}
	return n;
}

/* "80 31" of 1.69 build 472 on: a range of the decoded form of a file
 * (DSC / CompressedBG), looked for like LoadFile does but without the
 * disc prompt; the codes of DecodeRange, 1 when the file is not found, 5
 * also when the archive entry cannot be read whole, 6 when it is larger
 * than the limit as stored. */
int LoadFileRangeDecoded(void* buf, const char* arc, const char* name, uint32_t off, uint32_t size)
{
	uint32_t a;
	int r;
	char path[0x104];

	r = LoadDirDecoded(buf, gBaseDir, name, off, size, NULL);
	if(r != 1)
		return r;
	if(!arc)
		return LoadDirDecoded(buf, gAltDir, name, off, size, NULL);
	PathJoin(path, gBaseDir, arc);
	a = ArcReadDecoded(buf, path, name, off, size);
	if((a == ARC_ERR_OPEN || a == ARC_ERR_NOT_FOUND) && DriveReady(gAltDir))
	{
		PathJoin(path, gAltDir, arc);
		a = ArcReadDecoded(buf, path, name, off, size);
	}
	switch(a) // the reader's codes mapped to those of DecodeRange
	{
		case ARC_ERR_OPEN:
		case ARC_ERR_NOT_FOUND: return 1;
		case ARC_ERR_RANGE: return 2;
		case ARC_ERR_OFFSET: return 3;
		case LOAD_ERR_DECODE: return 5;
		case LOAD_ERR_TOO_LARGE: return 6;
		default: return 0;
	}
}

/* "81 3C" of 1.573 on: the archive file `name` of the base directory -
 * or, when that is not one, of the alternative directory - has its index
 * read again on its next use (ArcMgr_Reset); the configuration windows
 * call it after replacing or deleting a theme archive.  0 when the
 * archive was found, 1 when not. */
int ReloadArchive(const char* name)
{
	char path[0x104];
	uint32_t r;
	PathJoin(path, gBaseDir, name);
	r = ArcMgr_Reset(gArcMgr, path);
	if(r == ARC_ERR_OPEN && DriveReady(gAltDir))
	{
		PathJoin(path, gAltDir, name);
		r = ArcMgr_Reset(gArcMgr, path);
	}
	return r != 0;
}

/* "81 35" of 1.588 on: the size of a loose file (arc NULL) or of an
 * archive entry as stored, without reading the data (a loose copy in the
 * base directory wins over the archive entry; the alternative directory
 * is tried only when the base directory has no such archive); 0 when it
 * is not found. */
uint32_t GetFileSizeFast(const char* arc, const char* name)
{
	uint32_t n = 0;
	char path[0x104];
	if(!arc)
	{
		if(ReadFileEx(NULL, &n, gBaseDir, name, 0, 0) != 0 && DriveReady(gAltDir))
		{
			n = 0;
			ReadFileEx(NULL, &n, gAltDir, name, 0, 0);
		}
		return n;
	}
	if(ReadFileEx(NULL, &n, gBaseDir, name, 0, 0) == 0 && n)
		return n;
	PathJoin(path, gBaseDir, arc);
	n = Arc_Read(NULL, path, name);
	if(n == ARC_ERR_OPEN && DriveReady(gAltDir))
	{
		PathJoin(path, gAltDir, arc);
		n = Arc_Read(NULL, path, name);
	}
	return n >= 0x80000000u ? 0 : n;
}

/* "80 35": the size a file takes once loaded (the decoded size of a DSC
 * stream; a CompressedBG reports its stored size), found by reading it
 * into a 32 MB scratch buffer; 0 when it is not found.  The alternative
 * directory is tried only when the base directory has no such archive.
 * From 1.69 build 472 on: GetFileSizeDecoded. */
uint32_t GetFileSize_(const char* arc, const char* name)
{
	uint8_t* buf;
	uint32_t n;
	char path[0x104];
	if(gEngine->gen >= GEN_1_69_472)
		return GetFileSizeDecoded(arc, name);
	buf = (uint8_t*)BGI_Alloc(0x2000000);
	memset(buf, 0, 16); // so that the DSC magic test fails on an empty read
	n = ReadWholeFile(buf, gBaseDir, name);
	if(!arc)
	{
		if(!n)
			n = ReadWholeFile(buf, gAltDir, name);
	}
	else if(!n)
	{
		PathJoin(path, gBaseDir, arc);
		n = Arc_Read(buf, path, name);
		if(n == ARC_ERR_OPEN && DriveReady(gAltDir))
		{
			PathJoin(path, gAltDir, arc);
			n = Arc_Read(buf, path, name);
		}
		if(n == ARC_ERR_OPEN || n == ARC_ERR_NOT_FOUND)
			n = 0;
	}
	if(n && BGI_IsDsc(buf))
		n = BGI_DscOutSize(buf);
	BGI_Free(buf);
	return n;
}

// Whether dir + name (also through the search list) exists and is not a directory.
int Dir_Exists(const char* dir, const char* name)
{
	char path[0x104];
	uint32_t a;
	int r;
	SearchNode_t* n;
	if(!DriveReady(dir))
		return 0;
	sprintf(path, "%s%s", dir, name);
	a = OS_FileAttrs(path);
	r = ((~a) >> 4) & 1; // the attributes are valid and the directory bit is clear
	if(!gFileSearchOn)
		return r;
	for(n = gSearchList; n && !r; n = n->next)
	{
		if(!DriveReady(dir))
			continue;
		sprintf(path, "%s%s\\%s", dir, n->name, name);
		a = OS_FileAttrs(path);
		r = ((~a) >> 4) & 1;
	}
	return r;
}

// "80 34": whether a loose file or archive entry exists along the loader's search order.
int FileExists(const char* arc, const char* name)
{
	char path[0x104];
	int r = Dir_Exists(gBaseDir, name);
	if(!arc)
		return r ? r : Dir_Exists(gAltDir, name);
	if(r)
		return r;
	PathJoin(path, gBaseDir, arc);
	r = Arc_Exists(path, name);
	if(r)
		return r;
	if(!DriveReady(gAltDir))
		return 0;
	PathJoin(path, gAltDir, arc);
	return Arc_Exists(path, name);
}

// "90 F0": the full path of a loose file, in the base directory, else the alternative one; 1 when found.
int FindMoviePath(char* dst, const char* name)
{
	char path[0x104];
	PathJoin(path, gBaseDir, name);
	if(OS_FileAttrs(path) != OS_INVALID_ATTRS)
	{
		strcpy(dst, path);
		return 1;
	}
	if(!DriveReady(gAltDir))
		return 0;
	PathJoin(path, gAltDir, name);
	if(OS_FileAttrs(path) != OS_INVALID_ATTRS)
	{
		strcpy(dst, path);
		return 1;
	}
	return 0;
}

/* "80 3C": prompt (OK retries, Cancel asks whether to abort) until `name`
 * exists as a file in the base directory; 1 when it does, 0 when the user
 * gave up. */
int PromptForDisk(const char* name, const char* title, const char* msg)
{
	int found = 0;
	while(!found)
	{
		char path[0x104];
		uint32_t a;
		if(DriveReady(gBaseDir))
		{
			PathJoin(path, gBaseDir, name);
			a = OS_FileAttrs(path);
			if(a != OS_INVALID_ATTRS)
			{
				found = ((~a) >> 4) & 1; // a file, not a directory
				if(found)
					continue;
			}
		}
		if(MsgBox(msg, title, OS_MB_OKCANCEL | OS_MB_ICONINFO) == OS_IDCANCEL &&
			MsgBox(MSG_ASK_ABORT, title, OS_MB_YESNO | OS_MB_ICONQUESTION | OS_MB_DEFBUTTON2) == OS_IDYES)
			break;
	}
	return found;
}

/* "80 3B": the file dialog - open (mode 0) or save (mode 1) - with the
 * filter "<desc>(*.<ext>) *.<ext>", the default extension, a title and an
 * initial directory.  0 when a file was chosen (its path in `path`, 0x104
 * bytes), -1 when the dialog was cancelled, 4 for an unknown mode. */
int FileDialog(char* path, const char* desc, const char* ext, const char* title, const char* initialDir, int mode)
{
	char filter[0x100];
	int ok;
	memset(path, 0, 0x104);
	sprintf(filter, "%s(*.%s) *.%s", desc, ext, ext);
	if(mode != 0 && mode != 1)
		return 4;
	ok = OS_FileDialog(mode, path, 0x104, filter, ext, initialDir, title);
	return ok ? 0 : -1;
}

/* "81 38" (1.553 on): the file dialog - open (kind 0) or save (kind 1) -
 * with `count` description / pattern pairs, a title and an initial
 * directory (either may be NULL), the default extension that of the
 * chosen filter.  The clock stands still while it is up.  0 when a file
 * was chosen (its path in `path`, which is zeroed first: 0x30c bytes), -1
 * when the dialog was cancelled, 4 for an unknown kind, 7 when count is
 * below 1 (path untouched). */
int FileDialogN(char* path, int count, const char* const* descs, const char* const* pats, const char* title,
	const char* initialDir, int kind)
{
	int r = 4;
	if(count < 1)
		return 7;
	Clock_BoxBegin();
	memset(path, 0, 0x30c);
	if(kind == 0 || kind == 1)
		r = OS_FileDialogN(kind, path, 0x30c, descs, pats, count, "", initialDir, title) ? 0 : -1;
	Clock_BoxEnd();
	return r;
}

char gEmptyPath[8];

/* "80 24" / "80 25": the files matching `pattern`, their names (with
 * `prefix` in front when given) stored into out[] when out is not NULL,
 * at most `max`; sub-directories are entered when `recurse` is set, with
 * their name added to the prefix.  The count. */
int FindFiles(char** out, const char* pattern, int recurse, const char* prefix, int max)
{
	OsFindData_t fd;
	OsFind_t* h = OS_FindFirst(pattern, &fd);
	int count = 0;
	if(!h)
		return 0;
	do
	{
		if(fd.attrs & OS_ATTR_DIRECTORY)
		{
			char sub[0x208], subPrefix[0x104], filePart[0x104];
			char* slash;
			int n;
			if(!recurse || strcmp(fd.name, ".") == 0 || strcmp(fd.name, "..") == 0)
				continue;
			// the pattern with the directory inserted before its file part
			strcpy(sub, pattern);
			slash = strrchr(sub, '\\');
			if(slash)
			{
				strcpy(filePart, slash + 1);
				sprintf(slash + 1, "%s\\%s", fd.name, filePart);
			}
			else
			{
				sprintf(sub, "%s\\%s", fd.name, pattern);
			}
			if(prefix)
				sprintf(subPrefix, "%s%s\\", prefix, fd.name);
			else
				sprintf(subPrefix, "%s\\", fd.name);
			n = FindFiles(out, sub, 1, subPrefix, max - count);
			count += n;
			if(out)
				out += n;
		}
		else
		{
			if(out && count < max) // a max of 0 or less enumerates nothing (Yubisaki Connection's boot passes 0)
			{
				if(prefix)
					sprintf(*out, "%s%s", prefix, fd.name);
				else
					strcpy(*out, fd.name);
				out++;
			}
			count++;
		}
	} while(OS_FindNext(h, &fd) && (max < 0 || count < max)); // a negative max counts without a bound ("80 24")
	OS_FindClose(h);
	return count;
}
