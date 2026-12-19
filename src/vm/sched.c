/*
 * This file is part of OpenBGI (https://openbgi.net).
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * sched.c - the main loop of the script VM: the scheduler that gives every
 *           thread its turn, the per-pass services, thread creation and
 *           the exclusive-thread switch (inc/bgi/vm.h)
 *
 * VmMain runs until the thread list empties: every pass gives each thread
 * a turn (Vm_RunThread executes its instructions until one yields), then
 * the frame services run (particles, panels, input, the display, the
 * window's message pump).  The scheduler codes the handlers return are
 * listed in docs/vm.md ("Threads and the scheduler").  The original wraps
 * the boot, the pass and the message pump in three C++ try blocks whose
 * catches set the flags of gSched; they are rendered with BGI_TRY frames
 * (inc/bgi/error.h), and a script error (ScriptError, a longjmp to the
 * innermost frame) lands in the same places.  The development tracing
 * aids (BGI_TRACE and friends) are in trace.c.
 */
#include "bgi/vm.h"
#include "bgi/wait.h"
#include "bgi/error.h"
#include "bgi/file.h"
#include "bgi/sys.h"
#include "bgi/msg.h"
#include "bgi/engine.h"
#include "bgi/input.h"
#include "bgi/display.h"
#include "bgi/gfx.h"
#include "bgi/panel.h"
#include "bgi/sysobj.h"
#include "bgi/sound.h"
#include "bgi/os.h"
#include "bgi/dbg.h"

uint32_t gSwitchThreadId;   // the thread that gets the turn after scheduler code 3 ("80 5E")
int gExclusiveOn;           // 1 while only gExclusiveThread runs ("80 5D")
Thread_t* gExclusiveThread; // that thread

// locals of VmMain that the "catch" blocks modify
static struct
{
	int restart;   // boot again when the list empties (scheduler code 5)
	int running;   // threads may execute instructions; 0 ends the machine once the counted waits are done
	Thread_t* cur; // thread whose turn it is (NULL between passes)
	int bootOk;    // the boot thread was created
} gSched;

/* make `t` the only thread the scheduler gives turns to ("80 5D"); NULL
 * lifts the restriction.  `on` is accepted for the caller's convenience
 * and ignored: the thread pointer alone decides. */
void SetExclusiveThread(Thread_t* t, int on)
{
	BGI_UNUSED(on);
	gExclusiveThread = t;
	gExclusiveOn = t != NULL;
}

/*
 * Load program `name` of archive `arc` into a fresh thread appended to the
 * list `parent` is part of ("80 44"; the boot thread), with the stack,
 * code and data sizes of Thread_New.  Returns the new thread's id.  A
 * program that loads as 0 bytes, or one too large for the code area, is a
 * script error raised in parent's context (a missing file makes LoadFile
 * itself prompt for the disc and throw when the user gives up).
 */
uint32_t SpawnThread(const char* arc, const char* name, uint32_t stackEntries,
	uint32_t codeSize, uint32_t dataSize, Thread_t* parent)
{
#if 0
	static int s_spawnLog = 0;
	if(s_spawnLog < 60)
	{
		FILE* fp = ((FILE*)0);
		if(fp)
		{
			fprintf(fp, "[SpawnThread] arc=%s name=%s\n", arc ? arc : "(null)", name ? name : "(null)");
			fflush(fp);
			fclose(fp);
		}
		s_spawnLog++;
	}
#endif
	uint8_t* origImage = (uint8_t*)BGI_Alloc(0x20000u);
	uint8_t* image = origImage;
	uint32_t id = 0;
	char msg[0x104];

	if(LoadFileCap((void**)&image, 0x20000u, arc, name) == 0)
	{
		sprintf(msg, MSG_PROGRAM_NOT_FOUND, arc, name);
		BGI_Free(image);
		ScriptError(msg, parent);
	}
	else
	{
		Thread_t* t = Thread_SpawnChild(parent, stackEntries, codeSize, dataSize);
		if(Thread_LoadModule(t, image, name) == 0x80000000u)
		{
			sprintf(msg, MSG_THREAD_CODE_FULL, arc, name);
			BGI_Free(image);
			ScriptError(msg, parent);
		}
		id = Thread_GetId(t);
	}
	BGI_Free(image);
	if(image != origImage)
		BGI_Free(origImage);
	return id;
}

/* the definition of "fresh state" for a script: every subsystem back to
 * its defaults, before each boot (the first one and every reboot of
 * scheduler code 5) */
void Vm_ResetSubsystems(void)
{
	SemMgr_Clear(gSemMgr);
	Set_CloseMode(1);
	SetStyleChangeKeys(0, 0);
	Display_Enable(1);
	Present_SetRate(250);
	BmpMgr_SetOption(0);
	Sound_ResetVolumes();
	Sound_ClearTable();
	DynMem_FreeAll();
	UserOp_Clear();
	Knob_UnregisterAll();
	Knob_ReleaseAll();
	Knob_SetGlobal(1);
	Target_Clear();
	Input_ResetLayers();
	WinMsgWait_Clear();
	MsgQueue_Clear();
	KeyState_Clear();
	Input_SetSwapButtons(0);
	Gfx_ResetAll();
	Gfx_SetBmpOption(0); // the bitmap option of "90 0F"
	Set_SaveEncode(1);
	Set_InputEnable(1);
	Set_SkipKeyEnable(1);
	Set_SkipLatch(0);
	History_Reset(0);
	Ring_DeleteAll();
	StrTab_Clear(0);
	Dict_DeleteAll();
	Panel_DeleteAll();
	Ptcl_AutoClear();
	Set_FileSearch(1);
	FileSearch_Clear();
	Select_RequireActive(0);
	EnableDragDrop(0);
	Wait_SetBlocking(1);
	Wait_SetPresentMode(1, 0);
}

// body of the first try block: create the boot thread (a stack of 0x1000 entries, the profile's code and data sizes)
static void Vm_BootThread(void)
{
	char arc[0x104], name[0x104];
	GetBootProgram(arc, name);
	gSched.bootOk = SpawnThread(arc, name, 0x1000, gEngine->bootCode, gEngine->bootData, gRootThread) != 0;
}

/*
 * One turn of one thread: poll its wait object when it is blocked, then
 * execute instructions until a handler returns a code other than 0 or the
 * turn limit is reached.  Returns the scheduler code of the last
 * instruction (0 when the limit ended the turn), or 1 when the thread did
 * not run: another thread is exclusive, the wait is still pending, the
 * machine is stopping, or the debugger hit a breakpoint.
 */
#ifdef __SWITCH__
volatile uint32_t g_wdPhase = 0;
volatile uint32_t g_wdOp = 0;
volatile uint32_t g_wdIp = 0;
extern void OsSwitch_StartWatchdog(void);
#endif

static void LogExitReason(const char* why)
{
#ifdef __SWITCH__
	FILE* fp = fopen("sdmc:/bgi_exit.txt", "a");
	if(fp)
	{
		fprintf(fp, "[Exit] %s\n", why);
		fflush(fp);
		fclose(fp);
	}
#else
	(void)why;
#endif
}

static int Vm_RunThread(Thread_t* t)
{
	uint32_t count = 0;
	int rc = 0;

	if(gExclusiveOn && t != gExclusiveThread)
		return 1;
	if(Thread_GetFlags(t) & THR_FLAG_WAITING)
	{
		int w = Thread_PollWait(t);
		if(w == 0)
			return 1; // still blocked
		if(w == -1)
		{
			LogExitReason("Thread_PollWait == -1");
			gSched.running = 0; // the wait failed: stop everything
			return 1;
		}
	}
	if(!gSched.running)
		return 1;

#if 0
	extern uint32_t g_vmFrameId;
	extern void SubOpProf_Reset(void);
	extern void SubOpProf_Top(uint32_t* outOp, uint32_t* outMs, uint32_t* outCnt);
	SubOpProf_Reset();
	uint32_t runT0 = OS_TicksMs();
	static uint32_t s_opTicks[256];
	static uint32_t s_opCount[256];
	memset(s_opTicks, 0, sizeof(s_opTicks));
	memset(s_opCount, 0, sizeof(s_opCount));
#endif
	while(rc == 0 && count < gDbgInsnLimit) // 0x100000, or 1 while the debugger steps by instruction
	{
		uint8_t op = Thread_FetchOp(t);
		if(gDbgHooked && Dbg_OnInsn(t, t->opIP, op))
		{ // a breakpoint: the instruction is not executed, the turn ends here
			Thread_SetIP(t, t->opIP);
			return 1;
		}
		if(gVmTraceOn)
			Vm_TraceBefore(t, op);
#if 0
		{
			extern uint32_t g_vmFrameId;
			if(g_vmFrameId == 299 || g_vmFrameId == 303)
			{
				FILE* fp = ((FILE*)0);
				if(fp)
				{
					fprintf(fp, "[OpTrace] frame=%u step=%d op=0x%04x ms=%u\n",
						(unsigned)g_vmFrameId, count, (unsigned)op, (unsigned)OS_TicksMs());
					fflush(fp);
					fclose(fp);
				}
			}
		}
#endif
		{
			static int s_trace32 = 0;
			uint32_t curOp = Thread_CurOpIP(t);
			if(s_trace32 < 40 && curOp >= 0x0043)
			{
				extern void OsSwitch_BootLog(const char* msg);
				char tbuf[96];
				snprintf(tbuf, sizeof(tbuf), "[trace32] #%02d IP=0x%04X op=0x%02X FP=0x%04X",
					s_trace32, curOp, op, Thread_GetFP(t));
				OsSwitch_BootLog(tbuf);
				s_trace32++;
			}
		}
		if(!vm_optable_main[op])
		{
			char msg[0x100];
			sprintf(msg, MSG_UNDEFINED_OP, op);
			ScriptError(msg, t);
		}
#if 0
		uint32_t opt0 = OS_TicksMs();
#endif
		rc = vm_optable_main[op](t);
#if 0
		s_opTicks[op] += OS_TicksMs() - opt0;
		s_opCount[op]++;
#endif
		if(gVmTraceOn)
			Vm_TraceAfter(t);
		count++;
	}
#if 0
	{
		uint32_t runMs = OS_TicksMs() - runT0;
		if(runMs > 500)
		{
			int top[3] = {-1, -1, -1};
			for(int k = 0; k < 3; k++)
			{
				uint32_t best = 0;
				for(int i = 0; i < 256; i++)
				{
					if(s_opTicks[i] > best && i != top[0] && i != top[1] && i != top[2])
					{
						best = s_opTicks[i];
						top[k] = i;
					}
				}
			}
			FILE* fp = ((FILE*)0);
			if(fp)
			{
				extern void SubOpProf_Top(uint32_t* outOp, uint32_t* outMs, uint32_t* outCnt);
				uint32_t topOp = 0, topMs = 0, topCnt = 0;
				SubOpProf_Top(&topOp, &topMs, &topCnt);
				fprintf(fp, "[SlowRunProf] frame=%u run=%ums top_sub=0x%04x:%ums(%ux) | op1=0x%02x:%ums(%ux) op2=0x%02x:%ums(%ux) op3=0x%02x:%ums(%ux)\n",
					(unsigned)g_vmFrameId, (unsigned)runMs, (unsigned)topOp, (unsigned)topMs, (unsigned)topCnt,
					top[0] >= 0 ? top[0] : 0, top[0] >= 0 ? (unsigned)s_opTicks[top[0]] : 0, top[0] >= 0 ? (unsigned)s_opCount[top[0]] : 0,
					top[1] >= 0 ? top[1] : 0, top[1] >= 0 ? (unsigned)s_opTicks[top[1]] : 0, top[1] >= 0 ? (unsigned)s_opCount[top[1]] : 0,
					top[2] >= 0 ? top[2] : 0, top[2] >= 0 ? (unsigned)s_opTicks[top[2]] : 0, top[2] >= 0 ? (unsigned)s_opCount[top[2]] : 0);
				fflush(fp);
				fclose(fp);
			}
		}
	}
#endif
	return rc;
}

/* body of the second try block: one pass over all threads in list order,
 * acting on the scheduler code each turn ends with */
static void Vm_RunPass(void)
{
	Thread_t* t = Thread_Next(gRootThread);
	int switchGuard = 0;
	while(t)
	{
		gSched.cur = t;
		switch(Vm_RunThread(t))
		{
			case 3: // switch to another thread at once (an unknown id ends the pass)
				if(++switchGuard > 256)
					return;
				t = Thread_FindById(gRootThread, gSwitchThreadId);
				gSched.cur = t;
				continue;
			case 4: // the thread ends: start the pass over
				Thread_KillChild(gRootThread, t);
				t = gRootThread;
				gSched.cur = t;
				break;
			case 5: // reboot
				LogExitReason("rc == 5 reboot");
				gSched.restart = 1;
				gSched.running = 0;
				break;
			case 6: // quit
				LogExitReason("rc == 6 quit");
				gSched.running = 0;
				break;
			default: // 0 (turn limit), 1, 2, > 6
				break;
		}
		t = Thread_Next(t);
	}
}

/* the per-pass services, after the threads had their turns; the message
 * pump is inside its own try block (WM_QUIT throws 0, which stops the
 * machine) */
void Vm_FrameServices(void)
{
	BgiTryFrame_t f;
	int presented;

	Ptcl_UpdateAll();
	Ptcl_AutoTick();
	Rain_UpdateAll();
	Rain_FrameTick();
	if(Panel_GetPollMode() == 0)
		Panel_PollAll();
	else
		Panel_PumpAll(); // "80 AF" mode 1 (1.573 on): the poll moves to the end of the pass
	Target_UpdateAll();
	Cursor_Update();
	CursorSprite_Update();
	Knob_Update();
	Input_Poll(1, 1);
#ifdef __SWITCH__
	uint32_t s0 = OS_TicksMs();
	extern uint32_t g_lastWinPresentMs;
	extern void ProfComp_Reset(void);
	extern void ProfComp_Dump(uint32_t frame, uint32_t composeMs);
	g_lastWinPresentMs = 0;
	ProfComp_Reset();
#endif
	presented = PresentFrame();
#ifdef __SWITCH__
	{
		extern void OsSwitch_WindowPresent(void);
		extern int OsSwitch_HasPendingPresent(void);
		if(presented == 0 || OsSwitch_HasPendingPresent())
			OsSwitch_WindowPresent();
	}
#if 0
	uint32_t s1 = OS_TicksMs();
	uint32_t s2 = OS_TicksMs();
	{
		extern uint32_t g_vmFrameId;
		uint32_t presentMs = s1 - s0;
		static int s_presentBreak = 0;
		if(presentMs > 20 && s_presentBreak < 15)
		{
			uint32_t winMs = g_lastWinPresentMs;
			uint32_t composeMs = (presentMs > winMs) ? (presentMs - winMs) : 0;
		{
			static int s_profComp100 = 0;
			if(composeMs > 100 && s_profComp100 < 15)
			{
				s_profComp100++;
				ProfComp_Dump(g_vmFrameId, composeMs);
			}
			else if(composeMs > 60 && s_presentBreak < 15)
			{
				ProfComp_Dump(g_vmFrameId, composeMs);
				s_presentBreak++;
			}
		}
		}
	}
#endif
#endif
	Movie_Tick();         // the ffmpeg player's frame, when a movie plays that way
	Dbg_OverlayPresent(); // the debugger over the picture, when it has no window of its own
	if(BGI_TRY(f))
	{
		while(PumpMessages())
			;
		BGI_END_TRY(f);
	}
	else
	{
		LogExitReason("PumpMessages WM_QUIT");
		gSched.running = 0; // catch (int): WM_QUIT
	}
#if 0
	uint32_t s3 = OS_TicksMs();
#endif
	Display_FrameIdle(presented); // the half-millisecond wait of 1.69; "80 52" from 1.535 on
#if 0
	{
		uint32_t s4 = OS_TicksMs();
		uint32_t totalSvc = s4 - s0;
		static int s_slowSvc = 0;
		if(totalSvc > 20 && s_slowSvc < 0)
		{
			FILE* fp = ((FILE*)0);
			if(fp)
			{
				fprintf(fp, "[SlowSvc] total=%ums present=%ums movie=%ums idle=%ums\n",
					(unsigned)totalSvc, (unsigned)(s1 - s0), (unsigned)(s3 - s2), (unsigned)(s4 - s3));
				fflush(fp);
				fclose(fp);
				fp = NULL;
			}
			s_slowSvc++;
		}
		{
			static int s_stallScene = 0;
			if(totalSvc > 150 && s_stallScene < 20)
			{
				extern uint32_t g_vmFrameId;
				extern uint32_t g_lastWinPresentMs;
				extern void SubOpProf_Top(uint32_t* outOp, uint32_t* outMs, uint32_t* outCnt);
				uint32_t topOp = 0, topMs = 0, topCnt = 0;
				SubOpProf_Top(&topOp, &topMs, &topCnt);
				uint32_t pMs = s1 - s0;
				uint32_t wMs = g_lastWinPresentMs;
				uint32_t cMs = (pMs > wMs) ? (pMs - wMs) : 0;
				FILE* fp = ((FILE*)0);
				if(fp)
				{
					fprintf(fp, "[StallScene] frame=%u total=%ums (compose=%u movie=%u win=%u idle=%u) | top_sub=0x%04x:%ums(%ux)\n",
						(unsigned)g_vmFrameId, (unsigned)totalSvc,
						(unsigned)cMs, (unsigned)(s3 - s2), (unsigned)wMs, (unsigned)(s4 - s3),
						(unsigned)topOp, (unsigned)topMs, (unsigned)topCnt);
					fflush(fp);
					fclose(fp);
				}
				s_stallScene++;
			}
		}
	}
#endif
	if(Panel_GetPollMode() == 1)
		Panel_PollAll(); // after the knobs and the message pump
}

/*
 * The main loop.  Creates the root thread and the semaphore manager, then
 * boots: reset every subsystem, load the boot program into the first
 * thread, and run passes (Vm_RunPass, then Vm_FrameServices and the
 * debugger's hook) until the thread list is empty.  A script error or a
 * quit stops the threads; they are destroyed once no counted wait (a load
 * on another OS thread) is outstanding, which empties the list.  A reboot
 * (scheduler code 5) goes through the boot again.  Returns 0.
 */
#ifdef __SWITCH__
#include <stdio.h>
static void VmBootLog(const char* msg)
{
	FILE* fp = ((FILE*)0);
	if(fp)
	{
		fprintf(fp, "%s\n", msg);
		fflush(fp);
		fclose(fp);
	}
}
#else
#define VmBootLog(msg) ((void)0)
#endif

uint32_t g_vmFrameId = 0;
uint32_t g_lastSubOp = 0;

int VmMain(void)
{
	BgiTryFrame_t f;
	VmBootLog("[VmMain] enter");

	Vm_TraceInit();
	gRootThread = Thread_New(0, 0, 0);
	gSemMgr = SemMgr_New();

	gSched.restart = 1;
	while(gSched.restart)
	{
		gSched.restart = 0;
		Vm_ResetSubsystems();

		gSched.bootOk = 0;
		VmBootLog("[VmMain] calling Vm_BootThread");
		if(BGI_TRY(f))
		{
			extern void OsSwitch_AudioStopAll(void);
			OsSwitch_AudioStopAll();
			Vm_BootThread();
			BGI_END_TRY(f);
		}
		else
		{
			VmBootLog("[VmMain] Vm_BootThread threw exception!");
			gSched.bootOk = 0; // catch (...)
		}
		if(!gSched.bootOk)
		{
			extern void OsSwitch_BootLog(const char* msg);
			OsSwitch_BootLog("[VmMain] bootOk == 0, exiting loop");
			VmBootLog("[VmMain] bootOk == 0, exiting loop");
			continue; // restart is 0 here: leaves the loop
		}
#ifdef __SWITCH__
		{
			static int s_scriptLogged = 0;
			if(!s_scriptLogged)
			{
				extern void OsSwitch_BootLog(const char* msg);
				s_scriptLogged = 1;
				OsSwitch_BootLog("[5/6] First script execution (ipl._bp)");
			}
		}
#endif
		VmBootLog("[VmMain] bootOk == 1, entering main loop");

		gSched.running = 1;
		int frameCount = 0;
		while(Thread_Next(gRootThread) != NULL)
		{
			g_vmFrameId++;
#ifdef __SWITCH__
			uint32_t t0 = OS_TicksMs();
#endif
			gSched.cur = NULL;
			if(BGI_TRY(f))
			{
				if(Dbg_GateRun()) // 0 while the debugger holds the threads
				if(BGI_TRY(f))
					Vm_RunPass();
				BGI_END_TRY(f);
			}
			else if(f.value == BGI_SCRIPT_ERROR_VALUE && Error_Keeping() && gSched.cur)
			{
				VmBootLog("[VmMain] script error kept (81 6A)");
				// 1.547 on, "81 6A": only the thread that raised the error
				// ends; event -1 tells the scripts (the message is kept for "81 6B")
				MsgQueue_Post(0xffffffff, 0, 0);
				Thread_KillChild(gRootThread, gSched.cur);
			}
			else
			{
				LogExitReason("VmMain BGI_TRY catch -> script error");
				VmBootLog("[VmMain] script error -> gSched.running = 0");
				// catch (int): a script error, already reported.  The original
				// also has a catch (...) for hardware faults that shows
				// "何らかの問題が発生しました" ("Some problem has occurred",
				// MSG_SOMETHING_WRONG); C has no equivalent.
				gSched.running = 0;
			}

#ifdef __SWITCH__
			uint32_t t1 = OS_TicksMs();
#endif
			Vm_FrameServices();
			Dbg_Pass();
#ifdef __SWITCH__
			{
				extern int bgiTrace;
                extern void BgiReport(const char *);
                static unsigned traceTick;
                if(bgiTrace && OS_TicksMs()-traceTick>=3000) {
                    traceTick=OS_TicksMs();
                    char msg[512];
                    int pos=snprintf(msg,sizeof msg,"vm %u",g_vmFrameId);
                    for(Thread_t *it=Thread_Next(gRootThread);it && pos>=0 && pos<420;it=Thread_Next(it)) {
                        ModuleNode_t *mod=it->modules;
                        while(mod && mod->base>it->opIP) mod=mod->next;
                        pos+=snprintf(msg+pos,sizeof msg-pos," %u:%.32s+%x",it->id,mod?mod->name:"?",it->opIP-(mod?mod->base:0));
                    }
                    BgiReport(msg); extern void BgiFlushFrames(void); BgiFlushFrames();
                    // Logging must not change whether a frame gets submitted.
                }
                static uint32_t s_lastHbMs = 0;
				static int s_hbCount = 0;
				uint32_t nowHb = OS_TicksMs();
				if(s_hbCount < 5 && (s_lastHbMs == 0 || nowHb - s_lastHbMs >= 1000))
				{
					extern void OsSwitch_BootLog(const char* msg);
					char hbuf[96];
					snprintf(hbuf, sizeof(hbuf), "[Heartbeat] frame=%u ticks=%u", (unsigned)g_vmFrameId, (unsigned)nowHb);
					OsSwitch_BootLog(hbuf);
					s_lastHbMs = nowHb;
					s_hbCount++;
				}
			}
#endif
#ifdef __SWITCH__
			{
				extern void OsSwitch_LoadProfFrameEnd(int frame, uint32_t totalMs);
				uint32_t t2 = OS_TicksMs();
                extern void Cbg2_ExpireRecent(uint32_t);
                Cbg2_ExpireRecent(t2);
                extern void Cbg_ExpireLayers(uint32_t);
                Cbg_ExpireLayers(t2);
                OsSwitch_LoadProfFrameEnd(frameCount, t2 - t0);
			}
#endif
#if 0
			{
				uint32_t t2 = OS_TicksMs();
				uint32_t msRun = t1 - t0;
				uint32_t msSvc = t2 - t1;
				static int s_slowLog = 0;
				if((msRun + msSvc > 50 && s_slowLog < 20) || (frameCount >= 295 && frameCount <= 306))
				{
					FILE* fp = ((FILE*)0);
					if(fp)
					{
						fprintf(fp, "[%s] frame=%d run=%ums svc=%ums total=%ums\n",
							(frameCount >= 295 && frameCount <= 306) ? "Hotspot" : "SlowFrame",
							frameCount, (unsigned)msRun, (unsigned)msSvc, (unsigned)(msRun + msSvc));
						fflush(fp);
						fclose(fp);
						fp = NULL;
					}
					if(msRun + msSvc > 50)
						s_slowLog++;
				}
			}
#endif
			if(frameCount == 0)
				VmBootLog("[VmMain] frame 0 Vm_FrameServices done");
			else if(frameCount == 1)
				VmBootLog("[Boot169] frame 1 reached");
			else if(frameCount == 10)
				VmBootLog("[Boot169] frame 10 reached");
			else if(frameCount == 60)
				VmBootLog("[Boot169] frame 60 reached");
			frameCount++;

			if(!gSched.running && WaitCount_Get() == 0)
			{
				VmBootLog("[VmMain] !gSched.running && WaitCount==0 -> KillAllChildren");
				Thread_KillAllChildren(gRootThread);
			}
		}
		VmBootLog("[VmMain] exited while(Thread_Next) loop");
	}

	VmBootLog("[VmMain] returning 0");

	Vm_TraceShutdown();
	Thread_Delete(gRootThread);
	gRootThread = NULL;
	SemMgr_Destroy(gSemMgr);
	gSemMgr = NULL;
	return 0;
}
