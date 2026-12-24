// SPDX-License-Identifier: BSD-2-Clause-Patent
// The firmware worker enters this path after the existing UFS root is ready.
// The stock layout places both firmware partitions on LUN 4 and NV on LUN 5.
// Each transfer takes a pooled slot and passes its read grant directly to hostScsiDir
// so LUN 4/5 firmware reads never serialize LUN 0 block I/O or race on a global grant.
#include "battery/HoujiFirmware.h"
#include "battery/HoujiFirmwareGpt.h"
static HoujiFirmwarePartition gHoujiModem, gHoujiMpss;
static unsigned gHoujiModemStage;
static uint32_t gHoujiModemResult,gHoujiModemSense;
extern "C" void houji_modem_status(unsigned *stage,uint32_t *result,uint32_t *sense) {
    // Same worker as the reader, copied into an immutable diagnostic phase.
    *stage=gHoujiModemStage;*result=gHoujiModemResult;*sense=gHoujiModemSense;
}
static IOReturn houjiFirmwareTransfer(const HoujiFirmwareReadGrant &grant,uint64_t lba,
                                    uint32_t blocks,void *to) {
    if(blocks>32 || lba>0xffffffffULL || (blocks && (!to || lba>0xffffffffULL-(blocks-1))))
        return kIOReturnBadArgument;
    if(!gHost.ready || gHost.poisoned) return kIOReturnNotReady;
    uint8_t cdb[10]={};
    if(blocks) {
        cdb[0]=0x28;cdb[2]=uint8_t(lba>>24);cdb[3]=uint8_t(lba>>16);
        cdb[4]=uint8_t(lba>>8);cdb[5]=uint8_t(lba);cdb[7]=uint8_t(blocks>>8);cdb[8]=uint8_t(blocks);
    }
    bool pooled = false;
    const UfsSlot slot = hostSlotTake(&pooled);
    uint32_t scsi = 0;
    IOReturn status = kIOReturnNotReady;
    for (unsigned attempt = 0;; ++attempt) {
        status = hostScsiDir(slot, grant.lun, cdb, blocks ? 10 : 6, blocks ? 2U : 0U,
                             blocks * 4096U, 1000000U, &scsi, nullptr, 0, nullptr, &grant);
        if (!hostRetryable(status, scsi, attempt)) break;
    }
    if(status==kIOReturnSuccess && blocks) memcpy(to, slot.data, blocks*4096U);
    gHoujiModemResult=static_cast<uint32_t>(status);gHoujiModemSense=gRootDiagnostic.sense;
    hostSlotGive(slot, pooled);
    return status;
}
extern "C" int houji_fw_partition(int mpss, uint64_t *blocks) {
    HoujiFirmwarePartition &selected = mpss ? gHoujiMpss : gHoujiModem;
    gHoujiModemStage=1;
    if(!blocks || !gHost.ready || gHost.poisoned || !houjiFirmwareReadsEnabled())return 0;
    if(selected.blocks){*blocks=selected.blocks;return 1;}
    bool ready=false;
    gHoujiModemStage=2;const HoujiFirmwareReadGrant metadata={1,0,0};
    for(unsigned i=0;i<3 && !ready;i++) {
        ready=houjiFirmwareTransfer(metadata,0,0,nullptr)==kIOReturnSuccess;
        if(gHost.poisoned)return 0;
        if(!ready)IOSleep(20);
    }
    if(!ready)return 0;
    // These buffers are worker-owned BSS, not a 20 KiB kernel stack frame.
    static uint8_t header[4096],entries[16384],again[4096];
    gHoujiModemStage=3;
    if(houjiFirmwareTransfer(metadata,1,1,header)!=kIOReturnSuccess)return 0;
    gHoujiModemStage=4;
    uint32_t bytes=houji_fw_gpt_bytes(header,sizeof(header));
    if(!bytes)return 0;
    gHoujiModemStage=5;
    if(houjiFirmwareTransfer(metadata,2,(bytes+4095)/4096,entries)!=kIOReturnSuccess)return 0;
    gHoujiModemStage=6;
    HoujiFirmwarePartition part={};
    if(!houji_fw_gpt_partition(header,entries,bytes,&part,mpss))return 0;
    gHoujiModemStage=7;
    if(houjiFirmwareTransfer(metadata,1,1,again)!=kIOReturnSuccess || memcmp(header,again,sizeof(header)))return 0;
    selected=part;*blocks=part.blocks;gHoujiModemStage=8;return 1;
}
extern "C" int houji_modem_partition(uint64_t *blocks) {
    return houji_fw_partition(0, blocks);
}
extern "C" int houji_fw_blocks(int mpss, uint64_t lba,uint32_t blocks,void *to) {
    const HoujiFirmwarePartition &selected = mpss ? gHoujiMpss : gHoujiModem;
    if(!selected.blocks || !to || !blocks || blocks>32 ||
       lba>=selected.blocks || blocks>selected.blocks-lba)return 0;
    const HoujiFirmwareReadGrant grant={2,selected.first,selected.blocks};
    return houjiFirmwareTransfer(grant,selected.first+lba,blocks,to)==kIOReturnSuccess;
}

// Serialized MPSS worker only. Each modem NV image is copied from its own validated LUN 5 partition.
// The returned copy is owned by the caller for the duration of the temporary boot.
extern "C" int houji_nv_snapshot(unsigned index, void **buffer, uint64_t *bytes) {
    static const char *names[] = {"modemst1","modemst2","fsg","fsc"};
    if(index>=4 || !buffer || !bytes || !houjiFirmwareReadsEnabled())return EINVAL;
    *buffer=nullptr;*bytes=0;
    static uint8_t header[4096],entries[16384],again[4096];
    const HoujiFirmwareReadGrant metadata={1,0,0,5};
    if(houjiFirmwareTransfer(metadata,0,0,nullptr)!=kIOReturnSuccess ||
       houjiFirmwareTransfer(metadata,1,1,header)!=kIOReturnSuccess)return EIO;
    const uint32_t count=houji_fw_gpt_bytes(header,sizeof header);
    if(!count || houjiFirmwareTransfer(metadata,2,(count+4095)/4096,entries)!=kIOReturnSuccess)return EIO;
    HoujiFirmwarePartition part={};
    if(!houji_fw_gpt_named_partition(header,entries,count,&part,names[index]) ||
       part.blocks>4096)return EINVAL;
    if(houjiFirmwareTransfer(metadata,1,1,again)!=kIOReturnSuccess || memcmp(header,again,sizeof header))return EIO;
    const uint64_t size=part.blocks*4096;
    void *copy=IOMalloc(size);
    if(!copy)return ENOMEM;
    const HoujiFirmwareReadGrant grant={2,part.first,part.blocks,5};
    for(uint64_t offset=0;offset<part.blocks;){
        const uint32_t blocks=(part.blocks-offset)>32?32:(uint32_t)(part.blocks-offset);
        if(houjiFirmwareTransfer(grant,part.first+offset,blocks,(uint8_t *)copy+offset*4096)!=kIOReturnSuccess){
            IOFree(copy,size);return EIO;
        }
        offset+=blocks;
    }
    *buffer=copy;*bytes=size;return 0;
}

// Read-only LUN 5 "persist" partition block reader for ADSP sensorspd FastRPC registry files.
static HoujiFirmwarePartition gHoujiPersist;
static int gHoujiPersistTried;

extern "C" int houji_persist_blocks(uint64_t lba, uint32_t blocks, void *to) {
    if (!to || !blocks || blocks > 32 || !gHost.ready || gHost.poisoned || !houjiFirmwareReadsEnabled())
        return 0;
    if (!gHoujiPersist.blocks) {
        if (gHoujiPersistTried) return 0;
        gHoujiPersistTried = 1;
        static uint8_t hdr[4096], ent[16384], chk[4096];
        const HoujiFirmwareReadGrant meta = {1, 0, 0, 5};
        if (houjiFirmwareTransfer(meta, 0, 0, nullptr) != kIOReturnSuccess ||
            houjiFirmwareTransfer(meta, 1, 1, hdr) != kIOReturnSuccess) return 0;
        const uint32_t cnt = houji_fw_gpt_bytes(hdr, sizeof hdr);
        if (!cnt || houjiFirmwareTransfer(meta, 2, (cnt + 4095) / 4096, ent) != kIOReturnSuccess) return 0;
        HoujiFirmwarePartition part = {};
        if (!houji_fw_gpt_named_partition(hdr, ent, cnt, &part, "persist") || !part.blocks || part.blocks > 16384)
            return 0;
        if (houjiFirmwareTransfer(meta, 1, 1, chk) != kIOReturnSuccess || memcmp(hdr, chk, sizeof hdr)) return 0;
        gHoujiPersist = part;
        IOLog("HOUJI PERSIST: LUN 5 persist first=%llu blocks=%llu (%llu KiB)\n",
              (unsigned long long)part.first, (unsigned long long)part.blocks,
              (unsigned long long)(part.blocks * 4ULL));
    }
    if (lba >= gHoujiPersist.blocks || blocks > gHoujiPersist.blocks - lba) return 0;
    const HoujiFirmwareReadGrant grant = {2, gHoujiPersist.first, gHoujiPersist.blocks, 5};
    return houjiFirmwareTransfer(grant, gHoujiPersist.first + lba, blocks, to) == kIOReturnSuccess;
}
