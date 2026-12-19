/*
 * This file is part of OpenBGI (https://openbgi.net).
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * events.c - SDL2 Event loop, Joy-Con / Gamepad, Touchscreen and Input mapping for Nintendo Switch
 */
#include "switch_internal.h"

extern void OsSwitch_ScreenToClient(int* x, int* y);
extern void OsSwitch_ClientToScreen(int* x, int* y);
extern void OsSwitch_GetOutputSize(int* outW, int* outH);
extern void OsSwitch_ForcePresent(void);
extern void OsSwitch_NotifyCursorMove(void);
extern void OsSwitch_AudioTick(void);
extern int Input_MoveFocusDir(int dx, int dy, int curX, int curY, int* outX, int* outY);
extern int Panel_EnsureFocusPos(int curX, int curY, int* outX, int* outY);
extern int Panel_TriggerFocusedClick(int curX, int curY);

volatile int g_bgiPrologueReached = 0;

void OS_SetEventHandlers(const OsEventHandlers_t* h)
{
	if(h)
		gSwitch.handlers = *h;
	else
		memset(&gSwitch.handlers, 0, sizeof(gSwitch.handlers));
}

void OS_PostQuit(void)
{
	gSwitch.quitPosted = 1;
}

void OS_DragAccept(int accept)
{
	BGI_UNUSED(accept);
}

/* 打开全部已连接的手柄。SDL 的事件只对 SDL_GameControllerOpen 过的
 * 设备发出 SDL_CONTROLLERBUTTON*，所以主机启动时和之后插入的手柄都
 * 必须显式打开；否则 A/B/十字键/摇杆一律收不到。 */
static void PadOpen(int deviceIndex)
{
	SDL_JoystickID id;
	int i;
	if(deviceIndex < 0 || !SDL_IsGameController(deviceIndex))
		return;
	/* 事件队列里排着的 SDL_CONTROLLERDEVICEADDED 会重复报告已打开的
	 * 设备：按实例 ID 去重，免得一个手柄占两个槽、按键报两遍 */
	id = SDL_JoystickGetDeviceInstanceID(deviceIndex);
	for(i = 0; i < (int)BGI_COUNTOF(gSwitch.pads); i++)
	{
		SDL_GameController* p = gSwitch.pads[i];
		if(p && SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(p)) == id)
			return;
	}
	for(i = 0; i < (int)BGI_COUNTOF(gSwitch.pads); i++)
	{
		if(!gSwitch.pads[i])
		{
			gSwitch.pads[i] = SDL_GameControllerOpen(deviceIndex);
			return;
		}
	}
}

static void PadClose(SDL_JoystickID id)
{
	int i;
	for(i = 0; i < (int)BGI_COUNTOF(gSwitch.pads); i++)
	{
		SDL_GameController* p = gSwitch.pads[i];
		if(!p)
			continue;
		if(SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(p)) == id)
		{
			SDL_GameControllerClose(p);
			gSwitch.pads[i] = NULL;
			return;
		}
	}
}

void OsSwitch_PadsInit(void)
{
	int i, n = SDL_NumJoysticks();
	for(i = 0; i < n; i++)
		PadOpen(i);
}

void OsSwitch_PadsShutdown(void)
{
	int i;
	for(i = 0; i < (int)BGI_COUNTOF(gSwitch.pads); i++)
	{
		if(gSwitch.pads[i])
		{
			SDL_GameControllerClose(gSwitch.pads[i]);
			gSwitch.pads[i] = NULL;
		}
	}
}

void OS_CursorSetShape(int shape)
{
	BGI_UNUSED(shape);
}

void OS_CursorShow(int show)
{
	BGI_UNUSED(show);
}

void OS_CursorGetPos(int* x, int* y)
{
	if(x) *x = gSwitch.mouseX;
	if(y) *y = gSwitch.mouseY;
}

void OS_CursorSetPos(int x, int y)
{
	int gw = gSwitch.clientW > 0 ? gSwitch.clientW : 800;
	int gh = gSwitch.clientH > 0 ? gSwitch.clientH : 600;
	if(x < 0) x = 0;
	if(y < 0) y = 0;
	if(x >= gw) x = gw - 1;
	if(y >= gh) y = gh - 1;
	gSwitch.mouseX = x;
	gSwitch.mouseY = y;
	if(gSwitch.handlers.mouse_move)
		gSwitch.handlers.mouse_move(x, y);
}

void OS_ScreenToClient(int* x, int* y)
{
	BGI_UNUSED(x);
	BGI_UNUSED(y);
}

void OS_ClientToScreen(int* x, int* y)
{
	BGI_UNUSED(x);
	BGI_UNUSED(y);
}

int OS_MouseButtonsSwapped(void)
{
	return 0;
}

int OS_KeyState(int vk)
{
	if(vk >= 0 && vk < 256)
		return gSwitch.keys[vk] ? 0x8000 : 0;
	return 0;
}

void OS_KeyboardState(uint8_t out[256])
{
	if(!out)
		return;
	for(int i = 0; i < 256; i++)
	{
		out[i] = gSwitch.keys[i] ? 0x80 : 0x00;
	}
}

static void LogRightOrKey(const char* src, int vk)
{
	static int s_rkLogs = 0;
	if(s_rkLogs < 12)
	{
		extern void OsSwitch_BootLog(const char* msg);
		extern int Panel_IsMenuMode(void);
		char lbuf[128];
		snprintf(lbuf, sizeof(lbuf), "[RightOrKey] src=%s vk=0x%02x menu=%d",
			src ? src : "?", vk, Panel_IsMenuMode());
		OsSwitch_BootLog(lbuf);
		s_rkLogs++;
	}
}

/* 记录按键状态 */
static void SetKey(int vk, int down)
{
	if(vk > 0 && vk < 256)
	{
		gSwitch.keys[vk] = down ? 1 : 0;
		if(down && (vk == 0x02 || vk == 0x1B || vk == 0x20))
			LogRightOrKey("SetKey", vk);
		if(down && vk != 0x01)
		{
			extern int g_traceAfterTitle;
			if(g_traceAfterTitle)
			{
				extern void OsSwitch_BootLog(const char* msg);
				static int s_setKeyLogs = 0;
				if(s_setKeyLogs < 60)
				{
					char lbuf[64];
					snprintf(lbuf, sizeof(lbuf), "[SetKey] vk=0x%X", vk);
					OsSwitch_BootLog(lbuf);
					s_setKeyLogs++;
				}
			}
		}
	}
}

/* SDL 键码转 Win32 Virtual Key (VK_*) */
static int SdlKeyToVk(SDL_Keycode k)
{
	if(k >= SDLK_a && k <= SDLK_z)
		return 0x41 + (k - SDLK_a);
	if(k >= SDLK_0 && k <= SDLK_9)
		return 0x30 + (k - SDLK_0);

	switch(k)
	{
		case SDLK_RETURN:    return 0x0D; // VK_RETURN
		case SDLK_ESCAPE:    return 0x1B; // VK_ESCAPE
		case SDLK_BACKSPACE: return 0x08; // VK_BACK
		case SDLK_TAB:       return 0x09; // VK_TAB
		case SDLK_SPACE:     return 0x20; // VK_SPACE
		case SDLK_LCTRL:
		case SDLK_RCTRL:     return 0x11; // VK_CONTROL
		case SDLK_LSHIFT:
		case SDLK_RSHIFT:    return 0x10; // VK_SHIFT
		case SDLK_LALT:
		case SDLK_RALT:      return 0x12; // VK_MENU
		case SDLK_UP:        return 0x26; // VK_UP
		case SDLK_DOWN:      return 0x28; // VK_DOWN
		case SDLK_LEFT:      return 0x25; // VK_LEFT
		case SDLK_RIGHT:     return 0x27; // VK_RIGHT
		case SDLK_PAGEUP:    return 0x21; // VK_PRIOR
		case SDLK_PAGEDOWN:  return 0x22; // VK_NEXT
		case SDLK_HOME:      return 0x24; // VK_HOME
		case SDLK_END:       return 0x23; // VK_END
		case SDLK_INSERT:    return 0x2D; // VK_INSERT
		case SDLK_DELETE:    return 0x2E; // VK_DELETE
		case SDLK_F1:        return 0x70;
		case SDLK_F2:        return 0x71;
		case SDLK_F3:        return 0x72;
		case SDLK_F4:        return 0x73;
		case SDLK_F5:        return 0x74;
		case SDLK_F6:        return 0x75;
		case SDLK_F7:        return 0x76;
		case SDLK_F8:        return 0x77;
		case SDLK_F9:        return 0x78;
		case SDLK_F10:       return 0x79;
		case SDLK_F11:       return 0x7A;
		case SDLK_F12:       return 0x7B;
		default:             return 0;
	}
}

/* 处理鼠标/触控点击与双击判断 */
static void OnMouseDown(int btn, int cx, int cy)
{
	gSwitch.mouseX = cx;
	gSwitch.mouseY = cy;

#ifdef BGI_INPUT_TRACE
	{ // (debug) the input coordinate trace for the menu mapping
		FILE* f = fopen("sdmc:/switch/openbgi/input_log.txt", "a");
		if(f)
		{
			fprintf(f, "down btn=%d x=%d y=%d\n", btn, cx, cy);
			fclose(f);
		}
	}
#endif

	int vk = (btn == 0) ? 0x01 : (btn == 1 ? 0x02 : 0x04);
	if(btn == 1)
		LogRightOrKey("OnMouseDown1", vk);
	SetKey(vk, 1);

	uint32_t now = OS_TicksMs();
	int isDbl = (btn == gSwitch.lastClickBtn &&
	             (now - gSwitch.lastClickTime) <= 400 &&
	             abs(cx - gSwitch.lastClickX) <= 15 &&
	             abs(cy - gSwitch.lastClickY) <= 15);

	gSwitch.lastClickBtn = btn;
	gSwitch.lastClickTime = now;
	gSwitch.lastClickX = cx;
	gSwitch.lastClickY = cy;

	/* WM_?BUTTONDBLCLK 语义：双击通知先于按下本身触发 */
	if(isDbl && gSwitch.handlers.double_click)
	{
		gSwitch.handlers.double_click(btn);
	}
	if(gSwitch.handlers.mouse_button)
	{
		gSwitch.handlers.mouse_button(btn, 1, cx, cy);
	}
}

static void OnMouseUp(int btn, int cx, int cy)
{
	gSwitch.mouseX = cx;
	gSwitch.mouseY = cy;

	int vk = (btn == 0) ? 0x01 : (btn == 1 ? 0x02 : 0x04);
	SetKey(vk, 0);

	if(gSwitch.handlers.mouse_button)
		gSwitch.handlers.mouse_button(btn, 0, cx, cy);
}

/* Switch 手柄按键映射为 Galgame 核心操作 */
static void HandleControllerButton(Uint8 btn, bool down)
{
	switch(btn)
	{
		/* B 键: 确认 / 前进 / 鼠标左键 */
		case SDL_CONTROLLER_BUTTON_B:
			SetKey(0x0D, down); // VK_RETURN
			if(down)
			{
				if(gSwitch.handlers.key_down) gSwitch.handlers.key_down(0x0D, 0);
				OnMouseDown(0, gSwitch.mouseX, gSwitch.mouseY);
			}
			else
			{
				if(gSwitch.handlers.key_up) gSwitch.handlers.key_up(0x0D);
				OnMouseUp(0, gSwitch.mouseX, gSwitch.mouseY);
			}
			break;

		/* A 键: 取消 / 返回 / 鼠标右键 */
		case SDL_CONTROLLER_BUTTON_A:
			SetKey(0x1B, down); // VK_ESCAPE
			if(down)
			{
				if(gSwitch.handlers.key_down) gSwitch.handlers.key_down(0x1B, 0);
				OnMouseDown(1, gSwitch.mouseX, gSwitch.mouseY);
			}
			else
			{
				if(gSwitch.handlers.key_up) gSwitch.handlers.key_up(0x1B);
				OnMouseUp(1, gSwitch.mouseX, gSwitch.mouseY);
			}
			break;

		/* X 键: 点击 Q.Save (530, 575) */
		case SDL_CONTROLLER_BUTTON_X:
			if(down)
				OnMouseDown(0, 530, 575);
			else
				OnMouseUp(0, 530, 575);
			break;

		/* Y 键: 点击 System 设置 (445, 575) */
		case SDL_CONTROLLER_BUTTON_Y:
			if(down)
				OnMouseDown(0, 445, 575);
			else
				OnMouseUp(0, 445, 575);
			break;

		/* L 键: 点击 Q.Load (615, 575) */
		case SDL_CONTROLLER_BUTTON_LEFTSHOULDER:
			if(down)
				OnMouseDown(0, 615, 575);
			else
				OnMouseUp(0, 615, 575);
			break;

		/* R / ZR 键: 快进 (Skip, 按住 Ctrl) */
		case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER:
			SetKey(0x11, down); // VK_CONTROL
			if(down && gSwitch.handlers.key_down) gSwitch.handlers.key_down(0x11, 0);
			if(!down && gSwitch.handlers.key_up) gSwitch.handlers.key_up(0x11);
			break;

		/* Plus (+) 键: 点击 Save (275, 575) */
		case SDL_CONTROLLER_BUTTON_START:
			if(down)
				OnMouseDown(0, 275, 575);
			else
				OnMouseUp(0, 275, 575);
			break;

		/* Minus (-) 键: 点击 Load (360, 575) */
		case SDL_CONTROLLER_BUTTON_BACK:
			if(down)
				OnMouseDown(0, 360, 575);
			else
				OnMouseUp(0, 360, 575);
			break;

		/* 十字键方向 */
		case SDL_CONTROLLER_BUTTON_DPAD_UP:
			SetKey(0x26, down);
			if(down && gSwitch.handlers.key_down) gSwitch.handlers.key_down(0x26, 0);
			if(!down && gSwitch.handlers.key_up) gSwitch.handlers.key_up(0x26);
			break;
		case SDL_CONTROLLER_BUTTON_DPAD_DOWN:
			SetKey(0x28, down);
			if(down && gSwitch.handlers.key_down) gSwitch.handlers.key_down(0x28, 0);
			if(!down && gSwitch.handlers.key_up) gSwitch.handlers.key_up(0x28);
			break;
		case SDL_CONTROLLER_BUTTON_DPAD_LEFT:
			SetKey(0x25, down);
			if(down && gSwitch.handlers.key_down) gSwitch.handlers.key_down(0x25, 0);
			if(!down && gSwitch.handlers.key_up) gSwitch.handlers.key_up(0x25);
			break;
		case SDL_CONTROLLER_BUTTON_DPAD_RIGHT:
			SetKey(0x27, down);
			if(down && gSwitch.handlers.key_down) gSwitch.handlers.key_down(0x27, 0);
			if(!down && gSwitch.handlers.key_up) gSwitch.handlers.key_up(0x27);
			break;

		default:
			break;
	}
}

/* 核心事件泵：每帧被上层循环驱动 */
#ifdef __SWITCH__
static PadState gNxPad;
static bool gNxInputInited = false;
static bool gTouchWasDown = false;
static int gTouchLastBtn = 0;
static int gClickLatchFrames = 0;
static int gClickLatchX = 0;
static int gClickLatchY = 0;
static int gRightLatchFrames = 0;
static int gRightLatchX = 0;
static int gRightLatchY = 0;
static int gEscLatchFrames = 0;
static int gSpaceLatchFrames = 0;
static int gAutoLatchFrames = 0;
static int gReturnLatchFrames = 0;
static int gPageUpLatchFrames = 0;
static int g_advBarFocused = 0;

static void OsSwitch_ResetToSafeCenter(void)
{
	extern void Panel_SetAdvBarHighlight(int btnIdx);
	g_advBarFocused = 0;
	Panel_SetAdvBarHighlight(-1);
	gSwitch.mouseX = gSwitch.clientW > 0 ? gSwitch.clientW/2 : 400;
	gSwitch.mouseY = gSwitch.clientH > 0 ? gSwitch.clientH/2 : 300;
	if(gSwitch.handlers.mouse_move)
		gSwitch.handlers.mouse_move(gSwitch.mouseX, gSwitch.mouseY);
	OsSwitch_NotifyCursorMove();
	OsSwitch_ForcePresent();
}

static void OsSwitch_TriggerCleanLeftClick(int x, int y)
{
	gSwitch.mouseX = x;
	gSwitch.mouseY = y;
	if(gSwitch.handlers.mouse_move)
		gSwitch.handlers.mouse_move(x, y);
	gClickLatchX = x;
	gClickLatchY = y;
	SetKey(0x01, 1);
	OnMouseDown(0, x, y);
	gClickLatchFrames = 1;
}

static void OsSwitch_TriggerCleanRightClick(int x, int y)
{
	extern int Panel_IsMenuMode(void);
	extern void OsSwitch_BootLog(const char* msg);
	static int s_rcLogs = 0;
	if(s_rcLogs < 15)
	{
		char lbuf[128];
		snprintf(lbuf, sizeof(lbuf), "[RightClick] menu=%d bar=%d xy=(%d,%d)",
			Panel_IsMenuMode(), g_advBarFocused, x, y);
		OsSwitch_BootLog(lbuf);
		s_rcLogs++;
	}
	SetKey(0x02, 1);
	OnMouseDown(1, x, y);
	gRightLatchX = x;
	gRightLatchY = y;
	gRightLatchFrames = 1;
}

static void OsSwitch_TriggerBacklog(void)
{
	SetKey(0x21, 1);
	if(gSwitch.handlers.key_down)
		gSwitch.handlers.key_down(0x21, 0);
	gPageUpLatchFrames = 2;
	if(gSwitch.handlers.mouse_wheel)
		gSwitch.handlers.mouse_wheel(120);
}

static void OsSwitch_PollNativeInput(int* gotEvent)
{
	extern int Panel_IsMenuMode(void);
	extern int Panel_TriggerQuickbarIdx(int idxFromLeft);
	if(!gNxInputInited)
	{
		padConfigureInput(1, HidNpadStyleSet_NpadStandard);
		padInitializeDefault(&gNxPad);
		hidInitializeTouchScreen();
		SDL_ShowCursor(SDL_DISABLE);
		gSwitch.mouseX = gSwitch.clientW > 0 ? gSwitch.clientW/2 : 400;
		gSwitch.mouseY = gSwitch.clientH > 0 ? gSwitch.clientH/2 : 300;
		if(gSwitch.handlers.mouse_move)
			gSwitch.handlers.mouse_move(gSwitch.mouseX, gSwitch.mouseY);
		gNxInputInited = true;
	}

	padUpdate(&gNxPad);
	u64 kDown = padGetButtonsDown(&gNxPad);
	u64 kUp   = padGetButtonsUp(&gNxPad);
	u64 kHeld = padGetButtons(&gNxPad);
	int menuMode = Panel_IsMenuMode();
	if(menuMode)
		g_advBarFocused = 0;
	if(kDown != 0 && kDown != HidNpadButton_A)
	{
		extern void OsSwitch_BootLog(const char* msg);
		static int s_padDownLogs = 0;
		if(s_padDownLogs < 50)
		{
			char lbuf[96];
			snprintf(lbuf, sizeof(lbuf), "[PadDown] kDown=0x%llx menu=%d bar=%d",
				(unsigned long long)kDown, menuMode, g_advBarFocused);
			OsSwitch_BootLog(lbuf);
			s_padDownLogs++;
		}
	}

	/* 1. 左摇杆 + 十字方向键 */
	static uint32_t sLastNavMs = 0;
	HidAnalogStickState stick = padGetStickPos(&gNxPad, 0);
	int navX = 0, navY = 0;
	if(kDown & HidNpadButton_Left)  navX = -1;
	else if(kDown & HidNpadButton_Right) navX = 1;
	if(kDown & HidNpadButton_Up)    navY = -1;
	else if(kDown & HidNpadButton_Down)  navY = 1;

	if(navX == 0 && navY == 0)
	{
		int stickX = (abs(stick.x) > 16000) ? (stick.x > 0 ? 1 : -1) : 0;
		int stickY = (abs(stick.y) > 16000) ? (stick.y > 0 ? -1 : 1) : 0;
		if(stickX != 0 || stickY != 0)
		{
			uint32_t now = OS_TicksMs();
			if(now - sLastNavMs >= 180)
			{
				navX = stickX;
				navY = stickY;
				sLastNavMs = now;
			}
		}
	}
	else
	{
		sLastNavMs = OS_TicksMs();
	}

	if(menuMode)
	{
		if(navX != 0 || navY != 0)
		{
			int fx = gSwitch.mouseX, fy = gSwitch.mouseY;
			if(Input_MoveFocusDir(navX, navY, gSwitch.mouseX, gSwitch.mouseY, &fx, &fy))
			{
				gSwitch.mouseX = fx;
				gSwitch.mouseY = fy;
				if(gSwitch.handlers.mouse_move)
					gSwitch.handlers.mouse_move(gSwitch.mouseX, gSwitch.mouseY);
				OsSwitch_NotifyCursorMove();
				OsSwitch_ForcePresent();
				*gotEvent = 1;
			}
		}
	}
	else
	{
		if(navX != 0)
		{
			int fx = gSwitch.mouseX, fy = gSwitch.mouseY;
			g_advBarFocused = 1;
			if(Input_MoveFocusDir(navX, 0, gSwitch.mouseX, gSwitch.mouseY, &fx, &fy))
			{
				gSwitch.mouseX = fx;
				gSwitch.mouseY = fy;
				if(gSwitch.handlers.mouse_move)
					gSwitch.handlers.mouse_move(gSwitch.mouseX, gSwitch.mouseY);
				OsSwitch_NotifyCursorMove();
				OsSwitch_ForcePresent();
				*gotEvent = 1;
			}
		}
		else if(navY != 0 && g_advBarFocused)
		{
			/* 处于功能栏聚焦时，先尝试上下导航（适配右侧竖排/网格功能键），无目标再脱离功能栏 */
			int fx = gSwitch.mouseX, fy = gSwitch.mouseY;
			if(Input_MoveFocusDir(0, navY, gSwitch.mouseX, gSwitch.mouseY, &fx, &fy))
			{
				gSwitch.mouseX = fx;
				gSwitch.mouseY = fy;
				if(gSwitch.handlers.mouse_move)
					gSwitch.handlers.mouse_move(gSwitch.mouseX, gSwitch.mouseY);
				OsSwitch_NotifyCursorMove();
				OsSwitch_ForcePresent();
			}
			else
			{
				OsSwitch_ResetToSafeCenter();
			}
			*gotEvent = 1;
		}
		else if(navY < 0 && (kDown & HidNpadButton_Up))
		{
			OsSwitch_TriggerBacklog();
			*gotEvent = 1;
		}
		else if(navY > 0 && (kDown & HidNpadButton_Down))
		{
			OsSwitch_ResetToSafeCenter();
			OsSwitch_TriggerCleanLeftClick(gSwitch.mouseX, gSwitch.mouseY);
			*gotEvent = 1;
		}
	}

	/* 1b. 右摇杆: 平滑自由虚拟鼠标光标 (可自由指点任意存档槽/设置滑块/功能键) */
	{
		HidAnalogStickState rstick = padGetStickPos(&gNxPad, 1);
		static uint32_t sLastRStickMs = 0;
		if(abs(rstick.x) > 4500 || abs(rstick.y) > 4500)
		{
			uint32_t now = OS_TicksMs();
			if(now - sLastRStickMs >= 16)
			{
				int gw = gSwitch.clientW > 0 ? gSwitch.clientW : 800;
				int gh = gSwitch.clientH > 0 ? gSwitch.clientH : 600;
				int dx = (abs(rstick.x) > 4500) ? (rstick.x / 1800) : 0;
				int dy = (abs(rstick.y) > 4500) ? (-rstick.y / 1800) : 0;
				int nx = gSwitch.mouseX + dx;
				int ny = gSwitch.mouseY + dy;
				if(nx < 0) nx = 0;
				if(ny < 0) ny = 0;
				if(nx >= gw) nx = gw - 1;
				if(ny >= gh) ny = gh - 1;
				gSwitch.mouseX = nx;
				gSwitch.mouseY = ny;
				g_advBarFocused = 1;
				if(gSwitch.handlers.mouse_move)
					gSwitch.handlers.mouse_move(nx, ny);
				OsSwitch_NotifyCursorMove();
				sLastRStickMs = now;
				*gotEvent = 1;
			}
		}
	}

	/* 单次边沿左键点击状态机: 按下 1 帧后，下一帧自动抬起 */
	if(gClickLatchFrames > 0)
	{
		gClickLatchFrames--;
		if(gClickLatchFrames == 0)
		{
			SetKey(0x01, 0);
			OnMouseUp(0, gClickLatchX, gClickLatchY);
		}
		*gotEvent = 1;
	}

	/* 单次边沿右键取消状态机: 按下 1 帧后，下一帧自动抬起 */
	if(gRightLatchFrames > 0)
	{
		gRightLatchFrames--;
		if(gRightLatchFrames == 0)
		{
			SetKey(0x02, 0); /* VK_RBUTTON */
			OnMouseUp(1, gRightLatchX, gRightLatchY);
			*gotEvent = 1;
		}
	}

	/* 2 帧空格 / Auto 脉冲 */
	if(gSpaceLatchFrames > 0 && --gSpaceLatchFrames == 0)
	{
		SetKey(0x20, 0);
		if(gSwitch.handlers.key_up) gSwitch.handlers.key_up(0x20);
	}
	if(gAutoLatchFrames > 0 && --gAutoLatchFrames == 0)
	{
		SetKey(0x41, 0);
		if(gSwitch.handlers.key_up) gSwitch.handlers.key_up(0x41);
	}
	if(gReturnLatchFrames > 0 && --gReturnLatchFrames == 0)
	{
		SetKey(0x0D, 0);
		if(gSwitch.handlers.key_up) gSwitch.handlers.key_up(0x0D);
	}
	if(gEscLatchFrames > 0 && --gEscLatchFrames == 0)
	{
		SetKey(0x1B, 0);
		if(gSwitch.handlers.key_up) gSwitch.handlers.key_up(0x1B);
	}
	if(gPageUpLatchFrames > 0 && --gPageUpLatchFrames == 0)
	{
		SetKey(0x21, 0);
		if(gSwitch.handlers.key_up) gSwitch.handlers.key_up(0x21);
	}

	/* 2. A 键 (HidNpadButton_A = 0x1, Switch 右侧键): 确认 / 推进对话 */
	if(kDown & HidNpadButton_A)
	{
		static int s_aConfirmLogs = 0;
		if(menuMode)
		{
			int fx = gSwitch.mouseX, fy = gSwitch.mouseY;
			if(Panel_EnsureFocusPos(gSwitch.mouseX, gSwitch.mouseY, &fx, &fy))
			{
				gSwitch.mouseX = fx;
				gSwitch.mouseY = fy;
			}
			if(gSwitch.handlers.mouse_move)
				gSwitch.handlers.mouse_move(gSwitch.mouseX, gSwitch.mouseY);
			if(!Panel_TriggerFocusedClick(gSwitch.mouseX, gSwitch.mouseY))
				OsSwitch_TriggerCleanLeftClick(gSwitch.mouseX, gSwitch.mouseY);
		}
		else if(g_advBarFocused)
		{
			if(gSwitch.handlers.mouse_move)
				gSwitch.handlers.mouse_move(gSwitch.mouseX, gSwitch.mouseY);
			if(!Panel_TriggerFocusedClick(gSwitch.mouseX, gSwitch.mouseY))
				OsSwitch_TriggerCleanLeftClick(gSwitch.mouseX, gSwitch.mouseY);
			OsSwitch_ResetToSafeCenter();
		}
		else
		{
			OsSwitch_ResetToSafeCenter();
			OsSwitch_TriggerCleanLeftClick(gSwitch.mouseX, gSwitch.mouseY);
		}
		if(s_aConfirmLogs < 20)
		{
			extern void OsSwitch_BootLog(const char* msg);
			char lbuf[128];
			snprintf(lbuf, sizeof(lbuf), "[Input] A Confirm (menu=%d bar=%d) at (%d,%d)",
				menuMode, g_advBarFocused, gSwitch.mouseX, gSwitch.mouseY);
			OsSwitch_BootLog(lbuf);
			s_aConfirmLogs++;
		}
		{
			extern int g_stepTrace;
			g_stepTrace = 25;
		}
		*gotEvent = 1;
	}

	/* 3. B 键 (HidNpadButton_B = 0x2, Switch 底部键): 取消 / 返回 / 脱离底部功能栏 */
	if(kDown & HidNpadButton_B)
	{
		static int s_bCancelLogs = 0;
		if(menuMode)
		{
			g_advBarFocused = 0;
			OsSwitch_TriggerCleanRightClick(gSwitch.mouseX, gSwitch.mouseY);
		}
		else if(g_advBarFocused)
		{
			OsSwitch_ResetToSafeCenter();
		}
		if(s_bCancelLogs < 20)
		{
			extern void OsSwitch_BootLog(const char* msg);
			char lbuf[112];
			snprintf(lbuf, sizeof(lbuf), "[Input] B Cancel (menu=%d bar=%d) at (%d,%d)",
				menuMode, g_advBarFocused, gSwitch.mouseX, gSwitch.mouseY);
			OsSwitch_BootLog(lbuf);
			s_bCancelLogs++;
		}
		*gotEvent = 1;
	}

	/* 4. X 键 (HidNpadButton_X): 脱离功能栏并将光标移至 center 发送干净左键推进剧情 */
	if(kDown & HidNpadButton_X)
	{
		OsSwitch_ResetToSafeCenter();
		OsSwitch_TriggerCleanLeftClick(gSwitch.mouseX, gSwitch.mouseY);
		*gotEvent = 1;
	}

	/* 5. Y 键: 切换 Auto 自动播放 (2 帧 'A' 键脉冲) */
	if(kDown & HidNpadButton_Y)
	{
		SetKey(0x41, 1);
		if(gSwitch.handlers.key_down) gSwitch.handlers.key_down(0x41, 0);
		gAutoLatchFrames = 2;
		*gotEvent = 1;
	}

	/* 6. R 键: 按住持续注入 VK_CONTROL 快进对话 */
	if(kDown & HidNpadButton_R)
	{
		SetKey(0x11, 1);
		if(gSwitch.handlers.key_down) gSwitch.handlers.key_down(0x11, 0);
		*gotEvent = 1;
	}
	if(kUp & HidNpadButton_R)
	{
		SetKey(0x11, 0);
		if(gSwitch.handlers.key_up) gSwitch.handlers.key_up(0x11);
		*gotEvent = 1;
	}

	/* 7. ZR 键: 点按触发 Skip 快进按钮 */
	if(kDown & HidNpadButton_ZR)
	{
		if(!Panel_TriggerQuickbarIdx(5))
		{
			SetKey(0x11, 1);
			if(gSwitch.handlers.key_down) gSwitch.handlers.key_down(0x11, 0);
		}
		*gotEvent = 1;
	}
	if(kUp & HidNpadButton_ZR)
	{
		if(kHeld & HidNpadButton_R)
		{
			SetKey(0x11, 1);
		}
		else
		{
			SetKey(0x11, 0);
			if(gSwitch.handlers.key_up) gSwitch.handlers.key_up(0x11);
		}
		*gotEvent = 1;
	}

	/* 8. L 键: 快速存档 (Q.Save) */
	if(kDown & HidNpadButton_L)
	{
		Panel_TriggerQuickbarIdx(0);
		*gotEvent = 1;
	}

	/* 9. ZL 键: 快速读档 (Q.Load) */
	if(kDown & HidNpadButton_ZL)
	{
		Panel_TriggerQuickbarIdx(1);
		*gotEvent = 1;
	}

	/* 10. + 键: 打开系统设置 (Config) */
	if(kDown & HidNpadButton_Plus)
	{
		if(!Panel_TriggerQuickbarIdx(7))
		{
			SetKey(0x1B, 1);
			if(gSwitch.handlers.key_down) gSwitch.handlers.key_down(0x1B, 0);
			gEscLatchFrames = 2;
		}
		*gotEvent = 1;
	}

	/* 11. - 键: 打开存档菜单 (Save) / L+R+Minus 组合键刷写性能日志 */
	if((kHeld & (HidNpadButton_L | HidNpadButton_R)) == (HidNpadButton_L | HidNpadButton_R) && (kDown & HidNpadButton_Minus))
	{
		extern void OsSwitch_PerfFlushLog(const char* reason);
		OsSwitch_PerfFlushLog("hotkey");
	}
	else if(kDown & HidNpadButton_Minus)
	{
		Panel_TriggerQuickbarIdx(2);
		*gotEvent = 1;
	}

	/* 5. 触屏映射: 1280x720 屏幕 (160..1119, 0..719) -> 游戏 (0..799, 0..599) */
	HidTouchScreenState touch = {0};
	if(hidGetTouchScreenStates(&touch, 1) && touch.count > 0)
	{
		int sw, sh;
		OsSwitch_GetOutputSize(&sw, &sh);
		int tx = ((int)touch.touches[0].x * sw) / 1280;
		int ty = ((int)touch.touches[0].y * sh) / 720;
		OsSwitch_ScreenToClient(&tx, &ty);
		gSwitch.mouseX = tx;
		gSwitch.mouseY = ty;
		if(gSwitch.handlers.mouse_move)
			gSwitch.handlers.mouse_move(tx, ty);
		if(!gTouchWasDown)
		{
			gTouchLastBtn = (touch.count >= 2) ? 1 : 0;
			{
				extern void OsSwitch_BootLog(const char* msg);
				static int s_touchLogs = 0;
				if(s_touchLogs < 15)
				{
					char lbuf[96];
					snprintf(lbuf, sizeof(lbuf), "[Touch] btn=%d xy=(%d,%d)", gTouchLastBtn, tx, ty);
					OsSwitch_BootLog(lbuf);
					s_touchLogs++;
				}
			}
			OnMouseDown(gTouchLastBtn, tx, ty);
			gTouchWasDown = true;
		}
		*gotEvent = 1;
	}
	else if(gTouchWasDown)
	{
		OnMouseUp(gTouchLastBtn, gSwitch.mouseX, gSwitch.mouseY);
		gTouchWasDown = false;
		*gotEvent = 1;
	}
}
#endif

int OS_PumpMessages(void)
{
	if(gSwitch.quitPosted)
	{
		gSwitch.quitPosted = 0;
		if(gSwitch.handlers.quit)
			gSwitch.handlers.quit();
		return 1;
	}

	int nativeGot = 0;
#ifdef __SWITCH__
	extern void OsSwitch_CpuBoostTick(void);
	OsSwitch_CpuBoostTick();
	OsSwitch_PollNativeInput(&nativeGot);
	OsSwitch_AudioTick();
#endif

	if(gSwitch.closeRequested)
	{
		gSwitch.closeRequested = 0;
		if(gSwitch.handlers.close_request)
			gSwitch.handlers.close_request();
		return 1;
	}

	SDL_Event ev;
	int gotEvent = 0;
	static int activatedOnce; // 主机没有窗口焦点概念：首次泵消息即视为激活
	if(!activatedOnce)
	{
		activatedOnce = 1;
		if(gSwitch.handlers.activate)
			gSwitch.handlers.activate(1);
	}

	while(SDL_PollEvent(&ev))
	{
		gotEvent = 1;
		switch(ev.type)
		{
			case SDL_QUIT:
				if(gSwitch.handlers.close_request)
					gSwitch.handlers.close_request();
				break;

			case SDL_WINDOWEVENT:
				if(ev.window.event == SDL_WINDOWEVENT_FOCUS_GAINED)
				{
					if(gSwitch.handlers.activate)
						gSwitch.handlers.activate(1);
				}
				else if(ev.window.event == SDL_WINDOWEVENT_FOCUS_LOST)
				{
					if(gSwitch.handlers.activate)
						gSwitch.handlers.activate(0);
				}
				break;

			/* 触控输入 */
			case SDL_FINGERDOWN:
			{
				int sw, sh;
				OsSwitch_GetOutputSize(&sw, &sh);
				int sx = (int)(ev.tfinger.x * sw);
				int sy = (int)(ev.tfinger.y * sh);
				int cx = sx, cy = sy;
				OsSwitch_ScreenToClient(&cx, &cy);
				if(gSwitch.handlers.mouse_move)
					gSwitch.handlers.mouse_move(cx, cy);
				{
					extern void OsSwitch_BootLog(const char* msg);
					static int s_sdlTouchLogs = 0;
					if(s_sdlTouchLogs < 15)
					{
						char lbuf[96];
						snprintf(lbuf, sizeof(lbuf), "[Touch] btn=0 xy=(%d,%d)", cx, cy);
						OsSwitch_BootLog(lbuf);
						s_sdlTouchLogs++;
					}
				}
				OnMouseDown(0, cx, cy);
				break;
			}
			case SDL_FINGERMOTION:
			{
				int sw, sh;
				OsSwitch_GetOutputSize(&sw, &sh);
				int sx = (int)(ev.tfinger.x * sw);
				int sy = (int)(ev.tfinger.y * sh);
				int cx = sx, cy = sy;
				OsSwitch_ScreenToClient(&cx, &cy);
				gSwitch.mouseX = cx;
				gSwitch.mouseY = cy;
				if(gSwitch.handlers.mouse_move)
					gSwitch.handlers.mouse_move(cx, cy);
				break;
			}
			case SDL_FINGERUP:
			{
				int sw, sh;
				OsSwitch_GetOutputSize(&sw, &sh);
				int sx = (int)(ev.tfinger.x * sw);
				int sy = (int)(ev.tfinger.y * sh);
				int cx = sx, cy = sy;
				OsSwitch_ScreenToClient(&cx, &cy);
				OnMouseUp(0, cx, cy);
				break;
			}

			/* 物理鼠标输入 */
			case SDL_MOUSEBUTTONDOWN:
			{
				int cx = ev.button.x, cy = ev.button.y;
				OsSwitch_ScreenToClient(&cx, &cy);
				{
					extern void OsSwitch_BootLog(const char* msg);
					static int s_sdlMouseLogs = 0;
					if(s_sdlMouseLogs < 30)
					{
						char lbuf[96];
						snprintf(lbuf, sizeof(lbuf), "[SDLMouse] btn=%d xy=(%d,%d)",
							(int)ev.button.button, cx, cy);
						OsSwitch_BootLog(lbuf);
						s_sdlMouseLogs++;
					}
				}
				/* 宿主（Ryubing）只转发按钮不转发移动：先把引擎内部光标
				 * 就位到点击点，否则面板按钮的命中检查用的是陈旧位置 */
				gSwitch.mouseX = cx;
				gSwitch.mouseY = cy;
				if(gSwitch.handlers.mouse_move)
					gSwitch.handlers.mouse_move(cx, cy);
				int btn = (ev.button.button == SDL_BUTTON_RIGHT) ? 1 :
				          (ev.button.button == SDL_BUTTON_MIDDLE ? 2 : 0);
				if(ev.button.button == SDL_BUTTON_RIGHT)
				{
					extern void OsSwitch_BootLog(const char* msg);
					static int s_sdlPassLogs = 0;
					if(s_sdlPassLogs < 15)
					{
						char lbuf[96];
						snprintf(lbuf, sizeof(lbuf), "[SDLPass] type=RMB val=0x%X", (unsigned)ev.button.button);
						OsSwitch_BootLog(lbuf);
						s_sdlPassLogs++;
					}
				}
				OnMouseDown(btn, cx, cy);
				break;
			}
			case SDL_MOUSEBUTTONUP:
			{
				int cx = ev.button.x, cy = ev.button.y;
				OsSwitch_ScreenToClient(&cx, &cy);
				gSwitch.mouseX = cx;
				gSwitch.mouseY = cy;
				int btn = (ev.button.button == SDL_BUTTON_RIGHT) ? 1 :
				          (ev.button.button == SDL_BUTTON_MIDDLE ? 2 : 0);
				OnMouseUp(btn, cx, cy);
				break;
			}
			case SDL_MOUSEMOTION:
			{
				int cx = ev.motion.x, cy = ev.motion.y;
				OsSwitch_ScreenToClient(&cx, &cy);
				gSwitch.mouseX = cx;
				gSwitch.mouseY = cy;
				if(gSwitch.handlers.mouse_move)
					gSwitch.handlers.mouse_move(cx, cy);
				break;
			}
			case SDL_MOUSEWHEEL:
			{
				if(gSwitch.handlers.mouse_wheel)
					gSwitch.handlers.mouse_wheel(ev.wheel.y * 120);
				break;
			}

			/* 手柄按键已由 OsSwitch_PollNativeInput (libnx PadState) 接管，不再由 SDL 重复/错位处理 */
			case SDL_CONTROLLERDEVICEADDED:
			case SDL_CONTROLLERDEVICEREMOVED:
			case SDL_CONTROLLERBUTTONDOWN:
			case SDL_CONTROLLERBUTTONUP:
			case SDL_CONTROLLERAXISMOTION:
			case SDL_JOYDEVICEADDED:
			case SDL_JOYDEVICEREMOVED:
			case SDL_JOYBUTTONDOWN:
			case SDL_JOYBUTTONUP:
			case SDL_JOYAXISMOTION:
			case SDL_JOYHATMOTION:
			case SDL_JOYBALLMOTION:
				break;

			/* 物理键盘输入 */
			case SDL_KEYDOWN:
			{
				int vk = SdlKeyToVk(ev.key.keysym.sym);
				if(vk == 0x1B || vk == 0x20 || vk == 0x02)
				{
					extern void OsSwitch_BootLog(const char* msg);
					static int s_sdlKeyPassLogs = 0;
					if(s_sdlKeyPassLogs < 15)
					{
						char lbuf[96];
						snprintf(lbuf, sizeof(lbuf), "[SDLPass] type=KEYDOWN val=0x%X", (unsigned)vk);
						OsSwitch_BootLog(lbuf);
						s_sdlKeyPassLogs++;
					}
				}
				if(vk)
				{
					extern void OsSwitch_BootLog(const char* msg);
					static int s_sdlKeyLogs = 0;
					if(s_sdlKeyLogs < 30)
					{
						char lbuf[96];
						snprintf(lbuf, sizeof(lbuf), "[SDLKey] sym=0x%x vk=0x%x",
							(unsigned)ev.key.keysym.sym, (unsigned)vk);
						OsSwitch_BootLog(lbuf);
						s_sdlKeyLogs++;
					}
					SetKey(vk, 1);
					if(gSwitch.handlers.key_down)
						gSwitch.handlers.key_down(vk, ev.key.repeat ? 1 : 0);
				}
				break;
			}
			case SDL_KEYUP:
			{
				int vk = SdlKeyToVk(ev.key.keysym.sym);
				if(vk)
				{
					SetKey(vk, 0);
					if(gSwitch.handlers.key_up)
						gSwitch.handlers.key_up(vk);
				}
				break;
			}

			default:
				break;
		}
	}

	if(gSwitch.audioDev > 0 && SDL_GetAudioDeviceStatus(gSwitch.audioDev) == SDL_AUDIO_PAUSED)
		SDL_PauseAudioDevice(gSwitch.audioDev, 0);

	return gotEvent;
}
