/*
 * This file is part of OpenBGI (https://openbgi.net).
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * window.c - Accelerated Rendering Pipeline for Nintendo Switch (1920x1080)
 */
#include "switch_internal.h"

struct OsDc
{
	int unused;
};

static struct OsDc gMainDc; /* OsDc_t 是 void 别名，仅以指针形式传递 */
static bool gNeedPresent = false;
static uint32_t* gBackbuffer = NULL;
static int gBackbufferW = 0;
static int gBackbufferH = 0;
static uint32_t gCursorLastMoveMs = 0;
static uint32_t gLastWinPresentTickMs = 0;

extern int Input_IsSkippingNow(void);

int OsSwitch_HasPendingPresent(void)
{
	return gNeedPresent ? 1 : 0;
}

void OsSwitch_NotifyCursorMove(void)
{
	gCursorLastMoveMs = SDL_GetTicks();
}

#ifdef __SWITCH__
#define FB_WIDTH  1920
#define FB_HEIGHT 1080
static Framebuffer gFb;
static bool gFbInited = false;
static bool directBlocks;
#endif

/* 获取当前输出分辨率（纯 libnx Framebuffer 固定 1066x600，由硬件等比缩放到 720p/1080p） */
void OsSwitch_GetOutputSize(int* outW, int* outH)
{
#ifdef __SWITCH__
	if(outW) *outW = FB_WIDTH;
	if(outH) *outH = FB_HEIGHT;
#else
	if(outW) *outW = SWITCH_SCREEN_WIDTH;
	if(outH) *outH = SWITCH_SCREEN_HEIGHT;
#endif
}

/* 计算游戏画面居中到当前输出屏幕的缩放与黑边偏移 */
static void GetGameViewport(int* outX, int* outY, int* outW, int* outH, float* outScale)
{
	int sw, sh;
	OsSwitch_GetOutputSize(&sw, &sh);
	int gw = gSwitch.clientW > 0 ? gSwitch.clientW : SWITCH_SCREEN_WIDTH;
	int gh = gSwitch.clientH > 0 ? gSwitch.clientH : SWITCH_SCREEN_HEIGHT;

	float scaleX = (float)sw / (float)gw;
	float scaleY = (float)sh / (float)gh;
	float scale = scaleX < scaleY ? scaleX : scaleY;

	int dw = (int)(gw * scale + 0.5f);
	int dh = (int)(gh * scale + 0.5f);
	int dx = (sw - dw) / 2;
	int dy = (sh - dh) / 2;

	if(outX) *outX = dx;
	if(outY) *outY = dy;
	if(outW) *outW = dw;
	if(outH) *outH = dh;
	if(outScale) *outScale = scale;
}

/* 屏幕像素坐标转游戏客户区坐标 */
void OsSwitch_ScreenToClient(int* x, int* y)
{
	if(!x || !y)
		return;
	int dx, dy, dw, dh;
	float scale;
	GetGameViewport(&dx, &dy, &dw, &dh, &scale);
	int gw = gSwitch.clientW > 0 ? gSwitch.clientW : SWITCH_SCREEN_WIDTH;
	int gh = gSwitch.clientH > 0 ? gSwitch.clientH : SWITCH_SCREEN_HEIGHT;

	int cx = (dw > 0) ? ((*x - dx) * gw) / dw : *x;
	int cy = (dh > 0) ? ((*y - dy) * gh) / dh : *y;

	if(cx < 0) cx = 0;
	if(cy < 0) cy = 0;
	if(cx >= gw) cx = gw - 1;
	if(cy >= gh) cy = gh - 1;

	*x = cx;
	*y = cy;
}

/* 游戏客户区坐标转屏幕像素坐标 */
void OsSwitch_ClientToScreen(int* x, int* y)
{
	if(!x || !y)
		return;
	int dx, dy, dw, dh;
	float scale;
	GetGameViewport(&dx, &dy, &dw, &dh, &scale);
	*x = (int)(*x * scale + 0.5f) + dx;
	*y = (int)(*y * scale + 0.5f) + dy;
}

/* 重新分配流式纹理与后备缓冲 */
static void ReallocateTexture(int w, int h)
{
	if(w <= 0 || h <= 0)
		return;

	if(gBackbuffer && gBackbufferW == w && gBackbufferH == h)
		return;

	if(gBackbuffer)
	{
		free(gBackbuffer);
		gBackbuffer = NULL;
	}

	gSwitch.texW = w;
	gSwitch.texH = h;
	gBackbufferW = w;
	gBackbufferH = h;
	gBackbuffer = (uint32_t*)calloc(w * h, sizeof(uint32_t));
}

int OS_WindowCreate(const OsWindowDesc_t* d)
{
	if(SDL_InitSubSystem(SDL_INIT_JOYSTICK | SDL_INIT_GAMECONTROLLER) < 0)
	{
		fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
		return 0;
	}

	/* 先打开已连接的手柄，之后插入的由 SDL_CONTROLLERDEVICEADDED 处理 */
	OsSwitch_PadsInit();

#ifdef __SWITCH__
	if(!gFbInited)
	{
		NWindow* win = nwindowGetDefault();
		nwindowSetSwapInterval(win, 0);
		Result fbRc = framebufferCreate(&gFb, win, FB_WIDTH, FB_HEIGHT, PIXEL_FORMAT_RGBA_8888, 3);
		FILE* fp = ((FILE*)0);
		if(fp)
		{
			fprintf(fp, "[OS_WindowCreate] nwindow=%p framebufferCreate(%dx%d) rc=0x%x\n", (void*)win, FB_WIDTH, FB_HEIGHT, (unsigned)fbRc);
			fflush(fp);
			fclose(fp);
		}
		if(R_SUCCEEDED(fbRc))
		{
			// The current libnx backend uses 16 GOBs per block. Retain the
            // linear path for layouts that do not match the fixed viewport.
            directBlocks=gFb.stride==FB_WIDTH*4 && gFb.fb_size>=gFb.stride*((FB_HEIGHT+127)&~127);
            if(!directBlocks && R_FAILED(framebufferMakeLinear(&gFb))) {
                framebufferClose(&gFb);
                return 0;
            }
			gFbInited = true;
		}
	}
#endif

	if(d && d->width > 0 && d->height > 0)
	{
		gSwitch.clientW = d->width;
		gSwitch.clientH = d->height;
	}
	else
	{
		gSwitch.clientW = 800;
		gSwitch.clientH = 600;
	}

	ReallocateTexture(gSwitch.clientW, gSwitch.clientH);

	gSwitch.alive = true;
	gSwitch.shown = true;
	gSwitch.active = true;

	if(gSwitch.handlers.created)
		gSwitch.handlers.created();
	if(gSwitch.handlers.activate)
		gSwitch.handlers.activate(1);

	{
		char logBuf[128];
		snprintf(logBuf, sizeof(logBuf), "[1/6] SDL & Window init (%dx%d)", gSwitch.clientW, gSwitch.clientH);
		OsSwitch_BootLog(logBuf);
	}
	return 1;
}

void OS_WindowDestroy(void)
{
	if(!gSwitch.alive)
		return;

	if(gSwitch.handlers.destroyed)
		gSwitch.handlers.destroyed();

	if(gSwitch.screenTexture)
	{
		SDL_DestroyTexture(gSwitch.screenTexture);
		gSwitch.screenTexture = NULL;
	}
	if(gBackbuffer)
	{
		free(gBackbuffer);
		gBackbuffer = NULL;
	}
	if(gSwitch.renderer)
	{
		SDL_DestroyRenderer(gSwitch.renderer);
		gSwitch.renderer = NULL;
	}
	if(gSwitch.window)
	{
		SDL_DestroyWindow(gSwitch.window);
		gSwitch.window = NULL;
	}

	gSwitch.alive = false;
	gSwitch.shown = false;
}

int OS_WindowAlive(void)
{
	return gSwitch.alive ? 1 : 0;
}

void OS_WindowShow(int show)
{
	gSwitch.shown = show ? true : false;
}

void OS_WindowSetTitle(const char* t)
{
	if(!gSwitch.window)
		return;
	if(t && *t)
	{
		char title[512];
		OsCommon_MainTitle(title, sizeof(title), t);
		SDL_SetWindowTitle(gSwitch.window, title);
	}
	else
	{
		SDL_SetWindowTitle(gSwitch.window, "OpenBGI");
	}
}

void OS_WindowMove(int x, int y)
{
	BGI_UNUSED(x);
	BGI_UNUSED(y);
}

void OS_WindowGetRect(int* x, int* y, int* w, int* h)
{
	if(x) *x = 0;
	if(y) *y = 0;
	OsSwitch_GetOutputSize(w, h);
}

int OS_WindowMinimized(void)
{
	return 0;
}

int OS_WindowActive(void)
{
	return gSwitch.active ? 1 : 0;
}

void OS_WindowMinimize(void)
{
}

void OS_WindowClose(void)
{
	gSwitch.closeRequested = 1;
}

void OS_ScreenSize(int* w, int* h)
{
	OsSwitch_GetOutputSize(w, h);
}

void OS_FrameMetrics(int* fw, int* fh)
{
	if(fw) *fw = 0;
	if(fh) *fh = 0;
}

int OS_FrameTop(void)
{
	return 0;
}

void OS_ImeStatus(int open)
{
	BGI_UNUSED(open);
}

int OS_DisplaySetMode(int fullscreen, int w, int h, int bpp)
{
	BGI_UNUSED(bpp);
	gSwitch.fullscreen = fullscreen ? 1 : 0;
	if(w > 0 && h > 0)
	{
		gSwitch.clientW = w;
		gSwitch.clientH = h;
		ReallocateTexture(w, h);
	}
	return 1;
}

void OS_DisplayRestore(void)
{
	gSwitch.fullscreen = 1;
}

void OS_WindowSetFullscreen(int modeW, int modeH)
{
	gSwitch.fullscreen = 1;
	if(modeW > 0 && modeH > 0)
	{
		gSwitch.clientW = modeW;
		gSwitch.clientH = modeH;
		ReallocateTexture(modeW, modeH);
	}
}

void OS_WindowSetWindowed(int x, int y, int clientW, int clientH)
{
	BGI_UNUSED(x);
	BGI_UNUSED(y);
	if(clientW > 0 && clientH > 0)
	{
		gSwitch.clientW = clientW;
		gSwitch.clientH = clientH;
		ReallocateTexture(clientW, clientH);
	}
}

void OS_WindowSetPicture(int w, int h)
{
	if(w > 0 && h > 0)
	{
		gSwitch.clientW = w;
		gSwitch.clientH = h;
		ReallocateTexture(w, h);
	}
}

OsDc_t* OS_WindowGetDc(void)
{
	return gSwitch.alive ? &gMainDc : NULL;
}

void OS_WindowReleaseDc(OsDc_t* dc)
{
	BGI_UNUSED(dc);
}

/* 核心像素传输：将源表面 src 拷贝至后备缓冲 */
// Submit only after all dirty rectangles in the frame have reached the backbuffer.
static int batchDepth;
static void SubmitBlits(void)
{
    if(!batchDepth && gNeedPresent && (!Input_IsSkippingNow() || OS_TicksMs()-gLastWinPresentTickMs>=100u))
        OsSwitch_WindowPresent();
}
void OsSwitch_BatchBlits(int begin)
{
    if(begin) ++batchDepth;
    else if(batchDepth) { --batchDepth; SubmitBlits(); }
}

static inline uint32_t SurfacePixel(const uint8_t* row,int x,int bits)
{
    if(bits==32) return ((const uint32_t*)row)[x];
    if(bits==8) return (uint32_t)row[x]*0x010101u;
    unsigned v=((const uint16_t*)row)[x];
    unsigned rgb=((v&0x7c00u)<<9)|((v&0x03e0u)<<6)|((v&31u)<<3);
    return rgb|((rgb>>5)&0x070707u);
}

static int ValidSurface(const OsSurface_t* src)
{
    return gSwitch.alive && gBackbuffer && src && src->pixels &&
        src->width>0 && src->height>0 && (src->bpp==32 || src->bpp==16 || src->bpp==8) &&
        src->pitch>0 && src->width<=src->pitch/(src->bpp/8);
}

void OS_BlitToWindow(OsDc_t* dc,int dstX,int dstY,int w,int h,const OsSurface_t* src,int srcX,int srcY)
{
    BGI_UNUSED(dc);
    if(!ValidSurface(src) || w<=0 || h<=0) return;
    int64_t x0=0,y0=0,x1=w,y1=h;
    if(dstX<0) x0=-(int64_t)dstX;
    if(dstY<0) y0=-(int64_t)dstY;
    if(x0+srcX<0) x0=-(int64_t)srcX;
    if(y0+srcY<0) y0=-(int64_t)srcY;
    if(x1+dstX>gBackbufferW) x1=(int64_t)gBackbufferW-dstX;
    if(y1+dstY>gBackbufferH) y1=(int64_t)gBackbufferH-dstY;
    if(x1+srcX>src->width) x1=(int64_t)src->width-srcX;
    if(y1+srcY>src->height) y1=(int64_t)src->height-srcY;
    if(x1<=x0 || y1<=y0) return;
    for(int y=(int)y0;y<y1;y++) {
        const uint8_t* row=(const uint8_t*)src->pixels+(size_t)(srcY+y)*src->pitch;
        uint32_t* out=gBackbuffer+(size_t)(dstY+y)*gBackbufferW+(dstX+x0);
        if(src->bpp==32) memcpy(out,row+(srcX+x0)*4,(size_t)(x1-x0)*4);
        else for(int x=(int)x0;x<x1;x++) out[x-x0]=SurfacePixel(row,srcX+x,src->bpp);
    }
    gNeedPresent=true;
    SubmitBlits();
}

void OS_StretchToWindow(OsDc_t* dc,int dstX,int dstY,int dstW,int dstH,const OsSurface_t* src,const int* clip)
{
    if(!ValidSurface(src) || dstW<=0 || dstH<=0) return;
    if(!clip && dstW==src->width && dstH==src->height) {
        OS_BlitToWindow(dc,dstX,dstY,dstW,dstH,src,0,0);
        return;
    }
    int64_t l=dstX,t=dstY,r=l+dstW,b=t+dstH;
    if(clip) {
        if(l<clip[0]) l=clip[0];
        if(t<clip[1]) t=clip[1];
        if(r>clip[2]) r=clip[2];
        if(b>clip[3]) b=clip[3];
    }
    if(l<0) l=0;
    if(t<0) t=0;
    if(r>gBackbufferW) r=gBackbufferW;
    if(b>gBackbufferH) b=gBackbufferH;
    if(l>=r || t>=b) return;
    for(int64_t y=t;y<b;y++) {
        int sy=(int)((y-dstY)*src->height/dstH);
        const uint8_t* row=(const uint8_t*)src->pixels+(size_t)sy*src->pitch;
        uint32_t* out=gBackbuffer+y*gBackbufferW;
        if(src->bpp==32 && dstW==src->width) memcpy(out+l,row+(l-dstX)*4,(r-l)*4);
        else for(int64_t x=l;x<r;x++) out[x]=SurfacePixel(row,(int)((x-dstX)*src->width/dstW),src->bpp);
    }
    gNeedPresent=true;
    SubmitBlits();
}

void OS_WindowFillBlack(void)
{
	if(gBackbuffer && gBackbufferW > 0 && gBackbufferH > 0)
	{
		memset(gBackbuffer, 0, gBackbufferW * gBackbufferH * sizeof(uint32_t));
	}
#ifdef __SWITCH__
	if(gFbInited)
	{
		uint32_t stride = 0;
		uint32_t* fb = (uint32_t*)framebufferBegin(&gFb, &stride);
		if(fb)
		{
			memset(fb, 0, directBlocks?gFb.fb_size:stride*FB_HEIGHT);
			framebufferEnd(&gFb);
			{
				static bool s_firstFrameLogged = false;
				if(!s_firstFrameLogged)
				{
					s_firstFrameLogged = true;
					OsSwitch_BootLog("[6/6] First frame submitted");
					OsSwitch_BootLogClose();
				}
			}
#if 0
			{
				static int s_present169 = 0;
				if(s_present169 < 3)
				{
					FILE* fp = ((FILE*)0);
					if(fp)
					{
						fprintf(fp, "[Present169] call=%d w=%d h=%d\n", s_present169, gBackbufferW, gBackbufferH);
						fflush(fp);
						fclose(fp);
						fp = NULL;
					}
					s_present169++;
				}
			}
#endif
		}
	}
#endif
	gNeedPresent = false;
	gLastWinPresentTickMs = OS_TicksMs();
}

#ifdef __SWITCH__
#ifdef __aarch64__
#include <arm_neon.h>
#endif
typedef void (*OsParallelFn)(int start, int end, void* ctx);
extern void OsSwitch_ParallelFor(int count, OsParallelFn fn, void* ctx);
extern void OsSwitch_WorkersShutdown(void);
extern void OsSwitch_PerfEndFrame(uint64_t totalTicks, uint64_t presentTicks);
extern void OsSwitch_PerfFlushLog(const char* reason);

typedef struct
{
	const uint32_t* src;
	uint32_t* fb;
	uint32_t pitch32;
	int srcW;
	int srcH;
	int offX;
	int offY;
	int dstW;
	int dstH;
	const int* mapX;
	const int* mapY;
} PresentScaleCtx_t;

// Tegra 16Bx2 sectors: each 16x8 RGBA tile occupies 128 words.
// Vertical groups of sixteen tiles are stored together.
static inline size_t BlockIndex(int x,int y)
{
    return (size_t)(y>>7)*FB_WIDTH*128+(x>>4)*2048+((y>>3)&15)*128+
        ((x&8)<<3)+((y&6)<<3)+((x&4)<<1)+((y&1)<<2)+(x&3);
}
static inline uint32x4_t Display4(const uint32_t* src)
{
    uint8x16_t v=vrev32q_u8(vreinterpretq_u8_u32(vld1q_u32(src)));
    return vsriq_n_u32(vdupq_n_u32(0xff000000u),vreinterpretq_u32_u8(v),8);
}
static void PresentBlocks(int first,int last,void* arg)
{
    const PresentScaleCtx_t* c=arg;
    // DispatchRows splits the 135 tile rows into 3 fixed, disjoint ranges.
    static uint32_t scratch[3][8][FB_WIDTH] __attribute__((aligned(64)));
    uint32_t (*rows)[FB_WIDTH]=scratch[first/45];
    int native=!c->mapX;
    for(int band=first;band<last;band++) {
        int y=band*8;
        const uint32_t* lines[8];
        for(int r=0;r<8;r++) {
            if(native) {lines[r]=c->src+(y+r)*FB_WIDTH;continue;}
            int dy=y+r-c->offY;
            if((unsigned)dy>=(unsigned)c->dstH) {
                memset(rows[r],0,sizeof rows[r]);lines[r]=rows[r];continue;
            }
            if(r && dy>0 && c->mapY[dy]==c->mapY[dy-1]) {lines[r]=lines[r-1];continue;}
            const uint32_t* in=c->src+(size_t)c->mapY[dy]*c->srcW;
            uint32_t* row=rows[r];
            if(c->offX) memset(row,0,c->offX*4);
            for(int x=0;x<c->dstW;x++) row[x+c->offX]=in[c->mapX[x]];
            int right=c->offX+c->dstW;
            if(right<FB_WIDTH) memset(row+right,0,(FB_WIDTH-right)*4);
            lines[r]=row;
        }
        uint32_t* base=c->fb+BlockIndex(0,y);
        for(int x=0;x<FB_WIDTH;x+=16) {
            uint32_t* tile=base+(x>>4)*2048;
            for(int side=0;side<2;side++) {
                int sx=x+8*side;
                for(int r=0;r<8;r+=2) {
                    const uint32_t *a=lines[r]+sx,*b=lines[r+1]+sx;
                    vst1q_u32(tile,Display4(a));
                    vst1q_u32(tile+4,Display4(b));
                    vst1q_u32(tile+8,Display4(a+4));
                    vst1q_u32(tile+12,Display4(b+4));
                    tile+=16;
                }
            }
        }
    }
}

/* 1920x1080 -> 1920x1080 (1:1 native): 3-core stripe parallel + NEON R/B swap directly into fb */
static void Present1080Direct_Stripe(int y0, int y1, void* pctx)
{
	const PresentScaleCtx_t* c = (const PresentScaleCtx_t*)pctx;
	// Reverse bytes within each BGRA pixel then drop the low alpha byte.
    const uint32x4_t alpha=vdupq_n_u32(0xff000000u);
    for(int y = y0; y < y1; y++)
	{
		const uint32_t* sRow = c->src + y * 1920;
		uint32_t* dRow = c->fb + y * c->pitch32;
		for(int x = 0; x + 4 <= 1920; x += 4)
		{
			uint32x4_t v = vld1q_u32(sRow + x);
			uint32x4_t rev=vreinterpretq_u32_u8(vrev32q_u8(vreinterpretq_u8_u32(v)));
            uint32x4_t out=vsriq_n_u32(alpha,rev,8);
            vst1q_u32(dRow + x, out);
		}
	}
}

static void PresentScaleGeneric_Stripe(int y0, int y1, void* pctx)
{
	const PresentScaleCtx_t* c = (const PresentScaleCtx_t*)pctx;
	// Convert one source row in normal RAM. Never read back the
    // write-combined framebuffer to produce vertically repeated rows.
    uint32_t line[FB_WIDTH];
    for(int y=y0;y<y1;) {
        const uint32_t* src=c->src+(size_t)c->mapY[y]*c->srcW;
        uint32_t* out=c->fb+(size_t)(c->offY+y)*c->pitch32+c->offX;
        int end=y+1;
        while(end<y1 && c->mapY[end]==c->mapY[y]) ++end;
        uint32_t* row=end==y+1 ? out : line;
        for(int x=0;x<c->dstW;x++) {
            uint32_t px=src[c->mapX[x]];
            row[x]=0xff000000u|(__builtin_bswap32(px)>>8);
        }
        if(row==line)
            for(int k=y;k<end;k++,out+=c->pitch32) memcpy(out,line,(size_t)c->dstW*4);
        y=end;
    }
}
#endif

/* 将后备缓冲提交渲染至屏幕 */
uint32_t g_lastWinPresentMs = 0;
// Opt-in trace. Keep per-present I/O out of the timed loop.
static struct FrameStamp {uint32_t ms,acquire,draw,submit;} stamps[1024];
static unsigned stampCount;
void BgiFlushFrames(void)
{
    if(!stampCount) return;
    FILE *f=fopen("sdmc:/frames.log","ab");
    if(f) {fwrite(stamps,sizeof(stamps[0]),stampCount,f);fclose(f);stampCount=0;}
}
void OsSwitch_WindowPresent(void)
{
	extern uint32_t g_vmFrameId;
	static uint32_t s_lastPresentFrame = 0xFFFFFFFFu;
	if(!gSwitch.alive || !gBackbuffer)
		return;
	if(s_lastPresentFrame == g_vmFrameId)
		return;
	s_lastPresentFrame = g_vmFrameId;

#ifdef __SWITCH__
	static uint64_t s_prevFrameEndTick = 0;
	if(gFbInited)
	{
		uint32_t stride = 0;
		uint64_t t0 = armGetSystemTick();
		uint32_t* fb = (uint32_t*)framebufferBegin(&gFb, &stride);
		if(fb)
		{
			uint64_t acquired=armGetSystemTick();
            uint32_t pitch32 = stride / 4;
			static int s_cleared = 0;
			if(!directBlocks && s_cleared<3)
			{
				memset(fb, 0, directBlocks?gFb.fb_size:stride*FB_HEIGHT);
				++s_cleared;
			}

			int offX = 0, offY = 0, dstW = FB_WIDTH, dstH = FB_HEIGHT;
			GetGameViewport(&offX, &offY, &dstW, &dstH, NULL);
			if(offX < 0) offX = 0;
			if(offY < 0) offY = 0;
			if(dstW <= 0) dstW = FB_WIDTH;
			if(dstH <= 0) dstH = FB_HEIGHT;
			if(dstW > FB_WIDTH) dstW = FB_WIDTH;
			if(dstH > FB_HEIGHT) dstH = FB_HEIGHT;
			if(offX + dstW > FB_WIDTH) dstW = FB_WIDTH - offX;
			if(offY + dstH > FB_HEIGHT) dstH = FB_HEIGHT - offY;

			if(gBackbufferW == 1920 && gBackbufferH == 1080 && offX == 0 && offY == 0 && dstW == 1920 && dstH == 1080)
			{
				PresentScaleCtx_t sctx = {gBackbuffer, fb, pitch32, gBackbufferW, gBackbufferH, 0, 0, 1920, 1080, NULL, NULL};
				if(directBlocks) OsSwitch_ParallelFor(FB_HEIGHT/8,PresentBlocks,&sctx);
                else OsSwitch_ParallelFor(1080, Present1080Direct_Stripe, &sctx);
			}
			else
			{
				static int mapX[FB_WIDTH];
				static int mapY[FB_HEIGHT];
				static int mappedSrcW = 0, mappedSrcH = 0, mappedDstW = 0, mappedDstH = 0;
				if(mappedSrcW != gBackbufferW || mappedSrcH != gBackbufferH || mappedDstW != dstW || mappedDstH != dstH)
				{
					for(int x = 0; x < dstW; x++)
						mapX[x] = (x * gBackbufferW) / dstW;
					for(int y = 0; y < dstH; y++)
						mapY[y] = (y * gBackbufferH) / dstH;
					mappedSrcW = gBackbufferW;
					mappedSrcH = gBackbufferH;
					mappedDstW = dstW;
					mappedDstH = dstH;
				}
				PresentScaleCtx_t sctx = {gBackbuffer, fb, pitch32, gBackbufferW, gBackbufferH, offX, offY, dstW, dstH, mapX, mapY};
				if(directBlocks) OsSwitch_ParallelFor(FB_HEIGHT/8,PresentBlocks,&sctx);
                else OsSwitch_ParallelFor(dstH, PresentScaleGeneric_Stripe, &sctx);
			}

			/* 隐藏软光标 */
			if(0 && gCursorLastMoveMs != 0 && (uint32_t)(SDL_GetTicks() - gCursorLastMoveMs) < 4000u && gBackbufferW > 0 && gBackbufferH > 0)
			{
				static const char* kArrow[16] = {
					"X...............",
					"XX..............",
					"XOX.............",
					"XOOX............",
					"XOOOX...........",
					"XOOOOX..........",
					"XOOOOOX.........",
					"XOOOOOOX........",
					"XOOOOOOOX.......",
					"XOOOOOXXXX......",
					"XOOXOOX.........",
					"XOX.XOOX........",
					"XX..XOOX........",
					"X....XOOX.......",
					".....XOOX.......",
					"......XX........"
				};
				int cx = offX + (gSwitch.mouseX * dstW) / gBackbufferW;
				int cy = offY + (gSwitch.mouseY * dstH) / gBackbufferH;
				for(int r = 0; r < 16; r++)
				{
					int py = cy + r;
					if(py < 0 || py >= FB_HEIGHT) continue;
					for(int c = 0; c < 16; c++)
					{
						char ch = kArrow[r][c];
						if(ch == '.') continue;
						int px = cx + c;
						if(px < 0 || px >= FB_WIDTH) continue;
						fb[py * pitch32 + px] = (ch == 'O') ? 0xFFFFFFFFu : 0xFF000000u;
					}
				}
			}

			uint64_t drawn=armGetSystemTick();
            extern int bgiTrace;
            if(bgiTrace) {
                static unsigned last,seq;
                unsigned now=OS_TicksMs();
                if(!seq || now-last>=3000) {
                    last=now;
                    static uint32_t small[180][320];
                    for(int iy=0;iy<180;iy++) for(int ix=0;ix<320;ix++)
                        small[iy][ix]=fb[directBlocks?BlockIndex(ix*6,iy*6):iy*6*pitch32+ix*6];
                    char name[80];
                    snprintf(name,sizeof name,"sdmc:/test-%03u.rgba",seq++%90);
                    FILE *out=fopen(name,"wb");
                    if(out){fwrite(small,1,sizeof small,out);fclose(out);}
                }
            }
            uint64_t queued=armGetSystemTick();
            framebufferEnd(&gFb);
            if(bgiTrace && stampCount<1024) {
                uint64_t done=armGetSystemTick();
                stamps[stampCount++]=(struct FrameStamp){OS_TicksMs(),acquired-t0,drawn-acquired,done-queued};
            }
			uint64_t tEnd = armGetSystemTick();
			uint64_t totalTicks = s_prevFrameEndTick ? (tEnd - s_prevFrameEndTick) : (tEnd - t0);
			s_prevFrameEndTick = tEnd;
			OsSwitch_PerfEndFrame(totalTicks, tEnd - t0);
			{
				static bool s_firstFrameLogged = false;
				static int s_presentCount = 0;
				static bool s_bootProfFlushed = false;
				if(!s_firstFrameLogged)
				{
					s_firstFrameLogged = true;
					OsSwitch_BootLog("[6/6] First frame submitted");
					OsSwitch_BootLogClose();
				}
				if(!s_bootProfFlushed)
				{
					s_presentCount++;
					if(s_presentCount >= 15)
					{
						extern void OsSwitch_BootProfFlushTitle(void);
						s_bootProfFlushed = true;
						OsSwitch_BootProfFlushTitle();
					}
				}
			}
		}
	}
#endif

	gNeedPresent = false;
	gLastWinPresentTickMs = OS_TicksMs();
}

void OsSwitch_ForcePresent(void)
{
	gNeedPresent = true;
	OsSwitch_WindowPresent();
}

void OsSwitch_WindowShutdown(void)
{
#ifdef __SWITCH__
	OsSwitch_PerfFlushLog("exit");
	OsSwitch_WorkersShutdown();
	if(gFbInited)
	{
		framebufferClose(&gFb);
		gFbInited = false;
	}
#endif
	if(gBackbuffer)
	{
		free(gBackbuffer);
		gBackbuffer = NULL;
	}
	gSwitch.alive = false;
}
