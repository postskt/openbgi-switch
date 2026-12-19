/*
 * This file is part of OpenBGI (https://openbgi.net).
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * arc.c - PackFile / BURIKO ARC20 archives, the archive manager chain and
 *         the file cache; interface in file.h
 *
 * Three parts:
 *
 *   FileSet      one archive: its index (entry names, offsets and sizes,
 *                converted from either on-disk format into ArcEntry_t) and
 *                the virtual operations contains / arcNameFor / readRange /
 *                sizeOf / matches on it.
 *   ArcMgr_*     the archive manager.  The manager is itself a FileSet:
 *                gArcMgr is the first node of a chain, one node per archive
 *                path that was ever opened.  A request names the archive by
 *                path and walks the chain until a node "matches" it (an empty
 *                node adopts the path and loads its index on the way), then
 *                forwards to that node's virtual implementation.  A request
 *                for an archive that does not exist leaves an unloaded node
 *                at the end of the chain, where the next request reuses it.
 *   FileSetList  the subclass registered by "80 38": a pseudo archive name
 *                that stands for a list of archive files in the directory of
 *                the path that matched; the members are searched in order
 *                through a private FileSet chain.
 *   FileCache    the loader's optional LRU cache of whole files, keyed by
 *                archive and entry name (enabled by "90 03").
 *
 * All names and paths are Shift-JIS; the index and every lookup are
 * lower-cased so that matching is case-insensitive.
 */
#include "bgi/file.h"
#include <stdlib.h>
#include "bgi/strutil.h"
#include "bgi/os.h"
#ifdef __SWITCH__
#include <switch.h>
extern void OsSwitch_PerfAddIoTicks(uint64_t dt);
#endif

static int ArcEntry_Cmp(const void* a, const void* b)
{
	return strcmp(((const ArcEntry_t*)a)->name, ((const ArcEntry_t*)b)->name);
}

static const ArcEntry_t* FileSet_FindEntry(const FileSet_t* s, const char* name)
{
	ArcEntry_t key;
	if(!s->entries || s->count <= 0)
		return NULL;
	strncpy(key.name, name, sizeof(key.name) - 1);
	key.name[sizeof(key.name) - 1] = '\0';
	SjisStrLwr(key.name);
	return (const ArcEntry_t*)bsearch(&key, s->entries, (size_t)s->count, sizeof(ArcEntry_t), ArcEntry_Cmp);
}

static void FileSet_CloseCached(FileSet_t* s)
{
	if(s->cachedOpen)
	{
		File_Dtor(&s->cachedFile);
		s->cachedOpen = 0;
	}
#ifdef __SWITCH__
	if(s->fileLock)
	{
		BGI_Free(s->fileLock);
		s->fileLock = NULL;
	}
#endif
}

FileSet_t* gArcMgr; // the head of the archive manager chain

// -------------------------------------------------------------------------
// FileSet
// -------------------------------------------------------------------------

static const FileSetVtbl_t FileSet_Vtbl;

// the base-class part of the constructor, shared with FileSetList
static void FileSet_BaseCtor(FileSet_t* s)
{
	memset(s, 0, sizeof(FileSet_t));
	s->vt = &FileSet_Vtbl;
	s->loaded = 0;
	s->next = NULL;
	s->entries = NULL;
	File_Ctor(&s->cachedFile);
	s->cachedOpen = 0;
	s->fileLock = NULL;
}

FileSet_t* FileSet_New(void)
{
	FileSet_t* s = (FileSet_t*)BGI_Calloc(sizeof(FileSet_t));
	FileSet_BaseCtor(s);
	return s;
}

/* release the index and the rest of the chain: every following node is torn
 * down and then destroyed through its vtable, as in the original */
static void FileSet_BaseDtor(FileSet_t* s)
{
	s->loaded = 0;
	FileSet_CloseCached(s);
	if(s->next)
	{
		FileSet_BaseDtor(s->next); // (recursion in the original)
		if(s->next)
			s->next->vt->destroy(s->next);
		s->next = NULL;
	}
	BGI_Free(s->entries);
	s->entries = NULL;
}

// the virtual destructor: releases the node, its index and the chain after it
static void FileSet_Destroy(FileSet_t* s)
{
	s->vt = &FileSet_Vtbl;
	FileSet_BaseDtor(s);
	BGI_Free(s);
}

// destroy through the vtable (a FileSetList frees its list too); NULL is allowed
void FileSet_Delete(FileSet_t* s)
{
	if(s)
		s->vt->destroy(s);
}

// copy the archive name out
static void FileSet_CopyName(FileSet_t* s, char* dst)
{
	strcpy(dst, s->name);
}

/*
 * Read the archive index of the file at `path` into the node.  Returns 0,
 * ARC_ERR_INDEX_OPEN when the file cannot be opened or ARC_ERR_INDEX_MAGIC
 * when it is neither a PackFile nor an ARC20 archive.  Entry and archive
 * names are lower-cased so that later lookups are case-insensitive.  A node
 * that already holds an index returns 0 without reading.
 */
static uint32_t FileSet_LoadIndex(FileSet_t* s, const char* path)
{
	File_t f;
	uint8_t hdr[16];
	uint32_t r = 0;
	int i;

	if(s->loaded)
		return 0;
	File_Ctor(&f);
	if(!File_OpenRead(&f, path))
	{
		r = ARC_ERR_INDEX_OPEN;
	}
	else if(File_Read(&f, hdr, 16) != 16 || (memcmp(hdr, PACKFILE_MAGIC, 12) != 0 && memcmp(hdr, ARC20_MAGIC, 12) != 0))
	{
		r = ARC_ERR_INDEX_MAGIC;
		File_Close(&f);
	}
#ifdef __SWITCH__
	if(r != 0)
	{
		static int s_arcErrLog = 0;
		if(s_arcErrLog < 15)
		{
			FILE* fp = ((FILE*)0);
			if(fp)
			{
				fprintf(fp, "[Boot169] FileSet_LoadIndex failed r=0x%x path=%s\n", (unsigned)r, path ? path : "(null)");
				fflush(fp);
				fclose(fp);
				fp = NULL;
			}
			s_arcErrLog++;
		}
	}
#endif
	else
	{
		// the two index formats are converted to ArcEntry_t on loading; the
		// entry count follows the 12-byte magic
		int arc20 = memcmp(hdr, ARC20_MAGIC, 12) == 0;
		uint32_t recSize = arc20 ? 0x80 : 32;
		uint8_t* raw;
		memcpy(&s->count, hdr + 12, 4);
		// entry offsets count from the end of the index
		s->dataBase = (uint32_t)s->count * recSize + 16;
		raw = (uint8_t*)BGI_Alloc((size_t)s->count * recSize + 1);
		File_Read(&f, raw, (uint32_t)s->count * recSize);
		s->entries = (ArcEntry_t*)BGI_Calloc((size_t)(s->count ? s->count : 1) * sizeof(ArcEntry_t));
		for(i = 0; i < s->count; i++)
		{
			const uint8_t* rec = raw + (size_t)i * recSize;
			if(arc20)
			{
				memcpy(s->entries[i].name, rec, 0x60);
				// a name that fills all 0x60 bytes loses its last character
				s->entries[i].name[0x5f] = 0;
				memcpy(&s->entries[i].offset, rec + 0x60, 4);
				memcpy(&s->entries[i].size, rec + 0x64, 4);
			}
			else
			{
				memcpy(s->entries[i].name, rec, 16);
				s->entries[i].name[16] = 0;
				memcpy(&s->entries[i].offset, rec + 16, 4);
				memcpy(&s->entries[i].size, rec + 20, 4);
			}
			SjisStrLwr(s->entries[i].name);
		}
		BGI_Free(raw);
		if(s->count > 1)
			qsort(s->entries, (size_t)s->count, sizeof(ArcEntry_t), ArcEntry_Cmp);
		strcpy(s->name, path);
		SjisStrLwr(s->name);
		s->loaded = 1;
		File_Close(&f);
	}
	File_Dtor(&f);
	return r;
}

/* is this node the archive at `path`?  A node without an index adopts the
 * path (loads it) and matches when that succeeded - an empty node any
 * path, a node whose index was dropped ("81 3C") only its own; a loaded
 * node matches when the lower-cased paths are equal. */
static int FileSet_Matches(FileSet_t* s, const char* path)
{
	char buf[0x104];
	strcpy(buf, path);
	SjisStrLwr(buf);
	if(!s->loaded)
	{
		if(!(!s->name[0] || strcmp(buf, s->name) == 0))
			return 0;
#ifdef __SWITCH__
		extern uint64_t OsSwitch_BootNowTick(void);
		extern void OsSwitch_BootProfAddArc(uint64_t dt);
		uint64_t t0 = OsSwitch_BootNowTick();
		uint32_t rc = FileSet_LoadIndex(s, path);
		OsSwitch_BootProfAddArc(OsSwitch_BootNowTick() - t0);
		return rc == 0;
#else
		return FileSet_LoadIndex(s, path) == 0;
#endif
	}
	return strcmp(buf, s->name) == 0;
}

// 1 when the archive has an entry of that name (case-insensitive)
static int FileSet_Contains(FileSet_t* s, const char* name)
{
	return FileSet_FindEntry(s, name) != NULL;
}

// copies the archive name to dst (when given) if `name` exists; 1 when it does
static int FileSet_ArcNameFor(FileSet_t* s, char* dst, const char* name)
{
	if(s->vt->contains(s, name) && dst)
		strcpy(dst, s->name);
	return s->vt->contains(s, name);
}

/*
 * Read `size` bytes from offset `off` of the entry `name` into dst; size 0
 * means "the whole entry".  Returns the number of bytes read, or
 * ARC_ERR_NOT_FOUND (no such entry), ARC_ERR_OPEN (the archive file cannot
 * be opened), ARC_ERR_OFFSET (size larger than the entry) or ARC_ERR_RANGE
 * (off + size beyond the entry).  With dst == NULL nothing is read and the
 * size that would have been read is returned.
 */
static uint32_t FileSet_ReadRange(FileSet_t* s, void* dst, const char* name, uint32_t off, uint32_t size)
{
	uint32_t r;
	const ArcEntry_t* e = FileSet_FindEntry(s, name);
	if(!e)
		return ARC_ERR_NOT_FOUND;

	if(size == 0)
		size = e->size;
	if(size > e->size)
		return ARC_ERR_OFFSET;
	if(off + size > e->size)
		return ARC_ERR_RANGE;
	if(!dst)
		return size; // a size query (the 1.588+ loaders pass no buffer for one)

#ifdef __SWITCH__
	uint64_t io0 = armGetSystemTick();
	if(!s->fileLock)
	{
		Mutex* m = (Mutex*)BGI_Calloc(sizeof(Mutex));
		mutexInit(m);
		s->fileLock = m;
	}
	mutexLock((Mutex*)s->fileLock);
#endif
	if(!s->cachedOpen)
	{
		File_Ctor(&s->cachedFile);
		if(File_OpenRead(&s->cachedFile, s->name))
			s->cachedOpen = 1;
	}
	if(!s->cachedOpen)
	{
		r = ARC_ERR_OPEN;
	}
	else
	{
		File_Seek(&s->cachedFile, s->dataBase + e->offset + off);
		r = File_Read(&s->cachedFile, dst, size);
	}
#ifdef __SWITCH__
	mutexUnlock((Mutex*)s->fileLock);
	OsSwitch_PerfAddIoTicks(armGetSystemTick() - io0);
#endif
	return r;
}

// the stored size of the entry `name`, or ARC_ERR_NOT_FOUND
static uint32_t FileSet_SizeOf(FileSet_t* s, const char* name)
{
	const ArcEntry_t* e = FileSet_FindEntry(s, name);
	return e ? e->size : ARC_ERR_NOT_FOUND;
}

static FileSet_t* ArcMgr_NextNode(FileSet_t* s);

/* 1.573 on ("81 3C"): the node that is the archive `path` drops its index
 * - it keeps its place and its name and reads the index again on its next
 * use, so that a replaced or deleted archive is seen as it now is; the
 * rest of the chain stays.  0 when a node was (or became) the archive,
 * ARC_ERR_OPEN when none is.  As in the original, a dropped node that was
 * the last of the chain adopts no other archive afterwards, so the chain
 * grows again only once that archive is read again. */
static uint32_t FileSet_Reset(FileSet_t* s, const char* path)
{
	FileSet_t* n;
	if(s->vt->matches(s, path))
	{
		s->loaded = 0;
		FileSet_CloseCached(s);
		BGI_Free(s->entries);
		s->entries = NULL;
		return 0;
	}
	n = ArcMgr_NextNode(s);
	return n ? n->vt->reset(n, path) : ARC_ERR_OPEN;
}

static const FileSetVtbl_t FileSet_Vtbl = {
	FileSet_Destroy, FileSet_Contains, FileSet_ArcNameFor,
	FileSet_ReadRange, FileSet_SizeOf, FileSet_Matches, FileSet_Reset};

// -------------------------------------------------------------------------
// Archive manager chain
// -------------------------------------------------------------------------

/* the node after `s`, created on demand once `s` holds an index; NULL when
 * `s` is still empty (it will adopt the next path itself) */
static FileSet_t* ArcMgr_NextNode(FileSet_t* s)
{
	if(s->next)
		return s->next;
	if(!s->loaded)
		return NULL;
	s->next = FileSet_New();
	return s->next;
}

// 1 when the archive `arc` has an entry `name`; 0 when it has not or cannot be opened
#ifdef __SWITCH__
extern int OsSwitch_RomfsLookup(const char* rel, char* outExact, size_t n);

static int SwitchLooseRomfsPath(const char* name, char* outPath, size_t n)
{
	char exact[256];
	if(!name || !name[0])
		return 0;
	if(OsSwitch_RomfsLookup(name, exact, sizeof(exact)))
	{
		snprintf(outPath, n, "romfs:/%s", exact);
		return 1;
	}
	/* 强制纯小写直连 romfs:/ 兜底，绕过目录缓存遗漏 */
	const char* base = name;
	for(const char* p = name; *p; p++)
	{
		if(*p == '/' || *p == '\\' || *p == ':')
			base = p + 1;
	}
	if(!base[0])
		return 0;
	char low[256];
	size_t i = 0;
	for(; base[i] && i < sizeof(low) - 1; i++)
	{
		unsigned char c = (unsigned char)base[i];
		low[i] = (c >= 'A' && c <= 'Z') ? (char)(c + 32) : (char)c;
	}
	low[i] = '\0';
	snprintf(outPath, n, "romfs:/%s", low);
	FILE* fp = fopen(outPath, "rb");
	if(fp)
	{
		fclose(fp);
		return 1;
	}
	return 0;
}

static uint32_t SwitchLooseReadRange(const char* romfsPath, void* dst, uint32_t off, uint32_t size)
{
	FILE* fp = fopen(romfsPath, "rb");
	if(!fp)
		return ARC_ERR_NOT_FOUND;
	fseek(fp, 0, SEEK_END);
	long fsz = ftell(fp);
	if(fsz < 0)
	{
		fclose(fp);
		return ARC_ERR_NOT_FOUND;
	}
	if(dst && strstr(romfsPath, "prologue") != NULL)
	{
		static int s_scriptLog = 0;
		if(s_scriptLog < 5)
		{
			FILE* lf = ((FILE*)0);
			if(lf)
			{
				fprintf(lf, "[ScriptOpen] path=%s size=%ld\n", romfsPath, fsz);
				fflush(lf);
				fclose(lf);
			}
			s_scriptLog++;
		}
	}
	uint32_t total = (uint32_t)fsz;
	if(!dst)
	{
		fclose(fp);
		return total;
	}
	if(off > total)
	{
		fclose(fp);
		return ARC_ERR_OFFSET;
	}
	uint32_t toRead = (size == 0) ? (total - off) : size;
	if(off + toRead > total)
	{
		fclose(fp);
		return ARC_ERR_RANGE;
	}
	fseek(fp, (long)off, SEEK_SET);
	size_t got = fread(dst, 1, toRead, fp);
	fclose(fp);
	return (uint32_t)got;
}
#endif

static int Path_DirName(char* dst, const char* path);
static int Path_BaseName(char* dst, const char* path);

static int ArcMgr_TryFallbackXxx(FileSet_t* mgr, const char* arc)
{
	char base[0x104], dir[0x104], pat[0x208];
	char* x;
	if(!mgr || !arc)
		return 0;
	if(!Path_BaseName(base, arc))
		strcpy(base, arc);
	SjisStrLwr(base);
	x = strstr(base, "xxx");
	if(!x)
		return 0;

	if(Path_DirName(dir, arc) && dir[0])
		snprintf(pat, sizeof(pat), "%s\\%s", dir, base);
	else
		snprintf(pat, sizeof(pat), "%s", base);
	for(char* p = strstr(pat, "xxx"); p; p = strstr(p + 3, "xxx"))
		p[0] = p[1] = p[2] = '?';

	int max = 128;
	char** names = (char**)BGI_Alloc((size_t)(max + 1) * sizeof(char*));
	for(int i = 0; i < max; i++)
		names[i] = (char*)BGI_Alloc(0x104);
	names[max] = NULL;

	int found = FindFiles(names, pat, 0, NULL, max);
	int ok = 0;
	if(found > 0)
	{
		if(found > max)
			found = max;
		for(int i = 0; i < found; i++)
		{
			for(int j = i + 1; j < found; j++)
			{
				if(strcmp(names[i], names[j]) > 0)
				{
					char* tmp = names[i];
					names[i] = names[j];
					names[j] = tmp;
				}
			}
		}
		names[found] = NULL;
		ok = Sys_RegisterFilelist(base, names);
		if(!ok)
		{
			/* FileSetList already exists: merge any missing members into it */
			for(FileSet_t* cur = mgr; cur; cur = cur->next)
			{
				if(cur->list && strcmp(cur->name, base) == 0)
				{
					int oldCnt = cur->listCount;
					char** merged = (char**)BGI_Alloc((size_t)(oldCnt + found) * sizeof(char*));
					memcpy(merged, cur->list, (size_t)oldCnt * sizeof(char*));
					int newCnt = oldCnt;
					for(int i = 0; i < found; i++)
					{
						char low[0x104];
						strcpy(low, names[i]);
						SjisStrLwr(low);
						int dup = 0;
						for(int k = 0; k < newCnt; k++)
						{
							if(strcmp(merged[k], low) == 0)
							{
								dup = 1;
								break;
							}
						}
						if(!dup)
						{
							merged[newCnt++] = BGI_Strdup(low);
							ok = 1;
						}
					}
					if(ok)
					{
						BGI_Free(cur->list);
						cur->list = merged;
						cur->listCount = newCnt;
					}
					else
					{
						BGI_Free(merged);
					}
					break;
				}
			}
		}
	}
	for(int i = 0; i < max; i++)
		BGI_Free(names[i]);
	BGI_Free(names);
	return ok;
}

static int ArcMgr_ExistsInner(FileSet_t* mgr, const char* arc, const char* name)
{
	FileSet_t* n;
	if(mgr->vt->matches(mgr, arc))
		return mgr->vt->contains(mgr, name);
	n = ArcMgr_NextNode(mgr);
	return n ? ArcMgr_ExistsInner(n, arc, name) : 0;
}

int ArcMgr_Exists(FileSet_t* mgr, const char* arc, const char* name)
{
#ifdef __SWITCH__
	char loose[300];
	if(SwitchLooseRomfsPath(name, loose, sizeof(loose)))
		return 1;
#endif
	if(ArcMgr_ExistsInner(mgr, arc, name))
		return 1;
	if(ArcMgr_TryFallbackXxx(mgr, arc))
		return ArcMgr_ExistsInner(mgr, arc, name);
	return 0;
}

/* copy the lower-cased path of the archive file that holds `name` to dst
 * (for a list archive that is the member, not the list name); 1 when found.
 * With dst == NULL only the existence check is made. */
static int ArcMgr_ArcNameForInner(FileSet_t* mgr, char* dst, const char* arc, const char* name)
{
	FileSet_t* n;
	if(mgr->vt->matches(mgr, arc))
		return mgr->vt->arcNameFor(mgr, dst, name);
	n = ArcMgr_NextNode(mgr);
	return n ? ArcMgr_ArcNameForInner(n, dst, arc, name) : 0;
}

int ArcMgr_ArcNameFor(FileSet_t* mgr, char* dst, const char* arc, const char* name)
{
	if(!dst)
		return ArcMgr_Exists(mgr, arc, name);
	if(ArcMgr_ArcNameForInner(mgr, dst, arc, name))
		return 1;
	if(ArcMgr_TryFallbackXxx(mgr, arc))
		return ArcMgr_ArcNameForInner(mgr, dst, arc, name);
	return 0;
}

// read the whole entry; see ArcMgr_ReadRange for the result
uint32_t ArcMgr_Read(FileSet_t* mgr, void* dst, const char* arc, const char* name)
{
	return ArcMgr_ReadRange(mgr, dst, arc, name, 0, 0);
}

/* read a range of the entry `name` of the archive `arc` (size 0: the whole
 * entry; dst NULL: only report the size).  Returns the bytes read or one
 * of the ARC_ERR_* codes of FileSet_ReadRange; ARC_ERR_OPEN also when the
 * archive itself cannot be opened or is not an archive. */
static uint32_t ArcMgr_ReadRangeInner(FileSet_t* mgr, void* dst, const char* arc, const char* name, uint32_t off, uint32_t size)
{
	FileSet_t* n;
	if(mgr->vt->matches(mgr, arc))
		return mgr->vt->readRange(mgr, dst, name, off, size);
	n = ArcMgr_NextNode(mgr);
	return n ? ArcMgr_ReadRangeInner(n, dst, arc, name, off, size) : ARC_ERR_OPEN;
}

uint32_t ArcMgr_ReadRange(FileSet_t* mgr, void* dst, const char* arc, const char* name, uint32_t off, uint32_t size)
{
#ifdef __SWITCH__
	char loose[300];
	if(SwitchLooseRomfsPath(name, loose, sizeof(loose)))
		return SwitchLooseReadRange(loose, dst, off, size);
#endif
	uint32_t r = ArcMgr_ReadRangeInner(mgr, dst, arc, name, off, size);
	if((r == ARC_ERR_OPEN || r == ARC_ERR_NOT_FOUND) && ArcMgr_TryFallbackXxx(mgr, arc))
		r = ArcMgr_ReadRangeInner(mgr, dst, arc, name, off, size);
	return r;
}

/* the stored size of the entry; ARC_ERR_NOT_FOUND, or ARC_ERR_OPEN when the
 * archive cannot be opened */
static uint32_t ArcMgr_SizeOfInner(FileSet_t* mgr, const char* arc, const char* name)
{
	FileSet_t* n;
	if(mgr->vt->matches(mgr, arc))
		return mgr->vt->sizeOf(mgr, name);
	n = ArcMgr_NextNode(mgr);
	return n ? ArcMgr_SizeOfInner(n, arc, name) : ARC_ERR_OPEN;
}

uint32_t ArcMgr_SizeOf(FileSet_t* mgr, const char* arc, const char* name)
{
#ifdef __SWITCH__
	char loose[300];
	if(SwitchLooseRomfsPath(name, loose, sizeof(loose)))
		return SwitchLooseReadRange(loose, NULL, 0, 0);
#endif
	uint32_t r = ArcMgr_SizeOfInner(mgr, arc, name);
	if((r == ARC_ERR_OPEN || r == ARC_ERR_NOT_FOUND) && ArcMgr_TryFallbackXxx(mgr, arc))
		r = ArcMgr_SizeOfInner(mgr, arc, name);
	return r;
}

// "81 3C": see FileSet_Reset
uint32_t ArcMgr_Reset(FileSet_t* mgr, const char* arc)
{
	return mgr->vt->reset(mgr, arc);
}

/* append `other` to the chain unless a node of that name exists; returns 1
 * when appended (the chain owns `other` from then on), 0 when a node of the
 * same name is already there (`other` is not taken over) */
int ArcMgr_Register(FileSet_t* mgr, FileSet_t* other)
{
	char buf[0x104];
	FileSet_CopyName(other, buf);
	if(strcmp(buf, mgr->name) == 0)
		return 0;
	if(mgr->next)
		return ArcMgr_Register(mgr->next, other);
	mgr->next = other;
	return 1;
}

// -------------------------------------------------------------------------
// FileSetList: a name that stands for a list of archive files
// -------------------------------------------------------------------------

static const FileSetVtbl_t FileSetList_Vtbl;

// an empty list archive; FileSetList_SetName and FileSetList_SetList fill it
FileSet_t* FileSetList_New(void)
{
	FileSet_t* s = (FileSet_t*)BGI_Calloc(sizeof(FileSet_t));
	FileSet_BaseCtor(s);
	s->vt = &FileSetList_Vtbl;
	s->listCount = 0;
	s->list = NULL;
	s->inner = FileSet_New();
	return s;
}

// the virtual destructor: frees the member names, the private chain and the base part
static void FileSetList_Destroy(FileSet_t* s)
{
	int i;
	s->vt = &FileSetList_Vtbl;
	for(i = 0; i < s->listCount; i++)
		BGI_Free(s->list[i]);
	BGI_Free(s->list);
	if(s->inner)
		s->inner->vt->destroy(s->inner);
	s->vt = &FileSet_Vtbl;
	FileSet_BaseDtor(s);
	BGI_Free(s);
}

// the pseudo archive name the list answers to (lower-cased); 0 for NULL
int FileSetList_SetName(FileSet_t* s, const char* name)
{
	if(!name)
		return 0;
	strcpy(s->name, name);
	SjisStrLwr(s->name);
	s->loaded = 1;
	return 1;
}

/* the member archive file names, a NULL-terminated array that is copied
 * (lower-cased); 0 for NULL or an empty array */
int FileSetList_SetList(FileSet_t* s, char** names)
{
	int i;
	if(!names)
		return 0;
	s->listCount = 0;
	while(names[s->listCount])
		s->listCount++;
	if(s->listCount <= 0)
		return 0;
	BGI_Free(s->list);
	s->list = (char**)BGI_Alloc(sizeof(char*) * s->listCount);
	for(i = 0; names[i]; i++)
	{
		s->list[i] = BGI_Strdup(names[i]);
		SjisStrLwr(s->list[i]);
	}
	return 1;
}

// directory part of a path (without the separator); 0 when there is none
static int Path_DirName(char* dst, const char* path)
{
	char* p1;
	char* p2;
	char* p;
	strcpy(dst, path);
	p1 = strrchr(dst, '\\');
	p2 = strrchr(dst, '/');
	p = (p1 && p2) ? (p1 > p2 ? p1 : p2) : (p1 ? p1 : p2);
	if(!p)
		return 0;
	*p = 0;
	return 1;
}

// file-name part of a path; 0 when the path has no directory part
static int Path_BaseName(char* dst, const char* path)
{
	const char* p1 = strrchr(path, '\\');
	const char* p2 = strrchr(path, '/');
	const char* p = (p1 && p2) ? (p1 > p2 ? p1 : p2) : (p1 ? p1 : p2);
	if(!p)
		return 0;
	strcpy(dst, p + 1);
	return 1;
}

/* the list matches a path whose file name equals the list name (a bare name
 * without a directory never matches); the directory of that path becomes
 * the place where the members live */
static int FileSetList_Matches(FileSet_t* s, const char* path)
{
	char base[0x104];
	int m;
	if(!Path_BaseName(base, path))
		return 0;
	SjisStrLwr(base);
	m = strcmp(base, s->name) == 0;
	if(m)
	{
		Path_DirName(s->dir, path);
		SjisStrLwr(s->dir);
	}
	return m;
}

/* search the members in order; the path of the first one that has `name`
 * goes to dst (when given).  1 when found. */
static int FileSetList_ArcNameFor(FileSet_t* s, char* dst, const char* name)
{
	char path[0x104];
	int i;
	for(i = 0; i < s->listCount; i++)
	{
		sprintf(path, "%s\\%s", s->dir, s->list[i]);
		if(ArcMgr_Exists(s->inner, path, name))
		{
			if(dst)
				strcpy(dst, path);
			return 1;
		}
	}
	return 0;
}

// 1 when any member has the entry
static int FileSetList_Contains(FileSet_t* s, const char* name)
{
	return s->vt->arcNameFor(s, NULL, name);
}

/* read from the first member that has the file; a hard error of a member
 * (the range errors) is returned at once, a missing entry or archive moves
 * on to the next member.  Returns as ArcMgr_ReadRange does. */
static uint32_t FileSetList_ReadRange(FileSet_t* s, void* dst, const char* name, uint32_t off, uint32_t size)
{
	char path[0x104];
	uint32_t r = ARC_ERR_OPEN; // the result for an empty list (uninitialised in the original)
	int i;
	for(i = 0; i < s->listCount; i++)
	{
		sprintf(path, "%s\\%s", s->dir, s->list[i]);
		r = ArcMgr_ReadRange(s->inner, dst, path, name, off, size);
		if(r < 0x80000000u || r == ARC_ERR_RANGE || r == ARC_ERR_OFFSET)
			return r;
	}
	return r;
}

/* the size from the first member that has the file; otherwise the last
 * member's error code (0x80000000 for an empty list) */
static uint32_t FileSetList_SizeOf(FileSet_t* s, const char* name)
{
	char path[0x104];
	uint32_t r = 0x80000000u;
	int i;
	for(i = 0; i < s->listCount; i++)
	{
		sprintf(path, "%s\\%s", s->dir, s->list[i]);
		r = ArcMgr_SizeOf(s->inner, path, name);
		if(r < 0x80000000u)
			break;
	}
	return r;
}

/* "81 3C" for a list: a path whose file name is one of the members is
 * reset in the members' private chain; a path that is no member - or the
 * member's reset found nothing - goes on down the main chain.  A path
 * without a directory answers ARC_ERR_OPEN at once. */
static uint32_t FileSetList_Reset(FileSet_t* s, const char* path)
{
	char base[0x104];
	uint32_t r = ARC_ERR_OPEN;
	FileSet_t* n;
	int i;
	if(!Path_BaseName(base, path))
		return ARC_ERR_OPEN;
	SjisStrLwr(base);
	for(i = 0; i < s->listCount; i++)
		if(strcmp(base, s->list[i]) == 0)
		{
			r = s->inner->vt->reset(s->inner, path);
			if(r == 0)
				break;
		}
	if(r != ARC_ERR_OPEN)
		return r;
	n = ArcMgr_NextNode(s);
	return n ? n->vt->reset(n, path) : ARC_ERR_OPEN;
}

static const FileSetVtbl_t FileSetList_Vtbl = {
	FileSetList_Destroy, FileSetList_Contains, FileSetList_ArcNameFor,
	FileSetList_ReadRange, FileSetList_SizeOf, FileSetList_Matches, FileSetList_Reset};

/* "80 38": register the pseudo archive `name` that stands for the
 * NULL-terminated `list` of archive files.  1 when registered, 0 when the
 * name or the list is empty or a node of that name already exists (the new
 * object is destroyed again then). */
int Sys_RegisterFilelist(const char* name, char** list)
{
	FileSet_t* s = FileSetList_New();
	int ok = 0;
	if(FileSetList_SetName(s, name) && FileSetList_SetList(s, list))
		ok = ArcMgr_Register(gArcMgr, s);
	if(!ok)
		s->vt->destroy(s);
	return ok;
}

// -------------------------------------------------------------------------
// FileCache
// -------------------------------------------------------------------------

typedef struct CacheEntry // one cached file
{
	char* arc;               // archive path, NULL for a loose file
	char* name;              // entry / file name
	uint8_t* data;           // a copy of the file
	uint32_t size;           // bytes
	uint32_t time;           // last use (ms, OS_TicksMs)
	struct CacheEntry* next; // next entry; the list is kept most recently used first
} CacheEntry_t;

struct FileCache
{
	uint32_t capacity;  // bytes of file data the cache may hold
	uint32_t used;      // bytes held
	uint32_t half;      // capacity / 2: the largest file accepted
	CacheEntry_t* head; // most recently used entry first
};

FileCache_t* gFileCache; // the loader's cache, NULL until "90 03" creates it

// a cache that holds up to `capacity` bytes of file data
FileCache_t* FileCache_New(uint32_t capacity)
{
	FileCache_t* c = (FileCache_t*)BGI_Calloc(sizeof(FileCache_t));
	c->capacity = capacity;
	c->used = 0;
	c->half = capacity >> 1;
	c->head = NULL;
	return c;
}

// unlink and free one entry; 1 if found
static int FileCache_Remove(FileCache_t* c, CacheEntry_t* e)
{
	CacheEntry_t **link = &c->head, *n = c->head;
	while(n && n != e)
	{
		link = &n->next;
		n = n->next;
	}
	if(!n)
		return 0;
	*link = n->next;
	c->used -= n->size;
	BGI_Free(n->arc);
	BGI_Free(n->name);
	BGI_Free(n->data);
	BGI_Free(n);
	return 1;
}

// Hits and inserts move to the front. The tail remains the oldest
// even across timer wrap or multiple loads in the same millisecond.
static CacheEntry_t* FileCache_Oldest(FileCache_t* c)
{
    CacheEntry_t* p=c->head;
    while(p && p->next) p=p->next;
    return p;
}

// free every entry and the cache itself
void FileCache_Delete(FileCache_t* c)
{
	while(FileCache_Remove(c, c->head))
		;
	BGI_Free(c);
}

/* store a copy of `data` under (arc, name) at the front; the least recently
 * used entries are evicted until it fits.  0 when the file is empty or
 * larger than half the capacity, 1 when stored. */
int FileCache_Add(FileCache_t* c, const char* arc, const char* name, const void* data, uint32_t size)
{
	CacheEntry_t* e;
	if(!data || !size || size>c->half) return 0;
    // BGI_Alloc may evict and destroy this very cache on allocation
    // failure. Caching is optional, so never enter its recovery path.
    while(size>c->capacity-c->used)
        if(!FileCache_Remove(c,FileCache_Oldest(c))) return 0;
    e=calloc(1,sizeof(*e));
    if(!e) return 0;
    if(arc) e->arc=malloc(strlen(arc)+1);
    if(name) e->name=malloc(strlen(name)+1);
    e->data=malloc((size_t)size+16);
    if((arc && !e->arc) || (name && !e->name) || !e->data) {
        free(e->arc);free(e->name);free(e->data);free(e);
        return 0;
    }
    if(arc) strcpy(e->arc,arc);
    if(name) strcpy(e->name,name);
    memcpy(e->data, data, size);
	e->size = size;
	e->time = OS_TicksMs();
	e->next = c->head;
	c->head = e;
	c->used += size;
	return 1;
}

// string equality where NULL only equals NULL
static int CacheStrEq(const char* a, const char* b)
{
	if(!a)
		return b == NULL;
	if(!b)
		return 0;
	return strcmp(a, b) == 0;
}

/* look up (arc, name), compared exactly (not lower-cased); on a hit copy the
 * data to dst, report its size in *size, move the entry to the front and
 * refresh its time stamp.  1 on a hit, 0 otherwise. */
int FileCache_Lookup(FileCache_t* c, void* dst, uint32_t* size, const char* arc, const char* name)
{
	CacheEntry_t **link = &c->head, *e = c->head;
	while(e)
	{
		if(CacheStrEq(arc, e->arc) && CacheStrEq(name, e->name))
			break;
		link = &e->next;
		e = e->next;
	}
	if(!e)
		return 0;
	if(dst) memcpy(dst, e->data, e->size);
	*size = e->size;
	*link = e->next;
	e->next = c->head;
	c->head = e;
	e->time = OS_TicksMs();
	return 1;
}
