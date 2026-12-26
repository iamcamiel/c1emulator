/* Copyright (c) 2026 Camiel Vanderhoeven
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
/* Module purpose: Host adapters for emulator media and console.
 * Structure: c1_fopen(), c1_tmpfile(), c1_fread() and c1_fwrite() implement
 * host-backed streams and sparse overlays. c1_fseek()/c1_ftell() provide
 * stream positioning; the native launcher may select persistent writes.
 */
/* Media-backed read-only streams and bounded, per-instance sparse write overlays. */
#define C1_HOST_IMPLEMENTATION
#include "browser_host.h"
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <errno.h>

enum { BLOCK=512, BUCKETS=1024, MAX_STREAMS=16, MAX_SECTORS=131072 };
struct page { uint32_t index; struct page *next; unsigned char data[BLOCK]; };
struct stream {
    bool used, error, overlay;
#ifdef C1_NATIVE_PERSISTENT
    bool persistent;
#endif
    int media;
    long pos,size;
    struct page *buckets[BUCKETS];
};
static struct stream streams[MAX_STREAMS];
static unsigned allocated;
static struct stream *special(FILE *f) {
    for(unsigned i=0;i<MAX_STREAMS;i++)
        if(streams[i].used && (void*)f==(void*)&streams[i]) return &streams[i];
    return NULL;
}
static struct stream *allocate(void) {
    for(unsigned i=0;i<MAX_STREAMS;i++) if(!streams[i].used) {
        memset(&streams[i],0,sizeof streams[i]);
        streams[i].used=true;
        return &streams[i];
    }
    errno=EMFILE; return NULL;
}
static struct page *lookup(struct stream *s,uint32_t index,bool create) {
    struct page **slot=&s->buckets[index%BUCKETS];
    for(struct page *p=*slot;p;p=p->next) if(p->index==index)return p;
    if(!create)return NULL;
    if(allocated>=MAX_SECTORS){errno=ENOSPC;s->error=true;return NULL;}
    struct page *p=calloc(1,sizeof *p);
    if(!p){s->error=true;return NULL;}
    p->index=index;p->next=*slot;*slot=p;++allocated;
    return p;
}
FILE *c1_fopen(const char *path,const char *mode) {
    if(strcmp(mode,"rb")!=0){errno=EACCES;return NULL;}
    if(path[0]!='@')return fopen(path,mode);
    int id=!strcmp(path,"@spu")?0:!strcmp(path,"@da0")?1:!strcmp(path,"@da1")?2:-1;
    if(id<0){errno=ENOENT;return NULL;}
    int32_t length=c1_host_media_size(id);
    if(length<=0){errno=EIO;return NULL;}
    struct stream *s=allocate();if(!s)return NULL;
    s->media=id;s->size=length;
    return (FILE*)(void*)s;
}
FILE *c1_tmpfile(void) {
    struct stream *s=allocate();if(!s)return NULL;
    s->overlay=true;
    return (FILE*)(void*)s;
}
FILE *c1_media_overlay(FILE *base) {
#ifdef C1_NATIVE_PERSISTENT
    struct stream *original=special(base);
    if(original && !original->overlay && c1_host_media_writable(original->media)) {
        struct stream *s=allocate();if(!s)return NULL;
        s->media=original->media;s->size=original->size;s->persistent=true;
        return (FILE*)(void*)s;
    }
#else
    (void)base;
#endif
    return c1_tmpfile();
}
int c1_fseek(FILE *f,long offset,int whence) {
    struct stream *s=special(f);if(!s)return fseek(f,offset,whence);
    long base=whence==SEEK_SET?0:whence==SEEK_CUR?s->pos:whence==SEEK_END?s->size:-1;
    if(base<0 || (offset>0 && base>LONG_MAX-offset) || (offset<0 && offset < -base)){
        errno=EINVAL;s->error=true;return -1;
    }
    s->pos=base+offset;return 0;
}
long c1_ftell(FILE *f){struct stream *s=special(f);return s?s->pos:ftell(f);}
size_t c1_fread(void *p,size_t size,size_t count,FILE *f) {
    struct stream *s=special(f);if(!s)return fread(p,size,count,f);
    if(!size||!count)return 0;
    if(count>SIZE_MAX/size){s->error=true;errno=EOVERFLOW;return 0;}
    size_t n=size*count;
    if(s->pos>=s->size)return 0;
    if(n>(size_t)(s->size-s->pos))n=(size_t)(s->size-s->pos);
    if(!s->overlay) {
        if(n>INT32_MAX || c1_host_media_read(s->media,(uint32_t)s->pos,p,(uint32_t)n)!=(int32_t)n){
            s->error=true;errno=EIO;return 0;
        }
        s->pos+=(long)n;return n/size;
    }
    size_t pos=0;unsigned char *out=p;
    while(pos<n){
        unsigned within=(unsigned)s->pos%BLOCK;size_t chunk=BLOCK-within;
        if(chunk>n-pos)chunk=n-pos;
        struct page *page=lookup(s,(uint32_t)((unsigned long)s->pos/BLOCK),false);
        if(page)memcpy(out+pos,page->data+within,chunk);else memset(out+pos,0,chunk);
        s->pos+=(long)chunk;pos+=chunk;
    }
    return pos/size;
}
size_t c1_fwrite(const void *p,size_t size,size_t count,FILE *f) {
    struct stream *s=special(f);
#ifdef C1_NATIVE_PERSISTENT
    if(s && s->persistent){
        if(!size||!count)return 0;
        if(count>SIZE_MAX/size || s->pos>s->size || size*count>(size_t)(s->size-s->pos) || size*count>INT32_MAX){
            s->error=true;errno=EOVERFLOW;return 0;
        }
        size_t n=size*count;
        if(c1_host_media_write(s->media,(uint32_t)s->pos,p,(uint32_t)n)!=(int32_t)n){
            s->error=true;errno=EIO;return 0;
        }
        s->pos+=(long)n;return count;
    }
#endif
    if(!s || !s->overlay){if(s)s->error=true;errno=EACCES;return 0;}
    if(!size||!count)return 0;
    if(count>SIZE_MAX/size || size*count>(size_t)(LONG_MAX-s->pos)){
        s->error=true;errno=EOVERFLOW;return 0;
    }
    size_t n=size*count,pos=0;const unsigned char *in=p;
    while(pos<n){
        unsigned within=(unsigned)s->pos%BLOCK;size_t chunk=BLOCK-within;
        if(chunk>n-pos)chunk=n-pos;
        struct page *page=lookup(s,(uint32_t)((unsigned long)s->pos/BLOCK),true);
        if(!page)break;
        memcpy(page->data+within,in+pos,chunk);
        s->pos+=(long)chunk;if(s->pos>s->size)s->size=s->pos;
        pos+=chunk;
    }
    return pos/size;
}
int c1_fgetc(FILE *f) {
    unsigned char c;
    return c1_fread(&c,1,1,f)==1?c:EOF;
}
int c1_ferror(FILE *f){struct stream *s=special(f);return s?s->error:ferror(f);}
int c1_fflush(FILE *f){struct stream *s=special(f);return s?0:fflush(f);}
int c1_fclose(FILE *f){
    struct stream *s=special(f);if(!s)return fclose(f);
    for(unsigned i=0;i<BUCKETS;i++){
        struct page *p=s->buckets[i];while(p){struct page *n=p->next;free(p);--allocated;p=n;}
    }
    memset(s,0,sizeof *s);return 0;
}