#include "nvmtl_host_alias.h"
#include <assert.h>
#include <string.h>
#include <stdio.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <unistd.h>
int main(int c,char**v){ size_t n=2*4096; nvmtl_host_alias k; int f=open(v[0],O_RDONLY);
 for(int kind=0;kind<3;kind++){ uint8_t*p; if(kind==0)p=mmap(0,n,3,MAP_ANON|MAP_PRIVATE,-1,0); else if(kind==1){mach_vm_address_t a=0;assert(!mach_vm_allocate(mach_task_self(),&a,n,1));p=(void*)a;} else p=mmap(0,n,3,MAP_PRIVATE,f,0);
  assert(p!=MAP_FAILED); memset(p,7,n); size_t off=kind?100:0; assert(!nvmtl_host_alias_make(&k,p+off,n-off)); assert(k.writable);
  uint8_t*d=nvmtl_host_alias_dst(&k,p+off); assert(d!=p+off); d[1]=9; assert(p[off+1]==9); p[off+4000]=11; assert(d[4000]==11);
  munmap(p,n); assert(d[1]==9); d[4000]=12; assert(d[4000]==12);   /* the crash: the app unmapped it first */
  uint8_t*q=mmap(p,n,3,MAP_ANON|MAP_PRIVATE|MAP_FIXED,-1,0); memset(q,1,n); d[2]=55; assert(q[off+2]==1); munmap(q,n); nvmtl_host_alias_drop(&k); }
 uint8_t*r=mmap(0,4096,1,MAP_PRIVATE,f,0); assert(!nvmtl_host_alias_make(&k,r,4096)); assert(!memcmp(nvmtl_host_alias_src(&k,r),r,4096)); assert(!nvmtl_host_alias_dst(&k,r)); nvmtl_host_alias_drop(&k);
 assert(nvmtl_host_alias_make(&k,0,10)==-1 && nvmtl_host_alias_dst(&k,v)==(uint8_t*)v); puts("alias ok"); return 0; }
