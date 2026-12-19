/*
 * This file is part of OpenBGI (https://openbgi.net).
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * files.c - File I/O, attributes, directory search and drives for Nintendo Switch
 */
#include "switch_internal.h"

struct OsFile
{
	FILE* f;
	char path[PATH_MAX];
	char tmpPath[PATH_MAX];
	int isWrite;
	int isAtomic;
};

#include <dirent.h>
#include <ctype.h>

static char** s_romfsNames = NULL;
static char** s_romfsExact = NULL;
static uint8_t* s_romfsIsDir = NULL;
static size_t s_romfsCount = 0;
static size_t s_romfsCap = 0;
static int s_romfsCached = 0;

static int RomfsCmp(const void* a, const void* b)
{
	return strcmp(*(const char* const*)a, *(const char* const*)b);
}

static int RomfsIdxCmp(const void* a, const void* b)
{
	size_t ia = *(const size_t*)a;
	size_t ib = *(const size_t*)b;
	return strcmp(s_romfsNames[ia], s_romfsNames[ib]);
}

static void RomfsAddEntry(const char* relExact, uint8_t isDir)
{
	if(s_romfsCount >= s_romfsCap)
	{
		size_t newCap = s_romfsCap ? s_romfsCap * 2 : 512;
		char** newNames = (char**)realloc(s_romfsNames, newCap * sizeof(char*));
		char** newExact = (char**)realloc(s_romfsExact, newCap * sizeof(char*));
		uint8_t* newDir = (uint8_t*)realloc(s_romfsIsDir, newCap * sizeof(uint8_t));
		/* A successful realloc invalidates the previous pointer even if a
           later allocation fails. Keep every successful allocation. */
        if(newNames) s_romfsNames = newNames;
        if(newExact) s_romfsExact = newExact;
        if(newDir) s_romfsIsDir = newDir;
        if(!newNames || !newExact || !newDir) return;
        s_romfsCap = newCap;
	}
	size_t len = strlen(relExact);
	char* low = (char*)malloc(len + 1);
	char* ex = (char*)malloc(len + 1);
	if(!low || !ex)
	{
		free(low);
		free(ex);
		return;
	}
	for(size_t i = 0; i <= len; i++)
	{
		low[i] = (char)tolower((unsigned char)relExact[i]);
		ex[i] = relExact[i];
	}
	s_romfsNames[s_romfsCount] = low;
	s_romfsExact[s_romfsCount] = ex;
	s_romfsIsDir[s_romfsCount] = isDir;
	s_romfsCount++;
}

static void ScanRomfsDir(const char* baseDir, const char* relPrefix)
{
	DIR* d = opendir(baseDir);
	if(!d) return;
	struct dirent* e;
	while((e = readdir(d)) != NULL)
	{
		if(e->d_name[0] == '.') continue;
		char relPath[512];
		char fullPath[512];
		if(relPrefix[0])
			snprintf(relPath, sizeof(relPath), "%s/%s", relPrefix, e->d_name);
		else
			snprintf(relPath, sizeof(relPath), "%s", e->d_name);
		snprintf(fullPath, sizeof(fullPath), "romfs:/%s", relPath);

		int isDir = 0;
#ifdef DT_DIR
		if(e->d_type == DT_DIR)
			isDir = 1;
		else if(e->d_type == DT_UNKNOWN)
#endif
		{
			struct stat st;
			if(stat(fullPath, &st) == 0 && S_ISDIR(st.st_mode))
				isDir = 1;
		}
		RomfsAddEntry(relPath, (uint8_t)isDir);
		if(isDir)
			ScanRomfsDir(fullPath, relPath);
	}
	closedir(d);
}

static void EnsureRomfsCache(void)
{
	if(s_romfsCached) return;
	s_romfsCached = 1;
	if(strncmp(gSwitch.exeDir, "romfs:/", 7) == 0)
	{
		ScanRomfsDir("romfs:/", "");
		if(s_romfsCount == 0)
			ScanRomfsDir("romfs:", "");
	}
	else if(gSwitch.exeDir[0])
	{
		char base[PATH_MAX];
		snprintf(base, sizeof(base), "%s", gSwitch.exeDir);
		size_t blen = strlen(base);
		if(blen > 1 && base[blen - 1] == '/')
			base[blen - 1] = '\0';
		ScanRomfsDir(base, "");
	}
	if(s_romfsCount > 1)
	{
		size_t* order = (size_t*)malloc(s_romfsCount * sizeof(size_t));
		char** tmpNames = (char**)malloc(s_romfsCount * sizeof(char*));
		char** tmpExact = (char**)malloc(s_romfsCount * sizeof(char*));
		uint8_t* tmpDir = (uint8_t*)malloc(s_romfsCount * sizeof(uint8_t));
		if(order && tmpNames && tmpExact && tmpDir)
		{
			for(size_t i = 0; i < s_romfsCount; i++)
				order[i] = i;
			qsort(order, s_romfsCount, sizeof(size_t), RomfsIdxCmp);
			for(size_t i = 0; i < s_romfsCount; i++)
			{
				size_t idx = order[i];
				tmpNames[i] = s_romfsNames[idx];
				tmpExact[i] = s_romfsExact[idx];
				tmpDir[i] = s_romfsIsDir[idx];
			}
			memcpy(s_romfsNames, tmpNames, s_romfsCount * sizeof(char*));
			memcpy(s_romfsExact, tmpExact, s_romfsCount * sizeof(char*));
			memcpy(s_romfsIsDir, tmpDir, s_romfsCount * sizeof(uint8_t));
		}
		free(order);
		free(tmpNames);
		free(tmpExact);
		free(tmpDir);
	}
}

static int RomfsFindIndex(const char* rel)
{
	if(!rel || !rel[0]) return -1;
	EnsureRomfsCache();
	if(!s_romfsNames || s_romfsCount == 0) return -1;
	while(*rel == '/' || *rel == '\\') rel++;
	if(!rel[0]) return -1;
	char low[256];
	size_t i = 0;
	for(; rel[i] && i < sizeof(low) - 1; i++)
		low[i] = (rel[i] == '\\') ? '/' : (char)tolower((unsigned char)rel[i]);
	low[i] = '\0';
	const char* key = low;
	char** found = (char**)bsearch(&key, s_romfsNames, s_romfsCount, sizeof(char*), RomfsCmp);
	if(found)
		return (int)(found - s_romfsNames);
	/* .arc 封包若带子目录前缀未命中，按纯文件名在缓存中兜底匹配 */
	const char* slash = strrchr(low, '/');
	if(slash && slash[1])
	{
		size_t blen = strlen(slash + 1);
		if(blen >= 4 && strcmp(slash + 1 + blen - 4, ".arc") == 0)
		{
			const char* bkey = slash + 1;
			found = (char**)bsearch(&bkey, s_romfsNames, s_romfsCount, sizeof(char*), RomfsCmp);
			if(found)
				return (int)(found - s_romfsNames);
		}
	}
	return -1;
}

int OsSwitch_RomfsLookup(const char* rel, char* outExact, size_t n)
{
	int idx = RomfsFindIndex(rel);
	if(idx < 0) return 0;
	if(outExact && n > 0)
		snprintf(outExact, n, "%s", s_romfsExact[idx]);
	return 1;
}

static char** s_sdmcNames = NULL;
static size_t s_sdmcCount = 0;
static int s_sdmcCached = 0;

extern void SwitchFileLock_Internal(void);
extern void SwitchFileUnlock_Internal(void);

static void EnsureSdmcCache(void)
{
	SwitchFileLock_Internal();
	if(s_sdmcCached) { SwitchFileUnlock_Internal(); return; }
	s_sdmcCached = 1;
	DIR* d = opendir(gSwitch.savesDir);
	if(!d) { SwitchFileUnlock_Internal(); return; }
	size_t cap = 256;
	s_sdmcNames = (char**)malloc(cap * sizeof(char*));
	if(!s_sdmcNames) { closedir(d); SwitchFileUnlock_Internal(); return; }
	struct dirent* e;
	while((e = readdir(d)) != NULL)
	{
		if(e->d_name[0] == '.') continue;
		if(s_sdmcCount >= cap)
		{
			cap *= 2;
			char** tmp = (char**)realloc(s_sdmcNames, cap * sizeof(char*));
			if(!tmp) break;
			s_sdmcNames = tmp;
		}
		size_t len = strlen(e->d_name);
		char* low = (char*)malloc(len + 1);
		if(!low) continue;
		for(size_t i = 0; i <= len; i++)
			low[i] = (char)tolower((unsigned char)e->d_name[i]);
		s_sdmcNames[s_sdmcCount++] = low;
	}
	closedir(d);
	if(s_sdmcCount > 1)
		qsort(s_sdmcNames, s_sdmcCount, sizeof(char*), RomfsCmp);
	SwitchFileUnlock_Internal();
}

void OsSwitch_InvalidateSdmcCache(void)
{
	SwitchFileLock_Internal();
	if(s_sdmcNames)
	{
		for(size_t i = 0; i < s_sdmcCount; i++)
			free(s_sdmcNames[i]);
		free(s_sdmcNames);
		s_sdmcNames = NULL;
	}
	s_sdmcCount = 0;
	s_sdmcCached = 0;
	SwitchFileUnlock_Internal();
}

void OsSwitch_RemoveSaveFile(const char* rel)
{
	if(!rel || !rel[0] || strstr(rel, ".."))
		return;
	char target[PATH_MAX];
	snprintf(target, sizeof(target), "%s/%s", gSwitch.savesDir, rel);
	remove(target);
	OsSwitch_InvalidateSdmcCache();
}

int OsSwitch_SdmcHas(const char* rel)
{
	if(!rel || !rel[0] || strchr(rel, '/')) return 0;
	SwitchFileLock_Internal();
	EnsureSdmcCache();
	if(!s_sdmcNames || s_sdmcCount == 0) { SwitchFileUnlock_Internal(); return 0; }
	char low[256];
	size_t i = 0;
	for(; rel[i] && i < sizeof(low) - 1; i++)
		low[i] = (char)tolower((unsigned char)rel[i]);
	low[i] = '\0';
	const char* key = low;
	int found = bsearch(&key, s_sdmcNames, s_sdmcCount, sizeof(char*), RomfsCmp) != NULL;
	SwitchFileUnlock_Internal();
	return found;
}

static int RomfsHasFile(const char* fpath)
{
	size_t savesLen = strlen(gSwitch.savesDir);
	if(savesLen > 0 && strncmp(fpath, gSwitch.savesDir, savesLen) == 0 && fpath[savesLen] == '/')
	{
		const char* name = fpath + savesLen + 1;
		if(!name[0] || strchr(name, '/')) return 1; /* 根目录或子目录存档直接放行给 stat/fopen */
		return OsSwitch_SdmcHas(name);
	}
	const char* name = NULL;
	if(strncmp(fpath, "romfs:/", 7) == 0)
	{
		name = fpath + 7;
	}
	else
	{
		size_t exeLen = strlen(gSwitch.exeDir);
		if(exeLen > 0 && strncmp(fpath, gSwitch.exeDir, exeLen) == 0)
			name = fpath + exeLen;
		else
			return 1;
	}
	if(!name[0]) return 1;
	EnsureRomfsCache();
	if(!s_romfsNames || s_romfsCount == 0) return 1;
	return RomfsFindIndex(name) >= 0;
}

OsFile_t* OS_FileOpenRead(const char* path)
{
#ifdef __SWITCH__
	extern uint64_t OsSwitch_BootNowTick(void);
	extern void OsSwitch_LoadProfAddT1(uint64_t dt, int hit);
	uint64_t t1Start = OsSwitch_BootNowTick();
#endif
	OsFile_t* f = (OsFile_t*)calloc(1, sizeof(*f));
	if(!f)
		return NULL;

	struct stat st;
	OsSwitch_Path(path, f->path, sizeof(f->path));

	if(strncmp(f->path, "romfs:/", 7) == 0 && f->path[7])
	{
		EnsureRomfsCache();
		if(s_romfsNames && s_romfsCount > 0)
		{
			int idx = RomfsFindIndex(f->path + 7);
			if(idx < 0 || (s_romfsIsDir && s_romfsIsDir[idx]))
			{
				free(f);
#ifdef __SWITCH__
				OsSwitch_LoadProfAddT1(OsSwitch_BootNowTick() - t1Start, 0);
#endif
				return NULL;
			}
		}
		else if(stat(f->path, &st) == 0 && S_ISDIR(st.st_mode))
		{
			free(f);
#ifdef __SWITCH__
			OsSwitch_LoadProfAddT1(OsSwitch_BootNowTick() - t1Start, 0);
#endif
			return NULL;
		}
	}
	else
	{
		if(!RomfsHasFile(f->path))
		{
			free(f);
#ifdef __SWITCH__
			OsSwitch_LoadProfAddT1(OsSwitch_BootNowTick() - t1Start, 0);
#endif
			return NULL;
		}

		/* 若打开的是目录，则视作打开失败 */
		if(stat(f->path, &st) == 0 && S_ISDIR(st.st_mode))
		{
			free(f);
#ifdef __SWITCH__
			OsSwitch_LoadProfAddT1(OsSwitch_BootNowTick() - t1Start, 0);
#endif
			return NULL;
		}
	}

	extern void SwitchFileLock_Internal(void);
	extern void SwitchFileUnlock_Internal(void);
	SwitchFileLock_Internal();
	f->f = fopen(f->path, "rb");
	if(!f->f)
	{
		SwitchFileUnlock_Internal();
		free(f);
#ifdef __SWITCH__
		OsSwitch_LoadProfAddT1(OsSwitch_BootNowTick() - t1Start, 0);
#endif
		return NULL;
	}
	/* .arc 归档高频 fseek 随机读取，使用 16 KB 缓冲避免每次 fseek 作废重读 256 KB */
	size_t plen = strlen(f->path);
	if(plen > 4 && strcasecmp(f->path + plen - 4, ".arc") == 0)
		setvbuf(f->f, NULL, _IOFBF, 16384);
	SwitchFileUnlock_Internal();
#ifdef __SWITCH__
	OsSwitch_LoadProfAddT1(OsSwitch_BootNowTick() - t1Start, 1);
#endif
	return f;
}

OsFile_t* OS_FileCreate(const char* path)
{
	OsFile_t* f = (OsFile_t*)calloc(1, sizeof(*f));
	if(!f)
		return NULL;

	/* 写入重定向至 sdmc saves 目录，并确保父目录存在 */
	OsSwitch_PathForWrite(path, f->path, sizeof(f->path));
	{
		char dir[PATH_MAX];
		snprintf(dir, sizeof(dir), "%s", f->path);
		char* slash = strrchr(dir, '/');
		if(slash && slash > dir)
		{
			*slash = '\0';
			extern void OsSwitch_EnsureDir(const char* p);
			OsSwitch_EnsureDir(dir);
		}
	}
	snprintf(f->tmpPath, sizeof(f->tmpPath), "%s.tmp", f->path);
	f->f = fopen(f->tmpPath, "w+b");
	if(!f->f)
	{
		free(f);
		return NULL;
	}
	f->isWrite = 1;
	f->isAtomic = 1;
	OsSwitch_InvalidateSdmcCache();
	return f;
}

OsFile_t* OS_FileOpenWrite(const char* path)
{
	OsFile_t* f = (OsFile_t*)calloc(1, sizeof(*f));
	if(!f)
		return NULL;

	OsSwitch_PathForWrite(path, f->path, sizeof(f->path));
	f->f = fopen(f->path, "r+b");
	if(!f->f && errno == ENOENT)
		f->f = fopen(f->path, "w+b");

	if(!f->f)
	{
		free(f);
		return NULL;
	}
	f->isWrite = 1;
	OsSwitch_InvalidateSdmcCache();
	return f;
}

#ifdef __SWITCH__
static RMutex gSwitchFileMutex;
static bool gSwitchFileMutexInit = false;
void SwitchFileLock_Internal(void)
{
	if(!gSwitchFileMutexInit)
	{
		rmutexInit(&gSwitchFileMutex);
		gSwitchFileMutexInit = true;
	}
	rmutexLock(&gSwitchFileMutex);
}
void SwitchFileUnlock_Internal(void)
{
	rmutexUnlock(&gSwitchFileMutex);
}
#define SwitchFileLock() SwitchFileLock_Internal()
#define SwitchFileUnlock() SwitchFileUnlock_Internal()
#else
void SwitchFileLock_Internal(void) {}
void SwitchFileUnlock_Internal(void) {}
#define SwitchFileLock()
#define SwitchFileUnlock()
#endif

void OS_FileClose(OsFile_t* f)
{
	if(!f)
		return;
	int needInvalidate = f->isWrite;
	int isAtomic = f->isAtomic;
	SwitchFileLock();
	if(f->f)
	{
		if(isAtomic)
			fflush(f->f);
		fclose(f->f);
		f->f = NULL;
	}
	if(isAtomic && f->tmpPath[0])
	{
		remove(f->path);
		rename(f->tmpPath, f->path);
	}
	SwitchFileUnlock();
	free(f);
	if(needInvalidate)
		OsSwitch_InvalidateSdmcCache();
}

uint32_t OS_FileRead(OsFile_t* f, void* buf, uint32_t n)
{
	if(!f || !f->f || !buf || n == 0)
		return 0;
	SwitchFileLock();
	size_t r = fread(buf, 1, n, f->f);
	SwitchFileUnlock();
	return (uint32_t)r;
}

uint32_t OS_FileWrite(OsFile_t* f, const void* buf, uint32_t n)
{
	if(!f || !f->f || !buf || n == 0)
		return 0;
	SwitchFileLock();
	size_t w = fwrite(buf, 1, n, f->f);
	SwitchFileUnlock();
	return (uint32_t)w;
}

int OS_FileSeek(OsFile_t* f, uint32_t pos)
{
	if(!f || !f->f)
		return 0;
	SwitchFileLock();
	int ok = fseek(f->f, (long)pos, SEEK_SET) == 0;
	SwitchFileUnlock();
	return ok;
}

uint32_t OS_FileSize(OsFile_t* f)
{
	if(!f || !f->f)
		return 0;
	struct stat st;
	if(stat(f->path, &st) == 0 && st.st_size > 0)
		return (uint32_t)st.st_size;
	if(fstat(fileno(f->f), &st) == 0 && st.st_size > 0)
		return (uint32_t)st.st_size;
	long cur = ftell(f->f);
	if(fseek(f->f, 0, SEEK_END) == 0)
	{
		long sz = ftell(f->f);
		fseek(f->f, cur, SEEK_SET);
		return (uint32_t)sz;
	}
	return 0;
}

/* Unix time to Windows FILETIME (100ns units since 1601-01-01) */
static void UnixToFileTime(time_t t, uint32_t* lo, uint32_t* hi)
{
	uint64_t ft = ((uint64_t)t + 11644473600ULL) * 10000000ULL;
	if(lo)
		*lo = (uint32_t)ft;
	if(hi)
		*hi = (uint32_t)(ft >> 32);
}

int OS_FileGetTime(OsFile_t* f, uint32_t* lo, uint32_t* hi)
{
	if(!f || !f->f)
		return 0;
	struct stat st;
	if(fstat(fileno(f->f), &st) != 0)
		return 0;
	UnixToFileTime(st.st_mtime, lo, hi);
	return 1;
}

int OS_FileSetTime(OsFile_t* f, uint32_t lo, uint32_t hi)
{
	BGI_UNUSED(f);
	BGI_UNUSED(lo);
	BGI_UNUSED(hi);
	return 1;
}

uint32_t OS_FileAttrs(const char* path)
{
	char p[PATH_MAX];
	struct stat st;
	OsSwitch_Path(path, p, sizeof(p));
	size_t savesLen = strlen(gSwitch.savesDir);
	int inSaves = (savesLen > 0 && strncmp(p, gSwitch.savesDir, savesLen) == 0 && p[savesLen] == '/');
	if(!inSaves && !RomfsHasFile(p))
	{
#if 0
		static int s_missLog = 0;
		if(s_missLog < 40)
		{
			FILE* fp = ((FILE*)0);
			if(fp)
			{
				fprintf(fp, "[FileAttrs-MISS] win=%s -> %s\n", path ? path : "(null)", p);
				fflush(fp);
				fclose(fp);
			}
			s_missLog++;
		}
#endif
		return OS_INVALID_ATTRS;
	}
	if(strncmp(p, "romfs:/", 7) == 0 && p[7])
	{
		int idx = RomfsFindIndex(p + 7);
		if(idx >= 0)
		{
			if(s_romfsIsDir && s_romfsIsDir[idx])
				return OS_ATTR_DIRECTORY;
			return OS_ATTR_NORMAL | OS_ATTR_READONLY;
		}
	}
	if(stat(p, &st) != 0)
		return OS_INVALID_ATTRS;

	uint32_t a = 0;
	if(S_ISDIR(st.st_mode))
		a |= OS_ATTR_DIRECTORY;
	if(!(st.st_mode & S_IWUSR))
		a |= OS_ATTR_READONLY;
	return a ? a : OS_ATTR_NORMAL;
}

int OS_FileSetAttrs(const char* path, uint32_t attrs)
{
	char p[PATH_MAX];
	struct stat st;
	OsSwitch_Path(path, p, sizeof(p));
	if(!RomfsHasFile(p))
		return OS_INVALID_ATTRS;
	if(stat(p, &st) != 0)
		return 0;
	if(attrs & OS_ATTR_READONLY)
		st.st_mode &= (mode_t) ~(S_IWUSR | S_IWGRP | S_IWOTH);
	else
		st.st_mode |= S_IWUSR;
	return chmod(p, st.st_mode) == 0;
}

int OS_FileDelete(const char* path)
{
	char p[PATH_MAX];
	OsSwitch_Path(path, p, sizeof(p));
	int ok = (unlink(p) == 0);
	if(ok) OsSwitch_InvalidateSdmcCache();
	return ok;
}

int OS_FileMove(const char* from, const char* to)
{
	char a[PATH_MAX], b[PATH_MAX];
	OsSwitch_Path(from, a, sizeof(a));
	OsSwitch_PathForWrite(to, b, sizeof(b));
	int ok = (rename(a, b) == 0);
	if(ok) OsSwitch_InvalidateSdmcCache();
	return ok;
}

int OS_FileCopy(const char* from, const char* to, int failIfExists)
{
	char a[PATH_MAX], b[PATH_MAX];
	char buf[0x10000];
	OsSwitch_Path(from, a, sizeof(a));
	OsSwitch_PathForWrite(to, b, sizeof(b));

	if(failIfExists && access(b, F_OK) == 0)
		return 0;

	FILE* in = fopen(a, "rb");
	if(!in)
		return 0;
	FILE* out = fopen(b, "wb");
	if(!out)
	{
		fclose(in);
		return 0;
	}

	size_t n;
	while((n = fread(buf, 1, sizeof(buf), in)) > 0)
	{
		fwrite(buf, 1, n, out);
	}
	fclose(in);
	fclose(out);
	OsSwitch_InvalidateSdmcCache();
	return 1;
}

int OS_DirCreate(const char* path)
{
	char p[PATH_MAX];
	OsSwitch_PathForWrite(path, p, sizeof(p));
	int ok = (mkdir(p, 0755) == 0);
	if(ok) OsSwitch_InvalidateSdmcCache();
	return ok;
}

int OS_DirRemove(const char* path)
{
	char p[PATH_MAX];
	OsSwitch_PathForWrite(path, p, sizeof(p));
	int ok = (rmdir(p) == 0);
	if(ok) OsSwitch_InvalidateSdmcCache();
	return ok;
}

/* 目录枚举 */
struct OsFind
{
	DIR* dir;
	char dirPath[PATH_MAX];
	char pattern[260];
};

static int FindFill(OsFind_t* h, OsFindData_t* out)
{
	struct dirent* e;
	while((e = readdir(h->dir)) != NULL)
	{
		if(!OsCommon_WildcardMatch(h->pattern, e->d_name))
			continue;

		char full[PATH_MAX];
		struct stat st;
		snprintf(full, sizeof(full), "%s/%s", h->dirPath, e->d_name);
		out->attrs = OS_ATTR_NORMAL;
		if(stat(full, &st) == 0)
		{
			out->attrs = 0;
			if(S_ISDIR(st.st_mode))
				out->attrs |= OS_ATTR_DIRECTORY;
			if(!(st.st_mode & S_IWUSR))
				out->attrs |= OS_ATTR_READONLY;
			if(!out->attrs)
				out->attrs = OS_ATTR_NORMAL;
		}

		/* 将匹配的文件名转为 Shift-JIS 填入 out->name */
		OsSwitch_UnicodeToSjis(0, NULL); // dummy check
		OS_Utf8ToSjis(e->d_name, out->name, sizeof(out->name));
		return 1;
	}
	return 0;
}

OsFind_t* OS_FindFirst(const char* pattern, OsFindData_t* out)
{
	OsFind_t* h = (OsFind_t*)calloc(1, sizeof(*h));
	if(!h)
		return NULL;

	char win[PATH_MAX], utfPat[260];
	const char* file = OsCommon_FilePart(pattern);
	size_t dirLen = (size_t)(file - pattern);
	if(dirLen >= sizeof(win))
		dirLen = sizeof(win) - 1;
	memcpy(win, pattern, dirLen);
	win[dirLen] = 0;

	if(dirLen == 0)
		strcpy(h->dirPath, gSwitch.exeDir);
	else
		OsSwitch_Path(win, h->dirPath, sizeof(h->dirPath));

	/* 去掉子目录路径尾随的 '/'（保留 "romfs:/" 根目录自身），避免 libnx opendir 失败 */
	size_t dpLen = strlen(h->dirPath);
	if(dpLen > 1 && h->dirPath[dpLen - 1] == '/' && strcmp(h->dirPath, "romfs:/") != 0)
		h->dirPath[dpLen - 1] = '\0';

	OsSwitch_SjisToUtf8(file, utfPat, sizeof(utfPat));
	snprintf(h->pattern, sizeof(h->pattern), "%s", utfPat);

	h->dir = opendir(h->dirPath);
	int ok = (h->dir != NULL) && FindFill(h, out);
	if(pattern && (strstr(pattern, "data06") || strstr(pattern, "Archive") || strstr(pattern, "archive")))
	{
		extern void OsSwitch_BootLog(const char* msg);
		static int s_findLogs = 0;
		if(s_findLogs < 10)
		{
			char lbuf[256];
			snprintf(lbuf, sizeof(lbuf), "[FindFirst] pat=%s dir=%s fpat=%s ok=%d",
				pattern, h->dirPath, h->pattern, ok);
			OsSwitch_BootLog(lbuf);
			s_findLogs++;
		}
	}
	if(!ok)
	{
		if(h->dir)
			closedir(h->dir);
		free(h);
		return NULL;
	}
	return h;
}

int OS_FindNext(OsFind_t* h, OsFindData_t* out)
{
	if(!h || !h->dir || !out)
		return 0;
	return FindFill(h, out);
}

void OS_FindClose(OsFind_t* h)
{
	if(!h)
		return;
	if(h->dir)
		closedir(h->dir);
	free(h);
}

/* 磁盘驱动器接口 */
uint32_t OS_DriveType(const char* root)
{
	if(!root)
		return OS_DRIVE_UNKNOWN;
	if((root[0] == 'C' || root[0] == 'c') && root[1] == ':')
		return OS_DRIVE_FIXED;
	return OS_DRIVE_NO_ROOT;
}

uint32_t OS_LogicalDrives(char* buf, uint32_t n)
{
	if(!buf || n < 4)
		return 0;
	/* 返回 "C:\" 格式的标准双 NUL 结尾驱动器字符串 */
	buf[0] = 'C';
	buf[1] = ':';
	buf[2] = '\\';
	buf[3] = '\0';
	if(n > 4)
		buf[4] = '\0';
	return 4;
}

int OS_VolumeReady(const char* root)
{
	BGI_UNUSED(root);
	return 1;
}

int OS_MediaPresent(char driveLetter)
{
	return (driveLetter == 'C' || driveLetter == 'c');
}
