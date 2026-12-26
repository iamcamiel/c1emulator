/* Copyright (c) 2026 Camiel Vanderhoeven
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
/* Module purpose: Xylogics 451-family SMD disk controller.
 * Structure: xy_media_open() attaches a logical disk; xy_access() dispatches
 * port transactions and xy_disk_sector() handles sector transfers.
 * xy_hde_transfer() models header/ECC operations; xy_complete() and
 * xy_interrupt() signal completion through Multibus.
 */
#include "xylogics.h"
#include "multibus.h"
#include "iop_bus.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Xylogics 451-family register interface; DKD-005 SMD images attach through the media model below. */
enum { XY_CSR=4, XY_RESET=5, XY_GO=0x80, XY_ERR=0x40, XY_IPND=0x10 };
enum { XY_CYLS=760, XY_HEADS=19, XY_SECTORS=59, XY_SECTOR_SIZE=512,
       XY_BLOCKS=XY_CYLS*XY_HEADS*XY_SECTORS, XY_READY=1 };
struct xy_track_ecc {
    uint64_t valid;
    uint8_t bytes[XY_SECTORS+1][4];
};
struct xy_media {
    FILE *base,*overlay;
    uint8_t changed[(XY_BLOCKS+7)/8];
    unsigned reads,writes,current_cylinder,mechanical_error;
    uint8_t *headers[XY_CYLS*XY_HEADS];
    uint8_t *spare[XY_CYLS*XY_HEADS];
    struct xy_track_ecc *raw_ecc[XY_CYLS*XY_HEADS];
};
static struct xy_media xy_media[4];
static unsigned xy_selected;
/* Xylogics 450 User's Manual rev B, 2.5.10 and 2.5.12:
 * type geometry is controller state independent of the selected unit.
 * Default all types to the backing DKD-005 geometry until programmed. */
struct xy_drive_size { uint16_t cyl; uint8_t head,sector,head_offset; };
static struct xy_drive_size xy_drive_sizes[4];
static bool xy_drive_size_valid[4];
static struct xy_drive_size xy_drive_size(unsigned type) {
    return xy_drive_size_valid[type] ?
           xy_drive_sizes[type] :
           (struct xy_drive_size){XY_CYLS-1,XY_HEADS-1,XY_SECTORS-1,0};
}
bool xy_media_open(unsigned unit,const char *path) {
    if (!path || !*path) return true;
    struct xy_media *m=&xy_media[unit];
    m->base=fopen(path,"rb");
    if (!m->base || fseek(m->base,0,SEEK_END) ||
        ftell(m->base)!=(long)XY_BLOCKS*XY_SECTOR_SIZE || !(m->overlay=tmpfile())) {
        fprintf(stderr,"DA%u: expected a %ld-byte DKD-005 logical image with a writable data stream\n",
                unit,(long)XY_BLOCKS*XY_SECTOR_SIZE);
        return false;
    }
    fprintf(stderr,"DA%u: attached DKD-005 image, %u sectors\n",unit,XY_BLOCKS);
    return true;
}
static bool xy_disk_sector(struct xy_media *m,unsigned n,bool write,uint8_t *buf) {
    const unsigned slot=n>>3,bit=1u<<(n&7u);
    FILE *f=write || (m->changed[slot]&bit) ? m->overlay:m->base;
    if (fseek(f,(long)n*XY_SECTOR_SIZE,SEEK_SET)) return false;
    if (write) {
        if (fwrite(buf,1,XY_SECTOR_SIZE,f)!=XY_SECTOR_SIZE) return false;
        m->changed[slot]|=(uint8_t)bit; ++m->writes;
    } else {
        if (fread(buf,1,XY_SECTOR_SIZE,f)!=XY_SECTOR_SIZE) return false;
        ++m->reads;
    }
    return true;
}
/* Optional, create-only export of changes made by native fsck or
 * another guest writer. 512-byte sectors prefixed by a big-endian LBA. */
static bool xy_export(const struct xy_media *m,const char *path) {
    if (!path || !*path) return true;
    FILE *f=fopen(path,"wbx");
    if (!f) return false;
    bool ok=true;
    for (unsigned lba=0;lba<XY_BLOCKS && ok;++lba) {
        if (!(m->changed[lba>>3]&(1u<<(lba&7)))) continue;
        const uint8_t index[]={lba>>24,lba>>16,lba>>8,lba};
        uint8_t buf[XY_SECTOR_SIZE];
        ok=!fseek(m->overlay,(long)lba*XY_SECTOR_SIZE,SEEK_SET) &&
           fread(buf,1,sizeof buf,m->overlay)==sizeof buf &&
           fwrite(index,1,sizeof index,f)==sizeof index &&
           fwrite(buf,1,sizeof buf,f)==sizeof buf;
    }
    return fclose(f)==0 && ok;
}
static uint8_t xy_addr[4],xy_status;
static unsigned xy_buffer_source;
static bool xy_buffer_source_valid;
static bool iop_dma_data(unsigned addr,uint8_t *bytes,unsigned count,bool store) {
    return iop_dma_channel(0,addr,bytes,count,store);
}
static unsigned xy_le16(const uint8_t *p) { return p[0]|((unsigned)p[1]<<8); }
static void xy_store16(uint8_t *p,unsigned v) { p[0]=(uint8_t)v; p[1]=(uint8_t)(v>>8); }
static unsigned xy_data_address(const uint8_t *p) {
    return (((p[0]&0x40 ? xy_le16(p+14):0)<<4)+xy_le16(p+12))&0xfffffu;
}
enum { XY_TRACK_HEADERS=(XY_SECTORS+1)*4 };
static uint8_t *xy_track_overlay(struct xy_media *m,unsigned track) {
    if (!m->headers[track]) m->headers[track]=malloc(XY_TRACK_HEADERS);
    return m->headers[track];
}
static void xy_build_headers(uint8_t *headers,unsigned cyl,unsigned head,
                             unsigned type,unsigned logical,unsigned interleave) {
    memset(headers,0xdd,XY_TRACK_HEADERS); /* Spare physical sector(s). */
    /* The 450 manual's sector-slip example groups logical sectors into
     * intervals. Early intervals get the remainder, so this is not
     * a modulo-stride permutation when the track isn't evenly divisible. */
    const unsigned interval=logical/interleave,remainder=logical%interleave;
    for (unsigned pos=0;pos<logical;++pos) {
        const unsigned group=pos%interleave,row=pos/interleave;
        const unsigned logical_sector=row+group*interval+
            (group<remainder?group:remainder);
        uint8_t *h=headers+4*pos;
        xy_store16(h,cyl);
        h[2]=(uint8_t)head;
        h[3]=(uint8_t)((type<<6)|logical_sector);
    }
}
static bool xy_physical_sector(struct xy_media *m,unsigned track,unsigned slot,
                               bool write,uint8_t *buf) {
    if (slot>XY_SECTORS) return false;
    if (slot<XY_SECTORS) {
        if (!xy_disk_sector(m,track*XY_SECTORS+slot,write,buf)) return false;
    } else {
        /* This physical sector is absent from the packed base image. */
        if (write) {
            if (!m->spare[track] && !(m->spare[track]=malloc(XY_SECTOR_SIZE))) return false;
            memcpy(m->spare[track],buf,XY_SECTOR_SIZE);
        } else if (m->spare[track]) memcpy(buf,m->spare[track],XY_SECTOR_SIZE);
        else memset(buf,0,XY_SECTOR_SIZE);
    }
    if (write && m->raw_ecc[track])
        m->raw_ecc[track]->valid&=~(UINT64_C(1)<<slot);
    return true;
}
enum { XY_HDE_SIZE=XY_SECTOR_SIZE+8 };
static uint32_t xy_reconstructed_ecc(const uint8_t *data) {
    /* Logical source images do not contain their original data ECC.
     * Generate a deterministic Fire-code trailer; the original 451
     * polynomial/seed is not verified. Explicit raw ECC is preserved. */
    uint32_t ecc=0;
    for (unsigned i=0;i<XY_SECTOR_SIZE;++i) {
        ecc^=(uint32_t)data[i]<<24;
        for (unsigned k=0;k<8;++k)
            ecc=(ecc<<1)^((ecc&UINT32_C(0x80000000))?UINT32_C(0x00a00805):0);
    }
    return ecc;
}
static unsigned xy_hde_transfer(struct xy_media *m,uint8_t *p,bool write,
                                unsigned cyl,unsigned head,unsigned type,
                                struct xy_drive_size size) {
    const unsigned track=cyl*XY_HEADS+head, physical=XY_SECTORS+1;
    const unsigned sector=p[7], count=xy_le16(p+10), step=1u+((p[4]>>3)&15u);
    const unsigned dma=xy_data_address(p);
    if (!count || count>physical) return 0x17;
    if (sector>=physical) return 0x0a;
    if (write && !m->headers[track]) {
        uint8_t *headers=xy_track_overlay(m,track);
        if (!headers) return 4;
        const unsigned logical=(size.sector<XY_SECTORS)?size.sector+1u:XY_SECTORS;
        xy_build_headers(headers,cyl,head+size.head_offset,type,logical,1);
    }
    if (write && !m->raw_ecc[track] &&
        !(m->raw_ecc[track]=calloc(1,sizeof *m->raw_ecc[track]))) return 4;
    struct xy_track_ecc *ecc=m->raw_ecc[track];
    for (unsigned j=0;j<count;++j) {
        const unsigned slot=(sector+j*step)%physical;
        const unsigned addr=(dma+j*XY_HDE_SIZE)&0xfffffu;
        uint8_t record[XY_HDE_SIZE];
        if (write) {
            if (!iop_dma_data(addr,record,sizeof record,false)) return 0x0e;
            if (!xy_physical_sector(m,track,slot,true,record+4)) return 4;
            memcpy(m->headers[track]+4*slot,record,4);
            memcpy(ecc->bytes[slot],record+4+XY_SECTOR_SIZE,4);
            ecc->valid|=UINT64_C(1)<<slot;
        } else {
            if (m->headers[track]) memcpy(record,m->headers[track]+4*slot,4);
            else if (slot>=XY_SECTORS) memset(record,0xdd,4);
            else {
                xy_store16(record,cyl);
                record[2]=(uint8_t)(head+size.head_offset);
                record[3]=(uint8_t)((type<<6)|slot);
            }
            if (!xy_physical_sector(m,track,slot,false,record+4)) return 4;
            uint8_t *trailer=record+4+XY_SECTOR_SIZE;
            if (ecc && (ecc->valid&(UINT64_C(1)<<slot)))
                memcpy(trailer,ecc->bytes[slot],4);
            else {
                const uint32_t check=xy_reconstructed_ecc(record+4);
                for (unsigned b=0;b<4;++b) trailer[b]=(uint8_t)(check>>(24u-8u*b));
            }
            if (!iop_dma_data(addr,record,sizeof record,true)) return 0x0e;
        }
    }
    if (p[0]&0x80) {
        p[7]=(uint8_t)((sector+count*step)%physical);
        xy_store16(p+10,0);
        xy_store16(p+12,xy_le16(p+12)+count*XY_HDE_SIZE);
    }
    return 0;
}
static unsigned xy_complete(uint8_t *p) {
    const unsigned cmd=p[0]&15u,unit=p[5]&3u;
    struct xy_media *m=&xy_media[unit];
    const unsigned cyl=xy_le16(p+8),head=p[6],sector=p[7],count=xy_le16(p+10);
    xy_selected=unit;
    if (cmd==0xc) {
        if (p[0]&0x20u) return 0x15;
        xy_buffer_source_valid=false;
        memset(xy_drive_size_valid,0,sizeof xy_drive_size_valid);
        return 0;
    }
    const unsigned type=p[5]>>6;
    if (cmd==0) return 0;
    if (cmd==0xb) {
        xy_drive_sizes[type]=(struct xy_drive_size){cyl,head,sector,p[16]};
        xy_drive_size_valid[type]=true;
        return 0;
    }
    if (cmd==9) {
        const struct xy_drive_size size=xy_drive_size(type);
        p[6]=size.head;
        p[7]=size.sector;
        xy_store16(p+8,size.cyl);
        /* On-cylinder and ready are active low; the drive's latched
         * hard-seek/fault outputs are active high. */
        p[10]=!m->base?0xc0:m->mechanical_error==0x25?8:
                            m->mechanical_error==0x18?4:0;
        p[11]=0; /* The archived 451 firmware revision is unknown. */
        xy_store16(p+12,XY_SECTOR_SIZE);
        p[14]=m->base?XY_SECTORS+1:0; /* Includes the physical spare. */
        p[16]=size.head_offset;
        return 0;
    }
    if (cmd==0xe) { /* Maintenance Buffer Load arms the source address. */
        xy_buffer_source=xy_data_address(p);
        xy_buffer_source_valid=true;
        return 0;
    }
    if (cmd==0xf) { /* Dump through the controller's single-sector FIFO. */
        uint8_t fifo[XY_SECTOR_SIZE];
        if (!xy_buffer_source_valid) return 0x15;
        if (!iop_dma_data(xy_buffer_source,fifo,sizeof fifo,false) ||
            !iop_dma_data(xy_data_address(p),fifo,sizeof fifo,true)) return 0x0e;
        return 0;
    }
    if (!m->base) return 0x16;
    if (cmd==6) { m->mechanical_error=0; m->current_cylinder=0; return 0; }
    if (cmd!=1 && cmd!=2 && cmd!=3 && cmd!=4 && cmd!=5 && cmd!=7 &&
        cmd!=8 && cmd!=0xau) return 0x15;
    const struct xy_drive_size size=xy_drive_size(type);
    if (cyl>size.cyl) return 7;
    if (head>size.head) return 0x20;
    /* Controller range checks are distinct from the physical drive.
     * A bad physical seek or head leaves the drive fault latched. */
    if (cyl>=XY_CYLS) return m->mechanical_error=0x25;
    if (head>=XY_HEADS) return m->mechanical_error=0x18;
    if (m->mechanical_error) return m->mechanical_error;
    m->current_cylinder=cyl;
    if (cmd==5) return 0;
    if (cmd==8 || cmd==0xau) return xy_hde_transfer(m,p,cmd==0xau,cyl,head,type,size);
    if (cmd==3 || cmd==4) {
        /* Track-header DMA includes physical spare sectors. The
         * backing file contains only data, so keep written headers in
         * a session-local overlay and synthesize the default layout. */
        if (!(p[1]&4u)) return 0x15;
        const unsigned track=cyl*XY_HEADS+head;
        uint8_t generated[XY_TRACK_HEADERS];
        uint8_t *headers=m->headers[track];
        if (cmd==3) {
            if (!iop_dma_data(xy_data_address(p),generated,XY_TRACK_HEADERS,false)) return 0x0e;
            if (!(headers=xy_track_overlay(m,track))) return 4;
            memcpy(headers,generated,XY_TRACK_HEADERS);
        } else {
            if (!headers) {
                headers=generated;
                const unsigned logical=(size.sector<XY_SECTORS)?size.sector+1u:XY_SECTORS;
                xy_build_headers(headers,cyl,head+size.head_offset,type,logical,1);
            }
            if (!iop_dma_data(xy_data_address(p),headers,XY_TRACK_HEADERS,true)) return 0x0e;
        }
        if (p[0]&0x80) {
            if (cmd==4) {
                /* The buffer describes the physical track, but AUD
                 * advances CHS by the requested number of sectors. */
                const unsigned next=sector+count,tracks=head+next/(XY_SECTORS+1u);
                p[6]=(uint8_t)(tracks%(size.head+1u));
                p[7]=(uint8_t)(next%(XY_SECTORS+1u));
                xy_store16(p+8,cyl+tracks/(size.head+1u));
            } else {
                p[6]=(head==size.head)?0:(uint8_t)(head+1);
                p[7]=0;
                xy_store16(p+8,cyl+(head==size.head));
            }
            xy_store16(p+10,0);
            xy_store16(p+12,xy_le16(p+12)+XY_TRACK_HEADERS);
        }
        return 0;
    }
    if (cmd==7) {
        const unsigned logical=(size.sector<XY_SECTORS)?size.sector+1u:XY_SECTORS;
        /* Track-aligned format is sufficient for the native C1
         * diagnostic. Partial-track format is not implemented. */
        if (sector || !count || count%logical) return 0x17;
        const unsigned tracks=count/logical, interleave=1u+((p[4]>>3)&15u);
        unsigned next_cyl=cyl,next_head=head;
        uint8_t blank[XY_SECTOR_SIZE]={0};
        for (unsigned i=0;i<tracks;++i) {
            if (next_cyl>=XY_CYLS || next_cyl>size.cyl || next_head>=XY_HEADS) return 7;
            const unsigned track=next_cyl*XY_HEADS+next_head;
            uint8_t *headers=xy_track_overlay(m,track);
            if (!headers) return 4;
            /* Adaptive format skews the start by the head number.
             * Each interleave phase walks to the end of the data span,
             * then restarts one slot after the previous phase origin. */
            memset(headers,0xdd,XY_TRACK_HEADERS);
            unsigned origin=next_head,pos=origin;
            const unsigned last=origin+logical-1;
            for (unsigned j=0;j<logical;++j) {
                const unsigned slot=pos%(XY_SECTORS+1u);
                uint8_t *h=headers+4*slot;
                h[0]=(uint8_t)next_cyl;
                h[1]=(uint8_t)((next_cyl>>8)|(j&0xc0u));
                h[2]=(uint8_t)(next_head+size.head_offset);
                h[3]=(uint8_t)((type<<6)|(j&0x3fu));
                if (!xy_physical_sector(m,track,slot,true,blank)) return 4;
                pos+=interleave;
                if (pos>last) pos=++origin;
            }
            if (++next_head>size.head) { ++next_cyl; next_head=0; }
        }
        if (p[0]&0x80) {
            p[6]=(uint8_t)next_head;
            p[7]=0;
            xy_store16(p+8,next_cyl);
            xy_store16(p+10,0);
        }
        return 0;
    }
    if (!count) return 0x17;
    if (sector>=XY_SECTORS || sector>size.sector) return 0x0a;
    unsigned lba=(cyl*XY_HEADS+head)*XY_SECTORS+sector;
    if (count>XY_BLOCKS-lba) return 0x0a;
    const unsigned data=xy_data_address(p);
    for (unsigned j=0;j<count;++j) {
        uint8_t buf[XY_SECTOR_SIZE];
        const unsigned a=data+j*XY_SECTOR_SIZE, track=(lba+j)/XY_SECTORS;
        unsigned position=(lba+j)%XY_SECTORS;
        const uint8_t *headers=m->headers[track];
        if (headers) {
            const unsigned logical=position;
            for (position=0;position<=XY_SECTORS;++position) {
                const uint8_t *h=headers+4*position;
                if (xy_le16(h)==track/XY_HEADS &&
                    h[2]==track%XY_HEADS+size.head_offset &&
                    h[3]==((type<<6)|logical)) break;
            }
            if (position>XY_SECTORS) return 0x0a;
        }
        if (cmd==1 && !iop_dma_data(a,buf,sizeof buf,false)) return 0x0e;
        if (!xy_physical_sector(m,track,position,cmd==1,buf)) return 4;
        if (cmd==2 && !iop_dma_data(a,buf,sizeof buf,true)) return 0x0e;
    }
    if (p[0]&0x80) {
        const unsigned next=lba+count;
        p[6]=(uint8_t)((next/XY_SECTORS)%XY_HEADS);
        p[7]=(uint8_t)(next%XY_SECTORS);
        xy_store16(p+8,next/(XY_HEADS*XY_SECTORS));
        xy_store16(p+10,0);
        xy_store16(p+12,xy_le16(p+12)+count*XY_SECTOR_SIZE);
    }
    fprintf(stderr,"DA%u: %s %u block(s) at LBA %u, DMA %05x\n",
            unit,cmd==1?"write":"read",count,lba,data);
    return 0;
}
bool xy_interrupt(void) { return (xy_status&XY_IPND)!=0; }
bool xy_access(unsigned port,bool write,unsigned *data) {
    if (port>XY_RESET) return false;
    if (!write) {
        if (port==XY_RESET) {
            memset(xy_addr,0,sizeof xy_addr);
            xy_buffer_source_valid=false;
            xy_status=0; /* The native driver supplies a 20-bit relocation. */
            multibus_release_device_irq(0,XY_IRQ);
        }
        *data=port<XY_CSR?xy_addr[port]:port==XY_CSR?
              xy_status|(xy_media[xy_selected].base?XY_READY:0):0;
        return true;
    }
    const unsigned v=*data&255u;
    if (port<XY_CSR) xy_addr[port]=(uint8_t)v;
    else if (port==XY_CSR) {
        xy_status&=(uint8_t)~(v&(XY_ERR|XY_IPND));
        if (!xy_interrupt()) multibus_release_device_irq(0,XY_IRQ);
    }
    if (port!=XY_CSR || !(v&XY_GO)) return true;
    const unsigned reloc=((unsigned)xy_addr[1]<<8)|xy_addr[0];
    unsigned offset=((unsigned)xy_addr[3]<<8)|xy_addr[2];
    /* IOPBs use Multibus DMA just like data buffers. A chain's next
     * offsets are always relative to the original relocation base. */
    for (unsigned count=0;count<4096;++count) {
        const unsigned addr=((reloc<<4)+offset)&0xfffffu;
        uint8_t p[24];
        if (!iop_dma_data(addr,p,sizeof p,false)) {
            fprintf(stderr,"Xylogics IOPB DMA cannot map %06x\n",addr);
            break;
        }
        /* The 451's diagnostic command D loops the parameter bytes
         * back via DMA after a 32-byte displacement. This is inferred
         * from DEV4100's walking-pattern transfer; the older 450
         * manual labels D reserved. No drive or sector is touched. */
        if (getenv("C1_XY_TRACE")) {
            fprintf(stderr,"Xylogics IOPB request %06x:",addr);
            for (unsigned i=0;i<sizeof p;++i) fprintf(stderr," %02x",p[i]);
            fputc('\n',stderr);
        }
        const bool dma_loopback=(p[0]&15u)==0xdu;
        unsigned completion=dma_loopback?0:xy_complete(p);
        const unsigned next=xy_le16(p+18);
        if ((p[0]&0x20u) && next==offset && !completion) completion=0x15;
        fprintf(stderr,"Xylogics IOPB %06x cmd=%02x mode=%02x unit=%02x status=%02x\n",
                addr,p[0],p[1],p[5],completion);
        p[2]=(uint8_t)(0x05u|(completion?0x80u:0));
        p[3]=(uint8_t)completion;
        if (!iop_dma_data(addr+2,p+2,(p[0]&15u)==9?15:12,true)) {
            fprintf(stderr,"Xylogics IOPB completion DMA cannot map %06x\n",addr);
            break;
        }
        if (dma_loopback && !iop_dma_data((addr+0x20u)&0xfffffu,p,16,true)) break;
        if (p[0]&0x10u) xy_status|=XY_IPND;
        if (completion) break;
        if (!(p[0]&0x20u)) return true;
        offset=next;
    }
    xy_status|=XY_ERR;
    return true;
}

bool xy_shutdown(const char *patch) {
    bool ok=true;
    for (unsigned i=0;i<4;++i) {
        struct xy_media *m=&xy_media[i];
        if (!m->base) continue;
        fprintf(stderr,"DA%u: %u disk sectors read, %u sectors written\n",i,m->reads,m->writes);
        if (i==0 && !xy_export(m,patch)) {
            fprintf(stderr,"DA0: could not export overlay sectors\n");
            ok=false;
        }
        for (unsigned track=0;track<XY_CYLS*XY_HEADS;++track) {
            free(m->headers[track]);
            free(m->spare[track]);
            free(m->raw_ecc[track]);
        }
        fclose(m->base);
        fclose(m->overlay);
    }
    return ok;
}
