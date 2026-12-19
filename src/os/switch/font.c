/*
 * This file is part of OpenBGI (https://openbgi.net).
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * font.c - FreeType2 Font Rasterizer & Switch SharedFont Integration for Nintendo Switch
 */
#include "switch_internal.h"

#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_SYNTHESIS_H
#include FT_OUTLINE_H
#include FT_SIZES_H
#include FT_SYNTHESIS_H
#include FT_TRUETYPE_TABLES_H

static FT_Library gFt = NULL;
static char gCustomFontPath[PATH_MAX] = {0};
static const void* gCustomFontMem = NULL;
static uint32_t gCustomFontMemSize = 0;

#ifdef __SWITCH__
static PlFontData gSharedFont;
static bool gSharedFontLoaded = false;
static PlFontData gSharedFontStd;
static bool gSharedFontStdLoaded = false;
#endif

struct OsFont
{
	FT_Face face;
	int height;
	int width;
	int bold;
	int italic;
	int ascent;
	int descent;
};

static bool FtInit(void)
{
	if(gFt)
		return true;
	if(FT_Init_FreeType(&gFt) != 0)
	{
		gFt = NULL;
		return false;
	}

#ifdef __SWITCH__
	Result rc = plInitialize(PlServiceType_User);
	if(R_SUCCEEDED(rc))
	{
		rc = plGetSharedFontByType(&gSharedFont, PlSharedFontType_ChineseSimplified);
		if(R_SUCCEEDED(rc))
		{
			gSharedFontLoaded = true;
		}
		if(R_SUCCEEDED(plGetSharedFontByType(&gSharedFontStd, PlSharedFontType_Standard)))
		{
			gSharedFontStdLoaded = true;
		}
		if(!gSharedFontLoaded && gSharedFontStdLoaded)
		{
			gSharedFont = gSharedFontStd;
			gSharedFontLoaded = true;
		}
	}
#endif

	OsSwitch_BootLog("[3/6] Font load");
	return true;
}

void OsSwitch_FontShutdown(void)
{
	if(gFt)
	{
		FT_Done_FreeType(gFt);
		gFt = NULL;
	}
#ifdef __SWITCH__
	if(gSharedFontLoaded)
	{
		plExit();
		gSharedFontLoaded = false;
	}
#endif
}

/* 探测字体文件路径 */
static bool ProbeFont(const char* path, char* out, size_t n)
{
	struct stat st;
	if(path && *path && stat(path, &st) == 0 && S_ISREG(st.st_mode))
	{
		snprintf(out, n, "%s", path);
		return true;
	}
	return false;
}

static bool ResolveFont(char* out, size_t n)
{
	if(gCustomFontPath[0] && ProbeFont(gCustomFontPath, out, n))
		return true;

	/* 依次探测 romfs 和 sdmc 中的常用字体名称 */
	static const char* candidates[] = {
		"romfs:/font.ttf",
		"romfs:/default.ttf",
		"sdmc:/switch/frelove/romfs/font.ttf",
		"romfs:/font.otf",
		"romfs:/msgothic.ttc",
		"sdmc:/switch/amairo_chocolate_2/font.ttf",
		"sdmc:/switch/openbgi/font.ttf",
		"sdmc:/switch/openbgi/default.ttf",
		NULL
	};

	for(int i = 0; candidates[i]; i++)
	{
		if(ProbeFont(candidates[i], out, n))
			return true;
	}

	return false;
}

int OS_FontAddFile(const char* path)
{
	if(!path || !*path)
		return 0;
	strncpy(gCustomFontPath, path, sizeof(gCustomFontPath) - 1);
	return 1;
}

int OS_FontAddMemory(const void* data, uint32_t size)
{
	if(!data || size == 0)
		return 0;
	gCustomFontMem = data;
	gCustomFontMemSize = size;
	return 1;
}

int OS_FontFaceExists(const char* face)
{
	BGI_UNUSED(face);
	return 1;
}

int OS_FontEnumFaces(char* buf, int charset, int* outBytes)
{
	static const char* const kFaces[] = {
		"\xe6\x80\x9d\xe6\xba\x90\xe9\xbb\x91\xe4\xbd\x93 Medium", // 思源黑体 Medium (UTF-8)
		"SourceHanSansSC-Medium",
		"System"
	};
	int bytes = 0;
	int count = (int)(sizeof(kFaces) / sizeof(kFaces[0]));
	int i;
	BGI_UNUSED(charset);
	if(buf)
		memset(buf, 0, 0x8000);
	for(i = 0; i < count; i++)
	{
		int len = (int)strlen(kFaces[i]) + 1;
		if(buf)
		{
			memcpy(buf + bytes, kFaces[i], (size_t)len);
		}
		bytes += len;
	}
	if(outBytes)
		*outBytes = 0x8000;
	return count;
}

static FT_Face gFallbackFace = NULL;

OsFont_t* OS_FontOpen(const char* face, int height, int width, int bold, int italic)
{
	char dbg[0x400];
	snprintf(dbg, sizeof dbg, "face='%s' h=%d w=%d bold=%d customMem=%p customPath='%s' shared=%d",
		face ? face : "(null)", height, width, bold, gCustomFontMem, gCustomFontPath, (int)gSharedFontLoaded);
	if(height <= 0 || !FtInit())
		return NULL;

	OsFont_t* f = (OsFont_t*)calloc(1, sizeof(*f));
	if(!f)
		return NULL;

	f->height = height;
	f->width = width > 0 ? width : (height / 2);
	f->bold = bold;
	f->italic = italic;

	char fontPath[PATH_MAX];
	FT_Error err = -1;
	fontPath[0] = 0;

	/* 1. 若有内存字体 */
	if(gCustomFontMem && gCustomFontMemSize > 0)
	{
		err = FT_New_Memory_Face(gFt, (const FT_Byte*)gCustomFontMem, (FT_Long)gCustomFontMemSize, 0, &f->face);
	}

	/* 2. 尝试从文件系统加载 */
	static FT_Face gCachedFace = NULL;
	if(err != 0 && gCachedFace)
	{
		f->face = gCachedFace;
		err = 0;
	}
	else if(err != 0 && ResolveFont(fontPath, sizeof(fontPath)))
	{
		err = FT_New_Face(gFt, fontPath, 0, &gCachedFace);
		if(err == 0)
		{
			f->face = gCachedFace;
			if(!gFallbackFace)
			{
				if(FT_New_Face(gFt, "romfs:/font_fallback.ttf", 0, &gFallbackFace) == 0)
				{
					if(FT_Select_Charmap(gFallbackFace, FT_ENCODING_UNICODE) != 0 && gFallbackFace->num_charmaps > 0)
						FT_Set_Charmap(gFallbackFace, gFallbackFace->charmaps[0]);
				}
			}
		}
	}

	/* 3. 在 Switch 上尝试加载系统共享字体 (简体中文字库优先，标准字库作回退) */
#ifdef __SWITCH__
	if(err != 0 && gSharedFontLoaded)
	{
		err = FT_New_Memory_Face(gFt, (const FT_Byte*)gSharedFont.address, (FT_Long)gSharedFont.size, 0, &f->face);
	}
	if(!gFallbackFace && gSharedFontStdLoaded)
	{
		if(FT_New_Memory_Face(gFt, (const FT_Byte*)gSharedFontStd.address, (FT_Long)gSharedFontStd.size, 0, &gFallbackFace) == 0)
		{
			if(FT_Select_Charmap(gFallbackFace, FT_ENCODING_UNICODE) != 0 && gFallbackFace->num_charmaps > 0)
				FT_Set_Charmap(gFallbackFace, gFallbackFace->charmaps[0]);
		}
	}
#endif

	if(err != 0 || !f->face)
	{
		FILE* df = fopen("sdmc:/switch/openbgi/fontdbg.txt", "w");
		if(df)
		{
			fprintf(df, "%s\nresolved='%s' ftErr=%d sharedLoaded=%d\n", dbg, fontPath, (int)err, (int)gSharedFontLoaded);
			fclose(df);
		}
		free(f);
		return NULL;
	}

	/* 选择 Unicode 字符映射表 */
	if(FT_Select_Charmap(f->face, FT_ENCODING_UNICODE) != 0 && f->face->num_charmaps > 0)
	{
		FT_Set_Charmap(f->face, f->face->charmaps[0]);
	}

	/* 设置像素尺寸 */
	FT_Set_Pixel_Sizes(f->face, 0, f->height);

	/* 计算基线 Ascent / Descent */
	TT_OS2* os2 = (TT_OS2*)FT_Get_Sfnt_Table(f->face, FT_SFNT_OS2);
	if(os2 && (os2->usWinAscent + os2->usWinDescent) > 0)
	{
		int cell = os2->usWinAscent + os2->usWinDescent;
		f->ascent = (int)((int64_t)f->height * os2->usWinAscent / cell);
		f->descent = f->height - f->ascent;
	}
	else
	{
		int cell = f->face->ascender - f->face->descender;
		if(cell > 0)
		{
			f->ascent = (int)((int64_t)f->height * f->face->ascender / cell);
			f->descent = f->height - f->ascent;
		}
		else
		{
			f->ascent = (f->height * 4) / 5;
			f->descent = f->height - f->ascent;
		}
	}

	{
		static bool s_fontLogged = false;
		if(!s_fontLogged)
		{
			s_fontLogged = true;
			OsSwitch_BootLog("[3/6] Font load");
		}
	}
	return f;
}

OsFont_t* OS_FontOpenMono(const char* face, int size, int bold)
{
	return OS_FontOpen(face, size, size / 2, bold, 0);
}

void OS_FontClose(OsFont_t* f)
{
	if(!f)
		return;
	/* 避免 FreeType2 2.13.3 在频繁开关 MonoFont 时触发 tt_glyphzone_done 堆释放崩溃 */
	f->face = NULL;
	free(f);
}

/* the code point of the character (`len` bytes) in the current text encoding:
 * UTF-8 first (1..4 bytes), falling back to GBK (CP936) when gOsTextGbk is set,
 * or Shift-JIS (CP932) otherwise */
static uint32_t OsSwitch_FontCodePoint(const char* s, int len)
{
	const uint8_t* u = (const uint8_t*)s;
	uint8_t b0 = u[0];
	if(b0 < 0x80)
		return b0;
	if(gOsTextGbk && !gOsTextUtf8 && len == 2 && b0 >= 0x81 && b0 <= 0xfe)
		return OsSwitch_GbkChar((uint16_t)((b0 << 8) | u[1]));
	if(len >= 2 && b0 >= 0xC2 && b0 <= 0xDF && (u[1] & 0xC0) == 0x80)
		return ((uint32_t)(b0 & 0x1F) << 6) | (uint32_t)(u[1] & 0x3F);
	if(len >= 3 && b0 >= 0xE0 && b0 <= 0xEF && (u[1] & 0xC0) == 0x80 && (u[2] & 0xC0) == 0x80)
		return ((uint32_t)(b0 & 0x0F) << 12) | ((uint32_t)(u[1] & 0x3F) << 6) | (uint32_t)(u[2] & 0x3F);
	if(len >= 4 && b0 >= 0xF0 && b0 <= 0xF4 && (u[1] & 0xC0) == 0x80 && (u[2] & 0xC0) == 0x80 && (u[3] & 0xC0) == 0x80)
		return ((uint32_t)(b0 & 0x07) << 18) | ((uint32_t)(u[1] & 0x3F) << 12) | ((uint32_t)(u[2] & 0x3F) << 6) | (uint32_t)(u[3] & 0x3F);
	if(gOsTextGbk)
	{
		if(len >= 2 && b0 >= 0x81 && b0 <= 0xfe)
			return OsSwitch_GbkChar((uint16_t)((b0 << 8) | u[1]));
		return b0;
	}
	if(len >= 2 && ((b0 >= 0x81 && b0 <= 0x9f) || (b0 >= 0xe0 && b0 <= 0xfc)))
		return OsSwitch_SjisChar((uint16_t)((b0 << 8) | u[1]));
	if(b0 >= 0xa1 && b0 <= 0xdf)
		return OsSwitch_SjisChar(b0);
	return b0;
}

/* 测量字符步进宽度 */
int OS_FontCharAdvance(OsFont_t* f, const char* sjis, int len)
{
	if(!f || !f->face || !sjis || len <= 0)
		return 0;

	FT_Set_Pixel_Sizes(f->face, 0, f->height);
	uint32_t cp = OsSwitch_FontCodePoint(sjis, len);
	{
#if 0
		static int s_fontHexLog = 0;
		if(s_fontHexLog < 15 && (unsigned char)sjis[0] >= 0x80)
		{
			s_fontHexLog++;
			FILE* df = fopen("sdmc:/font_hex.log", s_fontHexLog == 1 ? "w" : "a");
			if(df)
			{
				uint8_t u8[4] = {0};
				int ulen = 0;
				if(cp < 0x80) { u8[0] = (uint8_t)cp; ulen = 1; }
				else if(cp < 0x800) { u8[0] = 0xC0 | (cp >> 6); u8[1] = 0x80 | (cp & 0x3F); ulen = 2; }
				else if(cp < 0x10000) { u8[0] = 0xE0 | (cp >> 12); u8[1] = 0x80 | ((cp >> 6) & 0x3F); u8[2] = 0x80 | (cp & 0x3F); ulen = 3; }
				else { u8[0] = 0xF0 | (cp >> 18); u8[1] = 0x80 | ((cp >> 12) & 0x3F); u8[2] = 0x80 | ((cp >> 6) & 0x3F); u8[3] = 0x80 | (cp & 0x3F); ulen = 4; }
				fprintf(df, "[FontHex#%d] in=", s_fontHexLog);
				for(int i = 0; i < len && i < 8; i++)
					fprintf(df, "%02X ", (unsigned char)sjis[i]);
				fprintf(df, "-> cp=U+%04X utf8=", (unsigned)cp);
				for(int i = 0; i < ulen; i++)
					fprintf(df, "%02X ", u8[i]);
				fprintf(df, "\n");
				fclose(df);
			}
		}
#endif
	}
	FT_Face useFace = f->face;
	FT_UInt glyph_index = FT_Get_Char_Index(useFace, cp);
	if(glyph_index == 0 && gFallbackFace)
	{
		FT_UInt fb_idx = FT_Get_Char_Index(gFallbackFace, cp);
		if(fb_idx != 0)
		{
			useFace = gFallbackFace;
			glyph_index = fb_idx;
		}
	}
	if(glyph_index == 0)
	{
		/* 缺省宽度：半角/全角估算 */
		return (len == 1) ? f->width : (f->width * 2);
	}

	FT_Set_Pixel_Sizes(useFace, 0, f->height);
	if(FT_Load_Glyph(useFace, glyph_index, FT_LOAD_DEFAULT) == 0)
	{
		int adv = (int)(useFace->glyph->advance.x >> 6);
		return adv > 0 ? adv : ((len == 1) ? f->width : (f->width * 2));
	}

	return (len == 1) ? f->width : (f->width * 2);
}

/* 光栅化字符至 8-bit 单通道灰度缓冲 */
void OS_FontRender(OsFont_t* f, const char* sjis, int len, uint8_t* buf, int pitch, int w, int h)
{
	if(!f || !f->face || !sjis || len <= 0 || !buf || pitch <= 0 || w <= 0 || h <= 0)
		return;

	FT_Set_Pixel_Sizes(f->face, 0, f->height);
	uint32_t cp = OsSwitch_FontCodePoint(sjis, len);
	{
#if 0
		static int s_fontHexLog = 0;
		if(s_fontHexLog < 15 && (unsigned char)sjis[0] >= 0x80)
		{
			s_fontHexLog++;
			FILE* df = fopen("sdmc:/font_hex.log", s_fontHexLog == 1 ? "w" : "a");
			if(df)
			{
				uint8_t u8[4] = {0};
				int ulen = 0;
				if(cp < 0x80) { u8[0] = (uint8_t)cp; ulen = 1; }
				else if(cp < 0x800) { u8[0] = 0xC0 | (cp >> 6); u8[1] = 0x80 | (cp & 0x3F); ulen = 2; }
				else if(cp < 0x10000) { u8[0] = 0xE0 | (cp >> 12); u8[1] = 0x80 | ((cp >> 6) & 0x3F); u8[2] = 0x80 | (cp & 0x3F); ulen = 3; }
				else { u8[0] = 0xF0 | (cp >> 18); u8[1] = 0x80 | ((cp >> 12) & 0x3F); u8[2] = 0x80 | ((cp >> 6) & 0x3F); u8[3] = 0x80 | (cp & 0x3F); ulen = 4; }
				fprintf(df, "[FontHex#%d] in=", s_fontHexLog);
				for(int i = 0; i < len && i < 8; i++)
					fprintf(df, "%02X ", (unsigned char)sjis[i]);
				fprintf(df, "-> cp=U+%04X utf8=", (unsigned)cp);
				for(int i = 0; i < ulen; i++)
					fprintf(df, "%02X ", u8[i]);
				fprintf(df, "\n");
				fclose(df);
			}
		}
#endif
	}
	FT_Face useFace = f->face;
	FT_UInt glyph_index = FT_Get_Char_Index(useFace, cp);
	if(glyph_index == 0 && gFallbackFace)
	{
		FT_UInt fb_idx = FT_Get_Char_Index(gFallbackFace, cp);
		if(fb_idx != 0)
		{
			useFace = gFallbackFace;
			glyph_index = fb_idx;
		}
	}
	if(glyph_index == 0)
		return;

	FT_Set_Pixel_Sizes(useFace, 0, f->height);
	FT_Int32 load_flags = FT_LOAD_NO_BITMAP | FT_LOAD_TARGET_NORMAL;
	if(FT_Load_Glyph(useFace, glyph_index, load_flags) != 0)
		return;

	if(f->bold)
		FT_GlyphSlot_Embolden(useFace->glyph);
	if(FT_Render_Glyph(useFace->glyph, FT_RENDER_MODE_NORMAL) != 0)
		return;
	if(f->italic)
	{
		FT_GlyphSlot_Oblique(useFace->glyph);
	}

	FT_GlyphSlot slot = useFace->glyph;
	FT_Bitmap* bmp = &slot->bitmap;

	int x0 = slot->bitmap_left;
	int y0 = f->ascent - slot->bitmap_top;
	if(y0 + (int)bmp->rows > h)
		y0 = h - (int)bmp->rows;
	if(y0 < 0)
		y0 = 0;

	for(int r = 0; r < (int)bmp->rows; r++)
	{
		int dy = y0 + r;
		if(dy < 0 || dy >= h)
			continue;

		const uint8_t* srcRow = bmp->buffer + r * bmp->pitch;
		uint8_t* dstRow = buf + dy * pitch;

		for(int c = 0; c < (int)bmp->width; c++)
		{
			int dx = x0 + c;
			if(dx < 0 || dx >= w)
				continue;

			uint8_t val = srcRow[c];
			if(val > 0)
			{
				/* 叠加写入灰度/Coverage 值 */
				uint32_t blended = (uint32_t)dstRow[dx] + val;
				dstRow[dx] = blended > 255 ? 255 : (uint8_t)blended;
			}
		}
	}
}

/* 光栅化字符至 1-bit MSB-first 单色位图（供 MonoFont 使用） */
void OS_FontRenderMono(OsFont_t* f, const char* sjis, int len, uint8_t* bits, int pitch, int w, int h)
{
	if(!f || !f->face || !sjis || len <= 0 || !bits || pitch <= 0 || w <= 0 || h <= 0)
		return;

	FT_Set_Pixel_Sizes(f->face, 0, f->height);
	uint32_t cp = OsSwitch_FontCodePoint(sjis, len);
	{
#if 0
		static int s_fontHexLog = 0;
		if(s_fontHexLog < 15 && (unsigned char)sjis[0] >= 0x80)
		{
			s_fontHexLog++;
			FILE* df = fopen("sdmc:/font_hex.log", s_fontHexLog == 1 ? "w" : "a");
			if(df)
			{
				uint8_t u8[4] = {0};
				int ulen = 0;
				if(cp < 0x80) { u8[0] = (uint8_t)cp; ulen = 1; }
				else if(cp < 0x800) { u8[0] = 0xC0 | (cp >> 6); u8[1] = 0x80 | (cp & 0x3F); ulen = 2; }
				else if(cp < 0x10000) { u8[0] = 0xE0 | (cp >> 12); u8[1] = 0x80 | ((cp >> 6) & 0x3F); u8[2] = 0x80 | (cp & 0x3F); ulen = 3; }
				else { u8[0] = 0xF0 | (cp >> 18); u8[1] = 0x80 | ((cp >> 12) & 0x3F); u8[2] = 0x80 | ((cp >> 6) & 0x3F); u8[3] = 0x80 | (cp & 0x3F); ulen = 4; }
				fprintf(df, "[FontHex#%d] in=", s_fontHexLog);
				for(int i = 0; i < len && i < 8; i++)
					fprintf(df, "%02X ", (unsigned char)sjis[i]);
				fprintf(df, "-> cp=U+%04X utf8=", (unsigned)cp);
				for(int i = 0; i < ulen; i++)
					fprintf(df, "%02X ", u8[i]);
				fprintf(df, "\n");
				fclose(df);
			}
		}
#endif
	}
	FT_Face useFace = f->face;
	FT_UInt glyph_index = FT_Get_Char_Index(useFace, cp);
	if(glyph_index == 0 && gFallbackFace)
	{
		FT_UInt fb_idx = FT_Get_Char_Index(gFallbackFace, cp);
		if(fb_idx != 0)
		{
			useFace = gFallbackFace;
			glyph_index = fb_idx;
		}
	}
	if(glyph_index == 0)
		return;

	FT_Set_Pixel_Sizes(useFace, 0, f->height);
	FT_Int32 load_flags = FT_LOAD_NO_BITMAP | FT_LOAD_TARGET_NORMAL;
	if(FT_Load_Glyph(useFace, glyph_index, load_flags) != 0)
		return;

	FT_GlyphSlot_Embolden(useFace->glyph);
	if(FT_Render_Glyph(useFace->glyph, FT_RENDER_MODE_NORMAL) != 0)
		return;
	if(f->italic)
		FT_GlyphSlot_Oblique(f->face->glyph);

	FT_GlyphSlot slot = f->face->glyph;
	FT_Bitmap* bmp = &slot->bitmap;
	int x0 = slot->bitmap_left;
	int y0 = f->ascent - slot->bitmap_top;

	for(int r = 0; r < (int)bmp->rows; r++)
	{
		int dy = y0 + r;
		if(dy < 0 || dy >= h)
			continue;

		const uint8_t* srcRow = bmp->buffer + r * bmp->pitch;
		uint8_t* dstRow = bits + dy * pitch;

		for(int c = 0; c < (int)bmp->width; c++)
		{
			int dx = x0 + c;
			if(dx < 0 || dx >= w)
				continue;

			if(srcRow[c] >= 96)
			{
				int byteIdx = dx >> 3;
				if(byteIdx < pitch)
					dstRow[byteIdx] |= (uint8_t)(0x80u >> (dx & 7));
			}
		}
	}
}
