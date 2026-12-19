from pathlib import Path
import tempfile,subprocess
s=Path('src/core/cbg2.c').read_text()
s=s[s.index('#ifdef __SWITCH__\n#include <stdlib.h>\nextern uint32_t OS_TicksMs'): ]
code=r"""
#include <assert.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#define __SWITCH__ 1
typedef struct {char magic[16];uint16_t width,height;uint32_t bpp;} CbgHeader_t;
static unsigned calls,clockNow;
uint32_t OS_TicksMs(void){return clockNow;}
static uint32_t DecodeBody(const void* src,void* dst,uint32_t size){
 calls++;
 const CbgHeader_t* h=src;
 memset(dst,((unsigned char*)src)[size-1],16+h->width*h->height*3);
 return 0;
}
"""+s+r"""
int main(void){
 unsigned char *src=calloc(1,800000),*dst=malloc(15000000);
 CbgHeader_t *h=(void*)src;h->bpp=24;
 for(int k=0;k<2;k++){
  h->width=k?2760:1920;h->height=k?1640:1080;
  unsigned n=k?800000:30000,bytes=16+3*h->width*h->height;
  dst[bytes]=185;calls=0;
  for(int j=0;j<4;j++){
   src[n-1]=13+(j>>1);
   memset(dst,0,bytes);
   assert(!Cbg2_Decode(src,dst,n));
   assert(dst[bytes]==185 && dst[0]==src[n-1] && !memcmp(dst,dst+1,bytes-1));
  }
  assert(calls==2);
 }
 Cbg2_Decode(src,dst,800000);
 assert(recent);Cbg2_ExpireRecent(2999);assert(recent);
 Cbg2_ExpireRecent(3000);assert(!recent);
 free(src);free(dst);
 puts("PASS solid fill, duplicate, key change, byte guards and expiry");
}
"""
with tempfile.TemporaryDirectory() as d:
 p=Path(d)/'check.c'
 p.write_text(code)
 exe=p.with_suffix('.exe')
 subprocess.run(['gcc','-O2',str(p),'-o',str(exe)],check=True)
 subprocess.run([str(exe)],check=True)
for y in range(-16,240):assert y*76309>>16==y+(y*10773>>16)
for c in range(-128,128):
 assert c*104597>>16==2*c+(-26475*c>>16)
 assert c*132201>>16==2*c+(1129*c>>16)
 for b in range(-128,128):assert (b*25674+c*53278)>>16==c+((b*25674-c*12258)>>16)
print('PASS YCbCr signed fixed-point identities')
