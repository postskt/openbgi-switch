/*
 * This file is part of OpenBGI (https://openbgi.net).
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * audio.c - Native libnx audout 48kHz stereo PCM output (4x4096 ring buffer + dedicated thread)
 */
#include "switch_internal.h"
#include <malloc.h>

#ifdef __SWITCH__
#define AUDOUT_RATE       48000
#define AUDOUT_FRAMES     4096
#define AUDOUT_BUFS       4
#define AUDOUT_BUF_BYTES  (AUDOUT_FRAMES * 2 * sizeof(int16_t)) /* 0x4000 */
#define AUDOUT_ALIGN_SIZE ((AUDOUT_BUF_BYTES + 0xFFF) & ~0xFFF) /* 0x4000 */

static bool gAudoutInited = false;
static int gSrcRate = 44100;
static volatile bool gAudioPaused = false;
static volatile bool gAudioThreadRun = false;
static Thread gAudioThread;
static void* gAudioStack = NULL;

static AudioOutBuffer gAudBufs[AUDOUT_BUFS];
static uint8_t* gAudMem[AUDOUT_BUFS] = { NULL, NULL, NULL, NULL };

static int FillOneBuffer(AudioOutBuffer* buf)
{
	static int16_t srcBuf[8192 * 2];
	int16_t* dst = (int16_t*)buf->buffer;
	int maxAbs = 0;

	if(!gSwitch.audioFill)
	{
		memset(dst, 0, AUDOUT_BUF_BYTES);
		return 0;
	}

	int srcFrames = (AUDOUT_FRAMES * gSrcRate) / AUDOUT_RATE;
	if(srcFrames < 1) srcFrames = 1;
	if(srcFrames > 8192) srcFrames = 8192;

	gSwitch.audioFill(gSwitch.audioUser, srcBuf, srcFrames);

	for(int f = 0; f < AUDOUT_FRAMES; f++)
	{
		uint32_t fp = (uint32_t)(((uint64_t)f * (uint64_t)(srcFrames - 1) << 16) / (AUDOUT_FRAMES - 1));
		uint32_t idx = fp >> 16;
		uint32_t frac = fp & 0xFFFF;
		int32_t l0 = srcBuf[idx * 2];
		int32_t r0 = srcBuf[idx * 2 + 1];
		uint32_t next = idx+1 < (uint32_t)srcFrames ? idx+1 : idx;
        int32_t l1 = srcBuf[next * 2];
		int32_t r1 = srcBuf[next * 2 + 1];
		int16_t l = (int16_t)(l0 + (((int64_t)(l1 - l0) * frac) >> 16));
		int16_t r = (int16_t)(r0 + (((int64_t)(r1 - r0) * frac) >> 16));
		dst[f * 2]     = l;
		dst[f * 2 + 1] = r;
		int al = l < 0 ? -l : l;
		int ar = r < 0 ? -r : r;
		if(al > maxAbs) maxAbs = al;
		if(ar > maxAbs) maxAbs = ar;
	}

	buf->next = NULL;
	buf->buffer_size = AUDOUT_ALIGN_SIZE;
	buf->data_size = AUDOUT_BUF_BYTES;
	buf->data_offset = 0;
	return maxAbs;
}

static void AudioThreadFunc(void* arg)
{
	BGI_UNUSED(arg);
	bool loggedOut = false;
	bool loggedErr = false;

	while(gAudioThreadRun)
	{
		AudioOutBuffer* released = NULL;
		uint32_t count = 0;
		Result wrc = audoutWaitPlayFinish(&released, &count, 100000000ULL); /* 100ms 超时，便于安全退出 */
		if(R_FAILED(wrc) || !released)
		{
			continue;
		}

		int maxAbs = FillOneBuffer(released);
		Result arc = audoutAppendAudioOutBuffer(released);

		if(!loggedOut && maxAbs > 0)
		{
			loggedOut = true;
			FILE* fp = ((FILE*)0);
			if(fp)
			{
				fprintf(fp, "[Audio] thread out non-zero max=%d data_size=%lu append_rc=0x%x\n",
					maxAbs, (unsigned long)released->data_size, (unsigned)arc);
				fflush(fp);
				fclose(fp);
			}
		}
		else if(R_FAILED(arc) && !loggedErr)
		{
			loggedErr = true;
			FILE* fp = ((FILE*)0);
			if(fp)
			{
				fprintf(fp, "[Audio] append err=0x%x\n", (unsigned)arc);
				fflush(fp);
				fclose(fp);
			}
		}
	}
}

void OsSwitch_AudioTick(void)
{
	if(!gAudoutInited)
		return;
	for(int i = 0; i < AUDOUT_BUFS; i++)
	{
		AudioOutBuffer* released = NULL;
		uint32_t count = 0;
		Result rc = audoutGetReleasedAudioOutBuffer(&released, &count);
		if(R_FAILED(rc) || count == 0 || !released)
			break;
		FillOneBuffer(released);
		audoutAppendAudioOutBuffer(released);
	}
}
#endif

int OS_AudioOpen(int rate, OsAudioFill_t fill, void* user)
{
#ifdef __SWITCH__
	if(gAudoutInited)
		return 1;

	Result initRc = audoutInitialize();
	if(R_FAILED(initRc))
		return 0;

	Result startRc = audoutStartAudioOut();
	if(R_FAILED(startRc))
	{
		audoutExit();
		return 0;
	}

	gSrcRate = (rate > 0) ? rate : 44100;
	gSwitch.audioFill = fill;
	gSwitch.audioUser = user;
	gSwitch.audioStarted = true;
	gAudioPaused = false;

	Result prefillRc = 0;
	for(int i = 0; i < AUDOUT_BUFS; i++)
	{
		gAudMem[i] = (uint8_t*)memalign(0x1000, AUDOUT_ALIGN_SIZE);
		memset(gAudMem[i], 0, AUDOUT_ALIGN_SIZE);
		gAudBufs[i].next = NULL;
		gAudBufs[i].buffer = gAudMem[i];
		gAudBufs[i].buffer_size = AUDOUT_ALIGN_SIZE;
		gAudBufs[i].data_size = AUDOUT_BUF_BYTES;
		gAudBufs[i].data_offset = 0;
		Result r = audoutAppendAudioOutBuffer(&gAudBufs[i]);
		if(R_FAILED(r)) prefillRc = r;
	}

	gAudioStack = NULL;
	gAudoutInited = true;
	gAudioThreadRun = false;
	Result trc = 0;
	Result src = 0;

	{
		FILE* fp = ((FILE*)0);
		if(fp)
		{
			fprintf(fp, "[Audio] open init=0x%x start=0x%x prefill=0x%x threadCreate=0x%x threadStart=0x%x\n",
				(unsigned)initRc, (unsigned)startRc, (unsigned)prefillRc, (unsigned)trc, (unsigned)src);
			fflush(fp);
			fclose(fp);
		}
	}
	OsSwitch_BootLog("[2/6] Audio init");
	return 1;
#else
	BGI_UNUSED(rate);
	BGI_UNUSED(fill);
	BGI_UNUSED(user);
	return 0;
#endif
}

void OS_AudioClose(void)
{
#ifdef __SWITCH__
	if(!gAudoutInited)
		return;
	gAudioThreadRun = false;
	if(gAudioStack)
	{
		free(gAudioStack);
		gAudioStack = NULL;
	}
	audoutStopAudioOut();
	audoutExit();
	for(int i = 0; i < AUDOUT_BUFS; i++)
	{
		if(gAudMem[i])
		{
			free(gAudMem[i]);
			gAudMem[i] = NULL;
		}
	}
	gAudoutInited = false;
	gSwitch.audioStarted = false;
	gSwitch.audioFill = NULL;
	gSwitch.audioUser = NULL;
#endif
}

void OS_AudioPause(int pause)
{
#ifdef __SWITCH__
	gAudioPaused = (pause != 0);
#else
	BGI_UNUSED(pause);
#endif
}

int OS_AudioAvailable(void) { return 1; }
int OS_AudioStart(int rate, OsAudioFill_t fill, void* user) { return OS_AudioOpen(rate, fill, user); }
void OS_AudioStop(void) { OS_AudioClose(); }

int OS_PlaySoundFile(const char* path) { BGI_UNUSED(path); return 1; }
uint32_t OS_MciOpenCdAudio(const char* element) { BGI_UNUSED(element); return 0; }
int OS_MciSetTimeFormatTmsf(uint32_t dev) { BGI_UNUSED(dev); return 0; }
int OS_MciClose(uint32_t dev) { BGI_UNUSED(dev); return 0; }
int OS_MciStatus(uint32_t dev, uint32_t item, uint32_t* out) { BGI_UNUSED(dev); BGI_UNUSED(item); if(out) *out = 0; return 0; }
int OS_MciPlay(uint32_t dev, uint32_t from, uint32_t to, int notify) { BGI_UNUSED(dev); BGI_UNUSED(from); BGI_UNUSED(to); BGI_UNUSED(notify); return 0; }
int OS_MciStop(uint32_t dev) { BGI_UNUSED(dev); return 0; }

int OS_MovieOpen(const char* path) { BGI_UNUSED(path); return 0; }
int OS_MovieStart(int x, int y, int w, int h, int32_t volume, int32_t* lengthMs) { BGI_UNUSED(x); BGI_UNUSED(y); BGI_UNUSED(w); BGI_UNUSED(h); BGI_UNUSED(volume); if(lengthMs) *lengthMs = 0; return 0; }
void OS_MovieStop(void) {}
int OS_MovieIsRunning(void) { return 0; }
void OS_MovieSetVolume(int vol) { BGI_UNUSED(vol); }
