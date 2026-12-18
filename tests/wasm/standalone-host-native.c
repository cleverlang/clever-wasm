#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../dist/clever_wasm.h"
#define OFF_FUNCS 16928u
#define OFF_VSTACK 84000u
#define HDR_NUM_IMPORTED_FUNCS 15u
#define HDR_HOST_FUNC 16u
#define HDR_HOST_BASE 17u
int main(int argc, char **argv) {
  FILE *f=fopen(argc > 1 ? argv[1] : "candidate/host_guest.wasm","rb"); if(!f) return 2;
  fseek(f,0,SEEK_END); long n=ftell(f); rewind(f);
  uint8_t *bytes=malloc((size_t)n); fread(bytes,1,(size_t)n,f); fclose(f);
  const uint64_t words=1u<<20; uint64_t *vm=calloc(words,sizeof(uint64_t));
  uint8_t *mem=calloc(65536,1); uint64_t out[8]={0}, empty=0;
  if(clever_wasm_load(bytes,(uint64_t)n,vm,words,mem,65536)) return 3;
  uint32_t fn=clever_wasm_find_export(bytes,(uint64_t)n,vm,words,(const uint8_t*)"run",3);
  uint64_t expected=argc > 2 ? strtoull(argv[2],NULL,10) : 47;
  uint32_t rc=clever_wasm_call(vm,words,mem,65536,fn,&empty,0,0,1000,out,8);
  if(rc!=24 || vm[HDR_HOST_FUNC]!=1 || vm[HDR_NUM_IMPORTED_FUNCS]!=1) return 4;
  uint64_t base=vm[HDR_HOST_BASE], sig=vm[OFF_FUNCS+1];
  uint32_t nr=(uint32_t)(sig>>48);
  if(base+nr>16384 || nr!=1) return 5;
  vm[OFF_VSTACK+base]=40;
  uint64_t suspended=clever_wasm_fuel_remaining(vm,words);
  rc=clever_wasm_resume_host(vm,words,mem,65536,out,8);
  uint64_t resumed=clever_wasm_fuel_remaining(vm,words);
  printf("native C callback: status=%u result=%llu fuel=1000->%llu->%llu\n",rc,(unsigned long long)out[0],(unsigned long long)suspended,(unsigned long long)resumed);
  return rc==0 && out[0]==expected && resumed<suspended ? 0 : 6;
}
