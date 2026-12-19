from pathlib import Path
import tempfile,subprocess
def part(file,start,end):
 s=Path(file).read_text(encoding='utf8')
 i=s.index(start)
 return s[i:s.index(end,i)]
code=r"""
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <assert.h>
#include <time.h>
typedef struct {uint8_t *pixels;int w,h,mode,pitch;} Bmp_t;
enum {PM_RGB32,PM_ARGB32};
#define ROW(b,y) ((b)->pixels+(y)*(b)->pitch)
#define BLIT_PARALLEL(h,w,f,c) do{f(0,(h)/3,c);f((h)/3,h,c);}while(0)
typedef void OsDc_t;
typedef struct {void *pixels;int pitch,width,height,bpp;} OsSurface_t;
static struct {int alive;} gSwitch={1};
uint32_t frame[12],*gBackbuffer=frame;
int gBackbufferW=4,gBackbufferH=3,gNeedPresent,gLastWinPresentTickMs,calls;
#define BGI_UNUSED(x) (void)(x)
#define Input_IsSkippingNow() 0
#define OS_TicksMs() 1
void OsSwitch_WindowPresent(void){calls++;gNeedPresent=0;}
"""
code+=part('src/gfx/blit.c','typedef struct {\n    Bmp_t *dst;\n    const Bmp_t *a,*b;', '// =====')
code=code.replace('#include "fade.h"',Path('src/gfx/fade.h').read_text().replace('#pragma once',''))
code+=part('src/os/switch/window.c' ,'static int batchDepth;', 'void OS_WindowFillBlack')
code+="""
typedef struct {uint32_t valid,weight,isParent,parent,left,right;} CbgNode_t;
#define CBG_NODES 511
"""
code+=part('src/core/cbg.c','static int CbgReadWeights','static uint32_t CbgUnrle')
code+=part('src/core/cbg.c','static void CbgMtBuildLut8','typedef struct CbgMtCtx')
code+=part('src/core/cbg.c','static uint32_t CbgUnrle' ,'\n}')+'\n}\n'
code+="""
#include <math.h>
#define BGI_Ftol(x) ((int32_t)(x))
#define INV_65536 (1./65536)
#define DEG16_TO_RAD 2.663161090079238e-07
typedef struct {int l,t,r,b;} Rect_t;
typedef struct Obj Obj;
typedef struct {void(*getDrawPos)(Obj*,int32_t*);} Vtable;
struct Obj{Vtable* vt;int x,y;};
typedef struct {Obj obj;int mode,curAngle,curSx,curSy,subX,subY,anchorX,anchorY,curOx,curOy,skewOn,skewAmount;} Sprite_t;
void DispObj_GetDrawPos(Obj* o,int32_t* p){p[0]=o->x;p[1]=o->y;}
void draw(Obj* o,int32_t* p){
 Sprite_t* s=(Sprite_t*)o;DispObj_GetDrawPos(o,p);
 if(s->mode==5){p[0]-=s->anchorX;p[1]-=s->anchorY;}
}
void Rect_Offset(Rect_t* r,int x,int y){r->l+=x;r->r+=x;r->t+=y;r->b+=y;}
"""
sprite="src/gfx/sprite.c"
for start in ('static int32_t MulShr','static int Sprite_PlainProjection','int Sprite_MapUpdateRect'):
 if start.startswith('int Sprite_Map'):code+=part(sprite,'static int32_t Floor16','void Sprite_BoundsTransform')
 code+=part(sprite,start,'\n}')+'\n}\n'
code+=part('inc/bgi/codec.h','typedef struct CbgHeader','/* Layout of a decoded image')
code+="""
#define BGI_Alloc malloc
#define BGI_Free free
#define CbgDecrypt(ptr,len,key) ((void)0)
#define CbgCheck(ptr,len,sum,xor) 1
"""
code+=Path('src/core/cbg2.c').read_text(encoding='utf8').split('#include "bgi/codec.h"')[1]
code+="""
#define PIX32(b,x,y) (((uint32_t*)ROW(b,y))[x])
#define HALF_PI 1.5707963267948966
"""
xf="src/gfx/blit_xform.c"
code+=part(xf,'typedef struct XformMap','/* When the transform')
code+=part(xf,'static inline void ClipAxis','void Blit_SamplePair')
code+=part(xf,'typedef struct XformParCtx','#ifdef __aarch64__')
code+=r'''
#define Sat8(x) ((x)<0?0:(x)>255?255:(x))
static int Empty16(const uint32_t *p){for(int i=0;i<16;i++)if(p[i]>>25)return 0;return 1;}
'''
code+=part(xf,'static void Xform_RowWorker','int Blit_Xform(').rsplit('#endif',1)[0].replace('#ifdef __aarch64__','#if 1').replace('#if defined(__aarch64__)','#if 0')
code+=r'''
static void checkMargins(void){
 uint32_t src[383],dst[512],ref[512];
 Bmp_t a={(uint8_t*)src,383,1,PM_ARGB32,1532}, b={(uint8_t*)dst,512,1,PM_RGB32,2048};
 for(int n=0;n<2000;n++){
  XformMap_t m={0};m.startX=(n%460-90)*65536;m.colX=(n*5279%340000)-135000;
  int level=n%5?n%256:0;
  XformParCtx_t ctx={&b,&a,&m,level,2};
  for(int x=0;x<383;x++)src[x]=x<n%190||x>=383-(n*13)%191||n%7==0?0x01ffffee:0x915c8da3u*x;
  for(int i=0;i<512;i++){
   ref[i]=dst[i]=i*3145917u;
   int x=((int64_t)m.startX+(int64_t)m.colX*i)>>16;
   if((unsigned)x>=383)continue;
   unsigned alpha=src[x]>>25,w=(!level&&alpha==127)?128:(alpha*(256-level))>>8;
   for(int j=0;j<24;j+=8){
    unsigned v=(((src[x]>>j)&255)*w+((dst[i]>>j)&255)*(128-w))>>7;
    ref[i]=(ref[i]&~(255u<<j))|(v<<j);
   }
  }
  Xform_RowWorker(0,1,&ctx);
  assert(!memcmp(ref,dst,sizeof dst));
 }
 puts("PASS 1024000 scaled alpha pixels including reversed and transparent spans");
}
'''
code+="""
typedef struct FileCache FileCache_t;
static int failAfter=-1;
static void* maybeMalloc(size_t size){if(failAfter==0)return NULL;if(failAfter>0)failAfter--;return malloc(size);}
#define malloc maybeMalloc
#define BGI_Calloc(n) calloc(1,n)
"""
code+=Path('src/core/arc.c').read_text(encoding='utf8').split('typedef struct CacheEntry //')[1].join(['typedef struct CacheEntry //','\n#undef malloc\n'])
window=Path("src/os/switch/window.c").read_text(encoding="utf8")
end=window.index("} PresentScaleCtx_t;")+len("} PresentScaleCtx_t;")
code+="\n#define FB_WIDTH 1920\n"+window[window.rindex("typedef struct",0,end):end]+"\n"
code+=part("src/os/switch/window.c","static inline size_t BlockIndex","static inline uint32x4_t Display4")
code+="""
typedef struct {uint32_t v[4];} Four;
static Four Display4(const uint32_t* src){
 Four q;for(int j=0;j<4;j++)q.v[j]=0xff000000u|(__builtin_bswap32(src[j])>>8);return q;
}
static void vst1q_u32(uint32_t* out,Four a){memcpy(out,a.v,16);}
"""
code+=part("src/os/switch/window.c","static void PresentBlocks","/* 1920x1080 ->")
code+=part("src/os/switch/window.c","static void PresentScaleGeneric_Stripe","\n}")+"\n}\n"
code+=r"""
uint32_t ref(uint32_t a,uint32_t b,unsigned r,int alpha){
 unsigned x=(a>>24)*(256-r),sum=x+(b>>24)*r;
 if(alpha&&!sum)return 0;
 unsigned w=alpha?(x*128/sum)*2:256-r;
 unsigned out=alpha?(sum/256)<<24:0;
 for(int k=0;k<(alpha?24:32);k+=8)
 out|=((((a>>k)&255)*w+((b>>k)&255)*(256-w))/256)<<k;
 return out;
}

static void bench(int w,int h,int frames){
 size_t size=(size_t)w*h*4;
 uint32_t *a=malloc(size),*b=malloc(size),*d=malloc(size),*e=malloc(size);
 assert(a&&b&&d&&e);
 Bmp_t A={(void*)a,w,h,1,w*4},B=A,D=A; B.pixels=(void*)b;D.pixels=(void*)d;
 for(int i=0;i<w*h;i++){a[i]=i*2654435761u;b[i]=i*23142231u;d[i]=e[i]=0;}
 clock_t t=clock();
 for(int r=1;r<=frames;r++) for(int i=0;i<w*h;i++)e[i]=ref(a[i],b[i],5*r,1);
 clock_t mid=clock();
 for(int r=1;r<=frames;r++)assert(!Blit_CrossfadeTo(&D,&A,&B,5*r));
 clock_t end=clock();
 assert(!memcmp(d,e,size));
 printf("PASS %dx%d %d mixes host single thread, reference %.2f ms/mix, packed %.2f ms/mix\n",w,h,frames,(mid-t)*1000.0/CLOCKS_PER_SEC/frames,(end-mid)*1000.0/CLOCKS_PER_SEC/frames);
 free(a);free(b);free(d);free(e);
}


static void benchProjection(void) {
 int w=5070,h=7513;
 size_t bytes=(size_t)w*h*4;
 uint32_t *a=malloc(bytes),*b=malloc(bytes),*m=malloc(bytes);
 uint32_t *d=malloc(1280*720*4),*e=malloc(1280*720*4);
 assert(a&&b&&m&&d&&e);
 for(unsigned i=0;i<(unsigned)w*h;i++){a[i]=i*77133277u;b[i]=i*2387191u;}
 Bmp_t A={(void*)a,w,h,1,w*4},B=A,M=A,D={(void*)d,1280,720,0,5120},E=D;
 B.pixels=(void*)b;M.pixels=(void*)m;E.pixels=(void*)e;
 SampleCtx c={&D,&A,&B,{0},131,23,0};
 Xform_Setup(&c.map,640<<16,360<<16,2535<<16,3756<<16,18<<16,16384,16384);
 memset(d,0x52,1280*720*4);memset(e,0x52,1280*720*4);
 SampleCtx old=c;old.a=&M;old.b=NULL;old.dst=&E;
 clock_t t=clock();
 assert(!Blit_CrossfadeTo(&M,&A,&B,131));
 SampleRows(0,720,&old);
 clock_t mid=clock();
 SampleRows(0,720,&c);
 clock_t end=clock();
 assert(!memcmp(d,e,1280*720*4));
 printf("PASS 5070x7513 to 1280x720 angle 18 scale 0.25 all output equal. Full mix+sample %.2f ms, fused %.2f ms, avoided %zu bytes (host one draw)\n",(mid-t)*1000.0/CLOCKS_PER_SEC,(end-mid)*1000.0/CLOCKS_PER_SEC,bytes);
 free(a);free(b);free(m);free(d);free(e);
}
static void checkSamples(void){
 uint32_t a[57*33],b[57*33],buf[74*61];
 for(unsigned i=0;i<57*33;i++){a[i]=i*421093775u;b[i]=i*21240221u;}
 Bmp_t A={(void*)a,53,33,1,57*4},B=A,D={(void*)buf,71,61,0,74*4};B.pixels=(void*)b;
 for(int n=0;n<900;n++){
   int alpha=n&1,copy=n%3==0,pair=n%5!=0;
   A.mode=B.mode=alpha;
   unsigned r=n%257,l=n%7==0?0:n%256;
   SampleCtx c={&D,&A,pair?&B:0,{0},r,l,copy};
   Xform_Setup(&c.map,((n%93)-10)*65536+123,31*65536,18*65536,15*65536,(n*17%360)*65536,8000+n*199,6100+n*160);
   for(int i=0;i<74*61;i++)buf[i]=0x713279ab;
   SampleRows(0,22,&c);SampleRows(22,61,&c);
   for(int y=0;y<61;y++)for(int x=0;x<74;x++){
    int64_t u=((int64_t)c.map.startX+(int64_t)x*c.map.colX+(int64_t)y*c.map.rowX)>>16;
    int64_t v=((int64_t)c.map.startY+(int64_t)x*c.map.colY+(int64_t)y*c.map.rowY)>>16;
    int ok=u>=0&&v>=0&&u<53&&v<33;
    uint32_t val=0,old=0x713279ab;
    if(ok){int i=v*57+u;val=pair?ref(a[i],b[i],r,alpha):a[i];}
    uint32_t expect=old;
    if(x<71){
      if(copy||(!alpha&&!l))expect=val;
      else {
       int av=val>>25;
       int weight=alpha?(!l&&av==127?256:2*((av*(256-l))>>8)):256-l;
       expect=old&0xff000000;
       for(int sh=0;sh<24;sh+=8)expect|=((((val>>sh)&255)*weight+((old>>sh)&255)*(256-weight))>>8)<<sh;
      }
    }
    assert(buf[y*74+x]==expect);
   }
 }
 puts("PASS 900 rotated/scaled draws incl clipped rows, RGB, ARGB, mask copy, single/pair and padding");
}
static void checkLarge(void){
 CbgNode_t nodes[511];uint32_t wt[256];
 for(int i=0;i<256;i++)wt[i]=i<18?(1u<<i):0;
 int root=CbgBuildTree(nodes,wt,256);
 uint8_t *src=malloc(2000000),*a=malloc(512000),*b=malloc(512000);
 unsigned z=71;
 for(int i=0;i<2000000;i++){z=z*1664525u+1013904223u;src[i]=z>>24;}
 CbgPrefix* tab=malloc(sizeof(CbgPrefix)*4096);
 for(int i=0;i<3;i++){
  assert(CbgHuffDecode(a,src+i,nodes,root,250000,src+2000000));
  assert(CbgHuffLarge(b,src+i,nodes,root,250000,src+2000000,tab));
  assert(!memcmp(a,b,250000));
 }
 assert(!CbgHuffLarge(b,src,nodes,root,250000,src+20,tab));
 unsigned pos=0,n=0;
 for(int i=0;i<5000;i++){
  int m=src[300000+i]%48;src[pos++]=m;
  for(int j=0;j<m;j++)a[n++]=src[pos++]=(i&1)?j:i;
  m=src[400000+i]%36;src[pos++]=m;
  memset(a+n,0,m);n+=m;
 }
 assert(CbgUnrle(b,src,pos,n)==n&&!memcmp(a,b,n));
 free(tab);free(src);free(a);free(b);
 puts("PASS 750000 Huffman symbols vs scalar, long codes, truncation, 5000 RLE pairs");
}

static void checkScale(void){
 uint32_t input[37*9],output[92*23];int mx[72],my[19];
 for(unsigned k=0;k<37*9;k++)input[k]=k*121234567u;
 memset(output,0,sizeof output);
 for(int i=0;i<72;i++)mx[i]=i*37/72;
 for(int i=0;i<19;i++)my[i]=i*9/19;
 PresentScaleCtx_t ctx={input,output,92,37,9,7,2,72,19,mx,my};
 PresentScaleGeneric_Stripe(7,13,&ctx);PresentScaleGeneric_Stripe(0,7,&ctx);PresentScaleGeneric_Stripe(13,19,&ctx);
 for(int y=0;y<23;y++)for(int x=0;x<92;x++){
  uint32_t v=0;
  if(y>=2&&y<21&&x>=7&&x<79){
   unsigned q=input[my[y-2]*37+mx[x-7]];
   v=0xff000000|((q&255)<<16)|(q&0xff00)|((q>>16)&255);
  }
  assert(output[y*92+x]==v);
 }
 int16_t coef[64]={0};float q[64]={1.25f};uint8_t pixels[64];
 for(int k=-2048;k<=2048;k++){
   coef[0]=k;Idct(pixels,coef,q);
   for(int i=0;i<64;i++) assert(pixels[i]==Sample(k*q[0]));
 }
 puts("PASS replicated rows, stripe boundaries, channel order, 4097 constant DCT blocks");
}
static void checkBlocks(void){
 static uint32_t in[1920*1080],fb[1920*1152];
 int mx[1920],my[1080];
 for(unsigned i=0;i<1920*1080;i++)in[i]=i*29994577u;
 for(int n=0;n<3;n++){
    int w=n?800:1920,h=n?600:1080,dw=n?1440:1920,dh=n==2?1000:1080;
    int ox=(1920-dw)/2,oy=(1080-dh)/2;
    for(int i=0;i<dw;i++)mx[i]=i*w/dw;
    for(int i=0;i<dh;i++)my[i]=i*h/dh;
    PresentScaleCtx_t ctx={in,fb,1920,w,h,ox,oy,dw,dh,n?mx:NULL,n?my:NULL};
    PresentBlocks(45,90,&ctx);PresentBlocks(90,135,&ctx);PresentBlocks(0,45,&ctx);
    for(int y=0;y<1080;y++)for(int x=0;x<1920;x++){
      int tile=(y/128)*120*16+(x/16)*16+(y%128)/8;
      int sector=(x%16)/8*16+(y%8)/2*4+(x%8)/4*2+y%2;
      unsigned at=tile*128+sector*4+x%4;
      assert(BlockIndex(x,y)==at);
      uint32_t v=0;
      if(x>=ox&&x<ox+dw&&y>=oy&&y<oy+dh)v=in[my[y-oy]*w+mx[x-ox]];
      assert(fb[at]==(0xff000000u|((v&255)<<16)|(v&0xff00)|((v>>16)&255)));
    }
 }
 puts("PASS 6220800 tiled output pixels, native and scaled, bars, last partial block");
}
int main(){checkMargins();checkBlocks();checkScale();
 FileCache_t* cache=FileCache_New(16);uint8_t item[8]={1,2,3};uint32_t size;
 assert(FileCache_Add(cache,"arc","one",item,8));
 assert(FileCache_Add(cache,"arc","two",item,8));
 assert(FileCache_Lookup(cache,NULL,&size,"arc","one")&&size==8);
 assert(FileCache_Add(cache,"arc","three",item,8));
 assert(!FileCache_Lookup(cache,NULL,&size,"arc","two"));
 for(int i=0;i<3;i++){
  failAfter=i;assert(!FileCache_Add(cache,"arc","fail",item,8));
  assert(FileCache_Lookup(cache,NULL,&size,"arc","three"));
 }
 failAfter=-1;FileCache_Delete(cache);
 puts("PASS same-tick cache eviction, memory failures during path/name/data allocation");
 checkSamples();checkLarge();benchProjection();


 uint8_t buf2[512]={0},dst2[288]={0};
 CbgHeader_t *hdr=(void*)buf2;
 hdr->width=hdr->height=8;hdr->bpp=24;hdr->encLen=128;hdr->version=2;
 uint8_t* offset=buf2+48+128+192;
 offset[0]=196;
 assert(Cbg2_Decode(buf2,dst2,374)==0);
 assert(Cbg2_Decode(buf2,dst2,373)!=0);
 offset[0]=250;
 assert(Cbg2_Decode(buf2,dst2,374)!=0);
 hdr->bpp=32;offset[0]=200;memset(offset+4,255,4);
 assert(Cbg2_Decode(buf2,dst2,378)==0);
 assert(dst2[19]==255);
 assert(Cbg2_Decode(buf2,dst2,43)!=0);
 puts("PASS CBG2 compact RGB table, invalid offsets, opaque ARGB sentinel, short header (mock table checks)");
 Vtable vt={draw}; Sprite_t spr={.obj={&vt,820,90},.curSx=65536,.curSy=65536};
 Rect_t in={30,50,39,69},res;
 assert(Sprite_MapUpdateRect(&spr,&res,&in)&&res.l==850&&res.t==140&&res.r==859&&res.b==159);
 spr.mode=5;spr.anchorX=100;spr.anchorY=120;spr.curOx=100*65536;spr.curOy=120*65536;
 assert(Sprite_PlainProjection(&spr));
 assert(Sprite_MapUpdateRect(&spr,&res,&in)&&res.l==750&&res.t==20&&res.r==759&&res.b==39);
 spr.curSx*=2;spr.curSy/=2;
 assert(!Sprite_PlainProjection(&spr));
 assert(Sprite_MapUpdateRect(&spr,&res,&in)&&res.l<=680&&res.r>=699&&res.t<=55&&res.b>=64&&res.b<80);
 spr.skewOn=1;spr.skewAmount=10;assert(!Sprite_MapUpdateRect(&spr,&res,&in));
 puts("PASS sprite screen offset, projected anchor, unequal XY scaling, skew fallback");
 CbgNode_t nodes[511];uint32_t weights[256]={0};
 uint8_t bits[]={0x80},out[10];
 assert(CbgBuildTree(nodes,weights,256)==-1);
 weights[7]=1;int root=CbgBuildTree(nodes,weights,256);
 assert(CbgHuffDecode(out,bits,nodes,root,9,bits)&&out[8]==7);
 weights[5]=1;root=CbgBuildTree(nodes,weights,256);
 assert(CbgHuffDecode(out,bits,nodes,root,8,bits+1)&&out[0]==7&&out[7]==5);
 assert(CbgMtHuffDecode(out,bits,nodes,root,8,bits+1)&&out[0]==5&&out[7]==7);
 assert(!CbgHuffDecode(out,bits,nodes,root,9,bits+1));
 assert(!CbgMtHuffDecode(out,bits,nodes,root,9,bits+1));
 const uint8_t* cursor=bits;
 assert(!CbgReadWeights(weights,&cursor,bits+1));
 puts("PASS Huffman MSB/LSB, empty/single symbol, truncated inputs");
 bench(1280,720,40);
 bench(5070,7513,1);

 uint32_t a[400],b[400],d[400];
 for(int i=0;i<400;i++){
 a[i]=i*2654435761u;b[i]=i*23142231u;d[i]=42;
 if(i%3==0)b[i]=(b[i]&0xffffff)|(a[i]&0xff000000);
 }
 for(int m=0;m<2;m++){
 Bmp_t A={(void*)a,37,10,m,160},B=A,D=A;B.pixels=(void*)b;D.pixels=(void*)d;
 for(int r=0;r<=256;r++){
 assert(!Blit_CrossfadeTo(&D,&A,&B,r));
 for(int i=0;i<400;i++)assert(d[i]==(i%40<37?ref(a[i],b[i],r,m):42));
 }}
 puts("PASS 190180 pixels, 257 ratios, RGB/ARGB, guarded row padding");
 uint16_t pix[]={31,0x7c00,0x3e0,99,0x7fff,0,31,99};
 OsSurface_t surf={pix,8,3,2,16};
 OsSwitch_BatchBlits(1);
 OS_BlitToWindow(NULL,-1,0,3,1,&surf,0,0);
 OS_BlitToWindow(NULL,0,1,4,1,&surf,-1,1);
 assert(!calls);OsSwitch_BatchBlits(0);
 assert(calls==1&&frame[0]==0xff0000&&frame[1]==0xff00&&frame[4]==0&&frame[5]==0xffffff&&frame[7]==255);
 int clip[]={1,2,3,3};
 OS_StretchToWindow(NULL,0,0,6,3,&surf,clip);
 assert(frame[8]==0&&frame[9]==0xffffff&&frame[10]==0&&frame[11]==0&&calls==2);
 OS_BlitToWindow(NULL,INT32_MIN,0,5,1,&surf,0,0);assert(calls==2);
 puts("PASS clipped blits, RGB555, padded pitch, batch submission");
 uint8_t buf[6]={0},p[]={2,3,4,3,1,7},bad[]={128};
 assert(CbgUnrle(buf,p,6,6)==6&&buf[0]==3&&buf[4]==0&&buf[5]==7);
 assert(CbgUnrle(buf,p,6,5)==UINT32_MAX);
 assert(CbgUnrle(buf,p,2,6)==UINT32_MAX);
 assert(CbgUnrle(buf,bad,1,6)==UINT32_MAX);
 puts("PASS CBG RLE valid, overflow, short literal, short varint");
}
"""
with tempfile.TemporaryDirectory() as t:
 f=Path(t)/'test.c'
 f.write_text(code,encoding='utf8')
 exe=f.with_suffix('.exe')
 subprocess.run(['gcc','-std=c11','-O2',str(f),'-o',str(exe)],check=True)
 subprocess.run([str(exe)],check=True)

