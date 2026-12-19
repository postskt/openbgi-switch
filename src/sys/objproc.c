/*
 * This file is part of OpenBGI (https://openbgi.net).
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * objproc.c - the controller base of the panels, the id registry and the
 *             panel settings; interface in bgi/panel.h
 *
 * An ObjProc occupies a display object's `proc` slot (DispObj_SetProc) for
 * its lifetime and is reachable from scripts by the id the registry hands
 * out ("90 B8" / "91 B8" create one, "90 B9" deletes it, "80 A8" / "80 A9"
 * switch it).  Messages posted with "80 AC" queue up as dword lists and
 * are delivered by ObjProc_ProcessMessages at the start of the proc's
 * poll: a list whose first dword is 0 is the built-in "set enabled" (two
 * dwords), anything else goes to the subclass.  The scheduler polls every
 * enabled proc once per pass (Panel_PollAll, or Panel_PumpAll plus a late
 * Panel_PollAll in the "80 AF" mode 1).  The script entry points at the
 * end wrap the two panel kinds (button panels, src/sys/panel.c, and sprite
 * panels, src/sys/sprpanel.c) behind one id.
 */
#include <string.h>
#include "bgi/panel.h"
#include "bgi/gfx.h"
#include "bgi/gfx/gfxmgr.h"
#include "bgi/gfx/window.h"
#include "bgi/display.h"

struct Gfx* gPanelGfx;       // the graphics manager the panels draw with
struct BmpMgr* gPanelBmpMgr; // and its bitmap manager
uint32_t gProcSerial;        // the last id handed out; ids start at 1
int gProcPresent = 1;        // a dirty proc asks for a present

void Panel_SetGfxPtr(struct Gfx* g)
{
	gPanelGfx = g;
}

void Panel_SetBmpMgrPtr(struct BmpMgr* m)
{
	gPanelBmpMgr = m;
}

// ---- the base class --------------------------------------------------------

// the deleting destructor of the base
static void ObjProc_Destroy(ObjProc_t* p)
{
	ObjProc_Dtor(p);
	BGI_Free(p);
}

// the base poll: only the messages; never asks to stop
static int ObjProc_Poll(ObjProc_t* p)
{
	ObjProc_ProcessMessages(p);
	return 0;
}

// the base ignores every subclass message
static int ObjProc_OnMessage(ObjProc_t* p, int n, const uint32_t* data)
{
	return 1;
}

static const ObjProcVtbl_t ObjProc_Vtbl = {ObjProc_Destroy, ObjProc_Poll, ObjProc_OnMessage};

// Attach a new proc of `kind` to `obj` (enabled, no messages); the id is the next serial.
void ObjProc_Ctor(ObjProc_t* p, int kind, DispObj_t* obj)
{
	p->vt = &ObjProc_Vtbl;
	DispObj_SetProc(obj, p);
	p->id = ++gProcSerial;
	p->obj = obj;
	p->kind = kind;
	p->enabled = 1;
	p->dirty = 0;
	p->msgHead.n = 0;
	p->msgHead.data = NULL;
	p->msgHead.next = NULL;
}

// detach the oldest message; its dword count (0 when none), the data copied to `out` (0x100 dwords)
static int ObjProc_PopMessage(ObjProc_t* p, uint32_t* out)
{
	ProcMsg_t* m = p->msgHead.next;
	int n;
	if(!m)
		return 0;
	n = m->n;
	memcpy(out, m->data, (size_t)n * 4);
	p->msgHead.next = m->next;
	BGI_Free(m->data);
	BGI_Free(m);
	return n;
}

// Drop the queued messages and detach the proc from its object (the vtable falls back to the base).
void ObjProc_Dtor(ObjProc_t* p)
{
	uint32_t buf[0x100];
	p->vt = &ObjProc_Vtbl;
	while(ObjProc_PopMessage(p, buf) > 0)
		;
	DispObj_ClearProc(p->obj, p);
}

// "80 AC": append a message of n dwords (1 .. 0x100) to the proc's queue; 1 ok, 0 for a bad count
int ObjProc_PostMessage(ObjProc_t* p, int n, const uint32_t* data)
{
	ProcMsg_t* tail = &p->msgHead;
	ProcMsg_t* m;
	if(n <= 0 || n > 0x100)
		return 0;
	while(tail->next)
		tail = tail->next;
	m = (ProcMsg_t*)BGI_Alloc(sizeof *m);
	m->n = n;
	m->data = (uint32_t*)BGI_Alloc((size_t)n * 4);
	m->next = NULL;
	memcpy(m->data, data, (size_t)n * 4);
	tail->next = m;
	return 1;
}

/* Deliver every queued message, oldest first: a first dword of 0 with
 * one more dword sets the enabled flag (a 0 with any other count is
 * dropped), anything else goes to the subclass's onMessage. */
void ObjProc_ProcessMessages(ObjProc_t* p)
{
	uint32_t buf[0x100];
	int n;
	while((n = ObjProc_PopMessage(p, buf)) > 0)
	{
		if(buf[0] != 0)
			p->vt->onMessage(p, n, buf);
		else if(n == 2)
			ObjProc_SetEnabled(p, (int)buf[1]);
	}
}

void ObjProc_MarkDirty(ObjProc_t* p)
{
	p->dirty = 1;
}

// whether the proc's object is drawn at all: its sort key is at or above the "90 09" draw limit
int ObjProc_IsVisible(ObjProc_t* p)
{
	if(!p->obj)
		return 0;
	return p->obj->vt->sortKey(p->obj) >= Gfx_GetDrawLimit(gPanelGfx);
}

// a visible proc that drew something asks the display for a present; the dirty flag is cleared either way
void ObjProc_Flush(ObjProc_t* p)
{
	if(p->dirty && gProcPresent && ObjProc_IsVisible(p))
		Present_RequestDirty();
	p->dirty = 0;
}

// ---- the registry ----------------------------------------------

typedef struct ProcNode
{
	uint32_t id;           // the proc's id
	ObjProc_t* proc;       // the proc (owned: deleted with the node)
	struct ProcNode* next; // registered earlier
} ProcNode_t;

static uint32_t gProcCount;   // procs registered since the last Panel_DeleteAll
static ProcNode_t* gProcHead; // the most recently registered proc first

// put a proc in the registry; returns its id
static uint32_t SubObj_Register(ObjProc_t* p)
{
	ProcNode_t* n = (ProcNode_t*)BGI_Alloc(sizeof *n);
	n->id = p->id;
	n->proc = p;
	n->next = gProcHead;
	gProcHead = n;
	gProcCount++;
	return n->id;
}

// the proc with that id; NULL for an unknown id
ObjProc_t* SubObj_Find(uint32_t id)
{
	ProcNode_t* n;
	for(n = gProcHead; n; n = n->next)
		if(n->id == id)
			return n->proc;
	return NULL;
}

// "90 B9": destroy the proc with that id and drop it from the registry; 1 ok, 0 unknown id
int SubObj_Delete(uint32_t id)
{
	ProcNode_t** link = &gProcHead;
	ProcNode_t* n;
	for(n = gProcHead; n; link = &n->next, n = n->next)
	{
		if(n->id != id)
			continue;
		*link = n->next;
		if(n->proc)
			n->proc->vt->destroy(n->proc);
		BGI_Free(n);
		return 1;
	}
	return 0;
}

// Destroy every registered proc (the engine's reset and shutdown).
void Panel_DeleteAll(void)
{
	while(gProcHead)
		SubObj_Delete(gProcHead->id);
	gProcCount = 0;
}

// Once per pass: poll the enabled procs, newest first, until one of them returns non-zero; 0 then, else 1.
int Panel_PollAll(void)
{
	ProcNode_t* n;
	int go = 1;
	for(n = gProcHead; n && go; n = n->next)
	{
		if(ObjProc_GetEnabled(n->proc))
			go = n->proc->vt->poll(n->proc) == 0;
	}
	return go;
}

/* "80 AF" of 1.573 on: when the panels are polled in a pass.  Mode 0
 * polls them before the input (Panel_PollAll where 1.69 has it); mode 1
 * only delivers their messages at that point (Panel_PumpAll) and polls
 * them at the end of the pass, after the knobs. */
static int gPanelPollMode;

// 1 when the mode is 0 or 1 and was stored, 0 otherwise
int Panel_SetPollMode(int mode)
{
	if((unsigned)mode > 1)
		return 0;
	gPanelPollMode = mode;
	return 1;
}

int Panel_GetPollMode(void)
{
	return gPanelPollMode;
}

// The messages (and presents) of every enabled proc, without its input: mode 1's early pass.
void Panel_PumpAll(void)
{
	ProcNode_t* n;
	ProcNode_t* next;
	for(n = gProcHead; n; n = next)
	{
		next = n->next;
		if(n->proc && ObjProc_GetEnabled(n->proc))
		{
			ObjProc_ProcessMessages(n->proc); // the messages, then the flush while still enabled
			if(n->proc && ObjProc_GetEnabled(n->proc))
				ObjProc_Flush(n->proc);
		}
	}
}

// whether a display object has a proc attached ("90 51" / "90 81" refuse to delete one that has)
int Gfx_ObjHasProc(uint32_t h)
{
	DispObj_t* o = Gfx_FindObject(gGfx, h);
	if(!o)
		return 0;
	return o->proc != NULL;
}

// the proc with that id when it is a panel (kind 0x80); NULL otherwise
static ObjProc_t* SubObj_FindPanel(uint32_t id)
{
	ObjProc_t* p = SubObj_Find(id);
	if(p && p->kind == 0x80)
		return p;
	return NULL;
}

/* "90 B8" (kind 0, a button panel) / "91 B8" (kind 1, a sprite panel): a
 * panel on window `h`, registered; returns its id, or 0 for another kind.
 * An unknown handle still creates one, on a NULL window. */
uint32_t SubObj_Create(uint32_t h, int kind)
{
	Window_t* win = (Window_t*)Gfx_FindWindow(gGfx, h);
	ObjProc_t* p;
	switch(kind)
	{
		case 0: p = (ObjProc_t*)ButtonPanel_New(win); break;
		case 1: p = (ObjProc_t*)SpritePanel_New(win); break;
		default: return 0;
	}
	return SubObj_Register(p);
}

// ---- the panel settings --------------------------------------------------------

static uint32_t gPanelKeyMaps[4][24]; // "91 BF": the user-defined key maps 4 .. 7, one action per input bit
static int gPanelKeyMapsStale = 1;    // the maps have not been cleared yet
static int gPanelRequireActive;       // "90 AF": panels take input only while the window is active

// Clear the user key maps once (the first panel, or the first "91 BF").
void Panel_InitKeyMaps(void)
{
	if(gPanelKeyMapsStale)
	{
		memset(gPanelKeyMaps, 0, sizeof gPanelKeyMaps);
		gPanelKeyMapsStale = 0;
	}
}

// "91 BF": replace user key map `no` (4 .. 7) with 24 actions; 1 accepted, 0 bad number
int Panel_SetKeyMap(int no, const uint32_t* actions)
{
	Panel_InitKeyMaps();
	if((uint32_t)(no - 4) >= 4)
		return 0;
	memcpy(gPanelKeyMaps[no - 4], actions, sizeof gPanelKeyMaps[0]);
	return 1;
}

// user key map `no` (4 .. 7) for the panel update's table of maps
const uint32_t* Panel_UserKeyMap(int no)
{
	return gPanelKeyMaps[no - 4];
}

void Panel_SetRequireActive(int on)
{
	gPanelRequireActive = on;
}

// whether the panels may take input now
int Panel_Allowed(void)
{
	return gPanelRequireActive ? Window_IsActive() : 1;
}

// ---- the script entry points shared by both kinds -------------

/* "90 BA": start (or restart) button panel `id` from the script's table
 * at `desc` (copied with its tagged pointers resolved through thread t).
 * 0 ok, 1 no panel with that id, 2 the group table is unusable, 3 a
 * button table is, 4 the id is a sprite panel. */
int Panel_Start(uint32_t id, const void* desc, struct Thread* t)
{
	ObjProc_t* p = SubObj_FindPanel(id);
	PanelDesc_t* copy;
	int r;
	if(!p)
		return 1;
	if(ButtonPanel_IsSprite((ButtonPanel_t*)p))
		return 4;
	r = Panel_CopyDesc(&copy, (const PanelDescScript_t*)desc, t);
	if(r)
		return r;
	switch(ButtonPanel_Start((ButtonPanel_t*)p, copy))
	{
		case 0x80000001u: r = 2; break;
		case 0x80000002u: r = 3; break;
		default: r = 0; break;
	}
	Panel_FreeDesc(copy);
	return r;
}

// "91 BA": the same for sprite panel `id`; 4 when the id is a button panel
int SprPanel_Start(uint32_t id, const void* desc, struct Thread* t)
{
	ObjProc_t* p = SubObj_FindPanel(id);
	SpriteDesc_t* copy;
	int r;
	if(!p)
		return 1;
	if(!ButtonPanel_IsSprite((ButtonPanel_t*)p))
		return 4;
	r = SpritePanel_CopyDesc(&copy, (const SpriteDescScript_t*)desc, t);
	if(r)
		return r;
	switch(SpritePanel_Start((ButtonPanel_t*)p, copy))
	{
		case 0x80000001u: r = 2; break;
		case 0x80000002u: r = 3; break;
		default: r = 0; break;
	}
	{
		static int s_spLog = 0;
		int gc = copy->groupCount;
		int c0 = (gc > 0 && copy->groups) ? copy->groups[0].count : 0;
		int nzIdx = -1, b0 = -99, sh0 = -99, x0 = 0, y0 = 0, fl0 = 0;
		if(c0 > 0 && copy->groups[0].buttons)
		{
			int bi;
			nzIdx = 0;
			for(bi = 0; bi < c0; bi++)
			{
				if(copy->groups[0].buttons[bi].bmpNormal > 0 || copy->groups[0].buttons[bi].shown != 0)
				{
					nzIdx = bi;
					break;
				}
			}
			b0 = copy->groups[0].buttons[nzIdx].bmpNormal;
			sh0 = copy->groups[0].buttons[nzIdx].shown;
			x0 = copy->groups[0].buttons[nzIdx].x;
			y0 = copy->groups[0].buttons[nzIdx].y;
			fl0 = copy->groups[0].buttons[nzIdx].flags;
		}
		if((b0 > 0 || sh0 != 0) && s_spLog < 1)
		{
			extern void OsSwitch_BootLog(const char* msg);
			char lbuf[224];
			snprintf(lbuf, sizeof(lbuf), "[SprPanel] id=%u gc=%d c0=%d btn[%d]: b=%d sh=%d xy=(%d,%d) fl=0x%x -> r=%d",
				id, gc, c0, nzIdx, b0, sh0, x0, y0, fl0, r);
			OsSwitch_BootLog(lbuf);
			s_spLog++;
		}
	}
	SpritePanel_FreeDesc(copy);
	return r;
}

// "90 BC": the panel's state into six words at `out` (ButtonPanel_GetState); 1 when `id` is a panel
int SubObj_GetCursor(int32_t out[6], uint32_t id)
{
	ObjProc_t* p = SubObj_FindPanel(id);
	if(p)
	{
		ButtonPanel_GetState((ButtonPanel_t*)p, out);
		if(out[0] == 0)
		{
			static int s_curLogs = 0;
			extern int g_traceAfterClick;
			g_traceAfterClick = 1;
			if(s_curLogs < 8)
			{
				extern void OsSwitch_BootLog(const char* msg);
				char lbuf[160];
				snprintf(lbuf, sizeof(lbuf), "[Click] cursor started=%d grp=%d idx=%d flag=%d xy=(%d,%d)",
					out[0], out[1], out[2], out[3], out[4], out[5]);
				OsSwitch_BootLog(lbuf);
				s_curLogs++;
			}
		}
	}
	return p != NULL;
}

// "90 BD": the index of the panel's current group into *out; 1 when `id` is a panel
int SubObj_GetGroup(int32_t* out, uint32_t id)
{
	ObjProc_t* p = SubObj_FindPanel(id);
	if(p)
		*out = ButtonPanel_CurrentGroup((ButtonPanel_t*)p);
	return p != NULL;
}

// "90 BE": the selected button of every group into `out` (one word per group); 1 when `id` is a panel
int SubObj_GetSelections(int32_t* out, uint32_t id)
{
	ObjProc_t* p = SubObj_FindPanel(id);
	if(p)
		ButtonPanel_GetSelections((ButtonPanel_t*)p, out);
	return p != NULL;
}

// "90 BF": the oldest event of the panel's queue into three words at `out`; 1 when `id` is a panel
int SubObj_PopEvent(uint32_t out[3], uint32_t id)
{
	ObjProc_t* p = SubObj_FindPanel(id);
	if(p)
	{
		int r = ButtonPanel_PopEvent((ButtonPanel_t*)p, out);
		if(r && (out[0] == 0x10000006u || out[0] == 0x10000007u))
		{
			static int s_evLogs = 0;
			extern int g_traceAfterClick;
			g_traceAfterClick = 1;
			if(s_evLogs < 12)
			{
				extern void OsSwitch_BootLog(const char* msg);
				extern void OS_CursorGetPos(int* x, int* y);
				ButtonPanel_t* bp = (ButtonPanel_t*)p;
				int mx = 0, my = 0;
				char lbuf[160];
				OS_CursorGetPos(&mx, &my);
				snprintf(lbuf, sizeof(lbuf), "[Click] ev=0x%08x a=0x%08x b=0x%08x focus=%d xy=(%d,%d)",
					out[0], out[1], out[2], bp->focus, mx, my);
				OsSwitch_BootLog(lbuf);
				s_evLogs++;
			}
		}
	}
	return p != NULL;
}

/* "90 B6": paint the buttons of the script's table at `desc` once into
 * window `h`.  0 ok, 1 no such window, 2 the group table is unusable,
 * 3 a button table is. */
int Panel_Draw(uint32_t h, const void* desc, struct Thread* t)
{
	Window_t* win = (Window_t*)Gfx_FindWindow(gGfx, h);
	PanelDesc_t* copy;
	int r;
	if(!win)
		return 1;
	r = Panel_CopyDesc(&copy, (const PanelDescScript_t*)desc, t);
	if(r)
		return r;
	switch(Panel_Paint(win, copy))
	{
		case 0x80000001u: r = 2; break;
		case 0x80000002u: r = 3; break;
		default: r = 0; break;
	}
	Panel_FreeDesc(copy);
	return r;
}

// "90 B7": the same for a sprite-panel table (one sub-sprite per button)
int SprPanel_Draw(uint32_t h, const void* desc, struct Thread* t)
{
	Window_t* win = (Window_t*)Gfx_FindWindow(gGfx, h);
	SpriteDesc_t* copy;
	int r;
	if(!win)
		return 1;
	r = SpritePanel_CopyDesc(&copy, (const SpriteDescScript_t*)desc, t);
	if(r)
		return r;
	switch(SpritePanel_Paint(win, copy))
	{
		case 0x80000001u: r = 2; break;
		case 0x80000002u: r = 3; break;
		default: r = 0; break;
	}
	SpritePanel_FreeDesc(copy);
	return r;
}

typedef struct FocusBtnCand
{
	int32_t l, t, r, b;
	int hx, hy;
} FocusBtnCand_t;

static int IsAdvQuickbarRect(const Rect_t* rc)
{
	int w = rc->r - rc->l;
	int h = rc->b - rc->t;
	/* 1. 底部快捷栏按钮 */
	if(rc->t >= 960 && h <= 120)
		return 1;
	/* 2. 右侧常驻隐藏/功能图标 */
	if(rc->l >= 1750 && rc->t >= 750)
		return 1;
	/* 3. 对话框区域常驻小控件（如说话人旁的语音重播喇叭按钮、关闭按钮等，位于 rc.t >= 700 且面积较小） */
	if(rc->t >= 700 && w <= 200 && h <= 100)
		return 1;
	/* 4. 任意小尺寸常驻图标 */
	if(w <= 150 && h <= 64)
		return 1;
	return 0;
}

static int IsAdvBarOrRightIcon(const Rect_t* rc)
{
	if(rc->t >= 960 && rc->l < 1750 && (rc->b - rc->t) <= 120)
		return 1;
	if(rc->l >= 1750 && rc->t >= 750)
		return 1;
	return 0;
}

int Panel_IsMenuMode(void)
{
	ProcNode_t* n;
	for(n = gProcHead; n; n = n->next)
	{
		ButtonPanel_t* bp;
		int k;
		if(!n->proc || !ObjProc_GetEnabled(n->proc) || n->proc->kind != 0x80)
			continue;
		bp = (ButtonPanel_t*)n->proc;
		if(!bp->started || !bp->inputEnabled || !bp->buttons || bp->total <= 0)
			continue;
		for(k = 0; k < bp->total; k++)
		{
			const PanelInfo_t* info = &bp->buttons[k];
			Rect_t rc;
			int visibleLive = (info->hasBitmap && info->virt && info->virt->vt && info->virt->vt->isVisible &&
				info->virt->vt->screenRect && info->virt->vt->isVisible(info->virt));
			if(visibleLive)
			{
				info->virt->vt->screenRect(info->virt, &rc);
			}
			else if(bp->isSprite && info->hasNavRect)
			{
				rc.l = info->navL;
				rc.t = info->navT;
				rc.r = info->navR;
				rc.b = info->navB;
			}
			else
			{
				continue;
			}
			if(rc.r <= rc.l || rc.b <= rc.t || (rc.r - rc.l >= 1200 && rc.b - rc.t >= 680))
				continue;
			/* 只要存在位于 rc.t < 700 或大尺寸按钮（标题/设置/存档/历史/选择肢/确认弹窗），才判定为全屏菜单 */
			if(!IsAdvQuickbarRect(&rc))
				return 1;
		}
	}
	return 0;
}

typedef struct FocusBtnMeta
{
	ButtonPanel_t* bp;
	int flatIdx;
} FocusBtnMeta_t;

/* mode: 0 = 全部非全屏按钮, 1 = 仅非快捷栏菜单按钮, 2 = 底部快捷栏(y>=960, x<1750) + 右侧图标(队列末尾) */
static int CollectActivePanelButtonsMeta(FocusBtnCand_t* cands, FocusBtnMeta_t* meta, int maxCands, int mode)
{
	ProcNode_t* n;
	int count = 0;
	for(n = gProcHead; n && count < maxCands; n = n->next)
	{
		ButtonPanel_t* bp;
		int k;
		if(!n->proc || !ObjProc_GetEnabled(n->proc) || n->proc->kind != 0x80)
			continue;
		bp = (ButtonPanel_t*)n->proc;
		if(!bp->started || !bp->inputEnabled || !bp->buttons || bp->total <= 0)
			continue;
		for(k = 0; k < bp->total && count < maxCands; k++)
		{
			const PanelInfo_t* info = &bp->buttons[k];
			Rect_t rc;
			int hx, hy, foundHit = 0;
			int visibleLive = (info->hasBitmap && info->virt && info->virt->vt && info->virt->vt->isVisible &&
				info->virt->vt->screenRect && info->virt->vt->isVisible(info->virt));
			if(visibleLive)
			{
				info->virt->vt->screenRect(info->virt, &rc);
			}
			else if(mode == 2 && bp->isSprite && info->hasNavRect)
			{
				rc.l = info->navL;
				rc.t = info->navT;
				rc.r = info->navR;
				rc.b = info->navB;
			}
			else
			{
				continue;
			}
			if(rc.r <= rc.l || rc.b <= rc.t || (rc.r - rc.l >= 1200 && rc.b - rc.t >= 680))
				continue;
			if(mode == 1 && IsAdvQuickbarRect(&rc))
				continue;
			if(mode == 2 && !IsAdvBarOrRightIcon(&rc))
				continue;
			hx = (rc.l + rc.r) / 2;
			hy = (rc.t + rc.b) / 2;
			if(visibleLive)
			{
				if(!info->virt->vt->hitTest || info->virt->vt->hitTest(info->virt, hx - rc.l, hy - rc.t))
					foundHit = 1;
				else
				{
					int sy, sx;
					for(sy = rc.t + 4; sy < rc.b && !foundHit; sy += 8)
					{
						for(sx = rc.l + 4; sx < rc.r; sx += 8)
						{
							if(info->virt->vt->hitTest(info->virt, sx - rc.l, sy - rc.t))
							{
								hx = sx;
								hy = sy;
								foundHit = 1;
								break;
							}
						}
					}
				}
			}
			cands[count].l = rc.l;
			cands[count].t = rc.t;
			cands[count].r = rc.r;
			cands[count].b = rc.b;
			cands[count].hx = hx;
			cands[count].hy = hy;
			if(meta)
			{
				meta[count].bp = bp;
				meta[count].flatIdx = k;
			}
			count++;
		}
	}
	for(int i = 0; i < count; i++)
	{
		for(int j = i + 1; j < count; j++)
		{
			int swap = 0;
			if(mode == 2)
			{
				int rA = (cands[i].l >= 1750);
				int rB = (cands[j].l >= 1750);
				if(rB < rA)
					swap = 1;
				else if(rA == rB)
				{
					if(!rA)
					{
						if(cands[j].hx < cands[i].hx)
							swap = 1;
					}
					else if(cands[j].hy < cands[i].hy || (cands[j].hy == cands[i].hy && cands[j].hx < cands[i].hx))
						swap = 1;
				}
			}
			else
			{
				int ri = cands[i].hy / 24, rj = cands[j].hy / 24;
				if(rj < ri || (rj == ri && cands[j].hx < cands[i].hx))
					swap = 1;
			}
			if(swap)
			{
				FocusBtnCand_t tmp = cands[i];
				cands[i] = cands[j];
				cands[j] = tmp;
				if(meta)
				{
					FocusBtnMeta_t mt = meta[i];
					meta[i] = meta[j];
					meta[j] = mt;
				}
			}
		}
	}
	return count;
}

static int CollectActivePanelButtonsEx(FocusBtnCand_t* cands, int maxCands, int mode)
{
	return CollectActivePanelButtonsMeta(cands, NULL, maxCands, mode);
}

static int CollectActivePanelButtons(FocusBtnCand_t* cands, int maxCands)
{
	int menuMode = Panel_IsMenuMode();
	return CollectActivePanelButtonsEx(cands, maxCands, menuMode ? 1 : 2);
}

void Panel_SetAdvBarHighlight(int btnIdx)
{
	FocusBtnCand_t cands[64];
	FocusBtnMeta_t meta[64];
	int count = CollectActivePanelButtonsMeta(cands, meta, 64, 2);
	if(btnIdx < 0)
	{
		for(int i = 0; i < count; i++)
		{
			ButtonPanel_t* bp = meta[i].bp;
			const PanelVtbl_t* vt = (const PanelVtbl_t*)bp->p.vt;
			if(bp->focus != -1)
			{
				vt->setFocus(bp, -1, 0);
				ObjProc_MarkDirty(&bp->p);
			}
		}
		return;
	}
	if(btnIdx < count)
	{
		ButtonPanel_t* bp = meta[btnIdx].bp;
		const PanelVtbl_t* vt = (const PanelVtbl_t*)bp->p.vt;
		vt->setFocus(bp, meta[btnIdx].flatIdx, 0);
		ObjProc_MarkDirty(&bp->p);
	}
}

int Panel_TriggerQuickbarIdx(int idxFromLeft)
{
	FocusBtnCand_t cands[32];
	int count = CollectActivePanelButtonsEx(cands, 32, 2);
	static int s_qbLogged = 0;
	if(count > 0 && !s_qbLogged)
	{
		extern void OsSwitch_BootLog(const char* msg);
		char lbuf[256];
		int pos = snprintf(lbuf, sizeof(lbuf), "[Quickbar] count=%d:", count);
		for(int i = 0; i < count && pos < (int)sizeof(lbuf) - 20; i++)
			pos += snprintf(lbuf + pos, sizeof(lbuf) - pos, " %d:(%d,%d)", i, cands[i].hx, cands[i].hy);
		OsSwitch_BootLog(lbuf);
		s_qbLogged = 1;
	}
	if(idxFromLeft >= 0 && idxFromLeft < count)
		return Panel_TriggerFocusedClick(cands[idxFromLeft].hx, cands[idxFromLeft].hy);
	return 0;
}

int Panel_MoveFocusDir(int dx, int dy, int curX, int curY, int* outX, int* outY)
{
	FocusBtnCand_t cands[64];
	int count = CollectActivePanelButtons(cands, 64);
	int curIdx = -1, targetIdx = 0;
	static int s_focusLogs = 0;
	if(count <= 0)
		return 0;
	for(int i = 0; i < count; i++)
	{
		if(curX >= cands[i].l && curX <= cands[i].r && curY >= cands[i].t && curY <= cands[i].b)
		{
			curIdx = i;
			break;
		}
	}
	if(curIdx < 0)
	{
		targetIdx = 0;
	}
	else if(count == 1)
	{
		targetIdx = 0;
	}
	else
	{
		int bestScore = 0x7fffffff;
		int bestIdx = -1;
		for(int i = 0; i < count; i++)
		{
			int primary = 0, cross = 0;
			if(i == curIdx)
				continue;
			if(dx < 0)
			{
				if(cands[i].hx >= cands[curIdx].hx - 4) continue;
				primary = cands[curIdx].hx - cands[i].hx;
				cross = (cands[i].hy > cands[curIdx].hy) ? (cands[i].hy - cands[curIdx].hy) : (cands[curIdx].hy - cands[i].hy);
			}
			else if(dx > 0)
			{
				if(cands[i].hx <= cands[curIdx].hx + 4) continue;
				primary = cands[i].hx - cands[curIdx].hx;
				cross = (cands[i].hy > cands[curIdx].hy) ? (cands[i].hy - cands[curIdx].hy) : (cands[curIdx].hy - cands[i].hy);
			}
			else if(dy < 0)
			{
				if(cands[i].hy >= cands[curIdx].hy - 4) continue;
				primary = cands[curIdx].hy - cands[i].hy;
				cross = (cands[i].hx > cands[curIdx].hx) ? (cands[i].hx - cands[curIdx].hx) : (cands[curIdx].hx - cands[i].hx);
			}
			else if(dy > 0)
			{
				if(cands[i].hy <= cands[curIdx].hy + 4) continue;
				primary = cands[i].hy - cands[curIdx].hy;
				cross = (cands[i].hx > cands[curIdx].hx) ? (cands[i].hx - cands[curIdx].hx) : (cands[curIdx].hx - cands[i].hx);
			}
			int score = primary + cross * 2;
			if(score < bestScore)
			{
				bestScore = score;
				bestIdx = i;
			}
		}
		if(bestIdx >= 0)
			targetIdx = bestIdx;
		else
		{
			int step = (dx < 0 || dy < 0) ? -1 : 1;
			targetIdx = (curIdx + step + count) % count;
		}
	}
	if(outX) *outX = cands[targetIdx].hx;
	if(outY) *outY = cands[targetIdx].hy;
	if(!Panel_IsMenuMode())
		Panel_SetAdvBarHighlight(targetIdx);
	if(s_focusLogs < 24)
	{
		extern void OsSwitch_BootLog(const char* msg);
		char lbuf[128];
		snprintf(lbuf, sizeof(lbuf), "[Focus] dir=(%d,%d) idx=%d/%d -> (%d,%d)",
			dx, dy, targetIdx, count, cands[targetIdx].hx, cands[targetIdx].hy);
		OsSwitch_BootLog(lbuf);
		s_focusLogs++;
	}
	return 1;
}

int Panel_EnsureFocusPos(int curX, int curY, int* outX, int* outY)
{
	FocusBtnCand_t cands[64];
	int count = CollectActivePanelButtons(cands, 64);
	if(count <= 0)
		return 0;
	for(int i = 0; i < count; i++)
	{
		if(curX >= cands[i].l && curX <= cands[i].r && curY >= cands[i].t && curY <= cands[i].b)
			return 0;
	}
	if(outX) *outX = cands[0].hx;
	if(outY) *outY = cands[0].hy;
	return 1;
}

int Panel_TriggerFocusedClick(int curX, int curY)
{
	ProcNode_t* n;
	ButtonPanel_t* hitBp = NULL;
	int hitBtn = -1;
	ButtonPanel_t* fallbackBp = NULL;
	int fallbackFirstValid = -1;

	/* Phase 1: full traversal for exact rect hit (prefer topmost/latest panel) */
	for(n = gProcHead; n; n = n->next)
	{
		ButtonPanel_t* bp;
		int k, firstValid = -1;
		if(!n->proc || !ObjProc_GetEnabled(n->proc) || n->proc->kind != 0x80)
			continue;
		bp = (ButtonPanel_t*)n->proc;
		if(!bp->started || !bp->inputEnabled || !bp->buttons || bp->total <= 0)
			continue;
		for(k = 0; k < bp->total; k++)
		{
			const PanelInfo_t* info = &bp->buttons[k];
			Rect_t rc;
			int visibleLive = (info->hasBitmap && info->virt && info->virt->vt && info->virt->vt->isVisible &&
				info->virt->vt->screenRect && info->virt->vt->isVisible(info->virt));
			if(visibleLive)
			{
				info->virt->vt->screenRect(info->virt, &rc);
			}
			else if(bp->isSprite && info->hasNavRect)
			{
				rc.l = info->navL;
				rc.t = info->navT;
				rc.r = info->navR;
				rc.b = info->navB;
			}
			else
			{
				continue;
			}
			if(rc.r <= rc.l || rc.b <= rc.t || (rc.r - rc.l >= 1200 && rc.b - rc.t >= 680))
				continue;
			if(firstValid < 0)
				firstValid = k;
			if(curX >= rc.l && curX <= rc.r && curY >= rc.t && curY <= rc.b)
			{
				hitBp = bp;
				hitBtn = k;
				break;
			}
		}
		if(firstValid >= 0)
		{
			fallbackBp = bp;
			fallbackFirstValid = firstValid;
		}
	}

	/* Phase 2: only if no rect was hit anywhere, fall back to topmost active panel */
	if(!hitBp && fallbackBp)
	{
		hitBp = fallbackBp;
		if(fallbackBp->focus >= 0 && fallbackBp->focus < fallbackBp->total && fallbackBp->buttons[fallbackBp->focus].hasBitmap)
			hitBtn = fallbackBp->focus;
		else
			hitBtn = fallbackFirstValid;
	}

	if(hitBp && hitBtn >= 0)
	{
		const PanelInfo_t* f = &hitBp->buttons[hitBtn];
		const PanelVtbl_t* vt = (const PanelVtbl_t*)hitBp->p.vt;
		vt->setFocus(hitBp, hitBtn, 0);
		if(vt->decide(hitBp, hitBtn, 1))
		{
			extern void OsSwitch_BootLog(const char* msg);
			extern int g_traceAfterClick;
			char lbuf[160];
			snprintf(lbuf, sizeof(lbuf), "[PanelClick] panel_id=%u btn=%d group=%d index=%d xy=(%d,%d)",
				hitBp->p.id, hitBtn, f->group, f->index, curX, curY);
			OsSwitch_BootLog(lbuf);
			g_traceAfterClick = 1;
			if(hitBp->selectOnDecide)
				vt->setSelection(hitBp, f->group, f->index);
			if(vt->finishOnDecide(hitBp))
				hitBp->started = 0;
			return 1;
		}
	}
	return 0;
}

int Panel_GetMenuCandPos(int idx, int* outX, int* outY, int* outCount)
{
	FocusBtnCand_t cands[64];
	int count = CollectActivePanelButtonsEx(cands, 64, 1);
	if(outCount) *outCount = count;
	if(idx < 0 || idx >= count)
		return 0;
	if(outX) *outX = cands[idx].hx;
	if(outY) *outY = cands[idx].hy;
	return 1;
}
