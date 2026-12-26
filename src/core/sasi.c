/* Copyright (c) 2026 Camiel Vanderhoeven
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
/* Module purpose: SPU fixed-disk SASI target.
 * Structure: sasi_control() and sasi_lines() model interface control and
 * phase/status signals. decode() handles command blocks; sasi_in()/sasi_out()
 * move bytes through protocol phases and the disk/selected-write streams.
 */
#include "sasi.h"

/* Generic emulated fixed disk, deliberately not a controller model ID. */
static const uint8_t inquiry[36] = "\x00\x00\x01\x01\x1f\x00\x00\x00"
    "EMU     " "SPU DISK        " "0001";

/* SPU IO.5: status on the upper lane, control and data on the lower.
 * Phase handshakes are collapsed into individual data accesses. This
 * models polled operations, not the physical REQ/ACK timing or interrupts. */
uint8_t sasi_lines(const struct sasi *s) {
 static const unsigned lines[]={0,0x86,0x8a,0x82,0x8a,0x8a,0x8e,0x8f};
 return lines[s->phase];
}

void sasi_control(struct sasi *s,uint8_t v) {
 unsigned old=s->control;
 s->control=v;
 if (v&4) {
    s->phase=SASI_IDLE; s->count=0; s->why=NULL; return;
 }
 if ((v&2) && !(old&2) && s->phase==SASI_IDLE &&
     s->latch && !(s->latch&(s->latch-1))) {
    s->phase=SASI_CMD; s->count=0; s->why=NULL; ++s->selections;
 }
}

/* Six-byte SASI CDB: LUN in byte 1 high bits, 21-bit LBA, and an
 * 8-bit block count where zero represents 256. Validate the entire
 * requested 512-byte-sector range before entering a data phase. */
static bool decode(struct sasi *s) {
 unsigned lun=s->cdb[1]>>5;
 s->lba=((uint32_t)(s->cdb[1]&31)<<16)|((uint32_t)s->cdb[2]<<8)|s->cdb[3];
 s->blocks=s->cdb[4]?s->cdb[4]:256;
 s->pos=0;
 s->status=0;
 fprintf(stderr,"SASI CDB: %02x %02x %02x %02x %02x %02x\n",
       s->cdb[0],s->cdb[1],s->cdb[2],s->cdb[3],s->cdb[4],s->cdb[5]);
 if (lun || (s->cdb[0]!=0x08 && s->cdb[0]!=0x0a && s->cdb[0]!=0x00 && s->cdb[0]!=0x12 && s->cdb[0]!=0x03)) {
    s->why="unsupported command or LUN"; return false;
 }
 if (!s->disk) { s->why="no read-only SPU disk supplied"; return false; }
 if (s->cdb[0]==0x03) {
    /* The archived driver issues this legacy four-byte probe with
     * allocation length zero. No pending error, so code and address are zero. */
    s->reply_length=(s->cdb[4] && s->cdb[4]<4)?s->cdb[4]:4;
    s->phase=SASI_SENSE;
    return true;
 }
 if (s->cdb[0]==0x12) {
    if((s->cdb[1]&31) || s->cdb[2] || s->cdb[3]) {
        s->why="only standard INQUIRY is modeled"; return false;
    }
    s->reply_length=s->cdb[4]<sizeof inquiry?s->cdb[4]:sizeof inquiry;
    s->phase=s->reply_length?SASI_INQ:SASI_STATUS;
    return true;
 }
 if (s->cdb[0]==0) { s->phase=SASI_STATUS; return true; }
 if(s->lba<s->disk_base) { s->why="LBA precedes supplied disk slice"; return false; }
 const bool writing=s->cdb[0]==0x0a;
 if (writing && !s->overlay) { s->why="SASI writes require a writable data stream"; return false; }
 if(s->lba+s->blocks>(1u<<21) || fseek(s->disk,0,SEEK_END)!=0) {
    s->why="invalid SASI disk range"; return false;
 }
 long size=ftell(s->disk);
 if(size<0 || (s->lba-s->disk_base+s->blocks)*512u>(unsigned long)size) {
    s->why="SASI transfer exceeds image"; return false;
 }
 s->phase=writing?SASI_DATA_OUT:SASI_DATA;
 return true;
}
static bool overlay_changed(const struct sasi *s,uint32_t lba) {
 return (s->changed[lba>>3]&(1u<<(lba&7)))!=0;
}
/* Buffer a whole command before flushing its data to the write stream.
 * The changed-sector bitmap is the authority for selecting overlay bytes;
 * a sparse-file hole in the overlay never replaces an original sector. */
static bool overlay_write(struct sasi *s,uint8_t v) {
 s->pending[s->pos++]=v;
 if(s->pos!=s->blocks*512u) return true;
 if(fseek(s->overlay,(long)((s->lba-s->disk_base)*512u),SEEK_SET)!=0 ||
    fwrite(s->pending,512,s->blocks,s->overlay)!=s->blocks ||
    fflush(s->overlay)!=0) {
    s->why="cannot write SASI data stream"; return false;
 }
 for(uint32_t lba=s->lba;lba<s->lba+s->blocks;++lba)
    s->changed[lba>>3]|=1u<<(lba&7);
 fprintf(stderr,"SASI completed WRITE LBA %u, %u blocks\n",s->lba,s->blocks);
 s->phase=SASI_STATUS;
 return true;
}
bool sasi_out(struct sasi *s,uint8_t v) {
 if (s->phase==SASI_DATA_OUT) return overlay_write(s,v);
 if (s->phase==SASI_IDLE) { s->latch=v; return true; }
 if (s->phase!=SASI_CMD || s->count==6) { s->why="unexpected SASI data write"; return false; }
 s->cdb[s->count++]=v;
 return s->count!=6 || decode(s);
}
bool sasi_in(struct sasi *s,uint8_t *v) {
 switch(s->phase) {
 case SASI_SENSE:
    *v=0;
    if(++s->pos==s->reply_length) {
       fprintf(stderr,"SASI completed REQUEST SENSE, %u bytes\n",s->reply_length);
       s->phase=SASI_STATUS;
    }
    return true;
 case SASI_INQ:
    *v=inquiry[s->pos++];
    if(s->pos==s->reply_length) {
       fprintf(stderr,"SASI completed INQUIRY, %u bytes\n",s->reply_length);
       s->phase=SASI_STATUS;
    }
    return true;
 /* The absolute LBA identifies the overlay bit. disk_base maps an
  * extracted image slice back to this device address space. Seek once per
  * sector, then emit the guest-requested byte through the phase machine. */
 case SASI_DATA: {
    uint32_t lba=s->lba+s->pos/512u;
    bool changed=overlay_changed(s,lba);
    FILE *source=changed?s->overlay:s->disk;
    if((s->pos&511)==0 && fseek(source,(long)((lba-s->disk_base)*512u),SEEK_SET)!=0) {
        s->why="cannot seek to disk block"; return false;
    }
    if(changed && (s->pos&511)==0)
      fprintf(stderr,"SASI read back overlay LBA %u\n",lba);
    int c=fgetc(source);
    if(c==EOF) { s->why="truncated or unreadable SPU disk"; return false; }
    *v=(uint8_t)c;
    if(++s->pos==s->blocks*512u) {
        fprintf(stderr,"SASI completed READ LBA %u, %u blocks\n",s->lba,s->blocks);
        s->phase=SASI_STATUS;
    }
    return true;
 }
 case SASI_STATUS: *v=s->status; s->phase=SASI_MSG; return true;
 case SASI_MSG: *v=0; s->phase=SASI_IDLE; return true;
 default: s->why="unexpected SASI data read"; return false;
 }
}

