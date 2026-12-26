/* Copyright (c) 2026 Camiel Vanderhoeven
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
/* Module purpose: Core/host smoke test without guest media.
 * Structure: main() uses c1_start(), c1_step(), c1_put_byte() and cycle/LED
 * accessors to verify serial execution. The c1_host_media_* test callbacks
 * provide bounded fixture media and check sparse overlay behavior.
 */
/* No guest software needed: validate the independent browser adapter against the original demo. */
#include "browser_host.h"
#include <assert.h>
#include <stdbool.h>
#include <string.h>
#include <stdlib.h>
extern int c1_start(int,char **);
extern int c1_step(unsigned);
extern int c1_put_byte(int);
extern double c1_cycles(void);
extern unsigned c1_led_count(void);
static unsigned char output[4096];static size_t used;
void c1_host_tx(int v) { if(used+1<sizeof output)output[used++]=(unsigned char)v; }
int32_t c1_host_media_size(int id){return id==0?1024:-1;}
int32_t c1_host_media_read(int id,uint32_t offset,void *buf,uint32_t n){
    if(id!=0||offset>1024||n>1024-offset)return -1;
    unsigned char *p=buf;for(unsigned i=0;i<n;++i)p[i]=(unsigned char)(offset+i);return (int32_t)n;
}
int main(int argc,char **argv){
    assert(argc==2);
    FILE *disk=c1_fopen("@spu","rb");assert(disk);
    assert(c1_fseek(disk,-2,SEEK_END)==0&&c1_ftell(disk)==1022);
    assert(c1_fgetc(disk)==254&&c1_fgetc(disk)==255&&c1_fgetc(disk)==EOF);
    assert(c1_fclose(disk)==0);
    FILE *temp=c1_tmpfile();assert(temp);
    unsigned char in[]={0x55,0xaa},got[4]={1,1,1,1};
    assert(c1_fseek(temp,511,SEEK_SET)==0&&c1_fwrite(in,1,2,temp)==2);
    assert(c1_fseek(temp,509,SEEK_SET)==0&&c1_fread(got,1,4,temp)==4);
    assert(got[0]==0&&got[1]==0&&got[2]==0x55&&got[3]==0xaa);
    assert(c1_fclose(temp)==0);
    char *args[]={"spu", "--boot-block", argv[1], NULL};
    assert(c1_start(3,args)==0);
    for(unsigned i=0;i<20;i++)assert(c1_step(24)==0);
    assert(c1_cycles()>0&&c1_led_count()>0);
    assert(strstr((const char*)output,"SPU SERIAL DEMO"));
    const size_t first=used;
    assert(c1_put_byte('Z')==1&&c1_put_byte('Y')==0);
    for(unsigned i=0;i<20;i++)assert(c1_step(24)==0);
    assert(used>first&&output[first]=='Z');
    puts("PASS: media reads, sparse overlay, reactor initialization, generated demo, serial input/output, cycle and LED ABI");
}