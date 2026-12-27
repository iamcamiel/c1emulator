/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Camiel Vanderhoeven
 * Module purpose: Native EXOS queue regression using a bounded memory fixture.
 * Structure: iop_dma_channel() models the DMA address space; request(),
 * desc(), submit() and reply() drive genuine controller queue transitions.
 * The c1_host_eth_* callbacks exchange only in-process frame fixtures. */
#define C1_NATIVE_ETHERNET 1
#include "exos.h"
#include "iop_bus.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stddef.h>
static uint8_t mem[0x100000],wire_tx[1514],wire_rx[1514];
static unsigned tx_len,rx_len,tx_calls;
static const uint8_t mac[6]={2,0,0,0xc1,0,9};
bool iop_dma_channel(unsigned ch,unsigned a,uint8_t *b,unsigned n,bool store) {
    if(ch!=1 || a>=sizeof mem || n>sizeof mem-a)return false;
    if(store)memcpy(mem+a,b,n);else memcpy(b,mem+a,n);return true;
}
int c1_host_eth_enabled(void){return 1;}
void c1_host_eth_mac(uint8_t dst[6]){memcpy(dst,mac,6);}
int c1_host_eth_tx(const uint8_t *f,size_t n){assert(n<=sizeof wire_tx);memcpy(wire_tx,f,n);tx_len=(unsigned)n;++tx_calls;return 0;}
int c1_host_eth_rx(uint8_t *f,size_t capacity){unsigned n=rx_len;if(n>capacity)return -1;memcpy(f,wire_rx,n);rx_len=0;return (int)n;}
static void put16(uint8_t *p,unsigned v){p[0]=(uint8_t)(v>>8);p[1]=(uint8_t)v;}
static void put32(uint8_t *p,unsigned v){put16(p,v>>16);put16(p+2,v);}
static unsigned get16(const uint8_t *p){return ((unsigned)p[0]<<8)|p[1];}
static void port(unsigned p,bool w,unsigned d){exos_access(p,w,&d);}
static unsigned rq,rp;
static uint8_t *request(unsigned op,unsigned id){uint8_t *q=mem+0x2000+rq*64;memset(q,0,64);put16(q,((rq+1)%4)*64);q[3]=1;put16(q+4,58);q[11]=(uint8_t)id;q[12]=(uint8_t)op;rq=(rq+1)%4;return q;}
static void submit(void){port(1,true,1);}
static uint8_t *reply(unsigned op,unsigned id){uint8_t *q=mem+0x4000+rp*64;assert(!(q[3]&1));assert(q[11]==id && q[12]==op);rp=(rp+1)%4;return q;}
static void recycle(uint8_t *q){q[3]=3;put16(q+4,58);port(0,true,0);}
static void desc(uint8_t *q,unsigned i,unsigned n,unsigned a){put16(q+16+i*6,n);put32(q+18+i*6,a);}
int main(void){
    uint8_t *cfg=mem+0x1000;cfg[13]=3;cfg[20]=1;cfg[21]=3;
    put32(cfg+56,0x2000);put16(cfg+60,0x100);put32(cfg+68,0x4000);put16(cfg+72,0x100);
    for(unsigned i=0;i<4;i++){uint8_t *q=mem+0x4000+i*64;put16(q,((i+1)%4)*64);q[3]=3;put16(q+4,58);}
    const uint8_t init[]={0xff,0xff,0,0,0,0x10,0,0};port(0,false,0);for(unsigned i=0;i<8;i++)port(1,true,init[i]);assert(!memcmp(cfg+2,"2000",4));
    uint8_t *q=request(9,1);q[14]=2;q[15]=253;submit();q=reply(9,1);assert(!q[13]&&!memcmp(q+16,mac,6));recycle(q);
    q=request(8,2);q[14]=1;q[16]=1;submit();q=reply(8,2);assert(!q[13]);recycle(q);
    q=request(13,3);q[15]=2;desc(q,0,62,0x6000);desc(q,1,16,0x6100);submit();assert(!(q[3]&1));assert(!exos_interrupt());
    memset(mem+0x6000,0x5a,62);memset(mem+0x6100,0x5a,16);memset(wire_rx,0x42,60);memcpy(wire_rx,mac,6);rx_len=42;exos_tick(2048);q=reply(13,3);assert(q[13]==0&&q[14]==253);assert(get16(q+16)==62&&get16(q+22)==2);assert(!memcmp(mem+0x6000,wire_rx,42));for(unsigned i=42;i<60;i++)assert(mem[0x6000+i]==0);assert(mem[0x603c]==0x5a&&mem[0x6100]==0x5a);recycle(q);
    memset(mem+0x7000,0x20,20);memset(mem+0x7100,0x30,40);memcpy(mem+0x7000,mac,6);q=request(12,4);q[15]=2;desc(q,0,20,0x7000);desc(q,1,40,0x7100);submit();q=reply(12,4);assert(!q[13]&&tx_calls==1&&tx_len==60);assert(!memcmp(wire_tx,mem+0x7000,20)&&!memcmp(wire_tx+20,mem+0x7100,40));recycle(q);
    q=request(12,5);q[15]=1;desc(q,0,1515,0x7000);submit();q=reply(12,5);assert(q[13]==0x40&&tx_calls==1);recycle(q);
    q=request(12,6);q[15]=1;desc(q,0,60,0x100000);submit();q=reply(12,6);assert(q[13]==0xa1&&tx_calls==1);recycle(q);
    q=request(9,7);q[14]=1;q[15]=253;memset(q+16,0x11,6);submit();q=reply(9,7);assert(q[13]==0xd3);recycle(q);
    q=request(8,8);q[14]=1;q[16]=0;submit();q=reply(8,8);recycle(q);
    q=request(12,9);q[15]=1;desc(q,0,60,0x7000);submit();assert(!(q[3]&1)&&tx_calls==1);q=request(8,10);q[14]=1;q[16]=1;submit();q=reply(8,10);recycle(q);q=reply(12,9);assert(!q[13]&&tx_calls==2);recycle(q);
    puts("PASS: native EXOS actual queue ownership, asynchronous RX scatter/FCS counts, TX gather, bounded DMA, invalid descriptor errors, MAC policy and pending offline transmit.");return 0;
}
