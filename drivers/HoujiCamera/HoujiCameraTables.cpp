/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Clean-room Mach-O __CAM_TBL read-only segment locator & IEEE CRC32 verifier. */
#include "HoujiCameraTables.h"

#include <IOKit/IOLib.h>
#include <libkern/kernel_mach_header.h>
#include <mach-o/loader.h>
#include <string.h>

extern "C" {
extern unsigned long gPhysBase, gPhysSize, gVirtBase;
}

namespace HoujiCam {

namespace {

uint32_t computeCrc32(const uint8_t *data, uint32_t len)
{
    uint32_t crc = 0xffffffffu;
    for (uint32_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (unsigned b = 0; b < 8u; ++b) {
            const uint32_t mask = static_cast<uint32_t>(-static_cast<int32_t>(crc & 1u));
            crc = (crc >> 1) ^ (0xedb88320u & mask);
        }
    }
    return ~crc;
}

} // namespace

bool CameraTables::validateSlice(const CamTblSlice &s, uint32_t elemSize) const
{
    if (s.count == 0u) return true;
    if (s.offset < sizeof(CamTblHeader) || (s.offset & 3u) != 0u) return false;
    const uint64_t bytes = static_cast<uint64_t>(s.count) * elemSize;
    return s.offset <= size_ && bytes <= (size_ - s.offset);
}

bool CameraTables::load()
{
    if (hdr_) return true;

    const struct mach_header_64 *cands[2] = {
        &_mh_execute_header,
        reinterpret_cast<const struct mach_header_64 *>(gVirtBase),
    };

    struct segment_command_64 tblSeg;
    bzero(&tblSeg, sizeof(tblSeg));
    bool foundSeg = false;

    for (unsigned ci = 0; ci < 2u && !foundSeg; ++ci) {
        const struct mach_header_64 *h = cands[ci];
        if (!h || h->magic != MH_MAGIC_64 || h->ncmds > 512u || h->sizeofcmds > 0x40000u) continue;
        const uint8_t *p = reinterpret_cast<const uint8_t *>(h + 1);
        size_t left = h->sizeofcmds;
        bool bad = false;
        for (unsigned i = 0; i < h->ncmds; ++i) {
            if (left < sizeof(struct load_command)) { bad = true; break; }
            struct load_command lc;
            memcpy(&lc, p, sizeof(lc));
            if (lc.cmdsize < 8u || lc.cmdsize > left || (lc.cmdsize & 7u)) { bad = true; break; }
            if (lc.cmd == LC_SEGMENT_64 && lc.cmdsize >= sizeof(struct segment_command_64)) {
                struct segment_command_64 seg;
                memcpy(&seg, p, sizeof(seg));
                if (!strncmp(seg.segname, "__CAM_TBL", 16)) {
                    if (foundSeg || lc.cmdsize != sizeof(seg) || seg.nsects || seg.flags ||
                        seg.initprot != VM_PROT_READ || seg.maxprot != VM_PROT_READ) {
                        bad = true;
                        break;
                    }
                    tblSeg = seg;
                    foundSeg = true;
                }
            }
            p += lc.cmdsize;
            left -= lc.cmdsize;
        }
        if (bad || left) foundSeg = false;
    }

    if (!foundSeg || tblSeg.filesize < sizeof(CamTblHeader) || tblSeg.filesize > (2u * 1024u * 1024u) ||
        tblSeg.vmaddr < gVirtBase || tblSeg.vmsize < tblSeg.filesize ||
        tblSeg.vmaddr - gVirtBase > gPhysSize ||
        tblSeg.vmsize > gPhysSize - (tblSeg.vmaddr - gVirtBase)) {
        IOLog("HOUJI-CAM: __CAM_TBL segment missing or invalid (found=%u size=%llu)\n",
              foundSeg ? 1u : 0u, static_cast<unsigned long long>(tblSeg.filesize));
        return false;
    }

    const uint64_t tblPhys = gPhysBase + (tblSeg.vmaddr - gVirtBase);
    mem_ = IOMemoryDescriptor::withPhysicalAddress(
        static_cast<IOPhysicalAddress>(tblPhys),
        static_cast<IOByteCount>(tblSeg.filesize),
        kIODirectionIn);
    if (!mem_) {
        IOLog("HOUJI-CAM: __CAM_TBL descriptor alloc failed\n");
        return false;
    }

    map_ = mem_->map(kIOMapReadOnly | kIOMapCopybackCache);
    if (!map_ || !map_->getVirtualAddress() || map_->getLength() < tblSeg.filesize) {
        unload();
        IOLog("HOUJI-CAM: __CAM_TBL map failed\n");
        return false;
    }

    base_ = reinterpret_cast<const uint8_t *>(map_->getVirtualAddress());
    size_ = static_cast<uint32_t>(tblSeg.filesize);

    const auto *h = reinterpret_cast<const CamTblHeader *>(base_);
    if (h->magic != kCamTblMagic || h->version != kCamTblVersion || h->totalBytes != size_) {
        IOLog("HOUJI-CAM: __CAM_TBL header mismatch magic=0x%08x ver=%u len=%u/%u\n",
              h->magic, h->version, h->totalBytes, size_);
        unload();
        return false;
    }

    const uint32_t actualCrc = computeCrc32(base_ + 16u, size_ - 16u);
    if (actualCrc != h->crc32) {
        IOLog("HOUJI-CAM: __CAM_TBL crc32 mismatch got=0x%08x expect=0x%08x\n", actualCrc, h->crc32);
        unload();
        return false;
    }

    const CamTblSlice *phyAll[5] = {&h->phyCommon, &h->phy2ph, &h->phy3ph, &h->phy3phRate3p5, &h->phyIrq};
    bool ok = true;
    for (const CamTblSlice *s : phyAll) ok = ok && validateSlice(*s, sizeof(CamTblPhyReg));
    for (unsigned c = 0; ok && c < kCamCount; ++c) {
        const CamTblCamera &cam = h->cams[c];
        ok = cam.modeCount <= kCamTblMaxModes;
        const CamTblSlice *rs[5] = {&cam.initRegs, &cam.streamOnRegs, &cam.streamOffRegs, &cam.groupHoldOnRegs, &cam.groupHoldOffRegs};
        for (const CamTblSlice *s : rs) ok = ok && validateSlice(*s, sizeof(CamTblSensorReg));
        for (unsigned m = 0; ok && m < cam.modeCount; ++m) ok = validateSlice(cam.modes[m].regs, sizeof(CamTblSensorReg));
        ok = ok && validateSlice(h->toneLuts[c], sizeof(uint16_t));
    }
    if (ok) {
        const CamTblOis &o = h->teleOis;
        const CamTblSlice *bs[3] = {&o.progBytes, &o.coeffBytes, &o.memBytes};
        for (const CamTblSlice *s : bs) ok = ok && validateSlice(*s, 1u);
        const CamTblSlice *os[6] = {&o.fwInitOps, &o.calibOps, &o.gyroOps, &o.postInitOps, &o.activeOps, &o.sleepOps};
        for (const CamTblSlice *s : os) ok = ok && validateSlice(*s, sizeof(CamTblOisOp));
    }
    if (!ok) {
        IOLog("HOUJI-CAM: __CAM_TBL slice bounds invalid\n");
        unload();
        return false;
    }

    hdr_ = h;
    IOLog("HOUJI-CAM: __CAM_TBL mapped read-only (%u B, phys=%#llx, crc32=0x%08x OK)\n",
          size_, static_cast<unsigned long long>(tblPhys), actualCrc);
    return true;
}

void CameraTables::unload()
{
    hdr_ = nullptr;
    base_ = nullptr;
    size_ = 0;
    if (map_) {
        map_->release();
        map_ = nullptr;
    }
    if (mem_) {
        mem_->release();
        mem_ = nullptr;
    }
}

const CamTblCamera *CameraTables::camera(CamId cam) const
{
    if (!hdr_ || cam >= kCamCount) return nullptr;
    return &hdr_->cams[cam];
}

const void *CameraTables::rawSlice(const CamTblSlice &s, uint32_t elemSize, uint32_t *countOut) const
{
    if (countOut) *countOut = 0u;
    if (!hdr_ || !s.count || !validateSlice(s, elemSize)) return nullptr;
    if (countOut) *countOut = s.count;
    return base_ + s.offset;
}

const CamTblPhyReg *CameraTables::phySlice(const CamTblSlice &s, uint32_t *countOut) const
{
    return static_cast<const CamTblPhyReg *>(rawSlice(s, sizeof(CamTblPhyReg), countOut));
}

const CamTblSensorReg *CameraTables::regSlice(const CamTblSlice &s, uint32_t *countOut) const
{
    return static_cast<const CamTblSensorReg *>(rawSlice(s, sizeof(CamTblSensorReg), countOut));
}

const uint8_t *CameraTables::byteSlice(const CamTblSlice &s, uint32_t *countOut) const
{
    return static_cast<const uint8_t *>(rawSlice(s, 1u, countOut));
}

const CamTblOisOp *CameraTables::oisOpSlice(const CamTblSlice &s, uint32_t *countOut) const
{
    return static_cast<const CamTblOisOp *>(rawSlice(s, sizeof(CamTblOisOp), countOut));
}

const uint16_t *CameraTables::toneLut(CamId cam, uint32_t *countOut) const
{
    if (!hdr_ || cam >= kCamCount) { if (countOut) *countOut = 0u; return nullptr; }
    return static_cast<const uint16_t *>(rawSlice(hdr_->toneLuts[cam], sizeof(uint16_t), countOut));
}

} // namespace HoujiCam
