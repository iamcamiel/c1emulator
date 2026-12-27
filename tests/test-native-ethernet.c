/* Copyright (c) 2026 Camiel Vanderhoeven
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Native Ethernet boundary regression. The capture/send callbacks below
 * only access bounded in-memory fixtures; no adapter is opened and no
 * Ethernet frame can leave the test process. */
#include "native-ethernet.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static const uint8_t guest[]={0x02,0xc1,0x12,0x34,0x56,0x78};
static const uint8_t neighbor[]={0x00,0x11,0x22,0x33,0x44,0x55};
static const uint8_t other[]={0x02,0x11,0x22,0x33,0x44,0x66};
static const uint8_t broadcast[]={0xff,0xff,0xff,0xff,0xff,0xff};
static const uint8_t multicast[]={0x01,0x00,0x5e,0x00,0x00,0x01};
static uint8_t rx_queue[48][60],last_tx[1518];
static unsigned rx_count,rx_next,tx_count;
static size_t last_tx_length;
static int tx_result,rx_idle_result;

static void frame_make(uint8_t *frame,const uint8_t *dest,const uint8_t *src,size_t bytes) {
    memset(frame,0x5a,bytes);memcpy(frame,dest,6);memcpy(frame+6,src,6);frame[12]=0x08;frame[13]=0x00;
}
static void enqueue(const uint8_t *dest,const uint8_t *src) {
    assert(rx_count<48);frame_make(rx_queue[rx_count++],dest,src,sizeof rx_queue[0]);
}
static int mock_rx(uint8_t *frame,size_t capacity) {
    if(rx_next>=rx_count)return rx_idle_result;
    if(capacity<sizeof rx_queue[0]){++rx_next;return -2;}
    memcpy(frame,rx_queue[rx_next++],sizeof rx_queue[0]);return sizeof rx_queue[0];
}
static int mock_tx(const uint8_t *frame,size_t length) {
    assert(length<=sizeof last_tx);memcpy(last_tx,frame,length);last_tx_length=length;++tx_count;return tx_result;
}
int main(void) {
    uint8_t frame[1519],mac[6];const struct c1_eth_test_ops ops={mock_rx,mock_tx};
    assert(c1_host_eth_enabled()==0);
    assert(c1_host_eth_rx(frame,sizeof frame)==0);
    assert(c1_host_eth_tx(frame,60)==-1);
    assert(c1_eth_test_attach("00:11:22:33:44:55",&ops)==-1); /* globally assigned */
    assert(c1_eth_test_attach("03:11:22:33:44:55",&ops)==-1); /* multicast */
    assert(c1_eth_test_attach("02:broken",&ops)==-1);
    assert(c1_eth_test_attach("02:c1:12:34:56:78",&ops)==0);
    assert(c1_host_eth_enabled()==1);c1_host_eth_mac(mac);assert(!memcmp(mac,guest,6));
    assert(c1_eth_test_attach("02:11:22:33:44:66",&ops)==-1); /* already active */
    enqueue(other,neighbor);     /* unrelated unicast */
    enqueue(guest,guest);        /* our own transmitted frame */
    enqueue(guest,neighbor);     /* delivered unicast */
    enqueue(broadcast,neighbor); /* delivered ARP broadcast */
    enqueue(multicast,neighbor); /* delivered multicast */
    assert(c1_host_eth_rx(frame,sizeof frame)==60&&!memcmp(frame,guest,6));
    assert(rx_next==3);
    assert(c1_host_eth_rx(frame,sizeof frame)==60&&!memcmp(frame,broadcast,6));
    assert(c1_host_eth_rx(frame,sizeof frame)==60&&!memcmp(frame,multicast,6));
    assert(c1_host_eth_rx(frame,sizeof frame)==0);
    rx_count=rx_next=0;for(unsigned i=0;i<33;++i)enqueue(other,neighbor);
    enqueue(guest,neighbor);
    assert(c1_host_eth_rx(frame,sizeof frame)==0&&rx_next==32); /* bounded discard */
    assert(c1_host_eth_rx(frame,sizeof frame)==60&&rx_next==34);
    rx_idle_result=-1;assert(c1_host_eth_rx(frame,sizeof frame)==-1);rx_idle_result=0;
    rx_count=rx_next=0;enqueue(guest,neighbor);
    assert(c1_host_eth_rx(frame,14)==0); /* cannot copy an oversized capture */
    frame_make(frame,broadcast,guest,42);
    assert(c1_host_eth_tx(frame,42)==0&&tx_count==1&&last_tx_length==60);
    assert(!memcmp(last_tx,frame,42));for(unsigned i=42;i<60;++i)assert(last_tx[i]==0);
    frame_make(frame,neighbor,guest,1518);
    assert(c1_host_eth_tx(frame,1518)==0&&tx_count==2&&last_tx_length==1518&&!memcmp(last_tx,frame,1518));
    assert(c1_host_eth_tx(frame,1519)==-1&&tx_count==2);
    assert(c1_host_eth_tx(frame,13)==-1&&tx_count==2);
    frame_make(frame,neighbor,other,60);assert(c1_host_eth_tx(frame,60)==-1&&tx_count==2);
    frame_make(frame,neighbor,guest,60);tx_result=-1;assert(c1_host_eth_tx(frame,60)==-1&&tx_count==3);
    c1_eth_close();assert(!c1_host_eth_enabled());c1_host_eth_mac(mac);for(unsigned i=0;i<6;++i)assert(mac[i]==0);
    assert(c1_host_eth_rx(frame,sizeof frame)==0&&c1_host_eth_tx(frame,60)==-1);
    puts("PASS: native Ethernet offline, exact guest MAC, RX filter/bounds, echo suppression, TX source/padding/limits and shutdown (in-memory wire only).");
    return 0;
}
