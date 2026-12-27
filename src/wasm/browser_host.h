/* Copyright (c) 2026 Camiel Vanderhoeven
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
/* Module purpose: Host interface shared by the WebAssembly adapter and native
 * launcher.
 * Structure: c1_host_media_size()/c1_host_media_read() provide bounded host
 * imports; c1_host_tx() emits serial output. The c1_f* stream adapters
 * substitute media operations; native-only callbacks provide writable media
 * and optional bounded Ethernet frame I/O (c1_host_eth_rx()/tx()).
 */
/*
 * Host interface for the shared C1 emulator core.
 * Browser media stays local to the emulator instance; no host writes.
 */
#ifndef C1_BROWSER_HOST_H
#define C1_BROWSER_HOST_H
#include <stdio.h>
#include <stdint.h>
#include <stddef.h>

#if defined(__wasm__)
#define C1_IMPORT(m,n) __attribute__((import_module(m),import_name(n)))
#else
#define C1_IMPORT(m,n)
#endif
extern void c1_host_tx(int byte) C1_IMPORT("env","c1_host_tx");
extern int32_t c1_host_media_size(int id) C1_IMPORT("c1_host","media_size");
extern int32_t c1_host_media_read(int id,uint32_t offset,void *buffer,uint32_t length) C1_IMPORT("c1_host","media_read");

/* The shared core can request an optional native Ethernet wire. These are
 * ordinary native callbacks only, never WASI/JavaScript imports. Frames
 * include the MAC header and payload but no physical preamble or FCS. */
#ifdef C1_NATIVE_ETHERNET
extern int c1_host_eth_enabled(void);
extern void c1_host_eth_mac(uint8_t mac[6]);
extern int c1_host_eth_rx(uint8_t *frame,size_t capacity);
extern int c1_host_eth_tx(const uint8_t *frame,size_t length);
#endif

FILE *c1_fopen(const char *path,const char *mode);
FILE *c1_tmpfile(void);
/* Associate the disk write stream with its exact base image. The browser
 * always receives a private sparse overlay; only the native CLI may opt in
 * to passing writes through to its explicitly opened writable base file. */
FILE *c1_media_overlay(FILE *base);
#ifdef C1_NATIVE_PERSISTENT
extern int c1_host_media_writable(int id);
extern int32_t c1_host_media_write(int id,uint32_t offset,const void *buffer,uint32_t length);
#endif
int c1_fseek(FILE *f,long offset,int whence);
long c1_ftell(FILE *f);
size_t c1_fread(void *p,size_t size,size_t count,FILE *f);
size_t c1_fwrite(const void *p,size_t size,size_t count,FILE *f);
int c1_fgetc(FILE *f);
int c1_ferror(FILE *f);
int c1_fflush(FILE *f);
int c1_fclose(FILE *f);

#ifndef C1_HOST_IMPLEMENTATION
#define fopen c1_fopen
#define tmpfile c1_tmpfile
#define fseek c1_fseek
#define ftell c1_ftell
#define fread c1_fread
#define fwrite c1_fwrite
#define fgetc c1_fgetc
#define ferror c1_ferror
#define fflush c1_fflush
#define fclose c1_fclose
#endif
#endif