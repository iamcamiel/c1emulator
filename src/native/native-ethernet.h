/* Copyright (c) 2026 Camiel Vanderhoeven
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Module purpose: Optional native Ethernet host transport. Ethernet frames
 * contain destination/source/type and payload, without preamble or FCS.
 * Structure: c1_eth_list()/c1_eth_open()/c1_eth_close() manage the selected
 * interface; c1_host_eth_rx()/tx() exchange bounded frames and the MAC API
 * supplies the guest address. No network opens without explicit selection.
 */
#ifndef C1_NATIVE_ETHERNET_H
#define C1_NATIVE_ETHERNET_H
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

int c1_eth_list(FILE *out,FILE *errors);
int c1_eth_open(const char *interface_name,const char *requested_mac,FILE *status);
void c1_eth_close(void);
int c1_host_eth_enabled(void);
void c1_host_eth_mac(uint8_t mac[6]);
int c1_host_eth_rx(uint8_t *frame,size_t capacity);
int c1_host_eth_tx(const uint8_t *frame,size_t length);

#ifdef C1_ETHERNET_TEST
/* A test-only transport substitutes bounded in-memory fixtures. It never
 * loads pcap or opens a real adapter. */
struct c1_eth_test_ops {
    int (*rx)(uint8_t *frame,size_t capacity);
    int (*tx)(const uint8_t *frame,size_t length);
};
int c1_eth_test_attach(const char *mac,const struct c1_eth_test_ops *ops);
#endif
#endif
