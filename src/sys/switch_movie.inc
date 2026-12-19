/* Switch MPEG-1 program streams. Decode on the VM thread, mix on the audio thread. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#if defined(__SWITCH__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif
#define PL_MPEG_IMPLEMENTATION
#include "pl_mpeg.h"

#ifdef __SWITCH__
extern void BgiReport(const char*);
#else
#define BgiReport(x) ((void)0)
#endif
static plm_t *decoder;
static uint32_t *pixels, *scaledPixels;
static int left, top, width, height, ready, mixing;
static uint32_t lastTick;
static double limit, target, framePeriod;
static int xmap[1920], ymap[1080];
static unsigned shown, decoded, drainStart;
static int draining;
static unsigned rate, phase;
#define QUEUE 32768
static float pcm[QUEUE][2];
static _Atomic unsigned produced, consumed;
static _Atomic int gain;

void MovieFx_SetVolume(int32_t volume)
{
    gain = volume <= -10000 ? 0 : volume >= 0 ? 32767 : (int)(32767 * pow(10, volume / 2000.0));
}

static void MixMovie(void *user, int32_t *acc, int frames)
{
    unsigned r = consumed, end = produced;
    /* Late buffers must not accumulate after a long VM/render stall.
       Keep a full audio callback plus the 50 ms decoder lead. */
    if(end-r > 11025) r=end-6615;
    int g = gain;
    while(frames-- > 0 && r != end) {
        for(int c=0;c<2;c++) *acc++ += (int32_t)(pcm[r % QUEUE][c] * g);
        ++r;
    }
    consumed = r;
}

static void QueueMovie(plm_t *p, plm_samples_t *s, void *user)
{
    unsigned w = produced;
    unsigned frames = (phase + s->count * 44100u) / rate;
    if(w - consumed > QUEUE - frames) return;
    if(rate==44100 && !phase) {
        unsigned start=w%QUEUE, first=QUEUE-start;
        if(first>frames) first=frames;
        memcpy(pcm[start],s->interleaved,first*sizeof pcm[0]);
        if(frames>first) memcpy(pcm[0],s->interleaved+first*2,(frames-first)*sizeof pcm[0]);
        produced=w+frames;
        return;
    }
    /* Keep fractional phase across MP2 blocks, including 32 and 48 kHz. */
    for(unsigned i=0;i<s->count;i++) {
        phase += 44100;
        while(phase >= rate) {
            phase -= rate;
            memcpy(pcm[w++ % QUEUE], s->interleaved + 2*i, sizeof pcm[0]);
        }
    }
    produced = w;
}

#ifdef __SWITCH__
extern void OsSwitch_ParallelFor(int count,void (*fn)(int,int,void*),void* arg);
static void MovieConvertRows(int y0,int y1,void* arg)
{
    // One work item covers two luma rows and their shared chroma row.
#ifdef __ARM_NEON
    const plm_frame_t *f=arg;
    if(!(f->width&7)) {
        for(int j=y0;j<y1;j++) for(unsigned x=0;x<f->width;x+=8) {
            unsigned c=j*f->cb.width+x/2;
            uint32_t u,v;
            memcpy(&u,f->cb.data+c,4);
            memcpy(&v,f->cr.data+c,4);
            uint8x8_t cb=vreinterpret_u8_u32(vdup_n_u32(u)),cr=vreinterpret_u8_u32(vdup_n_u32(v));
            int16x8_t b0=vreinterpretq_s16_u16(vsubl_u8(vzip1_u8(cb,cb),vdup_n_u8(128)));
            int16x8_t r0=vreinterpretq_s16_u16(vsubl_u8(vzip1_u8(cr,cr),vdup_n_u8(128)));
            // Exact high halves of the original signed 16.16 products.
            int16x8_t r=vaddq_s16(vshlq_n_s16(r0,1),vshrq_n_s16(vqdmulhq_n_s16(r0,-26475),1));
            int16x8_t b=vaddq_s16(vshlq_n_s16(b0,1),vshrq_n_s16(vqdmulhq_n_s16(b0,1129),1));
            int32x4_t lo=vmlal_n_s16(vmull_n_s16(vget_low_s16(b0),25674),vget_low_s16(r0),-12258);
            int32x4_t hi=vmlal_high_n_s16(vmull_high_n_s16(b0,25674),r0,-12258);
            int16x8_t g=vaddq_s16(r0,vcombine_s16(vshrn_n_s32(lo,16),vshrn_n_s32(hi,16)));
            for(int k=2*j;k<2*j+2;k++) {
                int16x8_t y=vreinterpretq_s16_u16(vsubl_u8(vld1_u8(f->y.data+k*f->y.width+x),vdup_n_u8(16)));
                y=vaddq_s16(y,vshrq_n_s16(vqdmulhq_n_s16(y,10773),1));
                uint8x8x4_t out={{vqmovun_s16(vaddq_s16(y,b)),vqmovun_s16(vsubq_s16(y,g)),vqmovun_s16(vaddq_s16(y,r)),vdup_n_u8(255)}};
                vst4_u8((uint8_t*)(pixels+k*f->width+x),out);
            }
        }
        return;
    }
#endif
    plm_frame_t frame=*(const plm_frame_t*)arg;
    frame.height=(y1-y0)*2;
    frame.y.data+=(size_t)y0*2*frame.y.width;
    frame.cb.data+=(size_t)y0*frame.cb.width;
    frame.cr.data+=(size_t)y0*frame.cr.width;
    plm_frame_to_bgra(&frame,(uint8_t*)(pixels+(size_t)y0*2*frame.width),frame.width*4);
}
static void MovieScaleRows(int y0,int y1,void* arg)
{
    (void)arg;
    for(int y=y0;y<y1;y++) {
        uint32_t* out=scaledPixels+y*width;
        const uint32_t* in=pixels+ymap[y];
        if(y>y0 && ymap[y]==ymap[y-1]) memcpy(out,out-width,width*4);
        else for(int x=0;x<width;x++) out[x]=in[xmap[x]];
    }
}
#endif

static void DecodeMovie(plm_t *p, plm_frame_t *f, void *user)
{
    if(f->width != (unsigned)plm_get_width(p) || f->height != (unsigned)plm_get_height(p)) return;
    ++decoded;
    if(f->time + framePeriod < target - 0.000001) return;
#ifdef __SWITCH__
    OsSwitch_ParallelFor(f->height/2,MovieConvertRows,f);
#else
    plm_frame_to_bgra(f, (uint8_t*)pixels, f->width*4);
#endif
    ready = 1;
}

void MovieFx_Stop(void)
{
    if(mixing) Wm_SetExternalMix(NULL,NULL);
    mixing = ready = 0;
    if(decoder) {BgiReport("movie stop"); plm_destroy(decoder);}
    decoder = NULL;
    free(pixels); free(scaledPixels);
    pixels = scaledPixels = NULL;
    produced = consumed = 0;
}

int MovieFx_IsRunning(void) { return decoder != NULL; }

int MovieFx_Start(const char *path,int x,int y,int w,int h,int32_t volume,int32_t *lengthMs)
{
    char native[1024];
    MovieFx_Stop();
    *lengthMs = 0;
    if(w<=0 || h<=0 || w>1920 || h>1080) return 0;
    OS_PathNative(path,native,sizeof native);
    decoder = plm_create_with_filename(native);
    if(!decoder || !plm_has_headers(decoder)) goto fail;
    int sw=plm_get_width(decoder), sh=plm_get_height(decoder);
    if(sw<=0 || sh<=0 || sw>1920 || sh>1080 || !plm_get_framerate(decoder)) goto fail;
    limit = plm_get_duration(decoder);
    if(!(limit>0 && limit<86400)) goto fail;
    pixels = malloc(sw*sh*4);
    if(w!=sw || h!=sh) scaledPixels = malloc(w*h*4);
    if(!pixels || ((w!=sw || h!=sh) && !scaledPixels)) goto fail;
    for(int x0=0;x0<w;x0++) xmap[x0]=x0*sw/w;
    for(int y0=0;y0<h;y0++) ymap[y0]=y0*sh/h*sw;
    framePeriod = 1.0/plm_get_framerate(decoder);
    shown = decoded = draining = 0;
    memset(pixels,255,sw*sh*4);
    left=x; top=y; width=w; height=h;
    plm_set_video_decode_callback(decoder,DecodeMovie,NULL);
    MovieFx_SetVolume(volume);
    extern uint32_t gWmFlags;
    rate = plm_get_samplerate(decoder);
    phase = 0;
    char format[128];
    snprintf(format,sizeof format,"MPEG %dx%d %.3f fps audio %d streams %u Hz",sw,sh,plm_get_framerate(decoder),plm_get_num_audio_streams(decoder),rate);
    BgiReport(format);
    if((rate==44100 || rate==48000 || rate==32000) && (gWmFlags & 1)) {
        plm_set_audio_decode_callback(decoder,QueueMovie,NULL);
        plm_set_audio_lead_time(decoder,0.05);
        Wm_SetExternalMix(MixMovie,NULL);
        mixing=1;
    } else plm_set_audio_enabled(decoder,0);
    *lengthMs=(int32_t)(limit*1000+0.5);
    BgiReport(mixing?"movie start audio":"movie start silent");
    lastTick=OS_TicksMs()-1;
    return 1;
fail:
    MovieFx_Stop();
    return 0;
}

int MovieFx_Tick(void)
{
    if(!decoder) return 0;
    uint32_t now=OS_TicksMs(), elapsed=now-lastTick;
    if(draining) {
        if(mixing && produced!=consumed && now-drainStart<500) return 1;
        char summary[144];
        snprintf(summary,sizeof summary,"movie natural end frames=%u/%u samples=%u/%u",shown,decoded,(unsigned)consumed,(unsigned)produced);
        BgiReport(summary);
        MovieFx_Stop();
        return 0;
    }
    if(!elapsed) return 1;
    lastTick=now;
    double dt = (elapsed>500 ? 500 : elapsed)*0.001;
    target=plm_get_time(decoder)+dt;
    plm_decode(decoder,dt);
    if(ready && gWindowAlive) {
        ready=0;

        if(shown++%60==0){
            char msg[120];
            snprintf(msg,sizeof msg,"movie %.3f samples %u/%u frames %u/%u",plm_get_time(decoder),consumed,produced,shown,decoded);
            BgiReport(msg);
        }
        if(scaledPixels) {

#ifdef __SWITCH__
            OsSwitch_ParallelFor(height,MovieScaleRows,NULL);
#else
            for(int y=0;y<height;y++)
                for(int x=0;x<width;x++)
                    scaledPixels[y*width+x]=pixels[ymap[y]+xmap[x]];
#endif
        }
        Bmp_t b={0};
        b.pixels=(uint8_t*)(scaledPixels ? scaledPixels : pixels);
        b.pitch=width*4; b.w=width; b.h=height; b.mode=PM_RGB32; b.bpp=4;
        OsDc_t *dc=OS_WindowGetDc();
        if(dc) { Window_DcBlit(dc,left,top,&b); OS_WindowReleaseDc(dc); }
    }
    if(plm_has_ended(decoder) || plm_get_time(decoder)>limit+1) {
        draining=1; drainStart=now;
    }
    return 1;
}
