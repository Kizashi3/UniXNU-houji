/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* RMTFS QMI v1, sector operations against worker-owned NV snapshots. */
#ifndef QCOM_RMTFS_H
#define QCOM_RMTFS_H
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "QcomQrtr.h"
struct QcomRmtfs {
    uint8_t *image[4];
    uint64_t bytes[4];
    uint8_t opened[4];
    volatile uint32_t *shared;
    uint32_t physical, capacity;
    uint64_t read_sectors, written_sectors;
};
static inline uint32_t rmtfs_le32(const uint8_t *p) {
    return p[0] | (uint32_t)p[1]<<8 | (uint32_t)p[2]<<16 | (uint32_t)p[3]<<24;
}
static inline void rmtfs_put32(uint8_t *p,uint32_t value) {
    for(unsigned i=0;i<4;++i)p[i]=(uint8_t)(value>>(8*i));
}
/* An entire iovec is validated before any snapshot or shared-memory change. */
static inline int rmtfs_iovec(QcomRmtfs *r,const QcomQmiMessage *m,unsigned file) {
    uint32_t n=0;
    const uint8_t *direction=qcom_qmi_tlv(m,2,&n);
    if(!direction || n!=1 || direction[0]>1)return 2;
    const bool write=direction[0]!=0;
    const uint8_t *vec=qcom_qmi_tlv(m,3,&n);
    if(!vec || !n || n!=1u+12u*vec[0] || !r->shared)return 2;
    for(unsigned i=0;i<vec[0];++i) {
        const uint8_t *entry=vec+1+12*i;
        const uint64_t disk=(uint64_t)rmtfs_le32(entry)*512;
        const uint32_t physical=rmtfs_le32(entry+4);
        const uint64_t bytes=(uint64_t)rmtfs_le32(entry+8)*512;
        if((physical&3) || physical<r->physical || physical-r->physical>r->capacity ||
           bytes>r->capacity-(physical-r->physical) ||
           disk>r->bytes[file] || bytes>r->bytes[file]-disk)return 2;
    }
    for(unsigned i=0;i<vec[0];++i) {
        const uint8_t *entry=vec+1+12*i;
        const uint64_t disk=(uint64_t)rmtfs_le32(entry)*512;
        const uint32_t offset=rmtfs_le32(entry+4)-r->physical;
        const uint32_t sectors=rmtfs_le32(entry+8);
        const uint64_t bytes=(uint64_t)sectors*512;
        uint8_t *image=r->image[file]+disk;
        volatile uint32_t *shared=r->shared+offset/4;
        for(uint64_t at=0;at<bytes;at+=4) {
            if(write)rmtfs_put32(image+at,shared[at/4]);
            else shared[at/4]=rmtfs_le32(image+at);
        }
        if(write)r->written_sectors+=sectors;
        else r->read_sectors+=sectors;
    }
    return 0;
}
/* Returns an encoded response size. Unknown message types are left for the caller. */
static inline uint32_t qcom_rmtfs_answer(QcomRmtfs *r,const uint8_t *packet,uint32_t length,uint8_t out[32]) {
    QcomQmiMessage m={};
    if(qcom_qmi_parse(packet,length,&m) || m.type!=QCOM_QMI_REQUEST)return 0;
    if(m.message<1 || m.message>5)return 0;
    uint32_t n=0,extra=0;
    unsigned error=0;
    uint64_t value=0;
    const uint8_t *id=qcom_qmi_tlv(&m,1,&n);
    if(m.message==1) {
        static const char *names[]={"/boot/modem_fs1","/boot/modem_fs2","/boot/modem_fsg","/boot/modem_fsc"};
        if(id && n && !id[n-1])--n;
        int file=-1;
        for(unsigned i=0;id && i<4;++i)
            if(n==strlen(names[i]) && !memcmp(id,names[i],n))file=(int)i;
        if(file<0 || !r->image[file])error=1;
        else {r->opened[file]=1;value=(unsigned)file+1;extra=4;}
    } else if(!id || n!=4 || !rmtfs_le32(id) || rmtfs_le32(id)>4 ||
              !r->opened[rmtfs_le32(id)-1])error=2;
    else {
        const unsigned file=rmtfs_le32(id)-1;
        switch(m.message) {
        case 2:r->opened[file]=0;break;
        case 3:error=rmtfs_iovec(r,&m,file);break;
        case 4:{
            const uint8_t *bytes=qcom_qmi_tlv(&m,2,&n);
            if(!bytes || n!=4 || !r->shared || rmtfs_le32(bytes)>r->capacity)error=2;
            else {value=r->physical;extra=8;}
            break;
        }
        case 5:extra=1;break;
        }
    }
    memset(out,0,32);
    out[0]=QCOM_QMI_RESPONSE;
    out[1]=(uint8_t)m.transaction;out[2]=(uint8_t)(m.transaction>>8);
    out[3]=(uint8_t)m.message;out[4]=(uint8_t)(m.message>>8);
    out[7]=2;out[8]=4;
    out[10]=error?1:0;out[12]=(uint8_t)error;
    uint32_t size=14;
    if(!error && extra){
        out[14]=0x10;out[15]=(uint8_t)extra;
        for(uint32_t i=0;i<extra;++i)out[17+i]=(uint8_t)(value>>(8*i));
        size+=3+extra;
    }
    out[5]=(uint8_t)(size-QCOM_QMI_HEADER);
    return size;
}
#endif
