#ifdef __SWITCH__
#include <switch.h>
#include <malloc.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>

typedef void (*OsParallelFn)(int start, int end, void* ctx);

typedef struct
{
	Thread thread;
	void* stack;
	int coreId;
	int start;
	int end;
	OsParallelFn fn;
	void* ctx;
	bool hasWork;
	bool busy;
	bool running;
} SwitchWorker_t;

static SwitchWorker_t gWorkers[2];
static Mutex gWorkMtx;
static CondVar gWorkCond;
static CondVar gDoneCond;
static Thread* gMainThreadHandle = NULL;
static bool gWorkersInited = false;
static bool gWorkersDead = false;

static void WorkerThreadMain(void* arg)
{
	SwitchWorker_t* w = (SwitchWorker_t*)arg;
	for(;;)
	{
		mutexLock(&gWorkMtx);
		while(!w->hasWork && w->running)
			condvarWait(&gWorkCond, &gWorkMtx);
		if(!w->running && !w->hasWork)
		{
			mutexUnlock(&gWorkMtx);
			break;
		}
		OsParallelFn fn = w->fn;
		int start = w->start;
		int end = w->end;
		void* ctx = w->ctx;
		w->hasWork = false;
		mutexUnlock(&gWorkMtx);

		if(fn && start < end)
			fn(start, end, ctx);

		mutexLock(&gWorkMtx);
		w->busy = false;
		condvarWakeOne(&gDoneCond);
		mutexUnlock(&gWorkMtx);
	}
}

void OsSwitch_WorkersInit(void)
{
	if(gMainThreadHandle == NULL)
		gMainThreadHandle = threadGetSelf();
	if(gWorkersInited || gWorkersDead)
		return;
	mutexInit(&gWorkMtx);
	condvarInit(&gWorkCond);
	condvarInit(&gDoneCond);

	int started=0;
    const int cores[2] = {1, 2};
	for(int i = 0; i < 2; i++)
	{
		SwitchWorker_t* w = &gWorkers[i];
		memset(w, 0, sizeof(*w));
		w->coreId = cores[i];
		w->running = true;
		w->stack = memalign(0x1000, 0x10000);
		if(!w->stack) break;
        Result rc = threadCreate(&w->thread, WorkerThreadMain, w, w->stack, 0x10000, 0x2C, cores[i]);
        if(R_SUCCEEDED(rc)) {
            rc=threadStart(&w->thread);
            if(R_SUCCEEDED(rc)) { ++started; continue; }
            threadClose(&w->thread);
        }
        free(w->stack);
        w->stack=NULL;
        break;
    }
    if(started != 2) {
        // Never dispatch work to an unstarted thread or reinitialise a live lock.
        gWorkersDead=true;
        mutexLock(&gWorkMtx);
        for(int i=0;i<started;i++) gWorkers[i].running=false;
        condvarWakeAll(&gWorkCond);
        mutexUnlock(&gWorkMtx);
        for(int i=0;i<started;i++) {
            threadWaitForExit(&gWorkers[i].thread);
            threadClose(&gWorkers[i].thread);
            free(gWorkers[i].stack);
            gWorkers[i].stack=NULL;
        }
        return;
    }
    gWorkersInited = true;
}

void OsSwitch_WorkersShutdown(void)
{
	if(!gWorkersInited)
		return;
	mutexLock(&gWorkMtx);
	for(int i = 0; i < 2; i++)
		gWorkers[i].running = false;
	condvarWakeAll(&gWorkCond);
	mutexUnlock(&gWorkMtx);

	for(int i = 0; i < 2; i++)
	{
		if(gWorkers[i].stack)
		{
			threadWaitForExit(&gWorkers[i].thread);
			threadClose(&gWorkers[i].thread);
			free(gWorkers[i].stack);
			gWorkers[i].stack = NULL;
		}
	}
	gWorkersInited = false;
	gWorkersDead = true;
}

static void DispatchRows(int count,int threshold,OsParallelFn fn,void* ctx)
{
	if(!fn || count <= 0)
		return;
	if(!gWorkersInited && !gWorkersDead)
		OsSwitch_WorkersInit();
	if(gMainThreadHandle != NULL && threadGetSelf() != gMainThreadHandle)
	{
		fn(0, count, ctx);
		return;
	}
	if(!gWorkersInited || count < threshold)
	{
		fn(0, count, ctx);
		return;
	}

	int b1 = count / 3;
	int b2 = (count * 2) / 3;

	mutexLock(&gWorkMtx);
	gWorkers[0].fn = fn;
	gWorkers[0].ctx = ctx;
	gWorkers[0].start = b1;
	gWorkers[0].end = b2;
	gWorkers[0].hasWork = true;
	gWorkers[0].busy = true;

	gWorkers[1].fn = fn;
	gWorkers[1].ctx = ctx;
	gWorkers[1].start = b2;
	gWorkers[1].end = count;
	gWorkers[1].hasWork = true;
	gWorkers[1].busy = true;

	condvarWakeAll(&gWorkCond);
	mutexUnlock(&gWorkMtx);

	/* Core 0 executes the top stripe in parallel */
	fn(0, b1, ctx);

	mutexLock(&gWorkMtx);
	while(gWorkers[0].busy || gWorkers[1].busy)
		condvarWait(&gDoneCond, &gWorkMtx);
	mutexUnlock(&gWorkMtx);
}

/* ========================================================================
 * 120-frame in-memory ring buffer profiler (zero per-frame SD I/O)
 * ======================================================================== */
void OsSwitch_ParallelFor(int count,OsParallelFn fn,void* ctx) { DispatchRows(count,96,fn,ctx); }
// Each item is a complete compressed band, not one scanline.
void OsSwitch_ParallelBands(int count,OsParallelFn fn,void* ctx) { DispatchRows(count,3,fn,ctx); }
#define PERF_RING_SIZE 120

typedef struct
{
	uint64_t totalTicks;
	uint64_t blitTicks;
	uint64_t presentTicks;
	uint64_t ioTicks;
} PerfSample_t;

static PerfSample_t gPerfRing[PERF_RING_SIZE];
static uint32_t gPerfHead = 0;
static uint32_t gPerfCount = 0;
static uint64_t gCurBlitTicks = 0;
static uint64_t gCurIoTicks = 0;

void OsSwitch_PerfAddBlitTicks(uint64_t dt)
{
	gCurBlitTicks += dt;
}

void OsSwitch_PerfAddIoTicks(uint64_t dt)
{
	gCurIoTicks += dt;
}

void OsSwitch_PerfEndFrame(uint64_t totalTicks, uint64_t presentTicks)
{
	PerfSample_t* s = &gPerfRing[gPerfHead];
	s->totalTicks = totalTicks;
	s->blitTicks = gCurBlitTicks;
	s->presentTicks = presentTicks;
	s->ioTicks = gCurIoTicks;
	gPerfHead = (gPerfHead + 1u) % PERF_RING_SIZE;
	if(gPerfCount < PERF_RING_SIZE)
		gPerfCount++;
	gCurBlitTicks = 0;
	gCurIoTicks = 0;
}

void OsSwitch_PerfFlushLog(const char* reason)
{
	if(gPerfCount == 0)
		return;
	uint64_t sumTot = 0, maxTot = 0;
	uint64_t sumBlit = 0, maxBlit = 0;
	uint64_t sumPres = 0, maxPres = 0;
	uint64_t sumIo = 0, maxIo = 0;
	for(uint32_t i = 0; i < gPerfCount; i++)
	{
		const PerfSample_t* s = &gPerfRing[i];
		sumTot += s->totalTicks;   if(s->totalTicks > maxTot) maxTot = s->totalTicks;
		sumBlit += s->blitTicks;   if(s->blitTicks > maxBlit) maxBlit = s->blitTicks;
		sumPres += s->presentTicks; if(s->presentTicks > maxPres) maxPres = s->presentTicks;
		sumIo += s->ioTicks;       if(s->ioTicks > maxIo) maxIo = s->ioTicks;
	}
	double freqMs = (double)armGetSystemTickFreq() / 1000.0;
	double avgTot = (double)sumTot / (double)gPerfCount / freqMs;
	double pkTot  = (double)maxTot / freqMs;
	double avgBlit = (double)sumBlit / (double)gPerfCount / freqMs;
	double pkBlit  = (double)maxBlit / freqMs;
	double avgPres = (double)sumPres / (double)gPerfCount / freqMs;
	double pkPres  = (double)maxPres / freqMs;
	double avgIo = (double)sumIo / (double)gPerfCount / freqMs;
	double pkIo  = (double)maxIo / freqMs;

	FILE* fp = fopen("sdmc:/perf_120.log", "a");
	if(fp)
	{
		fprintf(fp, "[Perf120:%s] frames=%u | total avg=%.2fms peak=%.2fms | (A)IO avg=%.2fms peak=%.2fms | (B)Blit avg=%.2fms peak=%.2fms | (C)Present avg=%.2fms peak=%.2fms\n",
			reason ? reason : "dump", (unsigned)gPerfCount,
			avgTot, pkTot, avgIo, pkIo, avgBlit, pkBlit, avgPres, pkPres);
		fclose(fp);
	}
}

/* 5-stage startup boot profiling (one-shot flush to sdmc:/boot_time.log on first frame) */
static uint64_t gBootT0 = 0;
static int gBootProfDone = 0;
static uint64_t gProfArcTicks = 0, gProfArcCount = 0;
static uint64_t gProfGdbTicks = 0, gProfGdbCount = 0;
static uint64_t gProfDscTicks = 0, gProfDscCount = 0;
static uint64_t gProfCbgTicks = 0, gProfCbgCount = 0, gProfCbgPixels = 0;

void OsSwitch_BootTimerStart(void)
{
	if(!gBootT0)
		gBootT0 = armGetSystemTick();
}

uint64_t OsSwitch_BootNowTick(void)
{
	return armGetSystemTick();
}

static uint64_t gLoadT1Ticks = 0, gLoadT2Ticks = 0, gLoadT3Ticks = 0, gLoadT4Ticks = 0;
static uint32_t gLoadT1Hit = 0, gLoadT1Miss = 0, gLoadT2Cnt = 0, gLoadT3Cnt = 0, gLoadT4Cnt = 0;

void OsSwitch_LoadProfAddT1(uint64_t dt, int hit)
{
	__atomic_fetch_add(&gLoadT1Ticks, dt, __ATOMIC_RELAXED);
	if(hit) __atomic_fetch_add(&gLoadT1Hit, 1, __ATOMIC_RELAXED);
	else    __atomic_fetch_add(&gLoadT1Miss, 1, __ATOMIC_RELAXED);
}

void OsSwitch_LoadProfAddT4(uint64_t dt)
{
	__atomic_fetch_add(&gLoadT4Ticks, dt, __ATOMIC_RELAXED);
	__atomic_fetch_add(&gLoadT4Cnt, 1, __ATOMIC_RELAXED);
}

void OsSwitch_LoadProfFrameEnd(int frame, uint32_t totalMs)
{
#if 0
	static int s_slowLogged = 0;
	if(frame > 5 && totalMs > 500 && s_slowLogged < 5)
	{
		s_slowLogged++;
		double freqMs = (double)armGetSystemTickFreq() / 1000.0;
		FILE* fp = fopen("sdmc:/boot.log", "a");
		if(fp)
		{
			fprintf(fp, "[LoadProf] frame=%d total=%ums | T1_open=%.1fms(hit=%u,miss=%u) T2_arc=%.1fms(%u) T3_dec=%.1fms(%u) T4_wr=%.1fms(%u)\n",
				frame, (unsigned)totalMs,
				(double)gLoadT1Ticks / freqMs, (unsigned)gLoadT1Hit, (unsigned)gLoadT1Miss,
				(double)gLoadT2Ticks / freqMs, (unsigned)gLoadT2Cnt,
				(double)gLoadT3Ticks / freqMs, (unsigned)gLoadT3Cnt,
				(double)gLoadT4Ticks / freqMs, (unsigned)gLoadT4Cnt);
			fclose(fp);
		}
	}
#else
	(void)frame;
	(void)totalMs;
#endif
	gLoadT1Ticks = gLoadT2Ticks = gLoadT3Ticks = gLoadT4Ticks = 0;
	gLoadT1Hit = gLoadT1Miss = gLoadT2Cnt = gLoadT3Cnt = gLoadT4Cnt = 0;
}

void OsSwitch_BootProfAddArc(uint64_t dt)
{
	__atomic_fetch_add(&gLoadT2Ticks, dt, __ATOMIC_RELAXED);
	__atomic_fetch_add(&gLoadT2Cnt, 1, __ATOMIC_RELAXED);
	if(gBootProfDone) return;
	__atomic_fetch_add(&gProfArcTicks, dt, __ATOMIC_RELAXED);
	__atomic_fetch_add(&gProfArcCount, 1, __ATOMIC_RELAXED);
}

void OsSwitch_BootProfAddGdb(uint64_t dt)
{
	if(gBootProfDone) return;
	__atomic_fetch_add(&gProfGdbTicks, dt, __ATOMIC_RELAXED);
	__atomic_fetch_add(&gProfGdbCount, 1, __ATOMIC_RELAXED);
}

void OsSwitch_BootProfAddDsc(uint64_t dt)
{
	__atomic_fetch_add(&gLoadT3Ticks, dt, __ATOMIC_RELAXED);
	__atomic_fetch_add(&gLoadT3Cnt, 1, __ATOMIC_RELAXED);
	if(gBootProfDone) return;
	__atomic_fetch_add(&gProfDscTicks, dt, __ATOMIC_RELAXED);
	__atomic_fetch_add(&gProfDscCount, 1, __ATOMIC_RELAXED);
}

void OsSwitch_BootProfAddCbg(uint64_t dt, uint64_t pixels)
{
	__atomic_fetch_add(&gLoadT3Ticks, dt, __ATOMIC_RELAXED);
	__atomic_fetch_add(&gLoadT3Cnt, 1, __ATOMIC_RELAXED);
	if(gBootProfDone) return;
	__atomic_fetch_add(&gProfCbgTicks, dt, __ATOMIC_RELAXED);
	__atomic_fetch_add(&gProfCbgCount, 1, __ATOMIC_RELAXED);
	__atomic_fetch_add(&gProfCbgPixels, pixels, __ATOMIC_RELAXED);
}

void OsSwitch_BootProfFlushTitle(void)
{
	if(gBootProfDone) return;
	gBootProfDone = 1;
#if 0
	uint64_t tEnd = armGetSystemTick();
	double freqMs = (double)armGetSystemTickFreq() / 1000.0;
	double totalMs = gBootT0 ? (double)(tEnd - gBootT0) / freqMs : 0.0;
	double arcMs = (double)gProfArcTicks / freqMs;
	double gdbMs = (double)gProfGdbTicks / freqMs;
	double dscMs = (double)gProfDscTicks / freqMs;
	double cbgMs = (double)gProfCbgTicks / freqMs;
	FILE* fp = fopen("sdmc:/boot_time.log", "w");
	if(fp)
	{
		fprintf(fp, "=== OpenBGI Switch Boot Timing (OS_Init -> First Frame) ===\n");
		fprintf(fp, "(1) ARC index load   : %.2f ms (calls=%llu)\n", arcMs, (unsigned long long)gProfArcCount);
		fprintf(fp, "(2) BGI.gdb decode   : %.2f ms (calls=%llu)\n", gdbMs, (unsigned long long)gProfGdbCount);
		fprintf(fp, "(3) DSC decode       : %.2f ms (calls=%llu)\n", dscMs, (unsigned long long)gProfDscCount);
		fprintf(fp, "(4) CBG decode       : %.2f ms (calls=%llu, pixels=%llu)\n", cbgMs, (unsigned long long)gProfCbgCount, (unsigned long long)gProfCbgPixels);
		fprintf(fp, "(5) Total boot time  : %.2f ms\n", totalMs);
		fclose(fp);
	}
#endif
}
#endif
