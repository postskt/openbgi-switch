from pathlib import Path
import subprocess,tempfile
s=Path('src/core/cbg.c').read_text(encoding='utf8')
code=r"""
#include <stdint.h>
#include <assert.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
typedef struct {uint16_t width,height;uint32_t bpp;} CbgMtHeader_t;
static uint32_t calls,ticks;
uint32_t OS_TicksMs(void){return ticks;}
static uint32_t CbgMtDecode(const void *src,void *dst,uint32_t n){
 calls++;
 unsigned v=((const unsigned char*)src)[n-1];
 if(v==9)return 4;
 const CbgMtHeader_t *h=src;
 memset(dst,v,16+4*h->width*h->height);
 return 0;
}
"""+s[s.index('// Keep two expensive'):s.index('#else\n#define DecodeLayer')]+r"""
int main(void){
 unsigned n=1100000,bytes=16+4*1600*1400;
 uint8_t *src=calloc(1,n),*dst=malloc(bytes+1);
 CbgMtHeader_t *h=(void*)src;
 h->width=1600;h->height=1400;h->bpp=32;
 uint8_t keys[]={1,2,1,3,2,9,9,2};
 int counts[]={1,2,2,3,4,5,6,6};
 for(int j=0;j<8;j++){
   ticks+=100;
   src[n-1]=keys[j]; memset(dst,99,bytes+1);
   assert(DecodeLayer(src,dst,n)==(keys[j]==9?4:0));
   assert(calls==counts[j] && dst[bytes]==99);
   if(keys[j]!=9)assert(dst[0]==keys[j]&&dst[bytes-1]==keys[j]);
 }
 Cbg_ExpireLayers(ticks+12000);assert(!layers[0].data&&!layers[1].data);
 free(src);free(dst);puts("PASS repeated layers, key change, eviction, failed decode, bounds and expiry");
}
"""
with tempfile.TemporaryDirectory() as d:
 p=Path(d)/'test.c';p.write_text(code)
 exe=p.with_suffix('.exe')
 subprocess.run(['gcc','-O2',str(p),'-o',str(exe)],check=True)
 subprocess.run([str(exe)],check=True)
