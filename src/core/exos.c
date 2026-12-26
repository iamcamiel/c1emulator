/* Copyright (c) 2026 Camiel Vanderhoeven
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
/* Module purpose: Excelan EXOS Multibus network controller model.
 * Structure: exos_access() handles Multibus ports; ex_configure() reads
 * configuration and queue descriptors via ex_dma(), while ex_service()
 * services requests on an isolated link. exos_interrupt() reports pending
 * status.
 */
#include "exos.h"
#include "iop_bus.h"
#include <stdint.h>
#include <string.h>
#include <stdio.h>

/* Boot-level Excelan EXOS register/queue model; no host network connection. */
static struct {
    uint8_t init[8], length, mode, mac[6];
    bool configured, irq, big;
    unsigned req_base, rep_base, req, rep;
} exos;

static unsigned ex_number(const uint8_t *p,unsigned n,bool big) {
    unsigned v=0;
    for (unsigned i=0;i<n;++i) v=(v<<8)|p[big?i:n-1-i];
    return v;
}
static bool ex_dma(unsigned addr,uint8_t *bytes,unsigned n,bool store) {
    return iop_dma_channel(1,addr,bytes,n,store);
}
static bool ex_queue(unsigned base,unsigned offset,unsigned *head,bool big) {
    uint8_t link[2];
    if (base>=0x100000 || offset>=0x100000-base ||
        !ex_dma(base+offset,link,sizeof link,false)) return false;
    *head=ex_number(link,2,big);
    return true;
}
static void ex_configure(void) {
    uint8_t m[80];
    const unsigned ptr=ex_number(exos.init+4,4,false);
    if (!ex_dma(ptr,m,sizeof m,false)) {
        fprintf(stderr,"EXOS 201: configuration DMA unavailable at %08x\n",ptr);
        return;
    }
    const bool big=m[20]==1 && m[21]==3;
    const unsigned req=ex_number(m+56,4,big), rep=ex_number(m+68,4,big);
    const unsigned rqoff=ex_number(m+60,2,big), rpoff=ex_number(m+72,2,big);
    if (m[7] || m[13]!=3 || !ex_queue(req,rqoff,&exos.req,big) ||
        !ex_queue(rep,rpoff,&exos.rep,big)) {
        uint8_t invalid=0xa7;
        ex_dma(ptr+6,&invalid,1,true);
        return;
    }
    exos.big=big;
    exos.req_base=req; exos.rep_base=rep;
    /* Locally administered unicast MAC for the isolated emulator. */
    const uint8_t mac[]={2,0,0,0xc1,0,1};
    memcpy(exos.mac,mac,sizeof mac);
    uint8_t reply[]={'2','0','0','0',0};
    exos.configured=ex_dma(ptr+2,reply,sizeof reply,true);
    if (exos.configured)
        fprintf(stderr,"EXOS 201: configured isolated link (queues %05x+%04x/%05x+%04x)\n",
                req,exos.req,rep,exos.rep);
}
static void ex_service(void) {
    /* Link-level messages in shared host memory. No frames are sent to
     * the host; receive requests may sit idle on this disconnected link. */
    for (unsigned i=0;i<32;++i) {
        uint8_t req[24],rep[24];
        const unsigned r=exos.req_base+exos.req, p=exos.rep_base+exos.rep;
        if (!ex_dma(r,req,sizeof req,false) || !(req[3]&1)) return;
        const unsigned op=req[12], flags=req[14];

        if (op==0x0d) { /* Accept an RX buffer; no packets can arrive. */
            req[3]&=(uint8_t)~1u;
            if (!ex_dma(r+3,req+3,1,true)) return;
            exos.req=ex_number(req,2,exos.big);
            continue;
        }
        if (!ex_dma(p,rep,sizeof rep,false) || !(rep[3]&1)) return;
        memcpy(rep+8,req+8,sizeof rep-8);
        rep[13]=0;
        switch (op) {
        case 8:
            if (flags&1) exos.mode=req[16];
            rep[16]=exos.mode;
            break;
        case 9:
            if (req[15]==253) {
                if (flags&1) memcpy(exos.mac,req+16,6);
                if (flags&2) memcpy(rep+16,exos.mac,6);
            } else if (req[15]==255 && (flags&2)) memset(rep+16,0xff,6);
            else rep[13]=0xd1;  /* unsupported address slot */
            break;
        case 10: break; /* slot enable, but nothing can arrive */
        case 11: { /* NX 200 NET_STSTCS: eight 32-bit counters, all zero. */
            unsigned count=ex_number(req+16,2,exos.big);
            const unsigned start=ex_number(req+18,2,exos.big);
            const unsigned buf=ex_number(req+20,4,exos.big);
            if (start>=8) count=0;
            else if (count>8-start) count=8-start;
            uint8_t zero[32]={0};
            if ((flags&2) && count && !ex_dma(buf,zero,4*count,true)) {
                count=0;
                rep[13]=0xa1;
            }
            rep[exos.big?16:17]=0;
            rep[exos.big?17:16]=(uint8_t)count;
            break;
        }
        case 12: case 14: rep[13]=0x20; break; /* no carrier */
        default: rep[13]=0xa1; break;
        }
        req[3]&=(uint8_t)~1u; rep[3]&=(uint8_t)~1u;
        if (!ex_dma(r+3,req+3,1,true) ||
            !ex_dma(p+8,rep+8,sizeof rep-8,true) ||
            !ex_dma(p+3,rep+3,1,true)) return;
        exos.req=ex_number(req,2,exos.big);
        exos.rep=ex_number(rep,2,exos.big);
        exos.irq=true;
    }
}
void exos_access(unsigned port,bool write,unsigned *data) {
    if (!write) {
        if (!port) {
            memset(&exos,0,sizeof exos); /* Read A resets the card. */
            *data=0;
        } else *data=1|(exos.irq?2:0); /* self-test passed, data port ready */
        return;
    }
    if (!port) { exos.irq=false; return; }
    if (exos.configured) { ex_service(); return; }
    if (exos.length==0 && (uint8_t)*data!=0xff) return;
    exos.init[exos.length++]=(uint8_t)*data;
    if (exos.length==8) {
        if (exos.init[1]==0xff && !exos.init[2] && !exos.init[3] && exos.init[7]==0)
            ex_configure();
        exos.length=0;
    }
}
bool exos_interrupt(void) { return exos.irq; }
