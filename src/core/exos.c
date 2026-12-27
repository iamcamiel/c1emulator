/* Copyright (c) 2026 Camiel Vanderhoeven
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
/* Module purpose: Excelan EXOS Multibus network controller model.
 * Structure: exos_access() handles Multibus ports; ex_configure() reads
 * configuration and queue descriptors via ex_dma(). ex_service_native(),
 * ex_tx() and ex_receive() transfer frames and asynchronous replies when
 * explicitly enabled; ex_service() retains the disconnected model for
 * other builds. exos_tick() schedules RX and exos_interrupt() reports IRQ.
 */
#include "exos.h"
#include "iop_bus.h"
#ifdef C1_NATIVE_ETHERNET
#include "browser_host.h"
#endif
#include <stdint.h>
#include <string.h>
#include <stdio.h>

/* Excelan EXOS register/queue model; native Ethernet is opt-in. */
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
#ifdef C1_NATIVE_ETHERNET
/* Excelan NX 200 Reference Manual 4200036-00 (May 1986), chapters 2 and 6:
 * https://bitsavers.org/communications/excelan/4200036-00_NX200refMay86.pdf
 * Queue entries have a six-byte
 * header (link, reserved, status, payload length). Link offsets are circular
 * and belong to the configured Multibus base, not to the CPU address space.
 * Retain pending RX payloads independently of request entries: the driver
 * recycles the latter immediately, while reply messages may be asynchronous. */
enum { EX_MSG_HEADER=6, EX_PAYLOAD_MAX=58, EX_RX_MAX=32, EX_FRAME_MAX=1514 };
struct ex_message { uint8_t bytes[EX_MSG_HEADER+EX_PAYLOAD_MAX]; unsigned length; };
static struct {
    struct ex_message rx[EX_RX_MAX];
    unsigned next,count,cycles;
    struct ex_message tx[4];
    unsigned tx_next,tx_count;
    uint8_t loop_frame[EX_FRAME_MAX];
    unsigned loop_len;
    uint8_t options;
    uint8_t addresses[256][6];
    uint8_t enabled[256],valid[256];
    uint32_t counters[8];
} exnet;
static bool ex_link_enabled(void) { return c1_host_eth_enabled()!=0; }
static void ex_put(uint8_t *p,unsigned n,unsigned v) {
    for (unsigned i=0;i<n;++i) {
        p[exos.big?n-1-i:i]=(uint8_t)v;
        v>>=8;
    }
}
static void exnet_init(void) {
    memset(&exnet,0,sizeof exnet);
    memcpy(exnet.addresses[253],exos.mac,6);
    memset(exnet.addresses[255],0xff,6);
    exnet.valid[253]=exnet.valid[255]=1;
    exnet.enabled[253]=exnet.enabled[255]=1;
}
static bool ex_read_message(unsigned addr,struct ex_message *m) {
    if (!ex_dma(addr,m->bytes,EX_MSG_HEADER,false) || !(m->bytes[3]&1u)) return false;
    m->length=ex_number(m->bytes+4,2,exos.big);
    if (m->length>EX_PAYLOAD_MAX) m->length=EX_PAYLOAD_MAX;
    return ex_dma(addr+EX_MSG_HEADER,m->bytes+EX_MSG_HEADER,m->length,false);
}
static bool ex_reply_ready(uint8_t h[EX_MSG_HEADER]) {
    return ex_dma(exos.rep_base+exos.rep,h,EX_MSG_HEADER,false) && (h[3]&1u);
}
static bool ex_complete(const struct ex_message *m,const uint8_t h[EX_MSG_HEADER]) {
    const unsigned p=exos.rep_base+exos.rep;
    const unsigned cap=ex_number(h+4,2,exos.big);
    const unsigned n=m->length<cap?m->length:cap;
    uint8_t len[2],status=(uint8_t)(h[3]&~7u);
    if (n<m->length) status|=4;
    ex_put(len,2,n);
    /* The guest sees payload and actual length before the ownership handoff. */
    if (!ex_dma(p+EX_MSG_HEADER,(uint8_t *)m->bytes+EX_MSG_HEADER,n,true) ||
        !ex_dma(p+4,len,2,true) || !ex_dma(p+3,&status,1,true)) return false;
    exos.rep=ex_number(h,2,exos.big);
    exos.irq=true;
    return true;
}
static bool ex_release(unsigned addr,const struct ex_message *m) {
    uint8_t status=(uint8_t)(m->bytes[3]&~3u);
    if (!ex_dma(addr+3,&status,1,true)) return false;
    exos.req=ex_number(m->bytes,2,exos.big);
    return true;
}
/* The address table is firmware-owned, and registered slots are only used
 * to classify frames after they have arrived on the configured host link. */
static unsigned ex_slot(const uint8_t dst[6]) {
    for (unsigned i=255;i>0;--i)
        if (exnet.enabled[i] && !memcmp(dst,exnet.addresses[i],6)) return i;
    return 0;
}
static unsigned ex_desc_count(const struct ex_message *m) {
    unsigned n=m->bytes[15];
    return n && n<=8 && m->length>=10u+6u*n?n:0;
}
static unsigned ex_match(const uint8_t dst[6]) {
    unsigned slot=ex_slot(dst);
    if(exos.mode==3 || (exos.mode==2 && (dst[0]&1u) && !slot)) return 254;
    return slot;
}
static void ex_count(unsigned i) { if(exnet.counters[i]!=UINT32_MAX) ++exnet.counters[i]; }
static unsigned ex_tx(struct ex_message *m) {
    uint8_t frame[EX_FRAME_MAX]; unsigned len=0,n=ex_desc_count(m);
    if (!exos.mode || !n) return 0xa1;
    for (unsigned i=0;i<n;++i) {
        const uint8_t *d=m->bytes+16+6*i;
        unsigned count=ex_number(d,2,exos.big),addr=ex_number(d+2,4,exos.big);
        if (count>sizeof frame-len) return 0x40;
        if (count && !ex_dma(addr,frame+len,count,false)) return 0xa1;
        len+=count;
    }
    if (len<14) return 0x40;
    m->bytes[14]=(uint8_t)ex_slot(frame);
    /* The 82586 pads Ethernet frames to the minimum wire length. Neither
     * the host backend nor the guest message includes preamble or FCS. */
    if (len<60) { memset(frame+len,0,60-len);len=60; }
    if (!(exnet.options&0x80) && c1_host_eth_tx(frame,len)<0) return 0x20;
    ex_count(0);
    /* TRANSMIT-with-self-receive (0x0e) also queues a filtered local frame. */
    if (m->bytes[12]==0x0e && ex_match(frame) && !exnet.loop_len) {
        memcpy(exnet.loop_frame,frame,len);exnet.loop_len=len;
    }
    return 0;
}
static void ex_receive(void) {
    if (!exos.mode || !exnet.count) return;
    uint8_t h[EX_MSG_HEADER],frame[EX_FRAME_MAX];
    if (!ex_reply_ready(h)) return;
    /* At most four frames per service: do not let an active link starve the
     * emulated processors. The bounded host interface receives raw frames. */
    for (unsigned tries=0;tries<4 && exnet.count;++tries) {
        int len;
        if (exnet.loop_len) {
            len=(int)exnet.loop_len;memcpy(frame,exnet.loop_frame,exnet.loop_len);exnet.loop_len=0;
        } else {
            if (exnet.options&0x80) return;
            len=c1_host_eth_rx(frame,sizeof frame);
        }
        if (len<=0 || len>(int)sizeof frame) return;
        if (len<14) continue;
        /* Virtual Ethernet links (e.g. Linux veth) can deliver valid short
         * frames without the physical MAC padding. The EXOS/82586 reports
         * the wire minimum (60 bytes plus FCS), so normalize only the
         * absent padding; never synthesize protocol bytes. */
        if (len<60) { memset(frame+len,0,60-len);len=60; }
        unsigned slot=ex_match(frame);
        if (!slot) continue;
        struct ex_message *m=&exnet.rx[exnet.next];
        unsigned n=ex_desc_count(m),pos=0,total=(unsigned)len+4;
        m->bytes[13]=0;m->bytes[14]=(uint8_t)slot;
        for (unsigned i=0;i<n;++i) {
            uint8_t *d=m->bytes+16+6*i;
            unsigned cap=ex_number(d,2,exos.big),addr=ex_number(d+2,4,exos.big);
            unsigned count=total-pos;
            if (count>cap) count=cap;
            /* RX completion counts the four-byte FCS, which NX200 does not
             * transfer. Never DMA past the actual host-supplied frame. */
            unsigned data=pos<(unsigned)len?(unsigned)len-pos:0;
            if (data>count) data=count;
            if (data && !ex_dma(addr,frame+pos,data,true)) {
                m->bytes[13]=0xa1;count=0;
            }
            ex_put(d,2,count);pos+=count;
        }
        if (pos<total && !m->bytes[13]) m->bytes[13]=4;
        if (!ex_complete(m,h)) return;
        ex_count(4);
        exnet.next=(exnet.next+1)%EX_RX_MAX;--exnet.count;
        if (!ex_reply_ready(h)) return;
    }
}
static void ex_service_native(void) {
    for (unsigned i=0;i<32;++i) {
        struct ex_message m={0};
        uint8_t h[EX_MSG_HEADER];
        const unsigned r=exos.req_base+exos.req;
        if (!ex_read_message(r,&m)) break;
        if (m.length<8) break; /* no opcode/result within this message */
        uint8_t *q=m.bytes;
        unsigned op=q[12],flags=q[14],slot=q[15];
        if (op==0x0d && ex_desc_count(&m)) {
            unsigned capacity=0;
            for(unsigned j=0;j<ex_desc_count(&m);++j) capacity+=ex_number(q+16+6*j,2,exos.big);
            if(capacity<64) {
                if (!ex_reply_ready(h)) break;
                q[13]=0x40;
                if(!ex_complete(&m,h) || !ex_release(r,&m)) break;
                continue;
            }
            if (exnet.count==EX_RX_MAX) break;
            exnet.rx[(exnet.next+exnet.count)%EX_RX_MAX]=m;
            if (!ex_release(r,&m)) break;
            ++exnet.count;
            continue;
        }
        if ((op==12 || op==14) && !exos.mode && ex_desc_count(&m)) {
            if (exnet.tx_count==4) break;
            exnet.tx[(exnet.tx_next+exnet.tx_count)%4]=m;
            if(!ex_release(r,&m)) break;
            ++exnet.tx_count;continue;
        }
        if (!ex_reply_ready(h)) break;
        q[13]=0;
        switch (op) {
        case 8:
            if (m.length<11) { q[13]=0xa1;break; }
            { unsigned previous=exos.mode,opts=exnet.options;
              if ((flags&1) && q[16]>3) { q[13]=0xa1;break; }
              if (flags&1) { exos.mode=q[16];exnet.options=q[15]; }
              if (flags&2) { q[16]=(uint8_t)previous;q[15]=(uint8_t)opts; } }
            break;
        case 9:
            if (m.length<16) { q[13]=0xa1;break; }
            if (slot==0 || slot==254) { q[13]=0xd1;break; }
            if ((flags&1) && ((slot==253 && memcmp(q+16,exos.mac,6)) || slot==255)) {
                q[13]=0xd3;break;
            }
            { uint8_t prior[6];memcpy(prior,exnet.addresses[slot],6);
              unsigned valid=exnet.valid[slot];
              if (flags&1) {
                  memcpy(exnet.addresses[slot],q+16,6);
                  exnet.valid[slot]=1;exnet.enabled[slot]=0;
              }
              if (flags&2) { memcpy(q+16,prior,6);q[14]=(uint8_t)((flags&~8u)|(valid?8:0)); } }
            break;
        case 10:
            if (m.length<10) { q[13]=0xa1;break; }
            if (!slot || slot==254) { q[13]=0xd1;break; }
            if (!exnet.valid[slot]) { q[13]=0xd2;break; }
            { unsigned old=exnet.enabled[slot];
              if (flags&1) exnet.enabled[slot]=(flags&4)!=0;
              if (flags&2) q[14]=(uint8_t)((flags&~4u)|(old?4:0)); }
            break;
        case 11: {
            if (m.length<18) { q[13]=0xa1;break; }
            unsigned count=ex_number(q+16,2,exos.big),start=ex_number(q+18,2,exos.big);
            const unsigned buf=ex_number(q+20,4,exos.big);
            if (start>=8) count=0;
            else if (count>8-start) count=8-start;
            uint8_t values[32]={0};
            for (unsigned j=0;j<count;++j) ex_put(values+4*j,4,exnet.counters[start+j]);
            if ((flags&2) && count && !ex_dma(buf,values,4*count,true)) { count=0;q[13]=0xa1; }
            if (flags&1) for (unsigned j=0;j<count;++j) exnet.counters[start+j]=0;
            ex_put(q+16,2,count);
            break;
        }
        case 12: case 14: q[13]=(uint8_t)ex_tx(&m);break;
        default: q[13]=0xa1;break;
        }
        if (!ex_complete(&m,h) || !ex_release(r,&m)) break;
    }
    while (exos.mode && exnet.tx_count) {
        uint8_t h[EX_MSG_HEADER]; if (!ex_reply_ready(h)) break;
        struct ex_message *m=&exnet.tx[exnet.tx_next];
        m->bytes[13]=(uint8_t)ex_tx(m);
        if (!ex_complete(m,h)) break;
        exnet.tx_next=(exnet.tx_next+1)%4;--exnet.tx_count;
    }
    ex_receive();
}
#endif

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
#ifdef C1_NATIVE_ETHERNET
    if (ex_link_enabled()) { c1_host_eth_mac(exos.mac);exnet_init(); }
#endif
    uint8_t reply[]={'2','0','0','0',0};
    exos.configured=ex_dma(ptr+2,reply,sizeof reply,true);
    if (exos.configured) {
#ifdef C1_NATIVE_ETHERNET
        if (ex_link_enabled())
            fprintf(stderr,"EXOS 201: configured native Ethernet (queues %05x+%04x/%05x+%04x)\n",req,exos.req,rep,exos.rep);
        else
#endif
            fprintf(stderr,"EXOS 201: configured isolated link (queues %05x+%04x/%05x+%04x)\n",req,exos.req,rep,exos.rep);
    }
}
static void ex_service(void) {
#ifdef C1_NATIVE_ETHERNET
    if (ex_link_enabled()) { ex_service_native();return; }
#endif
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
#ifdef C1_NATIVE_ETHERNET
            memset(&exnet,0,sizeof exnet);
#endif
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

#ifdef C1_NATIVE_ETHERNET
void exos_tick(unsigned cycles) {
    if (exos.configured && ex_link_enabled()) {
        exnet.cycles+=cycles;
        if (exnet.cycles>=2048) { exnet.cycles=0;ex_service_native(); }
    }
}
#endif
