/*
 * This file is part of OpenBGI (https://openbgi.net).
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * process.c - Process lifecycle, initialization and romfs/sdmc setup for Nintendo Switch
 */
#include "switch_internal.h"

SwitchContext_t gSwitch;
int bgiTrace;
void BgiReport(const char *msg) {
    if(!bgiTrace) return;
    FILE *f=fopen("sdmc:/bgi-test.log","a");
    if(f){fprintf(f,"%u %s\n",(unsigned)OS_TicksMs(),msg);fclose(f);}
}

static char gArgv0[PATH_MAX];

#ifdef __SWITCH__
void userAppInit(void)
{
#if 0
	FILE* fp = fopen("sdmc:/bgi_boot.log", "a");
	if(fp)
	{
		fprintf(fp, "[userAppInit] entered (Release-Final)\n");
		fflush(fp);
		fclose(fp);
	}
#endif
}

void userAppExit(void)
{
	/* 所有资源（audout/framebuffer/pads/font）已在 OS_Shutdown() 中按序释放 */
#if 0
	FILE* fp = fopen("sdmc:/bgi_boot.log", "a");
	if(fp)
	{
		fprintf(fp, "[userAppExit] enter\n");
		fflush(fp);
		fclose(fp);
		fp = NULL;
	}
#endif

	static bool s_romfsExited = false;
	if(!s_romfsExited && gSwitch.romfsMounted)
	{
		s_romfsExited = true;
		romfsExit();
		gSwitch.romfsMounted = false;
	}

#if 0
	fp = fopen("sdmc:/bgi_boot.log", "a");
	if(fp)
	{
		fprintf(fp, "[userAppExit] done\n");
		fflush(fp);
		fclose(fp);
		fp = NULL;
	}
#endif
}
#endif

void OS_SetArgv0(const char* argv0)
{
	if(argv0)
		strncpy(gArgv0, argv0, sizeof(gArgv0) - 1);
	else
		gArgv0[0] = '\0';
}

static bool gBootLogClosed = false;

void OsSwitch_BootLog(const char* msg)
{
	if(gBootLogClosed || !msg)
		return;
	FILE* fp = fopen("sdmc:/bgi_boot.log", "a");
	if(fp)
	{
		fprintf(fp, "%s\n", msg);
		fflush(fp);
		fclose(fp);
		fp = NULL;
	}
}

void OsSwitch_BootLogClose(void)
{
	gBootLogClosed = true;
}

#ifdef __SWITCH__
static Thread g_wdThread;
static bool g_wdStarted = false;
static void WatchdogThreadFunc(void* arg)
{
	(void)arg;
	extern uint32_t g_vmFrameId;
	extern volatile uint32_t g_wdPhase;
	extern volatile uint32_t g_wdOp;
	extern volatile uint32_t g_wdIp;
	uint32_t lastF = 0;
	for(;;)
	{
		svcSleepThread(3000000000ULL);
		uint32_t curF = g_vmFrameId;
		if(curF > 10 && curF == lastF)
		{
			FILE* fp = fopen("sdmc:/bgi_wdog.txt", "w");
			if(fp)
			{
				fprintf(fp, "HANG frame=%u phase=%u op=0x%04X ip=0x%X\n",
					(unsigned)curF, (unsigned)g_wdPhase, (unsigned)g_wdOp, (unsigned)g_wdIp);
				fflush(fp);
				fclose(fp);
			}
		}
		lastF = curF;
	}
}
void OsSwitch_StartWatchdog(void)
{
	if(g_wdStarted)
		return;
	g_wdStarted = true;
	if(R_SUCCEEDED(threadCreate(&g_wdThread, WatchdogThreadFunc, NULL, NULL, 0x8000, 0x3B, 1)))
		threadStart(&g_wdThread);
}
#else
void OsSwitch_StartWatchdog(void) {}
#endif

void OsSwitch_SetGameSavesDir(const char* sub)
{
	if(!sub || !*sub)
		return;
	snprintf(gSwitch.savesDir, sizeof(gSwitch.savesDir), "sdmc:/switch/%s", sub);
	OsSwitch_EnsureDir(gSwitch.savesDir);
	snprintf(gSwitch.regFile, sizeof(gSwitch.regFile), "%s/registry.txt", gSwitch.savesDir);
	OsSwitch_InvalidateSdmcCache();
}

int OS_Init(void)
{
    struct stat traceStat;
    bgiTrace = stat("sdmc:/bgi-test.on",&traceStat)==0;
    BgiReport("unified-4");
	{
		FILE* lfp = fopen("sdmc:/bgi_boot.log", "w");
		if(lfp)
		{
			fprintf(lfp, "[Boot] log initialized (build=cbg_perf_fix_v4)\n");
			fflush(lfp);
			fclose(lfp);
		}
	}
#ifdef __SWITCH__
	extern void OsSwitch_BootTimerStart(void);
	OsSwitch_BootTimerStart();
#endif
	memset(&gSwitch, 0, sizeof(gSwitch));
#ifdef __SWITCH__
	/* gBootLogClosed = true; */
#endif

	/* 1. 初始化 RomFS (Nintendo Switch 虚拟文件系统) */
#ifdef __SWITCH__
	{
		/* A loose NRO has no process data storage on Ryujinx. */
#ifdef BGI_LOOSE_NRO
        Result rc = 1;
#else
        Result rc = romfsInit();
#endif
		{
			char logBuf[128];
			snprintf(logBuf, sizeof(logBuf), "[OS_Init] romfsInit rc=0x%x", (unsigned)rc);
			OsSwitch_BootLog(logBuf);
		}
		if(R_SUCCEEDED(rc))
		{
			gSwitch.romfsMounted = true;
			strncpy(gSwitch.exeDir, SWITCH_DEFAULT_ROMFS_DIR, sizeof(gSwitch.exeDir) - 1);
		}
		else
		{
			struct stat sdmcSt;
			gSwitch.romfsMounted = false;
			char root[PATH_MAX], check[PATH_MAX];
            snprintf(root,sizeof root,"%s",gArgv0);
            char *slash=strrchr(root,'/');
            if(slash) slash[1]=0;
            if(!slash || strncmp(root,"sdmc:/",6)!=0)
                strcpy(root,"sdmc:/switch/openbgi/");
            snprintf(check,sizeof check,"%sromfs/system.arc",root);
            if(stat(check,&sdmcSt)==0) {
                snprintf(gSwitch.exeDir,sizeof gSwitch.exeDir,"%sromfs/",root);
                OsSwitch_BootLog("[OS_Init] NRO adjacent romfs");
            }
            else
			{
				if(!getcwd(gSwitch.exeDir, sizeof(gSwitch.exeDir) - 2))
					strcpy(gSwitch.exeDir, ".");
				strncat(gSwitch.exeDir, "/", sizeof(gSwitch.exeDir) - strlen(gSwitch.exeDir) - 1);
			}
		}
	}
#else
	{
		/* 非 Switch 或 RomFS 失败时使用当前目录 */
		gSwitch.romfsMounted = false;
		if(!getcwd(gSwitch.exeDir, sizeof(gSwitch.exeDir) - 2))
			strcpy(gSwitch.exeDir, ".");
		strncat(gSwitch.exeDir, "/", sizeof(gSwitch.exeDir) - strlen(gSwitch.exeDir) - 1);
	}
#endif
	{
		char logBuf[256];
		snprintf(logBuf, sizeof(logBuf), "[OS_Init] exeDir=%s", gSwitch.exeDir);
		OsSwitch_BootLog(logBuf);
	}

	/* 2. 初始化持久化存储与存档路径 */
	strncpy(gSwitch.savesDir, SWITCH_DEFAULT_SAVES_DIR, sizeof(gSwitch.savesDir) - 1);
	OsSwitch_EnsureDir(gSwitch.savesDir);
	OsCommon_GbkLookup = OsSwitch_GbkChar; // GBK 模式（汉化游戏）的码页表

	/* 3. 注册表模拟文件 */
	snprintf(gSwitch.regFile, sizeof(gSwitch.regFile), "%s/registry.txt", gSwitch.savesDir);

	/* 4. 默认窗口尺寸与状态 */
	gSwitch.clientW = SWITCH_SCREEN_WIDTH;
	gSwitch.clientH = SWITCH_SCREEN_HEIGHT;
	gSwitch.modeW = SWITCH_SCREEN_WIDTH;
	gSwitch.modeH = SWITCH_SCREEN_HEIGHT;
	gSwitch.fullscreen = 1;
	gSwitch.active = true;
	gSwitch.lastClickBtn = -1;
	gSwitch.mouseX = 120;
	gSwitch.mouseY = 105;

	gSwitch.alive = true;

#ifdef __SWITCH__
	{
		extern void OsSwitch_WorkersInit(void);
		OsSwitch_WorkersInit();
	}
	extern void OsSwitch_CpuBoostPulse(void);
	OsSwitch_CpuBoostPulse();
#endif

	return 1;
}

#ifdef __SWITCH__
static int gCpuBoostActive = 0;
static uint64_t gLastBoostTick = 0;

void OsSwitch_CpuBoostPulse(void)
{
	gLastBoostTick = armGetSystemTick();
	if(!gCpuBoostActive)
	{
		appletSetCpuBoostMode(ApmCpuBoostMode_FastLoad);
		gCpuBoostActive = 1;
	}
}

void OsSwitch_CpuBoostTick(void)
{
	if(!gCpuBoostActive)
		return;
	uint64_t now = armGetSystemTick();
	if(now - gLastBoostTick > armGetSystemTickFreq() / 5)
	{
		appletSetCpuBoostMode(ApmCpuBoostMode_Normal);
		gCpuBoostActive = 0;
	}
}
#endif

extern void OS_AudioClose(void);
extern void OsSwitch_WindowShutdown(void);

void OS_Shutdown(void)
{
	static bool s_shutdownDone = false;
	if(s_shutdownDone)
		return;
	s_shutdownDone = true;

#ifdef __SWITCH__
	if(gCpuBoostActive)
	{
		appletSetCpuBoostMode(ApmCpuBoostMode_Normal);
		gCpuBoostActive = 0;
	}
#endif

	OS_AudioClose();
	OsSwitch_WindowShutdown();
	OsSwitch_PadsShutdown();
	OsSwitch_FontShutdown();

	if(SDL_WasInit(0))
	{
		SDL_Quit();
	}

	gSwitch.alive = false;
}

void OS_ExeDir(char* buf, size_t n)
{
	/* OpenBGI 假定主程序位于根盘符，所有资源路径都拼在 "C:\" 之后 */
	snprintf(buf, n, "C:\\");
}

void OS_BinaryDir(char* buf, size_t n)
{
	snprintf(buf, n, "%s", gSwitch.exeDir);
}

void OS_GameDir(char* buf, size_t n)
{
	snprintf(buf, n, "%s", gSwitch.exeDir);
}

int OS_SetGameDir(const char* dir)
{
	if(!dir || !*dir)
		return 0;
	strncpy(gSwitch.exeDir, dir, sizeof(gSwitch.exeDir) - 2);
	size_t len = strlen(gSwitch.exeDir);
	if(len > 0 && gSwitch.exeDir[len - 1] != '/')
	{
		gSwitch.exeDir[len] = '/';
		gSwitch.exeDir[len + 1] = 0;
	}
	return 1;
}

int OS_SetCurrentDir(const char* dir)
{
	BGI_UNUSED(dir);
	return 1;
}

/* 实例锁与互斥体模拟：Switch 沙盒单进程无需真正进程间互斥 */
struct OsMutex
{
	int dummy;
};

OsMutex_t* OS_InstanceMutexCreate(const char* name, int* alreadyExists)
{
	BGI_UNUSED(name);
	if(alreadyExists)
		*alreadyExists = 0;
	static OsMutex_t m;
	return &m;
}

void OS_InstanceMutexRelease(OsMutex_t* m)
{
	BGI_UNUSED(m);
}

int OS_NamedMutexExists(const char* name)
{
	BGI_UNUSED(name);
	return 0;
}
