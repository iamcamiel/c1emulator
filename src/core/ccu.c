/* Copyright (c) 2026 Camiel Vanderhoeven
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
/* Module purpose: CCU shared-memory communication model.
 * Structure: ccu_step() provides the high-level IOP bootstrap fallback when
 * genuine IOP firmware is disabled. It validates shared SPU packet queues
 * using get()/put(), accepts image blocks, and invokes the IOP launch
 * callback.
 */
#include "ccu.h"
#include <string.h>

/* Original SPU UNIX pq_* layout from the native driver. The linked CCU
 * queues use packet indices; SPU rx dispatch is separate from the
 * stack of free packets at 0xc000. */
enum {
    Q_TX=0xf38, Q_RX=0xf40, Q_FREE=0xc000,
    SLOT_BASE=0x1000, SLOT_SIZE=64, SLOT_LIMIT=0x2c0,
    STAGING=0xe000, MAX_BLOCK=0x400,
    CCU_ID=7, SPU_ID=8,
    P_LINK=0, P_INDEX=2, P_FLAGS=4, P_OWNER=5, P_DEST=6, P_SOURCE=7,
    P_ROUTE=8, P_RETURN=12, P_OP=16, P_ERROR=20, P_ADDRESS=24, P_COUNT=28,
    P_CHECKSUM=32
};
static bool get(jp_bus bus,void *ctx,uint32_t a,unsigned n,uint32_t *v) {
    return bus(ctx,a,n,false,v);
}
static bool put(jp_bus bus,void *ctx,uint32_t a,unsigned n,uint32_t v) {
    return bus(ctx,a,n,true,&v);
}

/* High-level CCU bootstrap fallback; the genuine IOP firmware path owns
 * this protocol when enabled. Treat the guest queue and packet indices as
 * untrusted memory: validate the linked-list shape before transferring a block. */
enum ccu_result ccu_step(struct ccu_boot *c,jp_bus bus,void *ctx,ccu_launch launch) {
    uint32_t head, lock, rx, tail, next, idx, flags, owner, dest, source, route, reply;
    if (!get(bus,ctx,Q_TX,2,&head) || !get(bus,ctx,Q_TX+4,1,&lock)) return CCU_ERROR;
    if (lock || !head) return CCU_IDLE;
    if (head>=SLOT_LIMIT) return CCU_ERROR;
    const unsigned p=SLOT_BASE+head*SLOT_SIZE;
    if (!get(bus,ctx,Q_TX+2,2,&tail) || !get(bus,ctx,p+P_LINK,2,&next) ||
        !get(bus,ctx,p+P_INDEX,2,&idx) || !get(bus,ctx,p+P_FLAGS,1,&flags) ||
        !get(bus,ctx,p+P_OWNER,1,&owner) || !get(bus,ctx,p+P_DEST,1,&dest) ||
        !get(bus,ctx,p+P_SOURCE,1,&source) || !get(bus,ctx,p+P_OP,4,&c->command) ||
        !get(bus,ctx,p+P_ADDRESS,4,&c->address) || !get(bus,ctx,p+P_COUNT,4,&c->count))
        return CCU_ERROR;
    if (idx!=head || next>=SLOT_LIMIT || next==head || !tail || tail>=SLOT_LIMIT ||
        (!next && tail!=head) || (next && tail==head) ||
        (flags&3)!=2 || owner!=CCU_ID || dest!=CCU_ID || source!=SPU_ID)
        return CCU_ERROR;

    enum ccu_result r;
    if (c->command==9) {
        uint32_t free_count;
        if (!get(bus,ctx,Q_FREE,1,&lock) || !get(bus,ctx,Q_FREE+2,2,&free_count))
            return CCU_ERROR;
        if (lock) return CCU_IDLE;
        if (free_count+1>=SLOT_LIMIT) return CCU_ERROR;
        if (!put(bus,ctx,p+P_FLAGS,1,1) || !put(bus,ctx,Q_FREE+4+2*(free_count+1),2,head) ||
            !put(bus,ctx,Q_FREE+2,2,free_count+1)) return CCU_ERROR;
        memset(c->ram,0,sizeof c->ram);
        memset(c->loaded,0,sizeof c->loaded);
        c->blocks=c->bytes=0;
        r=CCU_RESET;
    } else if (c->command==1 || c->command==3) {
        uint8_t block[MAX_BLOCK];
        uint32_t checksum=0;
        if (!get(bus,ctx,Q_RX,2,&rx) || !get(bus,ctx,Q_RX+4,1,&lock) ||
            !get(bus,ctx,p+P_ROUTE,4,&route) || !get(bus,ctx,p+P_RETURN,4,&reply))
            return CCU_ERROR;
        if (rx || lock) return CCU_IDLE;
        if (!(reply&0xffff) || (reply&0xffff)>=20) return CCU_ERROR;
        if (c->command==1) {
            if (!c->count || c->count>MAX_BLOCK || c->address>CCU_RAM_SIZE ||
                c->count>CCU_RAM_SIZE-c->address) return CCU_ERROR;
            for (unsigned i=0;i<c->count;++i) {
                uint32_t b;
                if (!get(bus,ctx,STAGING+i,1,&b)) return CCU_ERROR;
                block[i]=(uint8_t)b;
                checksum+=((c->count&1) || (i&1)) ? b : b<<8;
            }
            /* Track which bytes have actually arrived, independently of RAM
             * contents. A zero-valued word loaded from disk is still valid,
             * whereas an untouched zero word is not a valid launch target. */
            memcpy(c->ram+c->address,block,c->count);
            for (unsigned i=c->address;i<c->address+c->count;++i)
                c->loaded[i>>3]|=(uint8_t)(1u<<(i&7u));
            ++c->blocks;
            c->bytes+=c->count;
            r=CCU_LOAD;
        } else {
            const uint32_t a=c->address;
            if (route!=0xfe || c->count || (a&1) || a>=CCU_RAM_SIZE-1 ||
                (c->loaded[a>>3]&(3u<<(a&7u)))!=(3u<<(a&7u))) return CCU_ERROR;
            /* Launch commits the entry point, but must not execute until
             * this ROM-owned request is removed from the runtime queue. */
            if (!launch || !launch(ctx,a)) return CCU_BLOCKED;
            r=CCU_START;
        }
        /* Return ownership to SPU, reverse route/return tokens and publish
         * the reply in RX before removing the original TX request. */
        if (!put(bus,ctx,p+P_LINK,2,0) || !put(bus,ctx,p+P_OWNER,1,SPU_ID) ||
            !put(bus,ctx,p+P_DEST,1,SPU_ID) || !put(bus,ctx,p+P_SOURCE,1,CCU_ID) ||
            !put(bus,ctx,p+P_ROUTE,4,reply) || !put(bus,ctx,p+P_RETURN,4,route) ||
            !put(bus,ctx,p+P_ERROR,4,0) || !put(bus,ctx,p+P_CHECKSUM,4,checksum) ||
            !put(bus,ctx,Q_RX+2,2,head) || !put(bus,ctx,Q_RX,2,head)) return CCU_ERROR;
        c->checksum=checksum;
    } else {
        return CCU_BLOCKED;
    }
    if (!put(bus,ctx,Q_TX,2,next) || (!next && !put(bus,ctx,Q_TX+2,2,0)))
        return CCU_ERROR;
    return r;
}
