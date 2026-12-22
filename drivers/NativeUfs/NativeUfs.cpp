// SPDX-License-Identifier: BSD-2-Clause-Patent
// Native sheng SM8550 UFS bring-up. Default-off: no MMIO is touched unless
// native-ufs-probe=1 is present. This is a register probe, not a storage driver.
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <libkern/crypto/sha2.h>
#include <vm/vm_kern.h>
#include <vm/vm_map.h>
#include <vm/pmap.h>
#include <sys/param.h>
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
#include "verified_root.h"
#include "VerifiedBlockPolicy.h"
extern "C" {
extern const struct vr_crypto vr_xnu_crypto;
extern const uint8_t verified_root_key[];
}
#endif
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSKext.h>
#include <sys/vnode.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSIterator.h>
#include <IOKit/IOBSD.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
extern "C" {
#include <kern/ast.h>   // ast_pending: no C linkage block of its own
}
#include <machine/machine_routines.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSString.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <kern/debug.h>
#include "GccUfs.h"
#include "RootDiagnostics.h"
#include "TransferPoll.h"
#include "CompletionWait.h"
#include "SmmuTakeover.h"

static UfsRootDiagnostics gRootDiagnostic;
static bool gRootDiagnosticEnabled;
static void rootDiagnosticFailure (const char *reason);

extern "C" {
// Optional passive observer; absent in ordinary builds. It may run while a
// window lock is held, so its contract forbids blocking or transport access.
void boot_progress_poll (void) __attribute__((weak));
volatile uint32_t native_ufs_probe_calls = 0;
volatile uint32_t native_ufs_matched = 0;
volatile uint32_t native_ufs_probe_requested = 0;
volatile uint32_t native_ufs_mapped = 0;
volatile uint32_t native_ufs_status = 0;
// Root start: 1 entered, 2 host up, 3 layout found; the last soft-failure reason (a static string), for the boot page.
volatile uint32_t native_ufs_root_step = 0;
const char *volatile native_ufs_root_failure = nullptr;
volatile uint32_t native_ufs_cap = 0;
volatile uint32_t native_ufs_version = 0;
volatile uint32_t native_ufs_hcs = 0;
volatile uint32_t native_ufs_hce = 0;
volatile uint32_t native_ufs_utrl_ready = 0;
volatile uint64_t native_ufs_zc_reads = 0;
volatile uint64_t native_ufs_bounce_reads = 0;
volatile uint32_t native_ufs_uic_status = 0;
volatile uint32_t native_ufs_uic_result = 0;
}
extern "C" {
extern unsigned int vm_page_free_count, vm_page_active_count, vm_page_inactive_count,
  vm_page_wire_count, vm_page_speculative_count, vm_page_purgeable_count;
extern uint32_t vm_page_pages;
extern unsigned int memorystatus_available_pages;
extern int nprocs;
}

class NativeUfs : public IOService {
  OSDeclareDefaultStructors (NativeUfs)
  OSSharedPtr<IOMemoryMap> fMap;
  OSSharedPtr<IOBufferMemoryDescriptor> fCmdDesc;
  void inspect (void);
  void adoptAndRead (unsigned level);
  void dumpFirmwareList (void);
  void inspectSmmu (void);
  void inspectContextBanks (void);
  bool startRoot (IOService *provider);
  static bool waitSet (uintptr_t base, unsigned offset, uint32_t mask, unsigned loops);
public:
  IOService *probe (IOService *provider, SInt32 *score) override;
  bool start (IOService *provider) override;
  void stop (IOService *provider) override;
};

OSDefineMetaClassAndStructors (NativeUfs, IOService)

static uint32_t read32 (uintptr_t base, unsigned offset)
{
  return *reinterpret_cast<volatile uint32_t *> (base + offset);
}

static void write32 (uintptr_t base, unsigned offset, uint32_t value)
{
  *reinterpret_cast<volatile uint32_t *> (base + offset) = value;
}

static bool contains (const char *data, size_t length, const char *needle)
{
  size_t wanted = 0;
  while (needle[wanted]) {
    wanted++;
  }
  for (size_t at = 0; at + wanted <= length; at++) {
    size_t index = 0;
    while (index < wanted && data[at + index] == needle[index]) {
      index++;
    }
    if (index == wanted) {
      return true;
    }
  }
  return false;
}

IOService *NativeUfs::probe (IOService *provider, SInt32 *score)
{
  native_ufs_probe_calls = native_ufs_probe_calls + 1;
  if (OSDynamicCast (IOPlatformExpertDevice, provider)) {
    // Second personality (KernelConfigTables: IOMatchCategory NativeUfsRoot): attaches to the
    // root device, which starts before the platform expert publishes IOResources, so the
    // hardware probes run before the original AMFI (whose start panics without a PMGR).
    native_ufs_matched = 1;
    if (score) {
      *score = 500;
    }
    return this;
  }
  OSObject *property = provider->getProperty ("compatible");
  OSData *data = OSDynamicCast (OSData, property);
  OSString *string = OSDynamicCast (OSString, property);
  bool match = false;
  if (data) {
    const char *text = static_cast<const char *> (data->getBytesNoCopy ());
    match = text && contains (text, data->getLength (), "qcom,sm8550-ufshc");
  } else if (string) {
    const char *text = string->getCStringNoCopy ();
    match = text && contains (text, string->getLength (), "qcom,sm8550-ufshc");
  }
  if (!match) {
    return nullptr;
  }
  native_ufs_matched = 1;
  if (score) {
    *score = 1000;
  }
  return this;
}

bool NativeUfs::waitSet (uintptr_t base, unsigned offset, uint32_t mask, unsigned loops)
{
  for (unsigned index = 0; index < loops; index++) {
    if ((read32 (base, offset) & mask) == mask) {
      return true;
    }
    IODelay (1);
  }
  return false;
}

// Read-only inspection (native-ufs-probe=2): reports what firmware left behind.
// The physical windows are the sheng board DT's own GCC (0x100000) and UFS host
// (0x1d84000, 0x3000) ranges. The controller is read only if the GCC says its
// GDSC is powered and the AXI/AHB branches are running; nothing is written.
static uintptr_t mapPhys (uint64_t phys, uint64_t length, OSSharedPtr<IOMemoryMap> &keep)
{
  IODeviceMemory *memory = IODeviceMemory::withRange (phys, length);
  if (!memory) {
    return 0;
  }
  keep = OSSharedPtr<IOMemoryMap> (memory->map (kIOMapAnywhere | kIOMapInhibitCache), OSNoRetain);
  memory->release ();
  return keep ? static_cast<uintptr_t> (keep->getVirtualAddress ()) : 0;
}

void NativeUfs::inspect (void)
{
  OSSharedPtr<IOMemoryMap> gccMap, memPhyMap, hcMap;
  uintptr_t gcc = mapPhys (GCC_BASE + 0x77000, 0x1000, gccMap);
  uintptr_t memPhy = mapPhys (GCC_BASE + 0x9e000, 0x1000, memPhyMap);
  if (!gcc || !memPhy) {
    panic ("NATIVE_UFS inspect: GCC map failed gcc=%p memphy=%p", (void *) gcc, (void *) memPhy);
  }
  uint32_t gdsc = read32 (gcc, GCC_UFS_PHY_GDSCR - 0x77000);
  uint32_t axi = read32 (gcc, GCC_UFS_PHY_AXI_ENABLE - 0x77000);
  uint32_t ahb = read32 (gcc, GCC_UFS_PHY_AHB_ENABLE - 0x77000);
  uint32_t unipro = read32 (gcc, GCC_UFS_PHY_UNIPRO_CORE_ENABLE - 0x77000);
  uint32_t txs = read32 (gcc, GCC_UFS_PHY_TX_SYMBOL0_ENABLE - 0x77000);
  uint32_t rxs = read32 (gcc, GCC_UFS_PHY_RX_SYMBOL0_ENABLE - 0x77000);
  uint32_t aux = read32 (gcc, GCC_UFS_PHY_PHY_AUX_ENABLE - 0x77000);
  uint32_t memGdsc = read32 (memPhy, 0);
  // GDSCR bit31 PWR_ON; CBCR bit31 CLK_OFF.
  bool powered = (gdsc & 0x80000000U) != 0;
  // Hardware 2026-10-17: AXI running, AHB enabled but CLK_OFF (bit31). With bit1 (HW gating)
  // set the branch wakes on access, so enable bits, not CLK_OFF, gate the read-only probe.
  bool busClocks = !(axi & 0x80000000U) && (ahb & 0x1U) && (axi & 0x1U);
  uint32_t cap = 0, ver = 0, hcs = 0, hce = 0, utrlba = 0, is = 0;
  unsigned readHc = 0;
  if (powered && busClocks) {
    uintptr_t hc = mapPhys (UFS_HC_BASE, UFS_HC_SIZE, hcMap);
    if (hc) {
      cap = read32 (hc, 0x00);
      ver = read32 (hc, 0x08);
      is = read32 (hc, 0x20);
      hcs = read32 (hc, 0x30);
      hce = read32 (hc, 0x34);
      utrlba = read32 (hc, 0x50);
      readHc = 1;
    }
  }
  panic ("NATIVE_UFS inspect\n"
         "gdsc=%08x memphygdsc=%08x\n"
         "axi=%08x ahb=%08x unipro=%08x\n"
         "txsym=%08x rxsym=%08x aux=%08x\n"
         "hc_read=%u cap=%08x ver=%08x\n"
         "is=%08x hcs=%08x hce=%08x utrlba=%08x",
         gdsc, memGdsc, axi, ahb, unipro, txs, rxs, aux, readHc, cap, ver, is, hcs, hce, utrlba);
}

// Adopt the controller the firmware left running (native-ufs-probe=3) and issue
// read-only SCSI commands through one UTP transfer request slot. Nothing is written
// to the storage. The controller is not reset and the link is not restarted; the
// firmware's request list is stopped (refused if a request is outstanding) and replaced
// by ours. Interrupts stay masked and completion is polled.
namespace {
struct UfsResult {
  uint32_t ocs;      // UTRD overall command status; 0xf = never completed
  uint32_t response; // UPIU response byte
  uint32_t scsi;     // SCSI status byte
  uint32_t sense;    // sense key<<16 | ASC<<8 | ASCQ from the response UPIU's autosense data
  uint32_t senseLen; // sense data length reported by the device
  uint32_t seg;      // UPIU data segment length
};

static void be32 (uint8_t *at, uint32_t value)
{
  at[0] = value >> 24; at[1] = value >> 16; at[2] = value >> 8; at[3] = value;
}

static uint32_t getBe32 (const uint8_t *at)
{
  return (uint32_t (at[0]) << 24) | (uint32_t (at[1]) << 16) | (uint32_t (at[2]) << 8) | at[3];
}
}

static void cacheClean (const void *start, size_t length)
{
  uintptr_t address = reinterpret_cast<uintptr_t> (start) & ~uintptr_t (63);
  uintptr_t end = reinterpret_cast<uintptr_t> (start) + length;
  for (; address < end; address += 64) {
    __asm__ volatile ("dc cvac, %0" :: "r" (address) : "memory");
  }
  __asm__ volatile ("dsb sy" ::: "memory");
}

static void cacheCleanInvalidate (const void *start, size_t length)
{
  uintptr_t address = reinterpret_cast<uintptr_t> (start) & ~uintptr_t (63);
  uintptr_t end = reinterpret_cast<uintptr_t> (start) + length;
  for (; address < end; address += 64) {
    __asm__ volatile ("dc civac, %0" :: "r" (address) : "memory");
  }
  __asm__ volatile ("dsb sy" ::: "memory");
}

// The region is mapped as device memory: only aligned element-sized stores are allowed
// (bzero's block zeroing faulted on hardware, 2026-10-17).
static void zero32 (void *start, size_t length)
{
  volatile uint32_t *word = static_cast<volatile uint32_t *> (start);
  for (size_t index = 0; index < length / 4; index++) {
    word[index] = 0;
  }
}


// Give the UFS stream a pass-through mapping the way Linux does on this firmware.
// Hardware 2026-10-17: after hand-off apps_smmu has sCR0 = 0x002f0406 (USFCFG=1, unmatched
// streams fault), no stream-match entry for the UFS host (ID 0x60, `iommus = <&apps_smmu 0x60
// 0x0>` in the board DT), a TYPE=BYPASS S2CR reads back as FAULT, and sCR0 writes are ignored.
// Linux (drivers/iommu/arm/arm-smmu/arm-smmu-qcom.c, qcom_smmu_cfg_probe + qcom_smmu_write_s2cr,
// "bypass_quirk") meets exactly this: it reserves the LAST context bank (num_context_banks-1),
// writes SCTLR=0 (stage 1 disabled) and CBAR.TYPE=S1_TRANS_S2_BYPASS there, and maps a bypass
// stream as S2CR TYPE=TRANSLATE with CBNDX = that bank. S2CR is written before SMR
// (arm_smmu_write_sme). ARM IHI 0062D.c table 3-1 additionally requires VA64=1
// for inputs above 32 bits even with SCTLR.M=0. Storage DMA path only; this
// is physical pass-through, not a page-table or Adreno 4 KiB qualification.
// Bounded, allocation-free SMMU table text: no formatted output before panic.
static void smmuFormatTable (uintptr_t smmu, char *table, size_t size)
{
  static const char digits[] = "0123456789abcdef";
  char *out = table;
  char *end = table + size - 1;
  uint32_t idr0 = read32 (smmu, 0x20), idr1 = read32 (smmu, 0x24), idr2 = read32 (smmu, 0x28);
  unsigned groups = idr0 & 0xff;
  if (groups > 16) groups = 16;
  const char *prefix = "smmu table scr0=";
  while (*prefix) *out++ = *prefix++;
  for (int shift = 28; shift >= 0; shift -= 4) *out++ = digits[(read32 (smmu, 0) >> shift) & 15];
  *out++ = ' '; *out++ = 'i'; *out++ = 'd'; *out++ = 'r'; *out++ = '=';
  uint32_t ids[3] = { idr0, idr1, idr2 };
  for (unsigned k = 0; k < 3; k++) {
    for (int shift = 28; shift >= 0; shift -= 4) *out++ = digits[(ids[k] >> shift) & 15];
    *out++ = k == 2 ? ' ' : '/';
  }
  *out++ = 'n'; *out++ = '='; *out++ = digits[(groups >> 4) & 15]; *out++ = digits[groups & 15];
  for (unsigned i = 0; i < groups; i++) {
    if (out + 24 > end) break;
    *out++ = ' '; *out++ = digits[(i >> 4) & 15]; *out++ = digits[i & 15]; *out++ = ':';
    uint32_t smr = read32 (smmu, 0x800 + 4 * i);
    for (int shift = 28; shift >= 0; shift -= 4) *out++ = digits[(smr >> shift) & 15];
    if (smr & 0x80000000U) {
      uint32_t s2cr = read32 (smmu, 0xc00 + 4 * i);
      *out++ = '/';
      for (int shift = 28; shift >= 0; shift -= 4) *out++ = digits[(s2cr >> shift) & 15];
    }
  }
  *out = 0;
}


// ======================================================================================
// SM8650 DPU SMMU Stage-1 Direct Scanout (Phase 3B, gated by houji-dpu-scanout=1)
// Mirrors UniXNU/ShengUfs verified ARM SMMU-500 bank setup for MDSS streams 0x1c00/0x1c02:
//   - Always read-only probes apps_smmu (0x15000000) for 0x1c00/0x1c02 and logs bank state.
//   - Only when houji-dpu-scanout=1: installs Stage-1 table preserving 0x80000000..0xffffffff
//     as 1 GiB identity blocks (UEFI 0xFC400000 / 0xFD400000 stay intact) and adding 4 x 32 MiB
//     IOVA slots at 0x10000000..0x17ffffff for zero-copy IOSurface direct scanout.
//   - Watches live DPU fetches for 50 ms and automatically undoes translation on any fault.
// ======================================================================================
extern "C" volatile uint32_t native_ufs_dpu_smmu[24] = {};
extern "C" volatile uint32_t native_ufs_dpu_state = 0;
extern "C" volatile uint32_t native_ufs_dpu_check[8] = {};

static constexpr uint32_t kDpuWindow = 0x10000000U;
static constexpr uint32_t kDpuSlots = 8;
static constexpr uint32_t kDpuSlotBytes = 32U << 20;
static constexpr uint32_t kDpuSlotTables = kDpuSlotBytes >> 21; // 16 L3 tables per 32 MiB slot
static constexpr uint32_t kDpuFaults = 0xc00001feU;
static IOBufferMemoryDescriptor *gDpuTablesDesc __attribute__((unused)) = nullptr;
static uint64_t *gDpuTables = nullptr;
static uintptr_t gDpuCb = 0;
static uintptr_t gDpuLiveCb = 0;
static IOLock *gDpuLock = nullptr;
static uint64_t gDpuLeafAttrs = (1ULL << 10) | (1ULL << 6);

static void dpuClean (const void *start, size_t length)
{
  for (size_t off = 0; off < length; off += 64)
    __asm__ volatile ("dc civac, %0" :: "r" (static_cast<const uint8_t *> (start) + off) : "memory");
  __asm__ volatile ("dsb sy" ::: "memory");
}

static bool dpuTlbFlush (uintptr_t cb)
{
  write32 (cb, 0x618, 0);
  write32 (cb, 0x7f0, 0);
  __asm__ volatile ("dsb sy" ::: "memory");
  for (unsigned spin = 0; spin < 100000; ++spin) {
    if (!(read32 (cb, 0x7f4) & 1)) return true;
  }
  return false;
}

static void dpuEnable (uintptr_t cb, uint32_t bank, uint32_t oldSctlr, bool coherent, bool walkCoh)
{
  const size_t bytes = (2 + kDpuSlots * kDpuSlotTables) * 4096;
  IOBufferMemoryDescriptor *tables = IOBufferMemoryDescriptor::inTaskWithOptions (
    kernel_task,
    static_cast<IOOptionBits> (kIODirectionInOut) |
    static_cast<IOOptionBits> (kIOMemoryPhysicallyContiguous) |
    static_cast<IOOptionBits> (kIOMemoryMapperNone),
    bytes, 4096);
  gDpuLock = IOLockAlloc ();
  if (!tables || !gDpuLock) {
    if (tables) tables->release ();
    native_ufs_dpu_state = 0xdead0002U;
    return;
  }
  uint64_t *l1 = static_cast<uint64_t *> (tables->getBytesNoCopy ());
  const uint64_t pa = tables->getPhysicalSegment (0, nullptr, kIOMemoryMapperNone);
  bzero (l1, bytes);
  // Attribute 0: normal non-cacheable (0x44) by default, or WB-RA-WA inner-shareable if houji-dpu-coh=1.
  const uint64_t attrs = coherent
    ? ((1ULL << 10) | (3ULL << 8) | (1ULL << 6))
    : ((1ULL << 10) | (1ULL << 6));
  const uint32_t mair0 = coherent ? 0xffU : 0x44U;
  gDpuLeafAttrs = attrs;
  // Self-referencing L0/L1/L2 entry + 1 GiB identity blocks for 0x80000000..0xffffffff (UEFI 0xFC400000/0xFD400000).
  l1[0] = pa | 3ULL;
  l1[2] = 0x80000000ULL | ((1ULL << 10) | (1ULL << 6)) | 1ULL;
  l1[3] = 0xc0000000ULL | ((1ULL << 10) | (1ULL << 6)) | 1ULL;
  for (uint32_t t = 0; t < kDpuSlots * kDpuSlotTables; ++t) {
    l1[(kDpuWindow >> 21) + t] = (pa + (2ULL + t) * 4096ULL) | 3ULL;
  }
  dpuClean (l1, bytes);

  const uint32_t old[5] = {
    read32 (cb, 0x20), read32 (cb, 0x24), read32 (cb, 0x10), read32 (cb, 0x30), read32 (cb, 0x38)
  };
  // TCR: T0SZ=32, 4 KiB granule, EPD1=1; when walkCoh=1 (apps_smmu IDR0.CTTW=1), enable WB-RWA ISH walks (0x3500).
  const uint32_t tcrVal = 32U | (walkCoh ? 0x3500U : 0U) | (1U << 23);
  gDpuLiveCb = cb;
  write32 (cb, 0x20, static_cast<uint32_t> (pa));
  write32 (cb, 0x24, static_cast<uint32_t> (pa >> 32));
  write32 (cb, 0x10, 5U | (7U << 15));          // TCR2: 48-bit PA, SEP=7
  write32 (cb, 0x30, tcrVal);
  write32 (cb, 0x38, mair0);
  __asm__ volatile ("dsb sy" ::: "memory");

  volatile uint32_t *c = native_ufs_dpu_check;
  c[0] = read32 (cb, 0x20);
  c[1] = read32 (cb, 0x30);
  c[2] = read32 (cb, 0x58);

  const auto undo = [&] (uint32_t why) {
    write32 (cb, 0x0, oldSctlr);
    __asm__ volatile ("dsb sy; isb" ::: "memory");
    write32 (cb, 0x20, old[0]);
    write32 (cb, 0x24, old[1]);
    write32 (cb, 0x10, old[2]);
    write32 (cb, 0x30, old[3]);
    write32 (cb, 0x38, old[4]);
    const uint32_t fsr = read32 (cb, 0x58);
    if (fsr & (1U << 30)) write32 (cb, 0x8, 1);
    if (fsr & kDpuFaults) write32 (cb, 0x58, fsr);
    dpuTlbFlush (cb);
    tables->release ();
    if (gDpuLock) {
      IOLockFree (gDpuLock);
      gDpuLock = nullptr;
    }
    native_ufs_dpu_state = why;
  };

  if (c[0] != static_cast<uint32_t> (pa) || c[1] != tcrVal) {
    undo (0xdead0003U);
    return;
  }
  if (!dpuTlbFlush (cb)) {
    undo (0xdead0004U);
    return;
  }
  write32 (cb, 0x0, 1U | (1U << 5) | (1U << 6)); // SCTLR: M, CFRE, CFIE (terminate faults, never stall DPU)
  __asm__ volatile ("dsb sy; isb" ::: "memory");

  uint32_t fsr = 0, us = 0;
  for (; us < 50000; us += 500) {
    fsr = read32 (cb, 0x58);
    if (fsr & kDpuFaults) break;
    IODelay (500);
  }
  c[3] = fsr;
  c[7] = us;
  if (fsr & kDpuFaults) {
    c[4] = read32 (cb, 0x60);
    c[5] = read32 (cb, 0x64);
    c[6] = read32 (cb, 0x68);
    undo (0xdead0005U);
    return;
  }
  gDpuTablesDesc = tables;
  gDpuTables = l1;
  gDpuCb = cb;
  native_ufs_dpu_state = 0x80000000U | bank;
}

static void dpuProbeAndEnable (uintptr_t s)
{
  const uint32_t idr0 = read32 (s, 0x20), idr1 = read32 (s, 0x24);
  const unsigned groups = (idr0 & 255) > 128 ? 128 : (idr0 & 255);
  const unsigned banks = idr1 & 255;
  const unsigned pages = 1U << (((idr1 >> 28) & 7) + 1);
  native_ufs_dpu_smmu[1] = read32 (s, 0x0);
  native_ufs_dpu_smmu[2] = idr0;
  native_ufs_dpu_smmu[3] = idr1;
  unsigned valid = 0;
  for (unsigned k = 0; k < 2; ++k) native_ufs_dpu_smmu[4 + 9 * k] = 0xffffffffU;
  for (unsigned i = 0; i < groups; ++i) {
    const uint32_t smr = read32 (s, 0x800 + 4 * i);
    if (!(smr & 0x80000000U)) continue;
    ++valid;
    const uint32_t mask = (smr >> 16) & 0x7fffU;
    for (unsigned k = 0; k < 2; ++k) {
      volatile uint32_t *r = &native_ufs_dpu_smmu[4 + 9 * k];
      if (r[0] != 0xffffffffU || ((smr ^ (0x1c00U + 2 * k)) & 0x7fffU & ~mask)) continue;
      const uint32_t s2cr = read32 (s, 0xc00 + 4 * i);
      const uint32_t bank = s2cr & 255U;
      r[0] = i | (bank << 16);
      r[1] = smr;
      r[2] = s2cr;
      if (((s2cr >> 16) & 3) == 0 && bank < banks && (pages + banks) * 4096 <= 0xd0000) {
        const uintptr_t cb = s + (pages + bank) * 4096;
        r[3] = read32 (s, 0x1000 + 4 * bank);
        r[4] = read32 (s, 0x1800 + 4 * bank);
        r[5] = read32 (cb, 0x0);
        r[6] = read32 (cb, 0x20);
        r[7] = read32 (cb, 0x24);
        r[8] = read32 (cb, 0x30);
        native_ufs_dpu_smmu[22 + k] = read32 (cb, 0x58);
      }
    }
  }
  native_ufs_dpu_smmu[0] = 0x80000000U | groups | (valid << 8) | (banks << 16);

  uint32_t scanout = 0, dpuCoh = 1, walkCoh = 0;
  PE_parse_boot_argn ("houji-dpu-scanout", &scanout, sizeof (scanout));
  PE_parse_boot_argn ("houji-dpu-coh", &dpuCoh, sizeof (dpuCoh));
  PE_parse_boot_argn ("houji-dpu-walk-coh", &walkCoh, sizeof (walkCoh));
  const uint32_t found = native_ufs_dpu_smmu[4], bank = found >> 16;
  if (scanout) {
    if (found != 0xffffffffU && bank < banks &&
        ((native_ufs_dpu_smmu[6] >> 16) & 3) == 0 &&
        !(native_ufs_dpu_smmu[9] & 1) &&
        ((native_ufs_dpu_smmu[7] >> 16) & 3) == 1) {
      dpuEnable (s + (pages + bank) * 4096, bank, native_ufs_dpu_smmu[9], dpuCoh != 0, walkCoh != 0);
    } else {
      native_ufs_dpu_state = 0xdead0001U;
    }
  }
  IOLog ("HOUJI-DPU-SMMU: grp=%u val=%u bnk=%u 1c00=(i=%u b=%u smr=%x s2cr=%x cbar=%x cba2r=%x sctlr=%x fsr=%x) "
         "1c02=(i=%u b=%u) req=%u coh=%u wcoh=%u state=%x\n",
         groups, valid, banks,
         found & 0xffffU, bank, native_ufs_dpu_smmu[5], native_ufs_dpu_smmu[6],
         native_ufs_dpu_smmu[7], native_ufs_dpu_smmu[8], native_ufs_dpu_smmu[9], native_ufs_dpu_smmu[22],
         native_ufs_dpu_smmu[13] & 0xffffU, native_ufs_dpu_smmu[13] >> 16,
         scanout, dpuCoh, walkCoh, native_ufs_dpu_state);
  if (scanout) {
    IOLog ("HOUJI-DPU-SMMU-EN: state=%x ttbr0=%x tcr=%x fsr0=%x fsr1=%x far=%x:%x fsynr0=%x us=%u\n",
           native_ufs_dpu_state, native_ufs_dpu_check[0], native_ufs_dpu_check[1],
           native_ufs_dpu_check[2], native_ufs_dpu_check[3], native_ufs_dpu_check[5],
           native_ufs_dpu_check[4], native_ufs_dpu_check[6], native_ufs_dpu_check[7]);
  }
}

extern "C" uint32_t native_ufs_dpu_live (unsigned reg)
{
  return gDpuLiveCb ? read32 (gDpuLiveCb, reg ? 0x58 : 0x0) : 0xffffffffU;
}

extern "C" uint32_t native_ufs_dpu_map (unsigned slot, const uint64_t *pages, unsigned count)
{
  if (!gDpuTables || slot >= kDpuSlots || count == 0 || count > kDpuSlotBytes / 4096) return 0;
  uint64_t *l3 = gDpuTables + 1024 + static_cast<size_t> (slot) * kDpuSlotTables * 512;
  const uint64_t attrs = gDpuLeafAttrs;
  for (unsigned i = 0; i < kDpuSlotTables * 512; ++i) {
    if (i < count && (pages[i] & 0xfffULL)) return 0;
    l3[i] = i < count ? (pages[i] | attrs | 3ULL) : 0ULL;
  }
  dpuClean (l3, kDpuSlotTables * 4096);
  IOLockLock (gDpuLock);
  const bool synced = dpuTlbFlush (gDpuCb);
  IOLockUnlock (gDpuLock);
  return synced ? (kDpuWindow + slot * kDpuSlotBytes) : 0;
}

extern "C" const uint64_t *native_adreno_scanout_leaves (uint32_t iova)
{
  if (!gDpuTables || iova < kDpuWindow) return nullptr;
  const uint32_t off = iova - kDpuWindow;
  if ((off & (kDpuSlotBytes - 1U)) != 0U) return nullptr;
  const uint32_t slot = off / kDpuSlotBytes;
  if (slot >= kDpuSlots) return nullptr;
  return gDpuTables + 1024 + static_cast<size_t> (slot) * kDpuSlotTables * 512;
}

static void smmuBypassStream (uint16_t stream, OSSharedPtr<IOMemoryMap> &keep, uint32_t *report,
                              uint64_t dma, uint64_t bytes)
{
  uintptr_t smmu = mapPhys (0x15000000ULL, 0xd0000, keep);
  if (!smmu) {
    panic ("NATIVE_UFS smmu: map failed");
  }
  UfsSmmuPlan plan = planUfsSmmu (stream, dma, bytes, [smmu](unsigned offset) { return read32 (smmu, offset); });
  gRootDiagnostic.smmuId1 = read32 (smmu, 0x24);
  gRootDiagnostic.smmuId2 = read32 (smmu, 0x28);
  gRootDiagnostic.smmuSlot = plan.slot;
  if (plan.error) {
    gRootDiagnostic.stage = "SMMU planning";
    gRootDiagnostic.result = static_cast<uint32_t> (kIOReturnNotReady);
    gRootDiagnostic.smr = plan.smr; gRootDiagnostic.s2cr = plan.s2cr;
    rootDiagnosticFailure (plan.error);
    char smmuTable[768];
    smmuFormatTable (smmu, smmuTable, sizeof smmuTable);
    panic ("NATIVE_UFS smmu: %s slot=%u smr=%x s2cr=%x\n%s", plan.error, plan.slot, plan.smr, plan.s2cr, smmuTable);
  }
  unsigned bank = plan.bank, index = plan.slot;
  uintptr_t cb = smmu + (plan.pages + bank) * 4096;
  const char *failure = configureUfsSmmu (plan, stream,
    [smmu](unsigned offset) { return read32 (smmu, offset); },
    [smmu](unsigned offset, uint32_t value) {
      write32 (smmu, offset, value);
      __asm__ volatile ("dsb sy" ::: "memory");
    });
  uint32_t smr = read32 (smmu, 0x800 + 4 * index), s2cr = read32 (smmu, 0xc00 + 4 * index);
  uint32_t cbar = read32 (smmu, 0x1000 + 4 * bank), sctlr = read32 (cb, 0x0);
  gRootDiagnostic.smr = smr; gRootDiagnostic.s2cr = s2cr;
  gRootDiagnostic.cbar = cbar; gRootDiagnostic.sctlr = sctlr;
  gRootDiagnostic.smmuId2 = read32 (smmu, 0x28);
  gRootDiagnostic.cba2r = read32 (smmu, 0x1800 + 4 * bank);
  if (failure) {
    gRootDiagnostic.stage = "SMMU readback";
    gRootDiagnostic.result = static_cast<uint32_t> (kIOReturnNotReady);
    rootDiagnosticFailure (failure);
    panic ("NATIVE_UFS smmu: %s idx=%u bank=%u cba2r=%x", failure, index, bank,
           gRootDiagnostic.cba2r);
  }
  report[0] = index | (bank << 16);
  report[1] = cbar;
  report[2] = sctlr;
}

void NativeUfs::adoptAndRead (unsigned level)
{
  OSSharedPtr<IOMemoryMap> hcMap;
  uintptr_t hc = mapPhys (UFS_HC_BASE, UFS_HC_SIZE, hcMap);
  if (!hc) {
    panic ("NATIVE_UFS adopt: controller map failed");
  }
  // The controller's own request list is the one region its DMA is known to reach
  // (hardware 2026-10-17: a kernel-allocated buffer at 0xf080f000 reset the system when the
  // first command was issued, and nothing below 0xc8000000 is allocatable). The firmware
  // zeroed it; use 16 KiB from UTRLBA as ordinary cached memory (the DT marks the host
  // dma-coherent). Test instrument only: the kernel may also own these pages.
  uint64_t fwList = (uint64_t (read32 (hc, 0x54)) << 32) | read32 (hc, 0x50);
  if (!fwList || (fwList & 0xfff)) {
    panic ("NATIVE_UFS adopt: no usable firmware list base=%llx", fwList);
  }
  IOMemoryDescriptor *region = IOMemoryDescriptor::withPhysicalAddress (fwList, 16384, kIODirectionInOut);
  OSSharedPtr<IOMemoryMap> regionMap;
  if (region) {
    regionMap = OSSharedPtr<IOMemoryMap> (region->map (kIOMapAnywhere), OSNoRetain);
    region->release ();
  }
  if (!regionMap) {
    panic ("NATIVE_UFS adopt: firmware list map failed base=%llx", fwList);
  }
  uint8_t *virt = reinterpret_cast<uint8_t *> (regionMap->getVirtualAddress ());
  uint64_t phys = fwList;
  zero32 (virt, 16384);
  cacheClean (virt, 16384);
  // Layout: [0,4096) request list (slot 0 used), [4096,5120) command + response UPIU +
  // PRDT, [8192,16384) data.
  const uint32_t ucdOffset = 4096, rspOffset = 512, prdtOffset = 1024, dataOffset = 8192;
  uint32_t hcsBefore = read32 (hc, 0x30);
  uint32_t doorbellBefore = read32 (hc, 0x58);
  if (doorbellBefore != 0 || read32 (hc, 0x78) != 0) {
    panic ("NATIVE_UFS adopt: firmware request outstanding doorbell=%08x hcs=%08x", doorbellBefore, hcsBefore);
  }
  OSSharedPtr<IOMemoryMap> smmuMap;
  uint32_t smmuReport[3] = { 0, 0, 0 };
  write32 (hc, 0x24, 0);            // mask interrupts
  write32 (hc, 0x60, 0);            // stop the firmware's request list
  __asm__ volatile ("dsb sy" ::: "memory");
  unsigned stopLoops = 10000;
  while ((read32 (hc, 0x60) & 1) && stopLoops--) IODelay (10);
  if (read32 (hc, 0x60) & 1) panic ("NATIVE_UFS adopt: request list did not stop");
  smmuBypassStream (0x60, smmuMap, smmuReport, phys, 16384);
  write32 (hc, 0x50, static_cast<uint32_t> (phys));
  write32 (hc, 0x54, static_cast<uint32_t> (phys >> 32));
  write32 (hc, 0x20, 0xffffffffU);  // clear stale status
  write32 (hc, 0x60, 1);
  if (!waitSet (hc, 0x30, 0x2, 100000)) {
    panic ("NATIVE_UFS adopt: request list not ready hcs=%08x", read32 (hc, 0x30));
  }
  if (level == 3) {
    panic ("NATIVE_UFS adopt: list replaced\n"
           "phys=%llx hcs=%08x->%08x\n"
           "is=%08x db=%08x rsr=%08x ba=%08x bau=%08x ie=%08x",
           phys, hcsBefore, read32 (hc, 0x30), read32 (hc, 0x20), read32 (hc, 0x58),
           read32 (hc, 0x60), read32 (hc, 0x50), read32 (hc, 0x54), read32 (hc, 0x24));
  }

  auto command = [&] (uint8_t lun, const uint8_t *cdb, unsigned cdbLength, bool toHost, uint32_t length) -> UfsResult {
    uint8_t *utrd = virt;
    uint8_t *ucd = virt + ucdOffset;
    zero32 (utrd, 32);
    zero32 (ucd, 1024 + 16);
    zero32 (virt + dataOffset, 8192);
    ucd[0] = 0x01;                  // COMMAND UPIU
    ucd[1] = toHost ? 0x40 : 0x00;  // flags: read
    ucd[2] = lun;
    ucd[3] = 0;                     // task tag
    be32 (ucd + 12, length);        // expected data transfer length
    for (unsigned index = 0; index < cdbLength; index++) {
      ucd[16 + index] = cdb[index];
    }
    uint64_t ucdPhys = phys + ucdOffset;
    uint32_t direction = length ? (toHost ? 2U : 1U) : 0U;
    *reinterpret_cast<uint32_t *> (utrd + 0) = 0x10000000U | (direction << 25);
    *reinterpret_cast<uint32_t *> (utrd + 8) = 0x0fU;     // OCS: not completed
    *reinterpret_cast<uint32_t *> (utrd + 16) = static_cast<uint32_t> (ucdPhys);
    *reinterpret_cast<uint32_t *> (utrd + 20) = static_cast<uint32_t> (ucdPhys >> 32);
    *reinterpret_cast<uint32_t *> (utrd + 24) = (512U >> 2) | ((rspOffset >> 2) << 16);   // response length | offset (dwords)
    uint32_t prdEntries = length ? 1U : 0U;
    *reinterpret_cast<uint32_t *> (utrd + 28) = prdEntries | ((prdtOffset >> 2) << 16);
    if (length) {
      uint64_t dataPhys = phys + dataOffset;
      uint8_t *prd = ucd + prdtOffset;
      *reinterpret_cast<uint32_t *> (prd + 0) = static_cast<uint32_t> (dataPhys);
      *reinterpret_cast<uint32_t *> (prd + 4) = static_cast<uint32_t> (dataPhys >> 32);
      *reinterpret_cast<uint32_t *> (prd + 12) = length - 1;
    }
    cacheClean (virt, 16384);
    write32 (hc, 0x20, 0xffffffffU);
    write32 (hc, 0x58, 1);          // ring slot 0
    UfsResult result = { 0xf, 0xff, 0xff, 0, 0, 0 };
    bool done = false;
    for (unsigned loops = 0; loops < 100000; loops++) {
      if (!(read32 (hc, 0x58) & 1)) {
        done = true;
        break;
      }
      IODelay (1);
    }
    cacheCleanInvalidate (virt, 16384);
    if (!done) {
      return result;
    }
    result.ocs = *reinterpret_cast<volatile uint32_t *> (utrd + 8) & 0xff;
    const uint8_t *rsp = ucd + rspOffset;
    result.response = rsp[6];
    result.scsi = rsp[7];
    // Response UPIU: 12-byte header, residual count, 16 reserved bytes, then the data segment
    // (2-byte sense length + sense data) at offset 32.
    result.seg = (uint32_t (rsp[10]) << 8) | rsp[11];
    result.senseLen = (uint32_t (rsp[32]) << 8) | rsp[33];
    result.sense = ((rsp[36] & 0xfU) << 16) | (uint32_t (rsp[46]) << 8) | rsp[47];
    return result;
  };

  // NOP OUT (kind 0) and Query read requests (kind 1: opcode 0x05 READ FLAG, 0x03 READ ATTRIBUTE).
  // Read-only: no data segment, no state change on the device. Returns the UPIU response byte and
  // the 32-bit value field (attributes) or flag byte via *value; ocs 0xf means no completion.
  auto query = [&] (unsigned kind, uint8_t opcode, uint8_t idn, uint32_t *value, uint32_t *respByte) -> uint32_t {
    uint8_t *utrd = virt;
    uint8_t *ucd = virt + ucdOffset;
    zero32 (utrd, 32);
    zero32 (ucd, 1024 + 16);
    if (kind == 0) {
      ucd[0] = 0x00;                // NOP OUT
    } else {
      ucd[0] = 0x16;                // QUERY REQUEST
      ucd[5] = 0x01;                // query function (header dword 1, byte 1): standard read request
      ucd[12] = opcode;
      ucd[13] = idn;
    }
    ucd[3] = 1;                     // task tag
    uint64_t ucdPhys = phys + ucdOffset;
    *reinterpret_cast<uint32_t *> (utrd + 0) = 0x10000000U;
    *reinterpret_cast<uint32_t *> (utrd + 8) = 0x0fU;
    *reinterpret_cast<uint32_t *> (utrd + 16) = static_cast<uint32_t> (ucdPhys);
    *reinterpret_cast<uint32_t *> (utrd + 20) = static_cast<uint32_t> (ucdPhys >> 32);
    *reinterpret_cast<uint32_t *> (utrd + 24) = (512U >> 2) | ((rspOffset >> 2) << 16);
    *reinterpret_cast<uint32_t *> (utrd + 28) = (prdtOffset >> 2) << 16;
    cacheClean (virt, 16384);
    write32 (hc, 0x20, 0xffffffffU);
    write32 (hc, 0x58, 1);
    bool done = false;
    for (unsigned loops = 0; loops < 100000; loops++) {
      if (!(read32 (hc, 0x58) & 1)) {
        done = true;
        break;
      }
      IODelay (1);
    }
    cacheCleanInvalidate (virt, 16384);
    if (!done) {
      return 0xf;
    }
    const uint8_t *rsp = ucd + rspOffset;
    *respByte = (uint32_t (rsp[0]) << 8) | rsp[6];     // response type << 8 | query/NOP response
    *value = getBe32 (rsp + 20);
    return *reinterpret_cast<volatile uint32_t *> (utrd + 8) & 0xff;
  };
  // Device state before waking it. Hardware 2026-10-17: NOP OUT answers, fDeviceInit = 0 (done),
  // bCurrentPowerMode = 0x33 (UFS-PowerDown) and every LU returns NOT READY. Linux resumes the
  // device with START STOP UNIT (power condition ACTIVE) to the UFS Device well-known LU 0xD0
  // (ufshcd_set_dev_pwr_mode); no user data is touched.
  uint32_t powerBefore = 0, powerAfter = 0, queryResp = 0, ignoredValue = 0;
  uint32_t wakeStatus = 0xee;
  if (level == 5 || level == 9) {
    query (1, 0x03, 0x02, &powerBefore, &queryResp);     // READ ATTRIBUTE bCurrentPowerMode
    uint8_t ssu[6] = { 0x1b, 0, 0, 0, 0x10, 0 };          // START STOP UNIT, power condition ACTIVE
    UfsResult w = command (0xd0, ssu, 6, false, 0);
    wakeStatus = (w.ocs << 16) | (w.response << 8) | w.scsi;
    for (unsigned settle = 0; settle < 50; settle++) {
      IODelay (1000);
    }
    query (1, 0x03, 0x02, &powerAfter, &queryResp);
    (void) ignoredValue;
  }
  if (level == 4) {
    uint8_t tur0[6] = { 0, 0, 0, 0, 0, 0 };
    UfsResult t = command (0, tur0, 6, false, 0);
    const uint8_t *rsp0 = virt + ucdOffset + rspOffset;
    panic ("NATIVE_UFS adopt: TEST UNIT READY lun0\n"
           "ocs=%x resp=%02x scsi=%02x\n"
           "phys=%llx hcs=%08x->%08x smmu idx/bank=%08x cbar=%08x\n"
           "is=%08x db=%08x rsr=%08x\n"
           "rsp=%08x %08x",
           t.ocs, t.response, t.scsi, phys, hcsBefore, read32 (hc, 0x30), smmuReport[0], smmuReport[1],
           read32 (hc, 0x20), read32 (hc, 0x58), read32 (hc, 0x60), getBe32 (rsp0), getBe32 (rsp0 + 4));
  }
  uint32_t hcsAfter = 0;
  const unsigned maxLun = 6;
  uint32_t status[maxLun], last[maxLun], blockSize[maxLun], senseOf[maxLun];
  for (unsigned lun = 0; lun < maxLun; lun++) {
    status[lun] = 0xee; last[lun] = 0; blockSize[lun] = 0; senseOf[lun] = 0;
    uint8_t tur[6] = { 0x00, 0, 0, 0, 0, 0 };
    UfsResult r = { 0xf, 0xff, 0xff, 0, 0, 0 };
    for (unsigned attempt = 0; attempt < 3; attempt++) {
      r = command (static_cast<uint8_t> (lun), tur, 6, false, 0);
      if (lun == 0 && attempt == 0 && r.ocs == 0xf) {
        // Never completed: stop here and report instead of waiting out every command.
        const uint8_t *rsp = virt + ucdOffset + rspOffset;
        panic ("NATIVE_UFS adopt: first command did not complete\n"
               "phys=%llx hcs=%08x->%08x\n"
               "is=%08x db=%08x rsr=%08x ba=%08x\n"
               "utrd2=%08x rsp=%08x %08x",
               phys, hcsBefore, read32 (hc, 0x30),
               read32 (hc, 0x20), read32 (hc, 0x58), read32 (hc, 0x60), read32 (hc, 0x50),
               *reinterpret_cast<volatile uint32_t *> (virt + 8), getBe32 (rsp), getBe32 (rsp + 4));
      }
      if (r.ocs == 0 && r.scsi == 0) {
        break;
      }
    }
    uint8_t cap[10] = { 0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    r = command (static_cast<uint8_t> (lun), cap, 10, true, 8);
    status[lun] = (r.ocs << 16) | (r.response << 8) | r.scsi;
    senseOf[lun] = r.sense;
    if (r.ocs == 0 && r.scsi == 0) {
      last[lun] = getBe32 (virt + dataOffset);
      blockSize[lun] = getBe32 (virt + dataOffset + 4);
    }
  }
  if (level == 9) {
    // Read-only GPT survey of LUN 0 (4096-byte blocks): header fields and CRCs for before/after
    // comparison, then every non-empty entry among the first 64. Nothing is written.
    if (blockSize[0] != 4096) {
      panic ("NATIVE_UFS gpt: unexpected LUN0 block size %08x", blockSize[0]);
    }
    uint8_t rd[10] = { 0x28, 0, 0, 0, 0, 1, 0, 0, 1, 0 };
    UfsResult h = command (0, rd, 10, true, 4096);
    if (h.ocs != 0 || h.scsi != 0) {
      panic ("NATIVE_UFS gpt: header read failed ocs=%x resp=%x scsi=%x", h.ocs, h.response, h.scsi);
    }
    const uint8_t *hdr = virt + dataOffset;
    auto le32 = [] (const uint8_t *at) -> uint32_t {
      return uint32_t (at[0]) | (uint32_t (at[1]) << 8) | (uint32_t (at[2]) << 16) | (uint32_t (at[3]) << 24);
    };
    auto le64 = [&] (const uint8_t *at) -> uint64_t {
      return uint64_t (le32 (at)) | (uint64_t (le32 (at + 4)) << 32);
    };
    uint32_t sig0 = le32 (hdr), sig1 = le32 (hdr + 4), hdrCrc = le32 (hdr + 16), entCrc = le32 (hdr + 88);
    uint64_t curLba = le64 (hdr + 24), bakLba = le64 (hdr + 32), firstUsable = le64 (hdr + 40), lastUsable = le64 (hdr + 48);
    uint64_t entLba = le64 (hdr + 72);
    uint32_t entCount = le32 (hdr + 80), entSize = le32 (hdr + 84);
    uint32_t guid0 = le32 (hdr + 56), guid1 = le32 (hdr + 60), guid2 = le32 (hdr + 64), guid3 = le32 (hdr + 68);
    if (sig0 != 0x20494645U || sig1 != 0x54524150U || entSize != 128 || entLba > 64) {
      panic ("NATIVE_UFS gpt: unexpected header sig=%08x %08x esz=%u elba=%llx", sig0, sig1, entSize, entLba);
    }
    uint32_t shown = entCount > 64 ? 64 : entCount;
    uint32_t blocks = (shown * 128 + 4095) / 4096;
    uint8_t rd2[10] = { 0x28, 0, 0, 0, 0, uint8_t (entLba), 0, 0, uint8_t (blocks), 0 };
    UfsResult e = command (0, rd2, 10, true, blocks * 4096);
    if (e.ocs != 0 || e.scsi != 0) {
      panic ("NATIVE_UFS gpt: entries read failed ocs=%x scsi=%x", e.ocs, e.scsi);
    }
    const uint8_t *ents = virt + dataOffset;
    static char text[3400];
    int used = snprintf (text, sizeof (text),
                         "NATIVE_UFS gpt LUN0 hdr crc=%08x ents crc=%08x cnt=%u\n"
                         "cur=%llx backup=%llx usable=%llx..%llx elba=%llx\n"
                         "disk guid %08x %08x %08x %08x last=%08x\n",
                         hdrCrc, entCrc, entCount, curLba, bakLba, firstUsable, lastUsable, entLba,
                         guid0, guid1, guid2, guid3, last[0]);
    unsigned column = 0, listed = 0;
    for (uint32_t index = 0; index < shown && used < int (sizeof (text)) - 80; index++) {
      const uint8_t *entry = ents + index * 128;
      bool empty = true;
      for (unsigned b = 0; b < 16; b++) {
        if (entry[b]) { empty = false; break; }
      }
      if (empty) {
        continue;
      }
      char name[14];
      for (unsigned c = 0; c < 13; c++) {
        uint8_t lo = entry[56 + 2 * c], hi = entry[57 + 2 * c];
        name[c] = (hi == 0 && lo >= 32 && lo < 127) ? char (lo) : (lo ? '?' : 0);
        if (!name[c]) { name[c] = 0; break; }
      }
      name[13] = 0;
      used += snprintf (text + used, sizeof (text) - used, "%u:%s %llx-%llx%s", index, name,
                        le64 (entry + 32), le64 (entry + 40), (++column % 3) ? "  " : "\n");
      listed++;
    }
    snprintf (text + used, sizeof (text) - used, "\nlisted=%u", listed);
    panic ("%s", text);
  }
  // INQUIRY of LUN 0: vendor/product bytes 8..23.
  uint8_t inquiry[6] = { 0x12, 0, 0, 0, 36, 0 };
  UfsResult inq = command (0, inquiry, 6, true, 36);
  uint32_t inqWord[4] = { 0, 0, 0, 0 };
  for (unsigned index = 0; index < 4; index++) {
    inqWord[index] = getBe32 (virt + dataOffset + 8 + index * 4);
  }
  // LBA 1 of LUN 0 holds the GPT header when the block size is 4096 (or 512).
  uint32_t gptStatus = 0xee, sig0 = 0, sig1 = 0;
  if (blockSize[0] >= 512 && blockSize[0] <= 4096) {
    uint8_t read10[10] = { 0x28, 0, 0, 0, 0, 1, 0, 0, 1, 0 };
    UfsResult g = command (0, read10, 10, true, blockSize[0]);
    gptStatus = (g.ocs << 16) | (g.response << 8) | g.scsi;
    if (g.ocs == 0 && g.scsi == 0) {
      sig0 = *reinterpret_cast<uint32_t *> (virt + dataOffset);
      sig1 = *reinterpret_cast<uint32_t *> (virt + dataOffset + 4);
    }
  }
  hcsAfter = read32 (hc, 0x30);
  panic ("NATIVE_UFS adopt+read\n"
         "hcs %08x->%08x pwr %08x->%08x ssu=%06x\n"
         "L0 st=%06x last=%08x bs=%08x sns=%06x\n"
         "L1 st=%06x last=%08x bs=%08x sns=%06x\n"
         "L2 st=%06x last=%08x bs=%08x sns=%06x\n"
         "L3 st=%06x last=%08x bs=%08x sns=%06x\n"
         "L4 st=%06x last=%08x bs=%08x sns=%06x\n"
         "L5 st=%06x last=%08x bs=%08x sns=%06x\n"
         "inq st=%06x %08x %08x %08x %08x\n"
         "inq sns=%06x slen=%x seg=%x\n"
         "rsp0 %08x %08x %08x %08x\n"
         "rsp8 %08x %08x %08x %08x\n"
         "gpt st=%06x sig=%08x %08x",
         hcsBefore, hcsAfter, powerBefore, powerAfter, wakeStatus,
         status[0], last[0], blockSize[0], senseOf[0], status[1], last[1], blockSize[1], senseOf[1],
         status[2], last[2], blockSize[2], senseOf[2], status[3], last[3], blockSize[3], senseOf[3],
         status[4], last[4], blockSize[4], senseOf[4], status[5], last[5], blockSize[5], senseOf[5],
         (inq.ocs << 16) | (inq.response << 8) | inq.scsi, inqWord[0], inqWord[1], inqWord[2], inqWord[3],
         inq.sense, inq.senseLen, inq.seg,
         getBe32 (virt + ucdOffset + rspOffset), getBe32 (virt + ucdOffset + rspOffset + 4),
         getBe32 (virt + ucdOffset + rspOffset + 8), getBe32 (virt + ucdOffset + rspOffset + 12),
         getBe32 (virt + ucdOffset + rspOffset + 32), getBe32 (virt + ucdOffset + rspOffset + 36),
         getBe32 (virt + ucdOffset + rspOffset + 40), getBe32 (virt + ucdOffset + rspOffset + 44),
         gptStatus, sig0, sig1);
}

// Read-only dump of the request list the firmware left (native-ufs-probe=6): shows where
// the firmware placed its descriptors, to compare with an allocation the controller's DMA
// is known to reach. Nothing is written and no register is touched except reads.
static uint32_t dumpWord (const volatile uint32_t *base, unsigned index)
{
  return base[index];
}

void NativeUfs::dumpFirmwareList (void)
{
  OSSharedPtr<IOMemoryMap> hcMap, listMap, ucdMap;
  uintptr_t hc = mapPhys (UFS_HC_BASE, UFS_HC_SIZE, hcMap);
  if (!hc) {
    panic ("NATIVE_UFS dump: controller map failed");
  }
  uint64_t listPhys = (uint64_t (read32 (hc, 0x54)) << 32) | read32 (hc, 0x50);
  uint32_t db = read32 (hc, 0x58), rsr = read32 (hc, 0x60), hcs = read32 (hc, 0x30);
  IOMemoryDescriptor *listDesc = IOMemoryDescriptor::withPhysicalAddress (listPhys, 4096, kIODirectionIn);
  if (!listDesc) {
    panic ("NATIVE_UFS dump: list descriptor failed phys=%llx", listPhys);
  }
  listMap = OSSharedPtr<IOMemoryMap> (listDesc->map (kIOMapAnywhere), OSNoRetain);
  listDesc->release ();
  if (!listMap) {
    panic ("NATIVE_UFS dump: list map failed phys=%llx", listPhys);
  }
  const volatile uint32_t *utrd = reinterpret_cast<const volatile uint32_t *> (listMap->getVirtualAddress ());
  uint64_t ucdPhys = (uint64_t (dumpWord (utrd, 5)) << 32) | dumpWord (utrd, 4);
  uint32_t ucd0 = 0, ucd1 = 0, ucd2 = 0, ucd3 = 0;
  if (ucdPhys) {
    IOMemoryDescriptor *ucdDesc = IOMemoryDescriptor::withPhysicalAddress (ucdPhys, 4096, kIODirectionIn);
    if (ucdDesc) {
      ucdMap = OSSharedPtr<IOMemoryMap> (ucdDesc->map (kIOMapAnywhere), OSNoRetain);
      ucdDesc->release ();
      if (ucdMap) {
        const volatile uint32_t *ucd = reinterpret_cast<const volatile uint32_t *> (ucdMap->getVirtualAddress ());
        ucd0 = dumpWord (ucd, 0); ucd1 = dumpWord (ucd, 1); ucd2 = dumpWord (ucd, 2); ucd3 = dumpWord (ucd, 3);
      }
    }
  }
  panic ("NATIVE_UFS dump: firmware list\n"
         "list=%llx hcs=%08x db=%08x rsr=%08x\n"
         "utrd0 %08x %08x %08x %08x\n"
         "utrd0 %08x %08x %08x %08x\n"
         "utrd1 %08x %08x %08x %08x\n"
         "ucd=%llx %08x %08x %08x %08x",
         listPhys, hcs, db, rsr,
         dumpWord (utrd, 0), dumpWord (utrd, 1), dumpWord (utrd, 2), dumpWord (utrd, 3),
         dumpWord (utrd, 4), dumpWord (utrd, 5), dumpWord (utrd, 6), dumpWord (utrd, 7),
         dumpWord (utrd, 8), dumpWord (utrd, 9), dumpWord (utrd, 10), dumpWord (utrd, 11),
         ucdPhys, ucd0, ucd1, ucd2, ucd3);
}

// Read-only dump of the apps SMMU (apps_smmu@15000000) global register space and the stream
// match entry for the UFS stream ID 0x60 (native-ufs-probe=7). SMMUv2 layout: sCR0 0x0,
// IDR0 0x20, sGFSR 0x48, SMR(n) 0x800+4n, S2CR(n) 0xc00+4n. Nothing is written.
void NativeUfs::inspectSmmu (void)
{
  OSSharedPtr<IOMemoryMap> map;
  uintptr_t smmu = mapPhys (0x15000000ULL, 0x1000, map);
  if (!smmu) {
    panic ("NATIVE_UFS smmu: map failed");
  }
  uint32_t scr0 = read32 (smmu, 0x00), idr0 = read32 (smmu, 0x20), idr1 = read32 (smmu, 0x24);
  uint32_t gfsr = read32 (smmu, 0x48);
  unsigned count = idr0 & 0xff;
  if (count > 128) {
    count = 128;
  }
  unsigned match = 0xffff, valid = 0, typeCount[4] = { 0, 0, 0, 0 };
  uint32_t matchSmr = 0, matchS2cr = 0;
  for (unsigned index = 0; index < count; index++) {
    uint32_t smr = read32 (smmu, 0x800 + 4 * index);
    uint32_t s2cr = read32 (smmu, 0xc00 + 4 * index);
    if (smr & 0x80000000U) {
      valid++;
      typeCount[(s2cr >> 16) & 3]++;
      uint32_t mask = (smr >> 16) & 0x7fff;
      if (match == 0xffff && (((smr ^ 0x60U) & 0x7fffU) & ~mask) == 0) {
        match = index;
        matchSmr = smr;
        matchS2cr = s2cr;
      }
    }
  }
  panic ("NATIVE_UFS smmu\n"
         "scr0=%08x idr0=%08x idr1=%08x gfsr=%08x\n"
         "nsmr=%u valid=%u types t0=%u t1=%u t2=%u\n"
         "sid0x60 match=%x smr=%08x s2cr=%08x",
         scr0, idr0, idr1, gfsr, count, valid, typeCount[0], typeCount[1], typeCount[2],
         match, matchSmr, matchS2cr);
}

// Read-only context-bank survey (native-ufs-probe=8): CBAR/CBA2R in gr1 and SCTLR/TTBR0 in the
// context banks, to find a bank the hypervisor leaves to us. Nothing is written.
void NativeUfs::inspectContextBanks (void)
{
  OSSharedPtr<IOMemoryMap> map;
  uintptr_t smmu = mapPhys (0x15000000ULL, 0xd0000, map);
  if (!smmu) {
    panic ("NATIVE_UFS cb: map failed");
  }
  uint32_t idr1 = read32 (smmu, 0x24);
  unsigned numCb = idr1 & 0xff;
  unsigned globalPages = 1U << (((idr1 >> 28) & 7) + 1);
  if (globalPages > 128 || numCb > 128 || (globalPages + numCb) * 0x1000 > 0xd0000) {
    panic ("NATIVE_UFS cb: unexpected geometry idr1=%08x", idr1);
  }
  unsigned cbarZero = 0, sctlrZero = 0, mSet = 0, bothZero = 0;
  uint32_t firstZero = 0xffff;
  for (unsigned index = 0; index < numCb; index++) {
    uint32_t cbar = read32 (smmu, 0x1000 + 4 * index);
    uint32_t sctlr = read32 (smmu + (globalPages + index) * 0x1000, 0x0);
    cbarZero += cbar == 0;
    sctlrZero += sctlr == 0;
    mSet += (sctlr & 1) != 0;
    if (cbar == 0 && sctlr == 0) {
      bothZero++;
      if (firstZero == 0xffff) {
        firstZero = index;
      }
    }
  }
  uintptr_t cb0 = smmu + globalPages * 0x1000, cb1 = cb0 + 0x1000, cbLast = cb0 + (numCb - 1) * 0x1000;
  panic ("NATIVE_UFS cb survey\n"
         "ncb=%u pages=%u cbar0=%u sctlr0=%u msset=%u both0=%u first0=%x\n"
         "cbar[0]=%08x cbar[1]=%08x cbar[%u]=%08x\n"
         "sctlr[0]=%08x sctlr[1]=%08x sctlr[last]=%08x\n"
         "cba2r[0]=%08x cba2r[1]=%08x",
         numCb, globalPages, cbarZero, sctlrZero, mSet, bothZero, firstZero,
         read32 (smmu, 0x1000), read32 (smmu, 0x1004), numCb - 1, read32 (smmu, 0x1000 + 4 * (numCb - 1)),
         read32 (cb0, 0), read32 (cb1, 0), read32 (cbLast, 0),
         read32 (smmu, 0x1800), read32 (smmu, 0x1804));
}

// ======================================================================================
// Root media: the live controller as a read-only block device.
//
// One shared host (a single UTP request slot, polled; interrupts stay masked) serves every
// block device. The DMA region is ordinary cached, physically contiguous kernel memory with
// explicit cache maintenance around each command (the stream is mapped through the reserved
// apps_smmu bypass context bank by smmuBypassStream, so physical addresses are used as-is).
// Nothing here writes to the storage: only INQUIRY-class and READ(10) commands are built, plus
// the single START STOP UNIT that wakes the device from the power-down the firmware left.
// ======================================================================================
namespace {
#include "RootTransportLayout.h"

struct UfsHost {
  OSSharedPtr<IOMemoryMap> hcMap, smmuMap;
  uintptr_t hc;
  IOBufferMemoryDescriptor *dma;
  uint8_t *virt;
  uint64_t phys;
  uint32_t dmaBytes;
  IOLock *lock;
  bool ready;
  bool poisoned = false;
  uintptr_t smmu = 0, cb = 0;
};
UfsHost gHost = { OSSharedPtr<IOMemoryMap> (), OSSharedPtr<IOMemoryMap> (), 0, nullptr, nullptr, 0, 0, nullptr, false };
extern "C" volatile uint32_t native_ufs_slots = 0;

static IOReturn recordTransport (IOReturn result, uint32_t ocs)
{
  gRootDiagnostic.result = static_cast<uint32_t> (result);
  gRootDiagnostic.ocs = ocs;
  if (result != kIOReturnSuccess && gRootDiagnosticEnabled) {
    // Read only the already mapped HC's status/registers used by this driver.
    gRootDiagnostic.hcs = read32 (gHost.hc, 0x30);
    gRootDiagnostic.hce = read32 (gHost.hc, 0x34);
    gRootDiagnostic.doorbell = read32 (gHost.hc, 0x58);
    gRootDiagnostic.interrupt = read32 (gHost.hc, 0x20);
    gRootDiagnostic.list = uint64_t (read32 (gHost.hc, 0x50)) |
                          (uint64_t (read32 (gHost.hc, 0x54)) << 32);
    gRootDiagnostic.runStop = read32 (gHost.hc, 0x60);
    gRootDiagnostic.ahit = read32 (gHost.hc, 0x18);
    for (unsigned i = 0; i < 5; ++i) gRootDiagnostic.uic[i] = read32 (gHost.hc, 0x38 + 4 * i);
    if (gHost.smmu && gHost.cb) {
      gRootDiagnostic.gfsr = read32 (gHost.smmu, 0x48);
      gRootDiagnostic.gsyn = read32 (gHost.smmu, 0x54);
      gRootDiagnostic.fsr = read32 (gHost.cb, 0x58);
      gRootDiagnostic.fsyn = read32 (gHost.cb, 0x68);
      gRootDiagnostic.far = uint64_t (read32 (gHost.cb, 0x60)) |
                            (uint64_t (read32 (gHost.cb, 0x64)) << 32);
    }
  }
  return result;
}

static void cacheCivac (const void *start, size_t length)
{
  uintptr_t address = reinterpret_cast<uintptr_t> (start) & ~uintptr_t (63);
  uintptr_t end = reinterpret_cast<uintptr_t> (start) + length;
  for (; address < end; address += 64) {
    __asm__ volatile ("dc civac, %0" :: "r" (address) : "memory");
  }
  __asm__ volatile ("dsb sy" ::: "memory");
}

// Clean only (not invalidate): for write buffers so another core's concurrent read/cache stays intact.
static void cacheClean (const void *start, size_t length)
{
  uintptr_t address = reinterpret_cast<uintptr_t> (start) & ~uintptr_t (63);
  uintptr_t end = reinterpret_cast<uintptr_t> (start) + length;
  for (; address < end; address += 64) {
    __asm__ volatile ("dc cvac, %0" :: "r" (address) : "memory");
  }
  __asm__ volatile ("dsb sy" ::: "memory");
}

static inline void ufsCoherentRelease (void) { __asm__ volatile ("dsb ishst" ::: "memory"); }
static inline void ufsCoherentAcquire (void) { __asm__ volatile ("dsb ish" ::: "memory"); }

// Device-owned cache lines must not be written back over DMA results. All
// callers use complete 64-byte lines from the dedicated page-aligned buffer.
static void cacheInvalidate (const void *start, size_t length)
{
  __asm__ volatile ("dsb sy" ::: "memory");
  uintptr_t address = reinterpret_cast<uintptr_t> (start);
  for (uintptr_t end = address + length; address < end; address += 64) {
    __asm__ volatile ("dc ivac, %0" :: "r" (address) : "memory");
  }
  __asm__ volatile ("dsb sy" ::: "memory");
}

static void hostWrite (unsigned offset, uint32_t value)
{
  __asm__ volatile ("dsb sy" ::: "memory");
  write32 (gHost.hc, offset, value);
  __asm__ volatile ("dsb sy" ::: "memory");
}

#include "RootQueue.h"

// Completion interrupt and zero-copy hooks of RootCommands.h; defined right after it.
static uint32_t hostCompletionCount (unsigned slot);
static bool hostInterruptMode (void);
static void hostWaitCompletion (unsigned slot, uint32_t seen, uint64_t started);
static void hostWaitDone (uint64_t started);
static uint64_t hostDmaAddress (const void *va);
#include "RootCommands.h"

// ---- Completion interrupt (GIC SPI 265 = INTID 297, level-high, UTRCE bit 0) --------------------------------------
extern "C" IOReturn armcpu_spi_attach (uint32_t, bool, void (*) (void *), void *, uint32_t *, uint64_t *) __attribute__((weak_import));
extern "C" IOReturn armcpu_spi_mask (uint32_t, bool) __attribute__((weak_import));
constexpr uint32_t kUfsIrq = 265 + 32;
static volatile uint32_t gIrqCount = 0;
static bool gIrqMode = false;
extern "C" volatile uint64_t native_ufs_irq_sleeps = 0, native_ufs_irqs = 0;
extern "C" volatile uint32_t native_ufs_irq_mode = 0;

static uint32_t hostCompletionCount (unsigned slot) { return __atomic_load_n (&gSlotGen[slot], __ATOMIC_ACQUIRE); }
static bool hostInterruptMode (void) { return gIrqMode && !gHostPanic; }
static uint64_t gSpinTicks = 0;
static uint32_t gSpinTicksUs = ~0U;
static uint32_t gWaitMode = kUfsWaitSpin;   // boot-arg native-ufs-wait (CompletionWait.h)
static volatile uint64_t gWaitPauses = 0, gWaitPauseTicks = 0, gIrqWakes = 0, gIrqWakeTicks = 0, gIrqWakeMaxTicks = 0, gIrqTimeouts = 0;
static volatile uint64_t gWaitYields = 0, gWaitRange[kUfsWaitRanges] = {};
struct alignas (64) UfsSlotSpin { volatile uint64_t pauses, ticks; };
static UfsSlotSpin gSlotSpin[kSlots];
static volatile uint64_t gSlotDoneAt[kSlots] = {};

static void hostWaitCompletion (unsigned slot, uint32_t seen, uint64_t started)
{
  const uint32_t spinUs = *static_cast<volatile uint32_t *> (&gSpinUs);
  if (spinUs != gSpinTicksUs) { nanoseconds_to_absolutetime (uint64_t (spinUs) * 1000, &gSpinTicks); gSpinTicksUs = spinUs; }
  const uint64_t now = mach_absolute_time ();
  const bool canBlock = preemption_enabled ();
  const bool preemptPending = canBlock && (*ast_pending () & AST_PREEMPTION) != 0;
  const uint64_t effSpin = ufsAdaptiveSpinTicks (gSpinTicks, __atomic_load_n (&gSlotsBusy, __ATOMIC_RELAXED));
  const UfsWaitStep step = ufsWaitStep (gWaitMode, hostInterruptMode (), canBlock, preemptPending, now - started, effSpin);
  if (step == UfsWaitStep::Spin) {
    __builtin_arm_wfe ();
    UfsSlotSpin &spin = gSlotSpin[slot];
    spin.pauses = spin.pauses + 1;
    spin.ticks = spin.ticks + (mach_absolute_time () - now);
    return;
  }
  if (step == UfsWaitStep::Pause) {
    IODelay (2);
    __atomic_fetch_add (&gWaitPauses, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add (&gWaitPauseTicks, mach_absolute_time () - now, __ATOMIC_RELAXED);
    return;
  }
  if (preemptPending && gWaitMode == kUfsWaitSpin && now - started < gSpinTicks) __atomic_fetch_add (&gWaitYields, 1, __ATOMIC_RELAXED);
  __atomic_store_n (&gSlotDoneAt[slot], 0, __ATOMIC_RELAXED);
  assert_wait_timeout ((event_t) (uintptr_t) &gSlotGen[slot], THREAD_UNINT, 1000, NSEC_PER_USEC);
  if (hostCompletionCount (slot) != seen) {
    clear_wait (current_thread (), THREAD_AWAKENED);
    return;
  }
  __atomic_fetch_add (&native_ufs_irq_sleeps, 1, __ATOMIC_RELAXED);
  thread_block (THREAD_CONTINUE_NULL);
  if (hostCompletionCount (slot) == seen) {
    __atomic_fetch_add (&gIrqTimeouts, 1, __ATOMIC_RELAXED);
    return;
  }
  const uint64_t done = __atomic_load_n (&gSlotDoneAt[slot], __ATOMIC_RELAXED), woke = mach_absolute_time ();
  if (!done) return;
  const uint64_t late = woke > done ? woke - done : 0;
  __atomic_fetch_add (&gIrqWakes, 1, __ATOMIC_RELAXED);
  __atomic_fetch_add (&gIrqWakeTicks, late, __ATOMIC_RELAXED);
  uint64_t longest = __atomic_load_n (&gIrqWakeMaxTicks, __ATOMIC_RELAXED);
  while (late > longest && !__atomic_compare_exchange_n (&gIrqWakeMaxTicks, &longest, late, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) { }
}

static void hostWaitDone (uint64_t started)
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds (mach_absolute_time () - started, &ns);
  __atomic_fetch_add (&gWaitRange[ufsWaitRange (ns / 1000)], 1, __ATOMIC_RELAXED);
}

static void hostInterrupt (void *)
{
  if (read32 (gHost.hc, 0x20) & 1) {
    write32 (gHost.hc, 0x20, 1);
    __asm__ volatile ("dsb sy" ::: "memory");
  }
  __atomic_add_fetch (&gIrqCount, 1, __ATOMIC_RELEASE);
  __atomic_fetch_add (&native_ufs_irqs, 1, __ATOMIC_RELAXED);
  uint32_t done = __atomic_load_n (&gOutstanding, __ATOMIC_ACQUIRE) & ~read32 (gHost.hc, 0x58);
  const uint64_t now = done ? mach_absolute_time () : 0;
  while (done) {
    const unsigned entry = static_cast<unsigned> (__builtin_ctz (done));
    done &= done - 1;
    const int slot = gEntrySlot[entry];
    if (slot < 0) continue;
    uint64_t clear = 0;
    __atomic_compare_exchange_n (&gSlotDoneAt[slot], &clear, now, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
    __atomic_add_fetch (&gSlotGen[slot], 1, __ATOMIC_RELEASE);
    thread_wakeup ((event_t) (uintptr_t) &gSlotGen[slot]);
  }
  __asm__ volatile ("sev" ::: "memory");
}

// Zero copy (RootCommands.h): kernel page physical address reachable by the storage stream (gDmaLimit).
static uint64_t gDmaLimit = 0;
static uint64_t hostDmaAddress (const void *va)
{
  const uint64_t address = ml_vtophys (reinterpret_cast<vm_offset_t> (va));
  return address && address < gDmaLimit && gDmaLimit - address >= 4096 ? address : 0;
}
extern "C" void native_ufs_set_zero_copy (int on) { gZeroCopy = on != 0; }
extern "C" void native_ufs_set_spin (uint32_t us) { gSpinUs = us; }

// Stage-1 36-bit 1 GiB WB-IS identity map + 3-round read-only LBA 1 silicon data-path coherence probe.
// gUfsCoherentProbed: 0=not run, 1=proven coherent, -1=ref/alloc fail, -2=disabled, -3=stage1/ATOS fail, -4=snoop mismatch.
static volatile int32_t gUfsCoherentProbed = 0;
static uint32_t gUfsSmmuBank = 0xffffffffU;
static IOBufferMemoryDescriptor *gUfsSmmuTable = nullptr;

static bool ufsAtosCheck (uintptr_t cb, uint64_t pa)
{
  const uint64_t page = pa & ~0xfffULL;
  write32 (cb, 0x800, static_cast<uint32_t> (page));
  write32 (cb, 0x804, static_cast<uint32_t> (page >> 32));
  __asm__ volatile ("dsb sy" ::: "memory");
  uint32_t spin = 0;
  while ((read32 (cb, 0x8f0) & 1U) && ++spin < 100000U) { }
  if (spin >= 100000U) return false;
  const uint32_t parLo = read32 (cb, 0x50), parHi = read32 (cb, 0x54);
  if (parLo & 1U) return false;
  const uint64_t out = ((static_cast<uint64_t> (parHi) << 32) | parLo) & 0x0000fffffffff000ULL;
  return out == page;
}

static void ufsSmmuRollbackBypass (uintptr_t cb)
{
  write32 (cb, 0x0, 0);
  __asm__ volatile ("dsb sy; isb" ::: "memory");
  const uint32_t fsr = read32 (cb, 0x58);
  if (fsr & (1U << 30)) write32 (cb, 0x8, 1U);
  if (fsr & kUfsSmmuFaults) write32 (cb, 0x58, fsr);
  write32 (cb, 0x618, 0);
  write32 (cb, 0x7f0, 0);
  __asm__ volatile ("dsb sy; isb" ::: "memory");
  for (unsigned spin = 0; spin < 100000U && (read32 (cb, 0x7f4) & 1U); ++spin) { }
}

static bool enableUfsStage1Coherent (uint64_t probePhys)
{
  if (!gHost.smmu || !gHost.cb || gUfsSmmuBank == 0xffffffffU) return false;
  const uintptr_t smmu = gHost.smmu, cb = gHost.cb;
  const uint32_t idr0 = read32 (smmu, 0x20), idr2 = read32 (smmu, 0x28);
  uint32_t tcr2 = 0;
  if (!ufsSmmuSupports36BitStage1 (idr0, idr2, &tcr2)) return false;
  IOBufferMemoryDescriptor *tbl = IOBufferMemoryDescriptor::inTaskWithOptions (
    kernel_task, static_cast<IOOptionBits> (kIODirectionInOut) | static_cast<IOOptionBits> (kIOMemoryPhysicallyContiguous) |
    static_cast<IOOptionBits> (kIOMemoryMapperNone), 4096, 4096);
  if (!tbl) return false;
  uint64_t *l1 = static_cast<uint64_t *> (tbl->getBytesNoCopy ());
  IOByteCount segLen = 0;
  const uint64_t tblPa = tbl->getPhysicalSegment (0, &segLen, kIOMemoryMapperNone);
  if (!l1 || !tblPa || (tblPa & 4095) || segLen < 4096 || tblPa >= (1ULL << 36)) {
    tbl->release ();
    return false;
  }
  ufsSmmuFillIdentityL1 (l1, tblPa);
  cacheCivac (l1, 4096);

  write32 (cb, 0x0, 0);
  __asm__ volatile ("dsb sy; isb" ::: "memory");
  write32 (cb, 0x20, static_cast<uint32_t> (tblPa));
  write32 (cb, 0x24, static_cast<uint32_t> (tblPa >> 32));
  write32 (cb, 0x10, tcr2);
  write32 (cb, 0x30, kUfsSmmuTcr36);
  write32 (cb, 0x38, kUfsSmmuMairWb);
  write32 (cb, 0x618, 0);
  write32 (cb, 0x7f0, 0);
  __asm__ volatile ("dsb sy; isb" ::: "memory");
  bool tlbOk = false;
  for (unsigned spin = 0; spin < 100000U; ++spin) {
    if (!(read32 (cb, 0x7f4) & 1U)) { tlbOk = true; break; }
  }
  const uint32_t fsrPre = read32 (cb, 0x58);
  if (fsrPre & kUfsSmmuFaults) write32 (cb, 0x58, fsrPre);
  if (!tlbOk || read32 (cb, 0x20) != static_cast<uint32_t> (tblPa) || read32 (cb, 0x30) != kUfsSmmuTcr36) {
    ufsSmmuRollbackBypass (cb);
    tbl->release ();
    return false;
  }
  write32 (cb, 0x0, kUfsSmmuSctlrOn);
  __asm__ volatile ("dsb sy; isb" ::: "memory");

  bool ok = (read32 (cb, 0x58) & kUfsSmmuFaults) == 0;
  if (ok && !(idr0 & (1U << 26))) {
    ok = ufsAtosCheck (cb, 0xd0000000ULL) &&
         ufsAtosCheck (cb, gHost.phys) &&
         ufsAtosCheck (cb, probePhys) &&
         ((read32 (cb, 0x58) & kUfsSmmuFaults) == 0);
  }
  if (!ok) {
    ufsSmmuRollbackBypass (cb);
    tbl->release ();
    return false;
  }
  gUfsSmmuTable = tbl;
  return true;
}

static void probeUfsCoherence (void)
{
  uint32_t wanted = 1;
  if (PE_parse_boot_argn ("native-ufs-coherent", &wanted, sizeof (wanted)) && wanted == 0) {
    gUfsCoherent = false;
    gUfsCoherentProbed = -2;
    return;
  }
  if (!gHost.ready || !gZeroCopy) return;
  uint8_t *ref = static_cast<uint8_t *> (IOMalloc (4096));
  if (!ref) return;
  if (hostRead4k (0, 1, 1, ref) != kIOReturnSuccess || memcmp (ref, "EFI PART", 8) != 0) {
    IOFree (ref, 4096);
    gUfsCoherentProbed = -1;
    return;
  }
  IOBufferMemoryDescriptor *dma = IOBufferMemoryDescriptor::inTaskWithOptions (
    kernel_task, static_cast<IOOptionBits> (kIODirectionInOut) | static_cast<IOOptionBits> (kIOMemoryPhysicallyContiguous) |
    static_cast<IOOptionBits> (kIOMemoryMapperNone), 4096, 4096);
  if (!dma) {
    IOFree (ref, 4096);
    gUfsCoherentProbed = -1;
    return;
  }
  uint8_t *probe = static_cast<uint8_t *> (dma->getBytesNoCopy ());
  IOByteCount segLen = 0;
  const uint64_t phys = dma->getPhysicalSegment (0, &segLen, kIOMemoryMapperNone);
  bool ok = (probe && phys && !(phys & 4095) && segLen >= 4096 && phys < gDmaLimit);
  bool stage1Enabled = false;
  if (ok) {
    stage1Enabled = enableUfsStage1Coherent (phys);
    if (!stage1Enabled) {
      gUfsCoherent = false;
      gUfsCoherentProbed = -3;
      dma->release ();
      IOFree (ref, 4096);
      return;
    }
  }
  const uint8_t fills[3] = { 0x5A, 0xA5, 0x3C };
  gUfsCoherent = true;
  for (unsigned r = 0; ok && r < 3; ++r) {
    memset (probe, fills[r], 4096);
    ufsCoherentRelease ();
    const UfsPrd prd = { phys, 4096U };
    bool pooled = false;
    const UfsSlot slot = hostSlotTake (&pooled);
    const uint8_t cdb[10] = { 0x28, 0, 0, 0, 0, 1, 0, 0, 1, 0 };
    uint32_t scsi = 0;
    const IOReturn st = hostScsiDir (slot, 0, cdb, 10, 2U, 4096U, 1000000U, &scsi, &prd, 1U, probe);
    hostSlotGive (slot, pooled);
    const bool fsrClean = (read32 (gHost.cb, 0x58) & kUfsSmmuFaults) == 0;
    if (st != kIOReturnSuccess || scsi != 0 || !fsrClean || memcmp (probe, ref, 4096) != 0) ok = false;
  }
  if (!ok && probe) cacheCivac (probe, 4096);
  gUfsCoherent = ok && !gHost.poisoned;
  if (!gUfsCoherent && stage1Enabled) {
    ufsSmmuRollbackBypass (gHost.cb);
    if (gUfsSmmuTable) { gUfsSmmuTable->release (); gUfsSmmuTable = nullptr; }
  }
  gUfsCoherentProbed = gUfsCoherent ? 1 : -4;
  dma->release ();
  IOFree (ref, 4096);
}

static void hostEnableInterrupt (void)
{
  if (gIrqMode || !&armcpu_spi_attach || !&armcpu_spi_mask) return;
  uint32_t mode = kUfsWaitSpin, spinUs = 0;
  if (PE_parse_boot_argn ("native-ufs-wait", &mode, sizeof (mode)) && mode <= kUfsWaitSleep) gWaitMode = mode;
  if (PE_parse_boot_argn ("native-ufs-spin-us", &spinUs, sizeof (spinUs))) gSpinUs = spinUs;
  if (armcpu_spi_attach (kUfsIrq, false, hostInterrupt, nullptr, nullptr, nullptr) != kIOReturnSuccess) return;
  hostWrite (0x24, 1);                      // UTRCE only
  if (armcpu_spi_mask (kUfsIrq, false) != kIOReturnSuccess) { hostWrite (0x24, 0); return; }
  gIrqMode = true;
  native_ufs_irq_mode = 1;
}

// DME_GET through UIC command registers (UFSHCI 5.6); read-only UniPro attribute query.
static int hostDmeGet (uint32_t attribute, uint32_t selector, uint32_t *value)
{
  if (!gHost.ready || !value || gHostPanic) return 0;
  IOLockLock (gHost.lock);
  int ok = 0;
  *value = 0xffffffffU;
  if (hostWaitRegister (0x30, 1U << 3, 1U << 3)) {
    hostWrite (0x20, 1U << 10);                       // clear stale UIC completion
    hostWrite (0x94, (attribute << 16) | (selector & 0xffff));
    hostWrite (0x98, 0);
    hostWrite (0x9c, 0);
    hostWrite (0x90, 0x01);                           // DME_GET
    if (hostWaitRegister (0x20, 1U << 10, 1U << 10)) {
      const uint32_t code = read32 (gHost.hc, 0x98) & 0xff;
      if (!code) { *value = read32 (gHost.hc, 0x9c); ok = 1; }
      else *value = 0xffff0000U | code;
      hostWrite (0x20, 1U << 10);
    }
  }
  IOLockUnlock (gHost.lock);
  return ok;
}

// Dedicated write-combined UTRL page + Region B for all 32 concurrent UTP command slots.
static OSSharedPtr<IOMemoryMap> gListMap;
static IOBufferMemoryDescriptor *gListDma, *gRegionB;
extern "C" volatile uint32_t native_ufs_list_mode = 0;   // 0 list in region A (entry 2s), 1 own WC page, 2 also region B
static bool hostReachable (uint64_t phys, uint64_t bytes, bool wide)
{
  if (!wide && phys + bytes > 0x100000000ULL) return false;
  if (!gHost.smmu) return false;
  const uint32_t idr2 = read32 (gHost.smmu, 0x28);
  for (unsigned shift = 0; shift <= 8; shift += 4) {
    const unsigned bits = ufsSmmuAddressBits ((idr2 >> shift) & 15);
    if (!bits || phys >= (1ULL << bits) || bytes > (1ULL << bits) - phys) return false;
  }
  return true;
}
static IOBufferMemoryDescriptor *hostContiguous (uint32_t bytes, IOOptionBits cache, bool wide, uint8_t **virt, uint64_t *phys)
{
  IOBufferMemoryDescriptor *dma = IOBufferMemoryDescriptor::inTaskWithOptions (
    kernel_task, static_cast<IOOptionBits> (kIODirectionInOut) | static_cast<IOOptionBits> (kIOMemoryPhysicallyContiguous) |
    static_cast<IOOptionBits> (kIOMemoryMapperNone) | cache, bytes, 4096);
  if (!dma) return nullptr;
  IOByteCount contiguous = 0;
  *virt = static_cast<uint8_t *> (dma->getBytesNoCopy ());
  *phys = dma->getPhysicalSegment (0, &contiguous, kIOMemoryMapperNone);
  if (!*virt || !*phys || (*phys & 4095) || contiguous < bytes || !hostReachable (*phys, bytes, wide)) {
    dma->release ();
    return nullptr;
  }
  bzero (*virt, bytes);
  cacheCivac (*virt, bytes);
  return dma;
}
static void hostSlotsUpgrade (unsigned regionSlots, unsigned entries, bool wide)
{
  if (gListDma || regionSlots < 2 || entries < regionSlots) return;
  uint8_t *cached = nullptr; uint64_t listPhys = 0;
  IOBufferMemoryDescriptor *list = hostContiguous (4096, kIOMapWriteCombineCache, wide, &cached, &listPhys);
  if (!list) return;
  OSSharedPtr<IOMemoryMap> map (list->createMappingInTask (kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache), OSNoRetain);
  uint8_t *listVirt = map ? reinterpret_cast<uint8_t *> (map->getVirtualAddress ()) : nullptr;
  if (!listVirt) { list->release (); return; }
  for (unsigned i = 0; i < 4096; ++i) listVirt[i] = 0;
  __asm__ volatile ("dsb sy" ::: "memory");
  gListDma = list; gListMap = map; gUtrlPhys = listPhys;
  for (unsigned e = 0; e < 32; ++e) gEntrySlot[e] = -1;
  for (unsigned s = 0; s < regionSlots; ++s)
    hostSlotGeometry (s, listVirt + 32 * s, s, gHost.virt + ufsSlotUcdOffset (s), gHost.phys + ufsSlotUcdOffset (s),
                      gHost.virt + ufsSlotDataOffset (s), gHost.phys + ufsSlotDataOffset (s));
  gListUncached = true;
  unsigned total = regionSlots;
  native_ufs_list_mode = 1;
  uint8_t *b = nullptr; uint64_t bPhys = 0;
  if (regionSlots == kRegionSlots && entries >= kSlots && (gRegionB = hostContiguous (kRegionBBytes, 0, wide, &b, &bPhys))) {
    for (unsigned k = 0; k < kRegionSlots; ++k)
      hostSlotGeometry (kRegionSlots + k, listVirt + 32 * (kRegionSlots + k), kRegionSlots + k, b + k * kUcdStride,
                        bPhys + k * kUcdStride, b + kRegionBDataOffset + k * kDataMax, bPhys + kRegionBDataOffset + k * kDataMax);
    total = kSlots;
    native_ufs_list_mode = 2;
  }
  hostSlotsInit (total, gHost.lock);
  native_ufs_slots = gSlotCount;
}

// Bring the live controller up for reading: map, SMMU pass-through for the UFS stream, take over
// the request list, wake the device from UFS-PowerDown and wait for LUN 0 to be ready.
// `why` receives a short reason on failure.
static bool hostBringUp (const char **why)
{
  if (gHost.poisoned) {
    *why = "transport quarantined";
    return false;
  }
  if (gHost.ready) {
    return true;
  }
  gRootDiagnostic.stage = "controller map";
  gHost.hc = mapPhys (UFS_HC_BASE, UFS_HC_SIZE, gHost.hcMap);
  if (!gHost.hc) {
    *why = "controller map";
    return false;
  }
  if (gRootDiagnosticEnabled) {
    gRootDiagnostic.cap = read32 (gHost.hc, 0x00);
    gRootDiagnostic.version = read32 (gHost.hc, 0x08);
    gRootDiagnostic.hcs = read32 (gHost.hc, 0x30);
    gRootDiagnostic.hce = read32 (gHost.hc, 0x34);
  }
  gRootDiagnostic.stage = "DMA allocation";
  const bool wide = (read32 (gHost.hc, 0) & 0x01000000) != 0;
  const unsigned entries = (read32 (gHost.hc, 0) & 0x1f) + 1;
  unsigned slots = (entries + 1) / 2 < kRegionSlots ? (entries + 1) / 2 : kRegionSlots;
  gHost.lock = IOLockAlloc ();
  const uint32_t sizes[3] = { uint32_t (kDmaBytes), uint32_t (kDmaBytesEightSlots), uint32_t (kDmaBytesOneSlot) };
  const unsigned counts[3] = { kRegionSlots, 8, 1 };
  for (unsigned attempt = 0; attempt < 3 && !gHost.virt; ++attempt) {
    const uint32_t bytes = sizes[attempt];
    if (counts[attempt] > slots && counts[attempt] > 1) continue;
    IOBufferMemoryDescriptor *dma = IOBufferMemoryDescriptor::inTaskWithOptions (
      kernel_task, static_cast<IOOptionBits> (kIODirectionInOut) | static_cast<IOOptionBits> (kIOMemoryPhysicallyContiguous) |
      static_cast<IOOptionBits> (kIOMemoryMapperNone),
      bytes, 4096);
    if (!dma) continue;
    uint8_t *virt = static_cast<uint8_t *> (dma->getBytesNoCopy ());
    IOByteCount contiguous = 0;
    uint64_t phys = dma->getPhysicalSegment (0, &contiguous, kIOMemoryMapperNone);
    gRootDiagnostic.dma = phys;
    gRootDiagnostic.contiguous = contiguous;
    if (!virt || !phys || (phys & 4095) || contiguous < bytes || (!wide && phys + bytes > 0x100000000ULL)) {
      dma->release ();
      continue;
    }
    gHost.dma = dma; gHost.virt = virt; gHost.phys = phys; gHost.dmaBytes = bytes;
  }
  if (!gHost.virt || !gHost.lock) {
    *why = !gHost.lock ? "dma buffer" : "DMA address/contiguity";
    return false;
  }
  const unsigned regionSlots = gHost.dmaBytes == kDmaBytes ? slots : gHost.dmaBytes == kDmaBytesEightSlots ? (slots < 8 ? slots : 8) : 1;
  hostSlotGeometryRegionA (regionSlots);
  hostSlotsInit (regionSlots, gHost.lock);
  native_ufs_slots = gSlotCount;
  bzero (gHost.virt, gHost.dmaBytes);
  cacheCivac (gHost.virt, gHost.dmaBytes);
  uint32_t report[3] = { 0, 0, 0 };
  gRootDiagnostic.stage = "SMMU and request list";
  if (!hostStopQueue (why)) return false;
  smmuBypassStream (0x60, gHost.smmuMap, report, gHost.phys, gHost.dmaBytes);
  gHost.smmu = gHost.smmuMap->getVirtualAddress ();
  dpuProbeAndEnable (gHost.smmu);
  uint32_t idr1 = read32 (gHost.smmu, 0x24);
  gUfsSmmuBank = report[0] >> 16;
  gHost.cb = gHost.smmu + ((1U << (((idr1 >> 28) & 7) + 1)) + gUfsSmmuBank) * 4096;
  if (gRootDiagnosticEnabled) {
    gRootDiagnostic.gfsrBefore = read32 (gHost.smmu, 0x48);
    gRootDiagnostic.fsrBefore = read32 (gHost.cb, 0x58);
    gRootDiagnostic.smmuId2 = read32 (gHost.smmu, 0x28);
    gRootDiagnostic.cba2r = read32 (gHost.smmu, 0x1800 + 4 * gUfsSmmuBank);
  }
  {
    uint64_t limit = wide ? ~0ULL : 0x100000000ULL;
    const uint32_t idr2 = gHost.smmu ? read32 (gHost.smmu, 0x28) : 0;
    for (unsigned shift = 0; shift <= 8; shift += 4) {
      const unsigned bits = ufsSmmuAddressBits ((idr2 >> shift) & 15);
      const uint64_t width = bits ? (bits >= 64 ? ~0ULL : 1ULL << bits) : 0;
      if (width < limit) limit = width;
    }
    gDmaLimit = limit;
  }
  hostSlotsUpgrade (regionSlots, entries, wide);
  if (!hostStartQueue (why)) return false;
  gRootDiagnostic.stage = "NOP OUT";
  // NOP OUT proves the transport before touching the SCSI layer.
  if (hostNop () != kIOReturnSuccess) {
    gHost.ready = false;
    *why = "NOP OUT";
    return false;
  }
  uint32_t power = 0;
  gRootDiagnostic.stage = "power mode query";
  if (hostQueryRead (0x03, 0x02, &power) != kIOReturnSuccess) {
    gHost.ready = false;
    *why = "power mode query";
    return false;
  }
  gRootDiagnostic.power = power;
  if ((power & 0xff) != 0x11) {
    gRootDiagnostic.stage = "device wake";
    // START STOP UNIT, power condition ACTIVE, to the UFS Device well-known LU (as Linux resumes).
    uint8_t ssu[6] = { 0x1b, 0, 0, 0, 0x10, 0 };
    uint32_t scsi = 0;
    if (hostScsi (0xd0, ssu, 6, false, 0, 500000, &scsi) != kIOReturnSuccess) {
      gHost.ready = false;
      *why = "wake (START STOP UNIT)";
      return false;
    }
    IOSleep (50);
  }
  gRootDiagnostic.stage = "LUN ready";
  for (unsigned attempt = 0; attempt < 20; attempt++) {
    uint8_t tur[6] = { 0, 0, 0, 0, 0, 0 };
    uint32_t scsi = 0;
    if (hostScsi (0, tur, 6, false, 0, 200000, &scsi) == kIOReturnSuccess) {
      gHost.ready = true;
      uint32_t txGear = 0, rxGear = 0, hsSeries = 0, txLanes = 0, rxLanes = 0, pwrMode = 0;
      (void) hostDmeGet (0x1568, 0, &txGear);
      (void) hostDmeGet (0x1587, 0, &rxGear);
      (void) hostDmeGet (0x156a, 0, &hsSeries);
      (void) hostDmeGet (0x1560, 0, &txLanes);
      (void) hostDmeGet (0x1580, 0, &rxLanes);
      (void) hostDmeGet (0x1571, 0, &pwrMode);
      probeUfsCoherence ();
      unsigned ah8On = 1u;
      PE_parse_boot_argn ("houji-ufs-ah8", &ah8On, sizeof (ah8On));
      const uint32_t ufsCap = read32 (gHost.hc, 0x00);
      const uint32_t oldAhit = read32 (gHost.hc, 0x18);
      if (ah8On && (ufsCap & (1U << 23))) {
        /* JEDEC UFSHCI Auto-Hibern8: TS=3 (1 ms), AH8ITV=15 -> 15 ms idle Hibern8 (Linux ufs-qcom). */
        hostWrite (0x18, (3U << 10) | 15U);
        const uint32_t newAhit = read32 (gHost.hc, 0x18);
        IOLog ("NativeUfs: Auto-Hibern8 enabled cap=%08x ahit=%08x->%08x\n", ufsCap, oldAhit, newAhit);
      } else {
        IOLog ("NativeUfs: Auto-Hibern8 skipped on=%u cap=%08x ahit=%08x\n", ah8On, ufsCap, oldAhit);
      }
      hostEnableInterrupt ();
      IOLog ("NativeUfs: ready slots=%u list=%u irq=%u wait=%u spin=%uus coh=%u/%d dma_lim=0x%llx gear=tx%u/rx%u/hs%u/lanes=%u,%u/pwr=0x%x\n",
             gSlotCount, native_ufs_list_mode, native_ufs_irq_mode, gWaitMode, gSpinUs,
             gUfsCoherent ? 1U : 0U, static_cast<int> (gUfsCoherentProbed),
             static_cast<unsigned long long> (gDmaLimit), txGear, rxGear, hsSeries, txLanes, rxLanes, pwrMode);
      return true;
    }
    if (gHost.poisoned) break;
    IOSleep (10);
  }
  gHost.ready = false;
  *why = "LUN 0 not ready";
  return false;
}
}

namespace {
static uint32_t be32w (const uint8_t *at)
{
  return (uint32_t (at[0]) << 24) | (uint32_t (at[1]) << 16) | (uint32_t (at[2]) << 8) | at[3];
}

#include "RootLayout.h"
#include "RootWindowRead.h"
#include "RootPublication.h"

}

// ---- Persistent Data store window (sheng-data-persist) ----------------------------------------------------------
// The only part of this driver that ever writes. The consumer (NativeRamBlock's overlay) asks for a window of the given
// size at the END of the userdata partition. Mode 1 (boot argument sheng-data-persist=1) only reads: it proves the window and
// lets the consumer inspect its header. Mode 2 additionally opens the write window. A window is refused unless it lies inside
// the partition, clear of the flashed root image plus a 4 MiB guard, and is at most a quarter of the partition.
namespace {
struct StoreGeometry {
  bool valid;
  uint64_t first, last, imageBytes, entriesLba;
  uint32_t headerCrc, entriesCrc, entryCount;
};
StoreGeometry gStoreGeometry;
uint64_t gStoreRegionFirst, gStoreRegionBlocks;
// The diagnostic log (sheng-log=1): always the last 32 MiB of userdata, so the Data store's place does not depend on logging.
constexpr uint64_t kLogReserveBlocks = 8192;
// The log's export region: the 256 MiB just below the log window (the render server's pipeline caches, kits/sheng BootLog.c). It is
// part of the log's write window, so the store ends below both.
constexpr uint64_t kExportBlocks = 65536;
uint64_t gLogRegionFirst, gLogRegionBlocks;
// The reserve at the end of userdata that the Data store stays clear of: the log and its export region sit inside it (sheng-log=1), the rest
// is unused. sheng-log-reserve=<MiB>, default 1024; 0 gives all the room to Data and is only accepted with the log off. The store's place
// depends on it, so an image keeps one value for its whole life (a different value moves the store: the old one is read as blank).
constexpr uint32_t kDefaultReserveMiB = 1024;
static uint64_t reserveBlocks (void)
{
  static int64_t cached = -1;
  if (cached < 0) {
    uint32_t mib = kDefaultReserveMiB;
    if (!PE_parse_boot_argn ("sheng-log-reserve", &mib, sizeof (mib)) || mib > 16384) mib = kDefaultReserveMiB;
    cached = static_cast<int64_t> (mib) * 256;   // 4096-byte blocks
  }
  return static_cast<uint64_t> (cached);
}

static unsigned storeMode (void)
{
  static int cached = -1;
  if (cached < 0) {
    uint32_t value = 0;
    if (!PE_parse_boot_argn ("sheng-data-persist", &value, sizeof (value)) || value > 2) value = 0;
    cached = static_cast<int> (value);
  }
  return static_cast<unsigned> (cached);
}
}

static bool houjiFirmwareReadsEnabled ()
{
  unsigned enabled = 0;
  return gStoreGeometry.valid && PE_parse_boot_argn ("houji-battery-mode", &enabled, sizeof (enabled)) && (enabled == 1 || enabled == 2);
}

#include "HoujiFirmwareUfs.inc"

extern "C" unsigned native_ufs_store_mode (void) { return storeMode (); }

// Returns 1 and the first absolute 4096-byte LBA of the window, 0 on refusal (reason in *why, may be null).
extern "C" int native_ufs_store_open (uint64_t blocks, uint64_t *firstLba, const char **why)
{
  const char *reason = "";
  int ok = 0;
  if (!storeMode ()) reason = "off";
  else if (!gStoreGeometry.valid || !gHost.ready) reason = "no root layout";
  else if (gStoreRegionBlocks) reason = "already open";
  else {
    uint64_t partition = gStoreGeometry.last - gStoreGeometry.first + 1;
    uint64_t imageBlocks = (gStoreGeometry.imageBytes + 4095) / 4096;
    const uint64_t reserve = reserveBlocks ();
    if (!blocks || reserve >= partition || blocks > partition - reserve) reason = "size";
    else if (partition - blocks - reserve < imageBlocks + 1024) reason = "overlaps the root image";
    else {
      // The reserve at the end of the partition belongs to the diagnostic log (its last 32 MiB, with the export region below them);
      // the store ends just below it.
      uint64_t first = gStoreGeometry.last + 1 - reserve - blocks;
      if (storeMode () == 2 && !hostStoreOpen (first, blocks)) reason = "window refused";
      else {
        gStoreRegionFirst = first;
        gStoreRegionBlocks = blocks;
        if (firstLba) *firstLba = first;
        ok = 1;
      }
    }
  }
  if (why) *why = reason;
  return ok;
}

// Store window commands, in mach_absolute_time ticks: count and time of reads, writes and cache flushes, and the longest single call.
extern "C" volatile uint64_t native_ufs_store_rd_ops = 0, native_ufs_store_rd_ticks = 0, native_ufs_store_wr_ops = 0,
                             native_ufs_store_wr_ticks = 0, native_ufs_store_sync_ops = 0, native_ufs_store_sync_ticks = 0,
                             native_ufs_store_max_ticks = 0;
static volatile uint32_t gStoreMaxKind = 0, gStoreMaxBlocks = 0;
static void storeAccount (volatile uint64_t *ops, volatile uint64_t *ticks, uint64_t t0, char kind, uint32_t blocks)
{
  const uint64_t spent = mach_absolute_time () - t0;
  __atomic_fetch_add (ops, 1, __ATOMIC_RELAXED);
  __atomic_fetch_add (ticks, spent, __ATOMIC_RELAXED);
  uint64_t seen = native_ufs_store_max_ticks;
  while (spent > seen) {
    if (!__atomic_compare_exchange_n (&native_ufs_store_max_ticks, &seen, spent, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) continue;
    __atomic_store_n (&gStoreMaxKind, static_cast<uint32_t> (kind), __ATOMIC_RELAXED);
    __atomic_store_n (&gStoreMaxBlocks, blocks, __ATOMIC_RELAXED);
    break;
  }
}

extern "C" int native_ufs_store_read (uint64_t rel, uint32_t blocks, void *dst)
{
  if (!gStoreRegionBlocks || !dst || !blocks || rel >= gStoreRegionBlocks || blocks > gStoreRegionBlocks - rel) return 0;
  const uint64_t t0 = mach_absolute_time ();
  const uint32_t asked = blocks;
  int ok = 1;
  while (blocks) {
    uint32_t chunk = blocks > kXferMax / 4096 ? static_cast<uint32_t> (kXferMax / 4096) : blocks;
    if (hostRead4k (0, gStoreRegionFirst + rel, chunk, dst) != kIOReturnSuccess) { ok = 0; break; }
    dst = static_cast<uint8_t *> (dst) + chunk * 4096ULL;
    rel += chunk;
    blocks -= chunk;
  }
  storeAccount (&native_ufs_store_rd_ops, &native_ufs_store_rd_ticks, t0, 'r', asked);
  return ok;
}

static int storeWrite (uint64_t rel, uint32_t blocks, const void *src, bool fua)
{
  if (storeMode () != 2 || !gStoreRegionBlocks || !src || !blocks || rel >= gStoreRegionBlocks ||
      blocks > gStoreRegionBlocks - rel) return 0;
  const uint64_t t0 = mach_absolute_time ();
  const uint32_t asked = blocks;
  int ok = 1;
  while (blocks) {
    uint32_t chunk = blocks > kXferMax / 4096 ? static_cast<uint32_t> (kXferMax / 4096) : blocks;
    if (hostWrite4k (0, gStoreRegionFirst + rel, chunk, src, fua) != kIOReturnSuccess) { ok = 0; break; }
    src = static_cast<const uint8_t *> (src) + chunk * 4096ULL;
    rel += chunk;
    blocks -= chunk;
  }
  storeAccount (&native_ufs_store_wr_ops, &native_ufs_store_wr_ticks, t0, 'w', asked);
  return ok;
}

extern "C" int native_ufs_store_write (uint64_t rel, uint32_t blocks, const void *src)
{
  return storeWrite (rel, blocks, src, true);
}

extern "C" int native_ufs_store_write_cached (uint64_t rel, uint32_t blocks, const void *src)
{
  return storeWrite (rel, blocks, src, false);
}

extern "C" int native_ufs_store_sync (void)
{
  if (storeMode () != 2 || !gStoreRegionBlocks) return 0;
  const uint64_t t0 = mach_absolute_time ();
  const int ok = hostSyncCache () == kIOReturnSuccess;
  storeAccount (&native_ufs_store_sync_ops, &native_ufs_store_sync_ticks, t0, 's', 0);
  return ok;
}

extern "C" int native_ufs_query_desc (uint8_t idn, uint8_t index, void *dst, uint32_t max_bytes, uint32_t *actual_bytes)
{
  return hostQueryReadDesc (idn, index, dst, max_bytes, actual_bytes) == kIOReturnSuccess ? 1 : 0;
}

extern "C" int native_ufs_rpmb_scsi (const uint8_t *cdb, uint32_t cdb_len, int direction, void *buf, uint32_t bytes, uint32_t *scsi_status)
{
  return hostRpmbScsi (cdb, cdb_len, direction < 0 ? 3U : static_cast<unsigned> (direction), buf, bytes, scsi_status) == kIOReturnSuccess ? 1 : 0;
}

extern "C" int native_ufs_dme_get (uint32_t attribute, uint32_t selector, uint32_t *value)
{
  return hostDmeGet (attribute, selector, value);
}

extern "C" void native_ufs_slot_stats (uint32_t *slots, uint32_t *peak, uint64_t *waits)
{
  *slots = gSlotCount; *peak = gSlotsPeak; *waits = gSlotWaits;
}

extern "C" int native_ufs_log_panic (void)
{
  gHostPanic = true;
  return gLogRegionBlocks != 0;
}

extern "C" void native_ufs_stats_text (char *out, size_t size);

// ---- Diagnostic log window (sheng-log=1) --------------------------------------------------------------------------
// The board's log writer (kits/sheng BootLog.c) gets the last kLogReserveBlocks of userdata and the kExportBlocks below them, refused
// unless the partition holds them clear of the flashed root image plus a 4 MiB guard. Off without the boot argument.
static unsigned logMode (void)
{
  static int cached = -1;
  if (cached < 0) {
    uint32_t value = 0;
    if (!PE_parse_boot_argn ("sheng-log", &value, sizeof (value)) || value > 1) value = 0;
    cached = static_cast<int> (value);
  }
  return static_cast<unsigned> (cached);
}

// Returns 1 with the window's first absolute LBA and size in 4096-byte blocks, 0 on refusal (reason in *why, may be null).
extern "C" int native_ufs_log_open (uint64_t *firstLba, uint64_t *blocks, const char **why)
{
  const char *reason = "";
  int ok = 0;
  if (!logMode ()) reason = "off";
  else if (!gStoreGeometry.valid || !gHost.ready) reason = "no root layout";
  else if (gLogRegionBlocks) reason = "already open";
  else {
    uint64_t partition = gStoreGeometry.last - gStoreGeometry.first + 1;
    uint64_t imageBlocks = (gStoreGeometry.imageBytes + 4095) / 4096;
    if (reserveBlocks () < kLogReserveBlocks + kExportBlocks) reason = "reserve too small for the log";
    else if (partition - reserveBlocks () < imageBlocks + 1024) reason = "overlaps the root image";
    else {
      uint64_t first = gStoreGeometry.last + 1 - kLogReserveBlocks;
      // One write window covers the export region and the log: [first - kExportBlocks, first + kLogReserveBlocks).
      if (!hostLogOpen (first - kExportBlocks, kExportBlocks + kLogReserveBlocks)) reason = "window refused";
      else {
        gLogRegionFirst = first;
        gLogRegionBlocks = kLogReserveBlocks;
        if (firstLba) *firstLba = first;
        if (blocks) *blocks = kLogReserveBlocks;
        ok = 1;
      }
    }
  }
  if (why) *why = reason;
  return ok;
}

extern "C" int native_ufs_log_write (uint64_t rel, uint32_t blocks, const void *src)
{
  if (!gLogRegionBlocks || !src || !blocks || rel >= gLogRegionBlocks || blocks > gLogRegionBlocks - rel) return 0;
  while (blocks) {
    uint32_t chunk = blocks > kDataMax / 4096 ? static_cast<uint32_t> (kDataMax / 4096) : blocks;
    if (hostWrite4k (0, gLogRegionFirst + rel, chunk, src) != kIOReturnSuccess) return 0;
    src = static_cast<const uint8_t *> (src) + chunk * 4096ULL;
    rel += chunk;
    blocks -= chunk;
  }
  return 1;
}

// ---- HOUJI: periodic kernel-log snapshot into the sheng-log window -------------------------------
struct houji_msgbuf {
	int msg_magic;
	int msg_size;
	int msg_bufx;
	int msg_bufr;
	char *msg_bufc;
};
extern "C" struct houji_msgbuf *msgbufp;

/* One snapshot of the msgbuf ring into the log window; returns 0 or a negative reason. */
static int
houjiLogWriteSnapshot (uint8_t *buf, uint32_t seq)
{
	if (!gStoreGeometry.valid || !gLogRegionBlocks || !buf) {
		return -1;
	}
	struct houji_msgbuf *mb = msgbufp;
	if (!mb || !mb->msg_bufc || mb->msg_magic != 0x063061 ||
	    mb->msg_size <= 0 || mb->msg_size > (1 << 23)) {
		return -2;
	}
	uint32_t size = (uint32_t)mb->msg_size;
	uint32_t idx = (uint32_t)mb->msg_bufx % size;
	uint32_t off = 0;
	memcpy (buf + off, "HOUJILOG", 8); off += 8;
	*(uint32_t *)(void *)(buf + off) = 1; off += 4;
	*(uint32_t *)(void *)(buf + off) = size; off += 4;
	*(uint32_t *)(void *)(buf + off) = idx; off += 4;
	*(uint32_t *)(void *)(buf + off) = seq; off += 4;
	*(uint64_t *)(void *)(buf + off) = 0; off += 8;
	memcpy (buf + off, mb->msg_bufc, size); off += size;
	uint32_t blocks = (off + 4095) / 4096;
	if (blocks > (uint32_t)kLogReserveBlocks) {
		blocks = (uint32_t)kLogReserveBlocks;
	}
	for (uint32_t done = 0; done < blocks; ) {
		uint32_t chunk = blocks - done;
		if (chunk > kXferMax / 4096) chunk = kXferMax / 4096;
		if (hostWrite4k (0, gLogRegionFirst + done, chunk,
		    buf + (uint64_t)done * 4096, false) != kIOReturnSuccess) {
			return -3;
		}
		done += chunk;
	}
	(void) hostSyncCache ();
	return 0;
}

static inline void houji_zone_top (void) {}
static inline unsigned long houji_sm_cache_hits (void) { return 0; }
static inline int houji_panel_is_blank (void) { return 0; }

static int houji_fb_test_parsed;
static int houji_fb_test_on;
static int houji_fb_probe_on;
static int houji_fb_probed;
static int houji_vfs_probed;
static int houji_vfs_probed_late;

/* HOUJI-FB-TEST: paint the bottom 48 rows of the firmware framebuffer with a
 * moving colour bar. Proves CPU scanout from a running kernel (no GPU). */
static void
houji_fb_test_step (uint32_t phase)
{
	static PE_Video video;
	static int state;
	static const uint32_t pal[8] = {
		0xffffff, 0xffff00, 0x00ffff, 0x00ff00,
		0xff00ff, 0xff0000, 0x0000ff, 0x111111
	};

	if (state == 0) {
		if (!PE_current_console (&video) || video.v_baseAddr == 0 ||
		    video.v_depth != 32 || video.v_height < 64 ||
		    video.v_rowBytes < video.v_width * 4 ||
		    video.v_rowBytes > (1u << 20)) {
			state = -1;
			IOLog ("HOUJI-FB: no usable 32bpp console framebuffer\n");
			return;
		}
		state = 1;
		IOLog ("HOUJI-FB: test on base=0x%llx w=%u h=%u stride=%u\n",
		    (unsigned long long)video.v_baseAddr,
		    (unsigned)video.v_width, (unsigned)video.v_height,
		    (unsigned)video.v_rowBytes);
	}
	if (state < 0) {
		return;
	}

	uint8_t *base = (uint8_t *)(uintptr_t)video.v_baseAddr;
	uint32_t w = (uint32_t)video.v_width;
	uint32_t h = (uint32_t)video.v_height;
	uint32_t stride = (uint32_t)video.v_rowBytes;
	uint32_t top = h > 48 ? h - 48 : 0;

	for (uint32_t y = top; y < h; y++) {
		uint32_t *row = (uint32_t *)(void *)(base + (uint64_t)y * stride);
		for (uint32_t x = 0; x < w; x++) {
			row[x] = pal[((x / 96) + phase) & 7];
		}
	}
}

/* HOUJI-VFS-PROBE: which of the paths userspace needs actually resolve. */
static void
houjiVfsProbe (void)
{
	static const char *paths[] = {
		"/usr/lib/libobjc-trampolines.dylib",
		"/private/preboot/usr/lib/libobjc-trampolines.dylib",
		"/System/Cryptexes",
		"/System/Cryptexes/OS",
		"/private/preboot/Cryptexes",
		"/private/preboot/Cryptexes/OS",
		"/usr/lib/libobjc.A.dylib",
		"/usr/lib",
		"/usr",
	};
	vfs_context_t ctx = vfs_context_kernel ();

	for (unsigned i = 0; i < sizeof (paths) / sizeof (paths[0]); i++) {
		vnode_t vp = NULL;
		errno_t err = vnode_lookup (paths[i], 0, &vp, ctx);
		IOLog ("HOUJI-VFS: %s -> %d%s\n", paths[i], err,
		    vp ? " (found)" : "");
		if (vp) {
			vnode_put (vp);
		}
	}
}

/* HOUJI-OWN-PROBE: launchd rejects plists whose uid/gid/mode is wrong; print the truth. */
static int houji_own_probed;

static void
houjiOwnershipProbe (void)
{
	static const char *paths[] = {
		"/System/Library/LaunchDaemons/com.apple.SpringBoard.plist",
		"/System/Library/LaunchDaemons/com.apple.backboardd.plist",
		"/System/Library/LaunchDaemons",
		"/usr/lib/libobjc-trampolines.dylib",
	};
	vfs_context_t ctx = vfs_context_kernel ();

	for (unsigned i = 0; i < sizeof (paths) / sizeof (paths[0]); i++) {
		vnode_t vp = NULL;
		struct vnode_attr va;
		errno_t err = vnode_lookup (paths[i], 0, &vp, ctx);
		if (err != 0) {
			IOLog ("HOUJI-OWN: %s lookup err %d\n", paths[i], err);
			continue;
		}
		VATTR_INIT (&va);
		VATTR_WANTED (&va, va_uid);
		VATTR_WANTED (&va, va_gid);
		VATTR_WANTED (&va, va_mode);
		VATTR_WANTED (&va, va_type);
		err = vnode_getattr (vp, &va, ctx);
		if (err == 0) {
			IOLog ("HOUJI-OWN: %s uid=%u gid=%u mode=0%o type=%u\n",
			    paths[i], (unsigned)va.va_uid, (unsigned)va.va_gid,
			    (unsigned)va.va_mode, (unsigned)va.va_type);
		} else {
			IOLog ("HOUJI-OWN: %s getattr err %d\n", paths[i], err);
		}
		vnode_put (vp);
	}
}

/* HOUJI-KEXT-PROBE: the graphics family ships prelinked but unstarted; start it. */
static void
houjiKextProbe (void)
{
	static const char *families[] = {
		"com.apple.iokit.IOMobileGraphicsFamily",
		"com.apple.iokit.IOSurface",
		"com.apple.iokit.IOGPUFamily",
	};

	for (unsigned i = 0; i < 3; i++) {
		bool loaded = OSKext::isKextWithIdentifierLoaded (families[i]);
		OSReturn rc = kOSReturnSuccess;
		if (!loaded) {
			rc = OSKext::loadKextWithIdentifier (families[i]);
		}
		IOLog ("HOUJI-KEXT: %s loaded=%d load=%d now=%d\n", families[i],
		    loaded, (int)rc,
		    OSKext::isKextWithIdentifierLoaded (families[i]));
	}
	const OSSymbol *sym = OSSymbol::withCString ("IOMobileFramebufferLegacy");
	const OSMetaClass *legacy = OSMetaClass::getMetaClassWithName (sym);
	IOLog ("HOUJI-KEXT: legacy meta=%p size=%u class=%s\n", legacy,
	    legacy ? legacy->getClassSize () : 0,
	    legacy ? legacy->getClassName () : "?");
}

/* HOUJI-FB-PROBE: recover the prelinked IOMobileFramebufferLegacy vtable.
 * The family ships without symbols, so the only trustworthy source is a real
 * instance: allocate one through its metaclass (no init/start) and report the
 * vptr plus every slot as a signed offset from it. The instance is leaked on
 * purpose; its destruction chain is unproven. Boot argument: houji-fb-probe=1. */
static void
houjiFbProbe (void)
{
	static char report[8192];
	OSObject *obj;
	const OSMetaClass *mc;
	uintptr_t vptr;
	unsigned at = 0;

	static const char *names[4] = {
		"IOMobileFramebufferLegacy",
		"IOMobileFramebuffer",
		"IOMobileFramebufferService",
		"IOMobileFramebufferUserClient"
	};

	for (unsigned n = 0; n < 4; n++) {
		obj = OSMetaClass::allocClassWithName (names[n]);
		IOLog ("HOUJI-FB: alloc %s -> %p\n", names[n], obj);
		if (obj) {
			break;
		}
	}
	if (!obj) {
		const OSSymbol *sym =
		    OSSymbol::withCString ("IOMobileFramebufferLegacy");
		const OSMetaClass *legacy =
		    OSMetaClass::getMetaClassWithName (sym);
		IOLog ("HOUJI-FB: no instance; legacy meta=%p size=%u class=%s\n",
		    legacy, legacy ? legacy->getClassSize () : 0,
		    legacy ? legacy->getClassName () : "?");
		/* The prelinked family has no symbols; its Legacy vtable sits at
		 * file VA 0xfffffff005def8e0 (recovered from the prelink extents),
		 * and the whole collection runs at link + vm_kernel_slide. */
		uint64_t slide = (uint64_t)(uintptr_t)vm_kernel_slide;
		uintptr_t vt = (uintptr_t)(0xfffffff005def8e0ULL + slide);
		IOLog ("HOUJI-FB: slide=0x%llx vt=0x%llx\n",
		    (unsigned long long)slide, (unsigned long long)vt);
		if (slide < (1ULL << 30) && (slide & 7) == 0) {
			at += snprintf (report + at, sizeof (report) - at,
			    "HOUJI-FB: static vtable\n");
			for (unsigned i = 0; i < 360 && at + 24 < sizeof (report); i++) {
				uintptr_t t = ((uintptr_t *)(void *)vt)[i];
				if (i % 6 == 0) {
					at += snprintf (report + at, sizeof (report) - at,
					    "HOUJI-FBV%u:", i);
				}
				at += snprintf (report + at, sizeof (report) - at, " %x",
				    (unsigned)(int32_t)(t - vt));
				if (i % 6 == 5) {
					at += snprintf (report + at, sizeof (report) - at, "\n");
				}
			}
			IOLog ("%s\n", report);
		}
		return;
	}
	mc = obj->getMetaClass ();
	vptr = *(uintptr_t *)(void *)obj;
	at += snprintf (report + at, sizeof (report) - at,
	    "HOUJI-FB: class_size=%u class=%s super=%s\n",
	    mc ? mc->getClassSize () : 0,
	    mc ? mc->getClassName () : "?",
	    mc && mc->getSuperClass () ? mc->getSuperClass ()->getClassName () : "?");
	at += snprintf (report + at, sizeof (report) - at,
	    "HOUJI-FB: obj=%p vptr=0x%llx legacy=%d fb=%d svc=%d\n", obj,
	    (unsigned long long)vptr,
	    obj->metaCast ("IOMobileFramebufferLegacy") != nullptr,
	    obj->metaCast ("IOMobileFramebuffer") != nullptr,
	    obj->metaCast ("IOMobileFramebufferService") != nullptr);
	for (unsigned i = 0; i < 360 && at + 24 < sizeof (report); i++) {
		uintptr_t target = ((uintptr_t *)(void *)vptr)[i];
		if (i % 6 == 0) {
			at += snprintf (report + at, sizeof (report) - at, "HOUJI-FBV%u:", i);
		}
		at += snprintf (report + at, sizeof (report) - at, " %x",
		    (unsigned)(int32_t)(target - vptr));
		if (i % 6 == 5) {
			at += snprintf (report + at, sizeof (report) - at, "\n");
		}
	}
	IOLog ("%s\n", report);
}

/* HOUJI: kernel console ring (osfmk/console/video_console.c) into the log window. */
#define HOUJI_CON_BLOCK 2560
extern "C" void houji_con_ring_info (char **buf, uint32_t *size,
    uint32_t *pos, uint64_t *total);

static void
houjiConRingWrite (uint8_t *buf)
{
	static uint64_t lastTotal;
	static int announced;
	char *ring = nullptr;
	uint32_t size = 0, pos = 0;
	uint64_t total = 0;
	uint32_t off = 0, blocks;

	houji_con_ring_info (&ring, &size, &pos, &total);
	if (!ring || size == 0 || size > (1u << 23) || pos >= size) {
		return;
	}
	if (!announced) {
		announced = 1;
		IOLog ("HOUJI-CON: ring size=%u total=%llu\n", size,
		    (unsigned long long)total);
	}
	if (total == lastTotal) {
		return;
	}
	lastTotal = total;
	memcpy (buf + off, "HOUJICON", 8); off += 8;
	*(uint32_t *)(void *)(buf + off) = 1; off += 4;
	*(uint32_t *)(void *)(buf + off) = size; off += 4;
	*(uint32_t *)(void *)(buf + off) = pos; off += 4;
	*(uint32_t *)(void *)(buf + off) = 0; off += 4;
	*(uint64_t *)(void *)(buf + off) = total; off += 8;
	memcpy (buf + off, ring, size); off += size;
	blocks = (off + 4095) / 4096;
	if (HOUJI_CON_BLOCK + blocks > (uint32_t)kLogReserveBlocks) {
		blocks = (uint32_t)kLogReserveBlocks - HOUJI_CON_BLOCK;
	}
	for (uint32_t done = 0; done < blocks; ) {
		uint32_t chunk = blocks - done;
		if (chunk > kXferMax / 4096) chunk = kXferMax / 4096;
		if (hostWrite4k (0, gLogRegionFirst + HOUJI_CON_BLOCK + done,
		    chunk, buf + (uint64_t)done * 4096, false) != kIOReturnSuccess) {
			return;
		}
		done += chunk;
	}
	(void) hostSyncCache ();
}

static uint8_t *gLogBuf;
static uint8_t *gPanicBuf;
static volatile int gSnapshotActive;
static void houjiExitCheck (void);

static void
houjiLogThread (void *param, wait_result_t wr)
{
	uint8_t *buf = static_cast<uint8_t *> (param);
	if (!gPanicBuf) {
		gPanicBuf = static_cast<uint8_t *> (IOMalloc ((1 << 23) + 4096));
	}
	gLogBuf = buf;
	uint32_t seq = 0;
	uint32_t tick = 0;
	uint32_t lastMsgIdx = 0xffffffffu;
	uint32_t logMs = 30000u;
	PE_parse_boot_argn ("houji_log_ms", &logMs, sizeof (logMs));
	if (logMs < 5000u) logMs = 5000u;
	if (logMs > 120000u) logMs = 120000u;
	const uint32_t logEvery = (logMs + 4999u) / 5000u;
	int warned = 0;
	bool blankSkipped = false;

	(void) wr;
	IOLog ("HOUJI-ARGS: %.400s\n", PE_boot_args ());
	for (;;) {
		houjiExitCheck ();
		if (houji_fb_test_parsed == 0) {
			houji_fb_test_parsed = 1;
			PE_parse_boot_argn ("houji-fb-test", &houji_fb_test_on,
			    sizeof(houji_fb_test_on));
			PE_parse_boot_argn ("houji-fb-probe", &houji_fb_probe_on,
			    sizeof(houji_fb_probe_on));
		}
		if (houji_fb_test_on) {
			houji_fb_test_step ((uint32_t)(tick / 6));
		}
		if (houji_fb_probe_on && !houji_vfs_probed && tick >= 1) {
			houji_vfs_probed = 1;
			houjiVfsProbe ();
			houjiKextProbe ();
		}
		if (!houji_own_probed && tick >= 1) {
			houji_own_probed = 1;
			houjiOwnershipProbe ();
		}
		if (houji_fb_probe_on && !houji_vfs_probed_late && tick >= 12) {
			houji_vfs_probed_late = 1;
			IOLog ("HOUJI-VFS: late pass\n");
			houjiVfsProbe ();
		}
		if (houji_fb_probe_on && !houji_fb_probed && tick >= 2) {
			houji_fb_probed = 1;
			houjiFbProbe ();
		}
		if ((++tick % 6) == 0) {
			extern unsigned int vm_page_free_count;
			IOLog ("HOUJI-MEM: free_pages=%u sm_hits=%lu\n",
			    vm_page_free_count, houji_sm_cache_hits ());
			houji_zone_top ();
		}
		if (tick == 1 || tick == 2 || tick == 4 || tick == 6 || tick == 12) {
			char statsBuf[512];
			native_ufs_stats_text (statsBuf, sizeof (statsBuf));
			const char *split = strnstr (statsBuf, " irqs=", sizeof (statsBuf));
			if (split) {
				IOLog ("HOUJI-UFS-STATS[t=%u]a: slots=%u peak=%u waits=%llu %.*s\n",
				    tick, gSlotCount, gSlotsPeak, static_cast<unsigned long long> (gSlotWaits),
				    static_cast<int> (split - statsBuf), statsBuf);
				IOLog ("HOUJI-UFS-STATS[t=%u]b:%s zc=%llu/%llu\n", tick, split,
				    static_cast<unsigned long long> (__atomic_load_n (&native_ufs_zc_reads, __ATOMIC_RELAXED)),
				    static_cast<unsigned long long> (__atomic_load_n (&native_ufs_bounce_reads, __ATOMIC_RELAXED)));
			} else {
				IOLog ("HOUJI-UFS-STATS[t=%u]: slots=%u peak=%u waits=%llu %s\n",
				    tick, gSlotCount, gSlotsPeak, static_cast<unsigned long long> (gSlotWaits), statsBuf);
			}
		}
		if (!logMode () || !gHost.ready) {
			continue;
		}
		if (!gStoreGeometry.valid) {
			if (!warned) { warned = 1; IOLog ("HOUJI-LOG: no store geometry\n"); }
			continue;
		}
		if (!gLogRegionBlocks) {
			uint64_t partition = gStoreGeometry.last - gStoreGeometry.first + 1;
			uint64_t imageBlocks = (gStoreGeometry.imageBytes + 4095) / 4096;
			uint64_t first;
			if (partition < kLogReserveBlocks + imageBlocks + 1024) {
				continue;
			}
			first = gStoreGeometry.last + 1 - kLogReserveBlocks;
			IOLog ("HOUJI-LOG: open lba=%llu blocks=%llu\n",
			    (unsigned long long)first, (unsigned long long)kLogReserveBlocks);
			if (!hostLogOpen (first, kLogReserveBlocks)) {
				IOLog ("HOUJI-LOG: window refused\n");
				continue;
			}
			gLogRegionFirst = first;
			gLogRegionBlocks = kLogReserveBlocks;
			IOLog ("HOUJI-LOG: window open lba=%llu blocks=%llu\n",
			    (unsigned long long)first, (unsigned long long)kLogReserveBlocks);
		}
		uint32_t earlyLog = 0;
		PE_parse_boot_argn ("houji-early-log", &earlyLog, sizeof (earlyLog));
		const bool isBlank = (houji_panel_is_blank () != 0);
		const uint32_t effEvery = (isBlank && seq > 0) ? (logEvery * 4u) : logEvery;
		const bool doFlush = (tick >= 4 || earlyLog) && ((seq == 0) || ((tick % effEvery) == 0) || (!isBlank && blankSkipped));
		if (isBlank && seq > 0 && (tick % logEvery) == 0 && !doFlush) blankSkipped = true;
		if (doFlush) {
			blankSkipped = false;
			struct houji_msgbuf *mb = msgbufp;
			if (mb && mb->msg_bufc && mb->msg_magic == 0x063061 &&
			    mb->msg_size > 0 && mb->msg_size <= (1 << 23)) {
				uint32_t size = (uint32_t)mb->msg_size;
				uint32_t idx = (uint32_t)mb->msg_bufx % size;
				bool writeOk = true;
				if (seq == 0 || idx != lastMsgIdx) {
					uint32_t off = 0;
					gSnapshotActive = 1;
					uint32_t blocks;
					memcpy (buf + off, "HOUJILOG", 8); off += 8;
					*(uint32_t *)(void *)(buf + off) = 1; off += 4;
					*(uint32_t *)(void *)(buf + off) = size; off += 4;
					*(uint32_t *)(void *)(buf + off) = idx; off += 4;
					*(uint32_t *)(void *)(buf + off) = ++seq; off += 4;
					*(uint64_t *)(void *)(buf + off) = 0; off += 8;
					memcpy (buf + off, mb->msg_bufc, size); off += size;
					blocks = (off + 4095) / 4096;
					if (blocks > (uint32_t)kLogReserveBlocks) {
						blocks = (uint32_t)kLogReserveBlocks;
					}
					/* Write msgbuf in kXferMax-sized chunks (cached + single sync for throughput). */
					for (uint32_t done = 0; done < blocks; ) {
						uint32_t chunk = blocks - done;
						if (chunk > kXferMax / 4096) chunk = kXferMax / 4096;
						if (hostWrite4k (0, gLogRegionFirst + done, chunk,
						    buf + (uint64_t)done * 4096, false) != kIOReturnSuccess) {
							writeOk = false;
							break;
						}
						done += chunk;
					}
					if (writeOk) {
						(void) hostSyncCache ();
					}
					gSnapshotActive = 0;
					if (writeOk) {
						lastMsgIdx = idx;
						if (seq == 1) {
							IOLog ("HOUJI-LOG: first write ok (period=%ums)\n", logEvery * 5000u);
						}
					} else if (!warned) {
						warned = 1;
						IOLog ("HOUJI-LOG: write failed scsi=%x sense=%x result=%x\n",
						    (unsigned)gRootDiagnostic.scsi, (unsigned)gRootDiagnostic.sense,
						    (unsigned)gRootDiagnostic.result);
					}
				}
				if (writeOk) {
					houjiConRingWrite (buf);
				}
			}
		}
		IOSleep (5000);
	}
}

// The export region below the log window: its size in blocks once the log is open, else 0; writes at a block offset inside it.
extern "C" uint64_t native_ufs_export_blocks (void) { return gLogRegionBlocks ? kExportBlocks : 0; }

extern "C" int native_ufs_export_write (uint64_t rel, uint32_t blocks, const void *src)
{
  if (!gLogRegionBlocks || !src || !blocks || rel >= kExportBlocks || blocks > kExportBlocks - rel) return 0;
  const uint64_t base = gLogRegionFirst - kExportBlocks;
  while (blocks) {
    uint32_t chunk = blocks > kDataMax / 4096 ? static_cast<uint32_t> (kDataMax / 4096) : blocks;
    if (hostWrite4k (0, base + rel, chunk, src) != kIOReturnSuccess) return 0;
    src = static_cast<const uint8_t *> (src) + chunk * 4096ULL;
    rel += chunk;
    blocks -= chunk;
  }
  return 1;
}

extern "C" int native_ufs_log_sync (void)
{
  return gLogRegionBlocks && hostSyncCache () == kIOReturnSuccess;
}

// ---- HOUJI: satisfy AMFI's PMGR lookup ----------------------------------------------------------
// AMFI's ConfigurationSettings (AppleMobileFileIntegrity, ConfigurationSettings.cpp:152) does
// IOService::serviceMatching("ApplePMGRNub") + waitForMatchingService and then, with the matched
// service's provider, reads the provider pointer at nub+0x88 and ORs 0x4 into its 32-bit value.
// Apple's own stack answers that query with the SoC PMGR driver (a subclass of ApplePMGRNub) that
// AppleBringUpPMGR matches from the device tree. This board's DT carries no pmgr node, so the
// query returns null and AMFI panics ("AMFI: No PMGR?") whenever the path is first taken (72 s in
// one boot, 856 s in another). The contract that satisfies it without any hardware access is the
// one the prelinked ApplePMGR base class already implements: a real ApplePMGRNub instance whose
// provider (+0x88) is null makes the imported read return 0xffffffff and the write a no-op.
// Publishing the nub plus one child service (the query matches services by provider class) is
// therefore enough, and touches no MMIO.
static void houjiPublishPmgrNub (void) { /* iOS 18 uses ADT /defaults/vmm-present = 1 */ }

// ---- HOUJI: unattended exit through the misc bootloader control block ---------------------------
// The bootloader reads the control block (first GPT entry named "misc") before it picks a slot.
// "bootonce-bootloader" is the standard Android request for one classic-fastboot boot; the
// bootloader clears it itself. Arming it at every start therefore makes any later reset (timed exit,
// panic, watchdog) land in fastboot, where the host watcher can boot skyward TWRP and pull this run's
// log window. The write touches one 4096-byte block, only the 32-byte command and 32-byte status
// fields; the A/B slot metadata at offset 2048 and everything else are preserved.
static bool gMiscKnown;
static uint64_t gMiscFirstLba, gMiscLastLba;
static volatile int gExitStarted;

static bool houjiFindGptPartition (const char *wanted, uint64_t *first, uint64_t *last)
{
  static uint8_t block[4096];
  if (!gHost.ready || !wanted || !wanted[0]) return false;
  if (hostRead4k (0, 1, 1, block) != kIOReturnSuccess) return false;
  if (le32 (block) != 0x20494645U || le32 (block + 4) != 0x54524150U) return false;
  const uint64_t entLba = le64 (block + 72);
  const uint32_t entCount = le32 (block + 80), entSize = le32 (block + 84);
  if (entSize != 128 || entCount == 0 || entCount > 1024 || entLba >= 0xffffffffULL) return false;
  const size_t wantedLength = strlen (wanted);
  if (wantedLength > 36) return false;
  const uint32_t blocks = (entCount * 128 + 4095) / 4096;
  for (uint32_t done = 0; done < blocks; ) {
    uint32_t chunk = blocks - done;
    if (chunk > 32) chunk = 32;
    if (hostRead4k (0, entLba + done, chunk, gScratch) != kIOReturnSuccess) return false;
    for (uint32_t blockIndex = 0; blockIndex < chunk; blockIndex++) {
      for (uint32_t entryIndex = 0; entryIndex < 32; entryIndex++) {
        const uint32_t index = (done + blockIndex) * 32 + entryIndex;
        if (index >= entCount) break;
        const uint8_t *entry = gScratch + blockIndex * 4096 + entryIndex * 128;
        bool used = false;
        for (unsigned b = 0; b < 16; b++) {
          if (entry[b]) { used = true; break; }
        }
        if (!used) continue;
        bool match = true;
        for (size_t c = 0; c < 36; c++) {
          const uint8_t lo = entry[56 + 2 * c], hi = entry[57 + 2 * c];
          if (c < wantedLength) {
            if (hi || lo != static_cast<uint8_t> (wanted[c])) { match = false; break; }
          } else if (lo || hi) {
            match = false;
            break;
          }
        }
        if (!match) continue;
        const uint64_t entryFirst = le64 (entry + 32), entryLast = le64 (entry + 40);
        if (entryFirst > entryLast) return false;
        if (first) *first = entryFirst;
        if (last) *last = entryLast;
        return true;
      }
    }
    done += chunk;
  }
  return false;
}

// The command written into the control block. Boot argument houji-bcb=<name>: "fastboot" (default)
// arms one classic-fastboot boot, "recovery" asks for recovery, "off" disables arming, any other
// value is written verbatim (at most 31 characters).
static const char *houjiBcbCommand (void)
{
  static char command[32];
  static int loaded;
  if (!loaded) {
    loaded = 1;
    command[0] = 0;
    if (PE_parse_boot_argn ("houji-bcb", command, sizeof (command))) {
      if (!strcmp (command, "off") || !strcmp (command, "0")) command[0] = 0;
      else if (!strcmp (command, "fastboot")) strlcpy (command, "bootonce-bootloader", sizeof (command));
      else if (!strcmp (command, "recovery")) strlcpy (command, "boot-recovery", sizeof (command));
    } else {
      strlcpy (command, "bootonce-bootloader", sizeof (command));
    }
  }
  return command[0] ? command : nullptr;
}

// 1 = written, 0 = already set, negative = refused (reason in the log).
extern "C" int native_ufs_bcb_write (const char *command)
{
  if (!gHost.ready) return -1;
  if (!command || !command[0] || strlen (command) > 31) return -2;
  if (!gMiscKnown) {
    uint64_t first = 0, last = 0;
    if (!houjiFindGptPartition ("misc", &first, &last)) return -3;
    if (gStoreGeometry.valid && first >= gStoreGeometry.first && first <= gStoreGeometry.last) return -4;
    gMiscFirstLba = first;
    gMiscLastLba = last;
    gMiscKnown = true;
    IOLog ("HOUJI-BCB: misc lba=%llu..%llu\n", (unsigned long long) gMiscFirstLba, (unsigned long long) gMiscLastLba);
  }
  if (!gMiscOpen && !hostMiscOpen (gMiscFirstLba, 1)) return -5;
  static uint8_t block[4096];
  if (hostRead4k (0, gMiscFirstLba, 1, block) != kIOReturnSuccess) return -6;
  const size_t length = strlen (command);
  if (!memcmp (block, command, length) && block[length] == 0) return 0;
  memset (block, 0, 32);
  memcpy (block, command, length);
  memset (block + 32, 0, 32);
  if (hostWrite4k (0, gMiscFirstLba, 1, block, true) != kIOReturnSuccess) return -7;
  // Read the block back: proof in this boot's own log that the command reached the medium,
  // independent of whether the bootloader later honors or clears it.
  static uint8_t verify[4096];
  if (hostRead4k (0, gMiscFirstLba, 1, verify) != kIOReturnSuccess) {
    IOLog ("HOUJI-BCB: wrote '%s' lba=%llu verify=read-failed\n", command, (unsigned long long) gMiscFirstLba);
    return 1;
  }
  const bool verified = !memcmp (verify, command, length) && verify[length] == 0;
  IOLog ("HOUJI-BCB: wrote '%s' lba=%llu verify=%u\n", command, (unsigned long long) gMiscFirstLba, verified);
  return verified ? 1 : -8;
}

static void houjiScmCall2 (uint64_t fid, uint64_t a0, uint64_t a1)
{
  register uint64_t x0 __asm__ ("x0") = fid;
  register uint64_t x1 __asm__ ("x1") = 2;
  register uint64_t x2 __asm__ ("x2") = a0;
  register uint64_t x3 __asm__ ("x3") = a1;
  register uint64_t x4 __asm__ ("x4") = 0;
  register uint64_t x5 __asm__ ("x5") = 0;
  register uint64_t x6 __asm__ ("x6") = 0;
  __asm__ volatile ("smc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3) : "r" (x4), "r" (x5), "r" (x6) : "memory");
}

static void houjiArmSharkySdam (const char *bcbCmd)
{
  if (!bcbCmd || (strcmp (bcbCmd, "boot-recovery") && strcmp (bcbCmd, "bootonce-bootloader"))) return;
  OSSharedPtr<IOMemoryMap> spmiCoreM, spmiCnfgM, spmiObsM;
  uintptr_t core = mapPhys (0x0c400000ULL, 0x10000, spmiCoreM);
  uintptr_t cnfg = mapPhys (0x0c42d000ULL, 0x4000, spmiCnfgM);
  uintptr_t obs  = mapPhys (0x0c440000ULL, 0x20000, spmiObsM);
  if (!core || !cnfg || !obs || (read32 (core, 0) >> 28) != 7u) return;
  uint32_t cnt = read32 (core, 4) & 0x7ffu;
  if (cnt > 1024u) cnt = 0;
  auto findApid = [&](uint16_t ppid) -> int {
    for (uint32_t i = 0; i < cnt; ++i) {
      uint32_t m = read32 (core, 0x2000u + i * 4u);
      if (m && (((m >> 8) & 0xfffu) == ppid) && ((read32 (cnfg, i * 4u) & 7u) == 0u)) return (int)i;
    }
    return -1;
  };
  auto spmiWr = [&](int apid, uint8_t off, uint32_t val, uint32_t bc) {
    if (apid < 0) return;
    OSSharedPtr<IOMemoryMap> chM;
    uintptr_t ch = mapPhys (0x0c500000ULL + (uint64_t)apid * 0x1000ULL, 0x1000, chM);
    if (!ch) return;
    write32 (ch, 0x10u, val);
    write32 (ch, 0u, ((uint32_t)off << 4) | bc);
    __asm__ volatile ("dsb sy" ::: "memory");
    for (uint32_t i = 0; i < 16384u && !(read32 (ch, 8u) & 1u); ++i) IODelay (1);
  };
  const bool rec = !strcmp (bcbCmd, "boot-recovery");
  int sdam2 = findApid (0x085u), sdam1 = findApid (0x071u);
  spmiWr (sdam2, 0x70u, rec ? 0x594b4853u : 0u, 3u);
  if (sdam1 >= 0) {
    uint8_t cur = 0;
    uint32_t ob = (uint32_t)sdam1 * 0x20u;
    write32 (obs, ob, (1u << 27) | (0x48u << 4));
    __asm__ volatile ("dsb sy" ::: "memory");
    for (uint32_t i = 0; i < 4096u; ++i) {
      uint32_t st = read32 (obs, ob + 8u);
      if (st & 1u) { if (!(st & 0x0eu)) cur = (uint8_t)read32 (obs, ob + 0x18u); break; }
      IODelay (1);
    }
    uint8_t next = (uint8_t)((cur & 0x01u) | ((rec ? 1u : 2u) << 1));
    spmiWr (sdam1, 0x48u, next, 0u);
  }
  IOLog ("HOUJI-BOOTEXIT: sharky sdam2=%d sdam1=%d mode=%s\n", sdam2, sdam1, rec ? "twrp" : "fastboot");
}

extern "C" void houji_torch_off (void);
extern "C" void houji_haptics_off (void);

static void houjiPsciReset (void)
{
  houji_torch_off ();
  houji_haptics_off ();
  // Clear SDI & TCSR_BOOT_MISC_DETECT just like SharkyBootDxe::ClearSdiDload() so cold reset is clean.
  houjiScmCall2 (0xC2000109ULL, 1ULL, 0ULL);
  houjiScmCall2 (0xC2000502ULL, 0x01FD9000ULL, 0ULL);
  houjiScmCall2 (0xC2000110ULL, 0ULL, 0ULL);
  register uint64_t x0 __asm__ ("x0") = 0x84000009;   // PSCI SYSTEM_RESET
  register uint64_t x1 __asm__ ("x1") = 0;
  register uint64_t x2 __asm__ ("x2") = 0;
  register uint64_t x3 __asm__ ("x3") = 0;
  __asm__ volatile ("smc #0" : "+r" (x0) : "r" (x1), "r" (x2), "r" (x3) : "memory");
  for (;;) { __asm__ volatile ("wfe"); }
}

// The msgbuf ring into a buffer the snapshot thread is not using. Runs with the transport lock held,
// only from the panic path, whose caller owns that lock through IOLockTryLock.
static void houjiPanicSnapshotHeld (uint32_t seq)
{
  struct houji_msgbuf *mb = msgbufp;
  if (!gPanicBuf || !gLogRegionBlocks || !mb || !mb->msg_bufc || mb->msg_magic != 0x063061 ||
      mb->msg_size <= 0 || mb->msg_size > (1 << 23)) {
    return;
  }
  const uint32_t size = (uint32_t) mb->msg_size;
  const uint32_t idx = (uint32_t) mb->msg_bufx % size;
  uint32_t off = 0;
  memcpy (gPanicBuf + off, "HOUJILOG", 8); off += 8;
  *(uint32_t *)(void *)(gPanicBuf + off) = 1; off += 4;
  *(uint32_t *)(void *)(gPanicBuf + off) = size; off += 4;
  *(uint32_t *)(void *)(gPanicBuf + off) = idx; off += 4;
  *(uint32_t *)(void *)(gPanicBuf + off) = seq; off += 4;
  *(uint64_t *)(void *)(gPanicBuf + off) = 1; off += 8;   // bit 0: written while panicking
  memcpy (gPanicBuf + off, mb->msg_bufc, size); off += size;
  uint32_t blocks = (off + 4095) / 4096;
  if (blocks > (uint32_t) kLogReserveBlocks) blocks = (uint32_t) kLogReserveBlocks;
  for (uint32_t done = 0; done < blocks; ) {
    uint32_t chunk = blocks - done;
    if (chunk > kDataMax / 4096) chunk = kDataMax / 4096;
    if (hostWrite4kHeld (gLogRegionFirst + done, chunk, gPanicBuf + (uint64_t) done * 4096) != kIOReturnSuccess) {
      return;
    }
    done += chunk;
  }
}

// The console ring into the same buffer. kprintf stops appending to the msgbuf once the debugger is
// entered (conslog_putc skips log_putc), so the panic text itself only exists in the video console
// ring; write that too, at the block offset the periodic writer uses.
static void houjiPanicConRingHeld (void)
{
  char *ring = nullptr;
  uint32_t size = 0, pos = 0;
  uint64_t total = 0;
  houji_con_ring_info (&ring, &size, &pos, &total);
  if (!gPanicBuf || !ring || !size || size > (1u << 23) || pos >= size) return;
  uint32_t off = 0;
  memcpy (gPanicBuf + off, "HOUJICON", 8); off += 8;
  *(uint32_t *)(void *)(gPanicBuf + off) = 1; off += 4;
  *(uint32_t *)(void *)(gPanicBuf + off) = size; off += 4;
  *(uint32_t *)(void *)(gPanicBuf + off) = pos; off += 4;
  *(uint32_t *)(void *)(gPanicBuf + off) = 0; off += 4;
  *(uint64_t *)(void *)(gPanicBuf + off) = total; off += 8;
  memcpy (gPanicBuf + off, ring, size); off += size;
  uint32_t blocks = (off + 4095) / 4096;
  if (HOUJI_CON_BLOCK + blocks > (uint32_t) kLogReserveBlocks) {
    blocks = (uint32_t) kLogReserveBlocks - HOUJI_CON_BLOCK;
  }
  for (uint32_t done = 0; done < blocks; ) {
    uint32_t chunk = blocks - done;
    if (chunk > kDataMax / 4096) chunk = kDataMax / 4096;
    if (hostWrite4kHeld (gLogRegionFirst + HOUJI_CON_BLOCK + done, chunk, gPanicBuf + (uint64_t) done * 4096) != kIOReturnSuccess) {
      return;
    }
    done += chunk;
  }
}

// Synchronously flush current HOUJILOG + HOUJICON snapshots to sda34 (safe while UFS is running).
extern "C" void native_ufs_flush_logs_now (void)
{
  if (!gLogBuf || !gLogRegionBlocks || !gHost.ready || gExitStarted) return;
  if (__atomic_exchange_n (&gSnapshotActive, 1, __ATOMIC_ACQ_REL)) return;
  if (houjiLogWriteSnapshot (gLogBuf, 0) == 0) {
    houjiConRingWrite (gLogBuf);
  }
  (void) hostSyncCache ();
  __atomic_store_n (&gSnapshotActive, 0, __ATOMIC_RELEASE);
}

// Flush the log snapshot, make the armed control block durable and reset. Never returns.
extern "C" void native_ufs_exit (const char *why)
{
  if (__atomic_exchange_n (&gExitStarted, 1, __ATOMIC_ACQ_REL)) {
    for (;;) { __asm__ volatile ("wfe"); }
  }
  IOLog ("HOUJI-BOOTEXIT: %s\n", why ? why : "?");
  if (gLogBuf && gLogRegionBlocks && !gSnapshotActive) {
    if (houjiLogWriteSnapshot (gLogBuf, 0) == 0) {
      houjiConRingWrite (gLogBuf);
    }
  }
  (void) hostSyncCache ();
  const char *bcbCmd = houjiBcbCommand ();
  const int bcb = native_ufs_bcb_write (bcbCmd);
  houjiArmSharkySdam (bcbCmd);
  IOLog ("HOUJI-BOOTEXIT: bcb=%d resetting\n", bcb);
  houjiPsciReset ();
}

// Boot argument houji-autoreboot=<seconds>: exit this boot into fastboot after that many seconds of
// kernel time. 0 (or absent) disables the timed exit.
static void houjiExitCheck (void)
{
  static int64_t deadline = -1;
  if (deadline < 0) {
    uint32_t seconds = 0;
    if (!PE_parse_boot_argn ("houji-autoreboot", &seconds, sizeof (seconds)) || seconds > 86400) seconds = 0;
    if (seconds) {
      uint64_t ticks = 0;
      nanoseconds_to_absolutetime ((uint64_t) seconds * NSEC_PER_SEC, &ticks);
      /* mach_absolute_time() counts from power-on, not from kernel start, so the deadline
       * has to be relative: a device that sat in the bootloader would otherwise expire at once. */
      deadline = (int64_t) (mach_absolute_time () + ticks);
      IOLog ("HOUJI-BOOTEXIT: timed exit in %u s bcb='%s'\n", seconds,
          houjiBcbCommand () ? houjiBcbCommand () : "off");
    } else {
      deadline = 0;
    }
  }
  if (deadline > 0 && mach_absolute_time () >= (uint64_t) deadline) {
    native_ufs_exit ("timeout");
  }
}

/*
 * HOUJI-BOOTGUARD: a boot that hangs between md init and the first exec would otherwise sit
 * on the screen forever with no log on the medium.  This thread resets into recovery when
 * init has not reported progress, and native_ufs_exit() flushes the log snapshot first.
 */
static volatile int gInitReached;

extern "C" void native_ufs_boot_progress (void)
{
  __atomic_store_n (&gInitReached, 1, __ATOMIC_RELEASE);
}

static void houjiBootGuardThread (void *arg, wait_result_t wr)
{
  uint32_t seconds = 150;
  (void) arg; (void) wr;
  {
    extern unsigned int ml_get_cpu_count (void);
    extern uint32_t processor_avail_count;
    extern volatile uint32_t armcpu_smp_step[8], armcpu_core_timer[8], armcpu_smp_fail[8];
    uint32_t st[8], tm[8], fl[8];
    for (int c = 0; c < 8; c++) {
      st[c] = armcpu_smp_step[c];
      tm[c] = armcpu_core_timer[c];
      fl[c] = armcpu_smp_fail[c];
    }
    IOLog ("HOUJI-CPU: topology=%u avail=%u step=%u/%u/%u/%u/%u/%u/%u/%u timer=%u/%u/%u/%u/%u/%u/%u/%u fail=%u/%u/%u/%u/%u/%u/%u/%u\n",
        ml_get_cpu_count (), processor_avail_count,
        st[0], st[1], st[2], st[3], st[4], st[5], st[6], st[7],
        tm[0], tm[1], tm[2], tm[3], tm[4], tm[5], tm[6], tm[7],
        fl[0], fl[1], fl[2], fl[3], fl[4], fl[5], fl[6], fl[7]);
  }
  if (!PE_parse_boot_argn ("houji-bootguard", &seconds, sizeof (seconds)) || seconds < 30 ||
      seconds > 3600) {
    seconds = 150;
  }
  for (uint32_t i = 0; i < seconds * 10; i++) {
    if (__atomic_load_n (&gInitReached, __ATOMIC_ACQUIRE)) {
      return;
    }
    IOSleep (100);
  }
  if (!__atomic_load_n (&gInitReached, __ATOMIC_ACQUIRE)) {
    native_ufs_exit ("boot-guard");
  }
}

static void houjiHardRebootThread (void *arg, wait_result_t wr)
{
  uint32_t seconds = 0;
  (void) arg; (void) wr;
  if (!PE_parse_boot_argn ("houji-hardreboot", &seconds, sizeof (seconds)) ||
      seconds < 60 || seconds > 3600) {
    return;
  }
  IOSleep (seconds * 1000);
  IOLog ("HOUJI-HARDREBOOT: reset after %u s\n", seconds);
  houjiPsciReset ();
}

static void houjiStartHardReboot (void)
{
  thread_t th = NULL;
  if (kernel_thread_start (houjiHardRebootThread, NULL, &th) == KERN_SUCCESS) {
    thread_deallocate (th);
    IOLog ("HOUJI-HARDREBOOT: armed\n");
  }
}

static void houjiStartBootGuard (void)
{
  thread_t th = NULL;
  if (kernel_thread_start (houjiBootGuardThread, NULL, &th) == KERN_SUCCESS) {
    thread_deallocate (th);
    IOLog ("HOUJI-BOOTGUARD: armed\n");
  }
}

// kPEPanicDiagnosticsDone is reached once the panic text and backtrace are in the msgbuf; the
// platform had no halt/restart callback at all, so a panic used to spin until the PMIC watchdog.
// Snapshotting there and resetting turns a panic into the same fastboot landing as the timed exit.
static void houjiInstallExit (void);
static int houjiHaltRestart (unsigned int type)
{
  if (type == kPEPanicSync) return 0;
  if (type == kPEHaltCPU) {
    for (;;) { __asm__ volatile ("wfe"); }
  }
  if (type == kPEPanicDiagnosticsDone) {
    if (gPanicBuf && gLogRegionBlocks) {
      gHostPanic = true;
      houjiPanicSnapshotHeld ((uint32_t) mach_absolute_time ());
      houjiPanicConRingHeld ();
    }
    houjiPsciReset ();
  }
  if (type == kPERestartCPU || type == kPEPanicRestartCPU || type == kPEPanicRestartCPUNoCallouts) {
    native_ufs_exit ("halt-restart");
  }
  return 0;
}

extern "C" int do_coredump;
static void houjiInstallExit (void)
{
  static bool installed;
  if (installed) return;
  installed = true;
  // A crashing user process otherwise dumps a multi-hundred-MB core into the 512 MiB
  // Data container (ENOSPC) and stalls the panic path ~113 s before we can reset.
  do_coredump = 0;
  IOLog ("HOUJI-EXIT: local coredump disabled\n");
  PE_halt_restart = houjiHaltRestart;
  IOLog ("HOUJI-BOOTEXIT: halt/restart hook installed\n");
  const char *command = houjiBcbCommand ();
  const int rc = command ? native_ufs_bcb_write (command) : -2;
  IOLog ("HOUJI-BOOTEXIT: arm '%s' rc=%d\n", command ? command : "off", rc);
  uint32_t autoSec = 0;
  if (command && PE_parse_boot_argn ("houji-autoreboot", &autoSec, sizeof (autoSec)) && autoSec > 0) {
    houjiArmSharkySdam (command);
  }
}

// Re-read the GPT header and entry array and compare their CRCs with what was recorded at root start. 0 = unchanged.
extern "C" unsigned native_ufs_store_gpt_check (void)
{
  if (!gStoreGeometry.valid || !gHost.ready) return 1;
  static uint8_t block[4096];
  if (hostRead4k (0, 1, 1, block) != kIOReturnSuccess) return 2;
  uint32_t headerBytes = le32 (block + 12);
  if (headerBytes < 92 || headerBytes > 4096 || rootCrc32 (block, headerBytes, true) != le32 (block + 16) ||
      le32 (block + 16) != gStoreGeometry.headerCrc) return 3;
  uint32_t blocks = (gStoreGeometry.entryCount * 128 + 4095) / 4096;
  static uint8_t entries[4096 * 4];
  if (blocks > 4 || hostRead4k (0, gStoreGeometry.entriesLba, blocks, entries) != kIOReturnSuccess) return 4;
  return rootCrc32 (entries, gStoreGeometry.entryCount * 128) == gStoreGeometry.entriesCrc ? 0 : 5;
}

// Root window request statistics for native_ufs_stats_text.
static volatile uint64_t gWindowRequests = 0, gWindowBytes = 0, gWindowTicks = 0, gBounceWaits = 0, gBounceWaitTicks = 0;

extern "C" void native_ufs_stats_text (char *out, size_t size)
{
  if (!out || !size) return;
  const auto us = [] (uint64_t ticks) { uint64_t ns = 0; absolutetime_to_nanoseconds (ticks, &ns); return static_cast<unsigned long long> (ns / 1000); };
  const auto count = [] (const volatile uint64_t &value) { return static_cast<unsigned long long> (__atomic_load_n (&value, __ATOMIC_RELAXED)); };
  const uint32_t kind = __atomic_load_n (&gStoreMaxKind, __ATOMIC_RELAXED);
  uint64_t spins = 0, spinTicks = 0, oldest = 0;
  unsigned oldSlot = 0;
  for (unsigned slot = 0; slot < kSlots; ++slot) { spins += gSlotSpin[slot].pauses; spinTicks += gSlotSpin[slot].ticks; }
  const uint64_t now = mach_absolute_time ();
  for (unsigned slot = 0; slot < kSlots; ++slot) {
    const uint64_t at = __atomic_load_n (&gSlotIssuedAt[slot], __ATOMIC_RELAXED);
    if (at && at < now && now - at > oldest) { oldest = now - at; oldSlot = slot; }
  }
  snprintf (out, size, "UFS direct=%llu staged=%llu busy=%llu long=%c/%u pauses=%llu/%lluus spins=%llu/%lluus yields=%llu "
            "done=%llu/%llu/%llu/%llu/%llu old=%llu/%x/%u takers=%u poison=%u/%x/%x irqs=%llu sleeps=%llu wakes=%llu/%lluus "
            "max=%lluus timeouts=%llu win=%llu/%lluM/%llums wait=%llu/%llums coh=%u/%d",
            count (gDirectCommands), count (gStagedCommands), count (gBusyRetries), kind ? static_cast<char> (kind) : '-',
            __atomic_load_n (&gStoreMaxBlocks, __ATOMIC_RELAXED), count (gWaitPauses), us (count (gWaitPauseTicks)),
            static_cast<unsigned long long> (spins), us (spinTicks), count (gWaitYields), count (gWaitRange[0]), count (gWaitRange[1]),
            count (gWaitRange[2]), count (gWaitRange[3]), count (gWaitRange[4]), us (oldest) / 1000,
            oldest ? gSlotOpcode[oldSlot] : 0U, oldest ? oldSlot : 0U, gSlotWaitersNow, gHost.poisoned ? 1U : 0U,
            gHost.poisoned ? gRootDiagnostic.result : 0U, gHost.poisoned ? gRootDiagnostic.opcode : 0U,
            count (native_ufs_irqs), count (native_ufs_irq_sleeps), count (gIrqWakes), us (count (gIrqWakeTicks)),
            us (count (gIrqWakeMaxTicks)), count (gIrqTimeouts), count (gWindowRequests), count (gWindowBytes) >> 20,
            us (count (gWindowTicks)) / 1000, count (gBounceWaits), us (count (gBounceWaitTicks)) / 1000,
            gUfsCoherent ? 1U : 0U, static_cast<int> (gUfsCoherentProbed));
}

#if defined(NATIVE_UFS_ROOT_PUBLICATION) && NATIVE_UFS_ROOT_PUBLICATION
// One read-only window of the root image as a block device: 512-byte sectors on top of 4096-byte
// UFS blocks, so the unchanged dmg disk images (GPT with 512-byte sectors) parse as they do on
// the virtio path.
class NativeUfsBlock : public IOBlockStorageDevice {
  OSDeclareDefaultStructors (NativeUfsBlock)
  uint64_t absolute = 0;      // byte offset of the window on LUN 0
  uint64_t bytes = 0;
  char label[32] = {};
  static constexpr unsigned kBounces = 16;
  uint8_t *bounces[kBounces] = {};
  uint32_t bounceFree = 0;
  IOLock *windowLock = nullptr;   // guards bounceFree only
  bool online = false;
  uint8_t *takeBounce ()
  {
    IOLockLock (windowLock);
    if (!bounceFree) {
      const uint64_t t0 = mach_absolute_time ();
      while (!bounceFree) IOLockSleep (windowLock, &bounceFree, THREAD_UNINT);
      __atomic_fetch_add (&gBounceWaits, 1, __ATOMIC_RELAXED);
      __atomic_fetch_add (&gBounceWaitTicks, mach_absolute_time () - t0, __ATOMIC_RELAXED);
    }
    const unsigned k = static_cast<unsigned> (__builtin_ctz (bounceFree));
    bounceFree &= ~(1U << k);
    IOLockUnlock (windowLock);
    return bounces[k];
  }
  void giveBounce (uint8_t *buffer)
  {
    IOLockLock (windowLock);
    for (unsigned k = 0; k < kBounces; ++k) if (bounces[k] == buffer) bounceFree |= 1U << k;
    IOLockWakeup (windowLock, &bounceFree, true);
    IOLockUnlock (windowLock);
  }
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
  struct vr_view verified = {};
  vm_offset_t verifiedStorage = 0;
  vm_size_t verifiedStorageBytes = 0;
  bool configureVerification ();
#endif
public:
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
  bool authenticatesVolume (const char *uuid, uint8_t *manifestDigest = nullptr) const;
  bool signedVolumeUuid (char out[37]) const;
#endif
  const char *windowLabel () const { return label; }
  bool configure (const char *name, uint64_t absoluteOffset, uint64_t size);
  bool start (IOService *provider) override;
  void free () override;
  IOReturn doEjectMedia () override { return kIOReturnUnsupported; }
  IOReturn doFormatMedia (UInt64) override { return kIOReturnNotWritable; }
  UInt32 doGetFormatCapacities (UInt64 *, UInt32) const override { return 0; }
  char *getVendorString () override { return const_cast<char *> ("Native"); }
  char *getProductString () override { return label; }
  char *getRevisionString () override { return const_cast<char *> ("1.0"); }
  char *getAdditionalDeviceInfoString () override { return const_cast<char *> ("UFS LUN 0 userdata window, read-only"); }
  IOReturn reportBlockSize (UInt64 *value) override { *value = 512; return kIOReturnSuccess; }
  IOReturn reportEjectability (bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn reportMaxValidBlock (UInt64 *value) override { *value = bytes / 512 - 1; return kIOReturnSuccess; }
  IOReturn reportMediaState (bool *present, bool *changed) override {
    *present = online; if (changed) *changed = false; return kIOReturnSuccess;
  }
  IOReturn reportRemovability (bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn reportWriteProtection (bool *value) override { *value = true; return kIOReturnSuccess; }
  IOReturn doSynchronizeCache () override { return online ? kIOReturnSuccess : kIOReturnNotReady; }
  IOReturn doSynchronize (UInt64, UInt64, IOOptionBits) override { return doSynchronizeCache (); }
  IOReturn getWriteCacheState (bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn setWriteCacheState (bool) override { return kIOReturnUnsupported; }
  IOReturn doAsyncReadWrite (IOMemoryDescriptor *, UInt64, UInt64, IOStorageAttributes *, IOStorageCompletion *) override;
};
OSDefineMetaClassAndStructors (NativeUfsBlock, IOBlockStorageDevice)

extern "C" {
volatile uint32_t native_ufs_blocks_published = 0;
volatile uint32_t native_ufs_publish_done = 0;
volatile uint64_t native_ufs_block_reads = 0;
volatile uint64_t native_ufs_block_failures = 0;
}

static char gRootDiagnosticText[2500];
static char gRootMediaText[1000];
// Passive diagnostic reader: cached software values only. It must remain safe
// when called from an IRQ while the transport is busy: no locks, allocations,
// MMIO reads, queue resets, or changes to the command/trust state. Fields can
// represent adjacent updates; this is explicitly not an atomic HW snapshot.
extern "C" void native_ufs_progress_text (char *out, size_t size)
{
  UfsRootDiagnostics sample = gRootDiagnostic;
  sample.published = native_ufs_blocks_published;
  sample.reads = native_ufs_block_reads;
  sample.failures = native_ufs_block_failures;
  formatUfsRootDiagnostics (out, size, sample, "cached values; not a new HW fault sample", "UFS CACHED SNAPSHOT");
}

static void rootDiagnosticFailure (const char *reason)
{
  // Kept even when the panic diagnostic is off, so the boot page can say why nothing was published.
  native_ufs_root_failure = reason;
  if (!gRootDiagnosticEnabled) return;
  gRootDiagnostic.published = native_ufs_blocks_published;
  gRootDiagnostic.reads = native_ufs_block_reads;
  gRootDiagnostic.failures = native_ufs_block_failures;
  formatUfsRootDiagnostics (gRootDiagnosticText, sizeof (gRootDiagnosticText), gRootDiagnostic, reason);
  strlcat (gRootDiagnosticText, gRootMediaText, sizeof (gRootDiagnosticText));
  panic ("%s", gRootDiagnosticText);
}

bool NativeUfsBlock::configure (const char *name, uint64_t absoluteOffset, uint64_t size)
{
  if (!name || !ufsWindowGeometry (absoluteOffset, size)) {
    return false;
  }
  strlcpy (label, name, sizeof (label));
  absolute = absoluteOffset;
  bytes = size;
  windowLock = IOLockAlloc ();
  if (!windowLock) return false;
  for (unsigned k = 0; k < kBounces; ++k) {
    bounces[k] = static_cast<uint8_t *> (IOMalloc (kDataMax));
    if (!bounces[k]) {
      if (!k) return false;
      break;
    }
    bounceFree |= 1U << k;
  }
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
  // Reads are served only after each 4096-byte integrity block verifies against the owner-signed
  // policy; without a matching policy the device is never published.
  return configureVerification ();
#else
  return true;
#endif
}

// Probe builds omit the verified-root policy, but the read path still times itself.
volatile uint64_t native_ufs_verify_ticks = 0, native_ufs_read_ticks = 0;
static inline uint64_t timerTicks (void) {uint64_t v; __asm__ volatile ("isb\n\tmrs %0, cntpct_el0" : "=r" (v)); return v;}
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
volatile uint64_t native_ufs_verified_blocks = 0;
volatile uint32_t native_ufs_integrity_failures = 0;

bool NativeUfsBlock::configureVerification ()
{
  gRootDiagnostic.stage = "policy selection";
  gRootDiagnostic.windowBytes = bytes;
  gRootDiagnostic.policyCount = verified_root_policy_count;
  gRootDiagnostic.verify = 0xffffffff;
  // Select the one policy whose signed image size equals this window; two matches are refused.
  const uint8_t *manifest = nullptr;
  uint64_t manifestBytes = 0;
  if (!verified_root_policy_count || verified_root_policy_count > 16) {
    gRootDiagnostic.stage = "policy count invalid";
    return false;
  }
  for (uint64_t index = 0; index < verified_root_policy_count; ++index) {
    const NativeVerifiedBlockPolicy &policy = verified_root_policies[index];
    if (!policy.manifest || policy.manifestBytes < VR_HEADER_BYTES + VR_SIGNATURE_BYTES) {
      gRootDiagnostic.stage = "policy envelope invalid";
      return false;
    }
    uint64_t imageBytes = 0;
    for (unsigned i = 0; i < 8; ++i) {
      imageBytes |= static_cast<uint64_t> (policy.manifest[24 + i]) << (8 * i);
    }
    if (imageBytes != bytes) {
      continue;
    }
    if (manifest) {
      gRootDiagnostic.stage = "duplicate capacity-matching policy";
      return false;
    }
    manifest = policy.manifest;
    manifestBytes = policy.manifestBytes;
  }
  if (!manifest) {
    gRootDiagnostic.stage = "no capacity-matching policy";
    return false;
  }
  gRootDiagnostic.stage = "policy storage";
  vm_size_t tableBytes = round_page (static_cast<vm_size_t> (manifestBytes));
  if (tableBytes < manifestBytes || tableBytes > UINT64_MAX - 4096) {
    gRootDiagnostic.stage = "policy size overflow";
    return false;
  }
  verifiedStorageBytes = tableBytes + 4096;
  gRootDiagnostic.stage = "policy allocation";
  if (kmem_alloc (kernel_map, &verifiedStorage, verifiedStorageBytes,
                  static_cast<kma_flags_t> (KMA_KOBJECT | KMA_DATA), VM_KERN_MEMORY_SECURITY) != KERN_SUCCESS) {
    return false;
  }
  memcpy (reinterpret_cast<void *> (verifiedStorage), manifest, manifestBytes);
  uint8_t *key = reinterpret_cast<uint8_t *> (verifiedStorage + tableBytes);
  memcpy (key, verified_root_key, VR_KEY_BYTES);
  gRootDiagnostic.stage = "policy read-only protection";
  if (vm_map_protect (kernel_map, verifiedStorage, verifiedStorage + verifiedStorageBytes,
                      VM_PROT_READ, TRUE) != KERN_SUCCESS) {
    return false;
  }
  gRootDiagnostic.stage = "owner signature and hash table";
  int status = vr_open (reinterpret_cast<const uint8_t *> (verifiedStorage), manifestBytes, key, 1,
                        &vr_xnu_crypto, &verified);
  gRootDiagnostic.verify = static_cast<uint32_t> (status);
  return status == VR_OK && verified.image_bytes == bytes;
}

bool NativeUfsBlock::authenticatesVolume (const char *uuid, uint8_t *manifestDigest) const
{
  if (!uuid || !online || !verifiedStorage || !verified.hashes) {
    return false;
  }
  static const char hex[] = "0123456789ABCDEF";
  char expected[37];
  unsigned at = 0;
  for (unsigned i = 0; i < 16; ++i) {
    if (i == 4 || i == 6 || i == 8 || i == 10) {
      expected[at++] = '-';
    }
    expected[at++] = hex[verified.volume_uuid[i] >> 4];
    expected[at++] = hex[verified.volume_uuid[i] & 15];
  }
  expected[at] = 0;
  if (strcmp (uuid, expected)) {
    return false;
  }
  if (manifestDigest) {
    // Hash only the authenticated envelope, excluding allocation padding and the key.
    const uint64_t envelope = VR_HEADER_BYTES + VR_SIGNATURE_BYTES + verified.block_count * 32;
    SHA384_CTX context;
    SHA384_Init (&context);
    SHA384_Update (&context, reinterpret_cast<const void *> (verifiedStorage), envelope);
    SHA384_Final (manifestDigest, &context);
  }
  return true;
}

bool NativeUfsBlock::signedVolumeUuid (char out[37]) const
{
  if (!verifiedStorage || !verified.hashes) {
    return false;
  }
  static const char hex[] = "0123456789ABCDEF";
  unsigned at = 0;
  for (unsigned i = 0; i < 16; ++i) {
    if (i == 4 || i == 6 || i == 8 || i == 10) {
      out[at++] = '-';
    }
    out[at++] = hex[verified.volume_uuid[i] >> 4];
    out[at++] = hex[verified.volume_uuid[i] & 15];
  }
  out[at] = 0;
  return true;
}

// Called from the root authorization query in NativeVirtioBlock: -1 when `provider` is not a
// UFS window, otherwise 1 if its signed volume UUID equals `uuid`, else 0.
extern "C" int native_ufs_block_authenticates (IOService *provider, const char *uuid, uint8_t *digest)
{
  NativeUfsBlock *block = OSDynamicCast (NativeUfsBlock, provider);
  if (!block) {
    return -1;
  }
  return block->authenticatesVolume (uuid, digest) ? 1 : 0;
}
#endif

bool NativeUfsBlock::start (IOService *provider)
{
  if (!bounceFree || !windowLock || !IOBlockStorageDevice::start (provider)) {
    return false;
  }
  if (OSDictionary *proto = OSDictionary::withCapacity (2)) {
    if (OSString *ic = OSString::withCString ("Apple Fabric")) {
      proto->setObject ("Physical Interconnect", ic);
      ic->release ();
    }
    if (OSString *loc = OSString::withCString ("Internal")) {
      proto->setObject ("Physical Interconnect Location", loc);
      loc->release ();
    }
    setProperty ("Protocol Characteristics", proto);
    proto->release ();
  }
  if (OSDictionary *dev = OSDictionary::withCapacity (1)) {
    if (OSString *med = OSString::withCString ("Solid State")) {
      dev->setObject ("Medium Type", med);
      med->release ();
    }
    setProperty ("Device Characteristics", dev);
    dev->release ();
  }
  setProperty ("IOMaximumByteCountRead", static_cast<uint64_t> (kXferMax), 64);
  setProperty ("IOMaximumBlockCountRead", static_cast<uint64_t> (kXferMax / 512), 64);
  online = true;
  registerService ();
  return true;
}

IOReturn NativeUfsBlock::doAsyncReadWrite (IOMemoryDescriptor *buffer, UInt64 block, UInt64 count,
                                           IOStorageAttributes *, IOStorageCompletion *completion)
{
  if (!buffer || !completion || !completion->action || !count || block >= bytes / 512 ||
      count > bytes / 512 - block || buffer->getLength () < count * 512) {
    return kIOReturnBadArgument;
  }
  if (buffer->getDirection () != kIODirectionIn) {
    return kIOReturnNotWritable;
  }
  if (!online) {
    return kIOReturnNotReady;
  }
  struct Operations {
    IOMemoryDescriptor *buffer;
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
    const vr_view *view;
#endif
    void lock () {}     // each request owns a dedicated bounce buffer from the pool
    void unlock () {}
    IOReturn read (uint64_t lba, uint32_t blocks, void *out) {
      uint64_t t0 = timerTicks ();
      IOReturn r = hostRead4k (0, lba, blocks, out);
      __atomic_fetch_add (&native_ufs_read_ticks, timerTicks () - t0, __ATOMIC_RELAXED);
      return r;
    }
    IOReturn verify (uint64_t index, const void *data, size_t length) {
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
      uint64_t t0 = timerTicks ();
      int status = vr_verify_block (view, index, data, length, &vr_xnu_crypto);
      __atomic_fetch_add (&native_ufs_verify_ticks, timerTicks () - t0, __ATOMIC_RELAXED);
      if (status != VR_OK) {
        gRootDiagnostic.stage = "read block integrity";
        gRootDiagnostic.verify = static_cast<uint32_t> (status);
        __atomic_fetch_add (&native_ufs_integrity_failures, 1, __ATOMIC_RELAXED);
        return kIOReturnNotPrivileged;
      }
      __atomic_fetch_add (&native_ufs_verified_blocks, 1, __ATOMIC_RELAXED);
      if (boot_progress_poll) boot_progress_poll ();
#else
      (void) index; (void) data; (void) length;
#endif
      return kIOReturnSuccess;
    }
    uint64_t copy (uint64_t offset, const void *data, uint64_t length) {
      uint64_t copied = buffer->writeBytes (offset, data, length);
      if (copied == length) __atomic_fetch_add (&native_ufs_block_reads, 1, __ATOMIC_RELAXED);
      return copied;
    }
  } operations = { buffer
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
    , &verified
#endif
  };
  const uint64_t entered = mach_absolute_time ();
  UfsWindowResult outcome = { kIOReturnSuccess, 0 };
  uint64_t zcDone = 0;
#if !defined(NATIVE_VERIFIED_BLOCK) || !NATIVE_VERIFIED_BLOCK
  if (gUfsCoherent && gZeroCopy && !(block & 7) && !(count & 7) && !(absolute & 4095)) {
    const uint64_t totalBytes = count * 512ULL;
    while (zcDone < totalBytes) {
      uint64_t want = totalBytes - zcDone;
      if (want > kXferMax) want = kXferMax;
      UfsPrd prd[kMaxPrds];
      unsigned prds = 0;
      uint64_t packed = 0;
      bool okPrd = true;
      while (packed < want) {
        IOByteCount segLen = 0;
        const addr64_t phys = buffer->getPhysicalSegment (zcDone + packed, &segLen, 0);
        if (!phys || (phys & 4095) || segLen < 4096 || phys >= gDmaLimit) { okPrd = false; break; }
        uint64_t take = want - packed;
        if (segLen < take) take = static_cast<uint64_t> (segLen) & ~4095ULL;
        if (!take || take > gDmaLimit - phys) { okPrd = false; break; }
        uint64_t segOff = 0;
        while (segOff < take) {
          uint64_t piece = take - segOff;
          if (piece > kPrdMax) piece = kPrdMax;
          const uint64_t addr = phys + segOff;
          if (prds && prd[prds - 1].addr + prd[prds - 1].bytes == addr && prd[prds - 1].bytes + piece <= kPrdMax) {
            prd[prds - 1].bytes += static_cast<uint32_t> (piece);
          } else {
            if (prds == kMaxPrds) break;
            prd[prds].addr = addr;
            prd[prds].bytes = static_cast<uint32_t> (piece);
            ++prds;
          }
          segOff += piece;
          packed += piece;
        }
        if (segOff < take) break;  // prd table full; submit what we packed
      }
      if (!okPrd || !prds || !packed || (packed & 4095)) break;
      const uint64_t lba = (absolute + block * 512ULL + zcDone) / 4096ULL;
      const uint64_t t0 = timerTicks ();
      IOReturn st = hostReadPrds (0, lba, static_cast<uint32_t> (packed / 4096ULL), prd, prds);
      __atomic_fetch_add (&native_ufs_read_ticks, timerTicks () - t0, __ATOMIC_RELAXED);
      if (st != kIOReturnSuccess) { outcome = { st, zcDone }; break; }
      zcDone += packed;
      __atomic_fetch_add (&native_ufs_block_reads, 1, __ATOMIC_RELAXED);
      __atomic_fetch_add (&native_ufs_zc_reads, 1, __ATOMIC_RELAXED);
    }
    if (outcome.status == kIOReturnSuccess && zcDone == totalBytes) {
      outcome.done = zcDone;
    }
  }
#endif
  if (outcome.status == kIOReturnSuccess && zcDone < count * 512ULL) {
    __atomic_fetch_add (&native_ufs_bounce_reads, 1, __ATOMIC_RELAXED);
    if (zcDone == 0) {
      uint8_t *bounce = takeBounce ();
      outcome = ufsReadWindow (operations, absolute, bytes, block, count, bounce);
      giveBounce (bounce);
    } else {
      // Finish tail via bounce while copying at offset zcDone
      struct TailOps {
        IOMemoryDescriptor *buffer; uint64_t baseOff;
        void lock () {}
        void unlock () {}
        IOReturn read (uint64_t lba, uint32_t blks, void *out) { return hostRead4k (0, lba, blks, out); }
        IOReturn verify (uint64_t, const void *, size_t) { return kIOReturnSuccess; }
        uint64_t copy (uint64_t off, const void *data, uint64_t len) {
          uint64_t c = buffer->writeBytes (baseOff + off, data, len);
          if (c == len) __atomic_fetch_add (&native_ufs_block_reads, 1, __ATOMIC_RELAXED);
          return c;
        }
      } tailOps = { buffer, zcDone };
      uint8_t *bounce = takeBounce ();
      UfsWindowResult tail = ufsReadWindow (tailOps, absolute, bytes, block + zcDone / 512ULL, count - zcDone / 512ULL, bounce);
      giveBounce (bounce);
      outcome = { tail.status, zcDone + tail.done };
    }
  }
  __atomic_fetch_add (&gWindowRequests, 1, __ATOMIC_RELAXED);
  __atomic_fetch_add (&gWindowBytes, outcome.done, __ATOMIC_RELAXED);
  __atomic_fetch_add (&gWindowTicks, mach_absolute_time () - entered, __ATOMIC_RELAXED);
  IOReturn result = outcome.status;
  uint64_t done = outcome.done;
  if (result != kIOReturnSuccess) {
    __atomic_fetch_add (&native_ufs_block_failures, 1, __ATOMIC_RELAXED);
    gRootDiagnostic.result = static_cast<uint32_t> (result);
    rootDiagnosticFailure ("root window read failed");
  }
  completion->action (completion->target, completion->parameter, result, done);
  return kIOReturnSuccess;
}

void NativeUfsBlock::free ()
{
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
  if (verifiedStorage) {
    kmem_free (kernel_map, verifiedStorage, verifiedStorageBytes);
    verifiedStorage = 0;
  }
#endif
  for (unsigned k = 0; k < kBounces; ++k) {
    if (bounces[k]) IOFree (bounces[k], kDataMax);
    bounces[k] = nullptr;
  }
  bounceFree = 0;
  if (windowLock) {
    IOLockFree (windowLock);
    windowLock = nullptr;
  }
  IOBlockStorageDevice::free ();
}

// Ordered publication of the root windows. The original owner-trust code resolves the SystemOS
// volume by UUID immediately after the root is mounted, so SystemOS must already have published its
// volume media by then; the OS window (whose volume is the root being waited for) goes last.
static NativeUfsBlock *gPendingDevice[4];
static unsigned gPending;
static bool gPendingAttached[4];
static char gPendingUuid[4][37];
static UfsRootPlan gPublicationPlan;
static NativeUfs *gPendingProvider;

static bool mediaWithUuidExists (const char *uuid, NativeUfsBlock *window)
{
  OSDictionary *matching = IOService::serviceMatching ("IOMedia");
  OSDictionary *properties = nullptr;
  OSString *wanted = nullptr;
  const bool exact = (uuid && uuid[0]);
  bool ready = (matching != nullptr);
  if (ready && exact) {
    properties = OSDictionary::withCapacity (1);
    wanted = OSString::withCString (uuid);
    ready = properties && wanted && properties->setObject ("UUID", wanted) &&
            matching->setObject ("IOPropertyMatch", properties);
  }
  bool found = false;
  if (ready) {
    OSIterator *iterator = IOService::getMatchingServices (matching);
    if (iterator) {
      for (unsigned matches = 0; matches < 64 && !found; ++matches) {
        IORegistryEntry *media = OSDynamicCast (IORegistryEntry, iterator->getNextObject ());
        if (!media) break;
        OSString *id = OSDynamicCast (OSString, media->getProperty ("UUID"));
        if (!exact && (!id || !id->getLength ())) continue;
        IORegistryIterator *parents = IORegistryIterator::iterateOver (
          media, gIOServicePlane, kIORegistryIterateRecursively | kIORegistryIterateParents);
        if (parents) {
          found = ufsMediaHasAncestor (*parents, window);
          parents->release ();
        }
        if (found && !exact && id) {
          IOLog ("NativeUfs: %s discovered child IOMedia UUID=%s\n",
                 window ? window->windowLabel () : "?", id->getCStringNoCopy ());
        }
      }
      iterator->release ();
    }
  }
  OSSafeReleaseNULL (wanted);
  OSSafeReleaseNULL (properties);
  OSSafeReleaseNULL (matching);
  return found;
}

static void captureMissingMedia (const char *uuid)
{
  int used = snprintf (gRootMediaText, sizeof (gRootMediaText), "Waiting for signed UUID %s\n", uuid);
  OSDictionary *matching = IOService::serviceMatching ("IOMedia");
  OSIterator *iterator = matching ? IOService::getMatchingServices (matching) : nullptr;
  unsigned count = 0;
  while (iterator && used < int (sizeof (gRootMediaText)) - 180 && count++ < 8) {
    IOService *media = OSDynamicCast (IOService, iterator->getNextObject ());
    if (!media) break;
    OSString *id = OSDynamicCast (OSString, media->getProperty ("UUID"));
    OSString *bsd = OSDynamicCast (OSString, media->getProperty (kIOBSDNameKey));
    OSNumber *size = OSDynamicCast (OSNumber, media->getProperty ("Size"));
    used += snprintf (gRootMediaText + used, sizeof (gRootMediaText) - used,
                      "media %.24s bytes=%llx uuid=%.36s\n",
                      bsd ? bsd->getCStringNoCopy () : "-", size ? size->unsigned64BitValue () : 0ULL,
                      id ? id->getCStringNoCopy () : "-");
  }
  OSSafeReleaseNULL (iterator);
  OSSafeReleaseNULL (matching);
  IOLog ("NativeUfs: missing media snapshot:\n%s", gRootMediaText);
}

// Used only for objects that were never started/published. Started objects
// retain their owner references even on a later failure; clients can have I/O.
static void discardPendingWindow (unsigned index)
{
  NativeUfsBlock *device = gPendingDevice[index];
  if (!device) return;
  if (gPendingAttached[index]) device->detach (gPendingProvider);
  gPendingAttached[index] = false;
  gPendingDevice[index] = nullptr;
  device->release ();
}

static void publishThread (void *, wait_result_t)
{
  struct Operations {
    bool start (unsigned index) {
      NativeUfsBlock *device = gPendingDevice[index];
      gRootDiagnostic.stage = "root window service start";
      gRootDiagnostic.publicationPhase = static_cast<unsigned> (UfsRootPhase::Start);
      gRootDiagnostic.publicationWindow = index;
      if (!device->start (gPendingProvider)) return false;
      native_ufs_blocks_published = native_ufs_blocks_published + 1;
      IOLog ("NativeUfs: published %s\n", device->windowLabel ());
      return true;
    }
    bool wait (unsigned index) {
      NativeUfsBlock *device = gPendingDevice[index];
      const char *uuid = gPendingUuid[index];
      gRootDiagnostic.stage = "media publication";
      gRootDiagnostic.publicationPhase = static_cast<unsigned> (UfsRootPhase::Media);
      gRootDiagnostic.publicationWindow = index;
      bool ready = false;
      // Diagnostic mode affects reporting only, never the dependency gate.
      for (unsigned tick = 0; tick <= 1500; ++tick) {
        ready = mediaWithUuidExists (uuid, device);
        if (ready || tick == 1500) break;
        IOSleep (20);
      }
      IOLog ("NativeUfs: %s volume %s %s\n", device->windowLabel (), uuid, ready ? "ready" : "not ready");
      if (!ready) captureMissingMedia (uuid);
      return ready;
    }
    void discard (unsigned index) { discardPendingWindow (index); }
  } operations;
  UfsRootPublicationResult result = ufsPublishRootWindows (operations, gPublicationPlan);
  if (result.phase == UfsRootPhase::Complete) {
    __atomic_store_n (&native_ufs_publish_done, 1U, __ATOMIC_RELEASE);
  }
  if (result.phase != UfsRootPhase::Complete) {
    gRootDiagnostic.result = result.phase == UfsRootPhase::Start ? kIOReturnIOError : kIOReturnTimeout;
    const char *reason = result.phase == UfsRootPhase::Start ? "root window service start failed" :
      (!strcmp (gPendingDevice[result.index]->windowLabel (), "SystemOS") ?
       "SystemOS signed volume not found" : "signed root window volume not found");
    IOLog ("NativeUfs: root publisher stopped at window %u; published=%u\n", result.index, result.published);
    // Start failures have already released their unpublished object; do not
    // dereference it here. The media-failure object is deliberately retained.
    rootDiagnosticFailure (reason);
  }
  gPendingProvider->release ();  // Balanced with successful thread dispatch.
}

// Memory snapshot (native-ufs-probe=13): root mode as usual, then, after a delay, the kernel's own
// page counters on the panic screen. Observation only.
extern "C" {
extern unsigned int vm_page_free_count, vm_page_active_count, vm_page_inactive_count,
  vm_page_wire_count, vm_page_speculative_count, vm_page_purgeable_count;
extern uint32_t vm_page_pages;
extern unsigned int memorystatus_available_pages;
extern int nprocs;
}

static void statsThread (void *argument, wait_result_t)
{
  unsigned delay = static_cast<unsigned> (reinterpret_cast<uintptr_t> (argument));
  IOSleep (delay * 1000);
  panic ("NATIVE_UFS memory snapshot after %u s\n"
         "pages total=%u free=%u active=%u inactive=%u wired=%u spec=%u purgeable=%u\n"
         "available=%u max_mem=%llx procs=%d blocks=%llu\n",
         delay, vm_page_pages, vm_page_free_count, vm_page_active_count, vm_page_inactive_count,
         vm_page_wire_count, vm_page_speculative_count, vm_page_purgeable_count,
         memorystatus_available_pages, max_mem, nprocs, native_ufs_block_reads);
}

// Storage discovery report (native-ufs-probe=12): a separate thread waits for the original
// IOStorageFamily to publish IOMedia for the root windows, then shows what exists on the screen.
// It must not run inside the matching thread that is starting NativeUfs.
static char gMediaReport[3000];

static void mediaReportThread (void *, wait_result_t)
{
  unsigned count = 0;
  for (unsigned tick = 0; tick < 200; tick++) {      // up to 20 s
    OSDictionary *matching = IOService::serviceMatching ("IOMedia");
    OSIterator *iterator = matching ? IOService::getMatchingServices (matching) : nullptr;
    count = 0;
    if (iterator) {
      while (iterator->getNextObject ()) {
        count++;
      }
      iterator->release ();
    }
    if (matching) {
      matching->release ();
    }
    if (count >= 4) {
      break;
    }
    IOSleep (100);
  }
  IOSleep (500);
  int used = snprintf (gMediaReport, sizeof (gMediaReport),
                       "NATIVE_UFS media report: published=%u reads=%llu failures=%llu media=%u\n",
                       native_ufs_blocks_published, native_ufs_block_reads, native_ufs_block_failures, count);
  OSDictionary *matching = IOService::serviceMatching ("IOMedia");
  OSIterator *iterator = matching ? IOService::getMatchingServices (matching) : nullptr;
  while (iterator && used < int (sizeof (gMediaReport)) - 200) {
    IOService *media = OSDynamicCast (IOService, iterator->getNextObject ());
    if (!media) {
      break;
    }
    OSString *uuid = OSDynamicCast (OSString, media->getProperty ("UUID"));
    OSString *bsd = OSDynamicCast (OSString, media->getProperty (kIOBSDNameKey));
    OSString *content = OSDynamicCast (OSString, media->getProperty ("Content"));
    OSNumber *size = OSDynamicCast (OSNumber, media->getProperty ("Size"));
    used += snprintf (gMediaReport + used, sizeof (gMediaReport) - used, "%s %s size=%llx uuid=%s\n",
                      bsd ? bsd->getCStringNoCopy () : "-", content ? content->getCStringNoCopy () : "-",
                      size ? size->unsigned64BitValue () : 0ULL, uuid ? uuid->getCStringNoCopy () : "-");
  }
  if (iterator) {
    iterator->release ();
  }
  if (matching) {
    matching->release ();
  }
  panic ("%s", gMediaReport);
}
#else
// Probe-only build: record the reason without the publication diagnostics.
static void rootDiagnosticFailure (const char *reason)
{
  native_ufs_root_failure = reason;
}
#endif

// Kernel-side root handoff: fill the loader-reserved ramdisk with the "OS" window
// read from UFS. Called from IOFindBSDRoot before mdevadd; a no-op unless
// native-ufs-fill is on the command line.
static uint64_t gFillBytes, gFillFnv, gFillHead, gFillTail, gFillBase;
static uint32_t gFillCrc;
static uint32_t gChunkCrc[192];
static int gChunks;

extern "C" uint32_t crc32 (uint32_t crc, const void *buf, size_t size);
extern "C" unsigned long gPhysBase, gPhysSize, gVirtBase;
extern "C" void pmap_protect (pmap_t pmap, vm_map_address_t start, vm_map_address_t end, vm_prot_t prot);

extern "C" void
native_ufs_fill_report (void)
{
  if (gFillBytes == 0) return;
  {
    uint32_t now = crc32 (0, (const void *)gFillBase, (size_t)gFillBytes);
    IOLog ("HOUJI-FILL: bytes=%llu fnv=%016llx crc=%08x head=%016llx tail=%016llx\n",
           gFillBytes, gFillFnv, (unsigned)now, gFillHead, gFillTail);
    IOLog ("HOUJI-FILL2: now=%08x fill=%08x %s\n",
           (unsigned)now, (unsigned)gFillCrc,
           (now == gFillCrc) ? "MATCH" : "DIFF-RAMDISK-CHANGED");
    IOLog ("HOUJI-RAMD: va=%#llx bytes=%llu physBase=%#lx physSize=%#lx virtBase=%#lx inside=%d\n",
           (unsigned long long)gFillBase, gFillBytes,
           gPhysBase, gPhysSize, gVirtBase,
           (gFillBase >= gVirtBase && (gFillBase - gVirtBase) < gPhysSize) ? 1 : 0);
    {
      int changed = 0;
      int i;
      for (i = 0; i < gChunks; i++) {
        uint64_t off = (uint64_t)i << 24;
        uint64_t n = gFillBytes - off;
        uint32_t c;
        if (n > (16ULL << 20)) n = 16ULL << 20;
        c = crc32 (0, (const void *)(gFillBase + off), (size_t)n);
        if (c != gChunkCrc[i]) {
          if (changed < 8) {
            IOLog ("HOUJI-CHUNK: idx %d off=%lluMiB fill=%08x now=%08x\n",
                   i, (unsigned long long)(off >> 20), gChunkCrc[i], (unsigned)c);
          }
          changed++;
        }
      }
      IOLog ("HOUJI-CHUNKS: total=%d changed=%d\n", gChunks, changed);
    }
  }
}

extern "C" boolean_t native_ufs_fill_ramdisk (vm_offset_t base, vm_size_t size)
{
  unsigned enabled = 0;
  PE_parse_boot_argn ("native-ufs-fill", &enabled, sizeof (enabled));
  if (!enabled || !base || size < 4096) return true;
  const char *why = "";
  if (!hostBringUp (&why)) {
    IOLog ("NativeUfs: fill bring-up failed: %s\n", why);
    return false;
  }
  RootLayout *layout = static_cast<RootLayout *> (IOMalloc (sizeof (RootLayout)));
  if (!layout) return false;
  bool found = findRootLayout (layout, &why);
  if (!found || layout->manifestStatus != 0) {
    IOLog ("NativeUfs: fill layout failed: %s status=%u\n", found ? "manifest" : why, layout->manifestStatus);
    IOFree (layout, sizeof (RootLayout));
    return false;
  }
  gStoreGeometry.valid = true;
  gStoreGeometry.first = layout->userdataFirst;
  gStoreGeometry.last = layout->userdataLast;
  gStoreGeometry.imageBytes = layout->imageBytes;
  IOLog ("HOUJI-LOG: geometry first=%llu last=%llu image=%llu\n",
      (unsigned long long)gStoreGeometry.first, (unsigned long long)gStoreGeometry.last,
      (unsigned long long)gStoreGeometry.imageBytes);
  const RootWindow *os = nullptr;
  for (unsigned i = 0; i < layout->windows; ++i) {
    if (!strcmp (layout->window[i].name, "OS")) os = &layout->window[i];
  }
  if (!os) {
    IOLog ("NativeUfs: fill: no OS window\n");
    IOFree (layout, sizeof (RootLayout));
    return false;
  }
  uint64_t bytes = os->size < size ? os->size : (uint64_t)size;
  IOLog ("NativeUfs: fill %llu MiB from window %s\n", bytes >> 20, os->name);
  const uint32_t chunkBlocks = kDataMax / 4096; // HOUJI-FILL-128K: full-size DMA reads (speed)
  for (uint64_t done = 0; done < bytes; ) {
    uint32_t blocks = (uint32_t)((bytes - done) / 4096);
    if (blocks > chunkBlocks) blocks = chunkBlocks;
    uint64_t lba = layout->userdataFirst + (os->offset + done) / 4096;
    IOReturn r = hostRead4k (0, lba, blocks, (void *)(base + done));
    if (r != kIOReturnSuccess) {
      IOLog ("NativeUfs: fill read failed at %llu/%llu (%x)\n", done, bytes, r);
      IOFree (layout, sizeof (RootLayout));
      return false;
    }
    done += (uint64_t)blocks * 4096;
    if ((done & ((256ULL << 20) - 1)) == 0) {
      IOLog ("NativeUfs: fill %llu/%llu MiB\n", done >> 20, bytes >> 20);
    }
  }
  /* HOUJI-RAMDISK-FLUSH: push the cached fill writes back to DRAM so the md/@apfs
   * page-in path (which may read via a different alias) sees the data on real HW. */
  for (uint64_t off = 0; off < bytes; off += (16ULL << 20)) {
    uint64_t n = bytes - off;
    if (n > (16ULL << 20)) n = (16ULL << 20);
    flush_dcache ((vm_offset_t)(base + off), (unsigned)n, 0);
  }
  /* HOUJI-FILL-VERIFY: sampled FNV-1a (first qword of every 4 KiB block) plus
   * head/tail qwords; compare against the host-side hash of the source volume. */
  {
    uint64_t fnv = 1469598103934665603ULL;
    for (uint64_t off = 0; off + 4096 <= bytes; off += 4096) {
      fnv = (fnv ^ *(volatile uint64_t *)(base + off)) * 1099511628211ULL;
      fnv = (fnv ^ *(volatile uint64_t *)(base + off + 0x800)) * 1099511628211ULL;
      fnv = (fnv ^ *(volatile uint64_t *)(base + off + 0xFF8)) * 1099511628211ULL;
    }
    uint64_t head = *(volatile uint64_t *)(base);
    uint64_t tail = *(volatile uint64_t *)(base + bytes - 8);
    gFillCrc = crc32 (0, (const void *)base, (size_t)bytes);
    gChunks = 0;
    for (uint64_t off = 0; off < bytes && gChunks < 192; off += (16ULL << 20)) {
      uint64_t n = bytes - off;
      if (n > (16ULL << 20)) n = 16ULL << 20;
      gChunkCrc[gChunks++] = crc32 (0, (const void *)(base + off), (size_t)n);
    }
    gFillBytes = bytes; gFillFnv = fnv; gFillHead = head; gFillTail = tail; gFillBase = base;
    IOLog ("NativeUfs: fill verify fnv=%016llx crc=%08x head=%016llx tail=%016llx\n",
           fnv, (unsigned)gFillCrc, head, tail);
    /* HOUJI-RO: write-protect the ramdisk so any post-fill kernel write traps. */
    {
      unsigned long long pstart = ((unsigned long long)base) & ~0xFFFULL;
      unsigned long long pend = (((unsigned long long)base) + bytes + 0xFFFULL) & ~0xFFFULL;
      pmap_protect (kernel_pmap, pstart, pend, 1 /* VM_PROT_READ */);
      IOLog ("NativeUfs: ramdisk write-protected %#llx+%#llx\n", pstart, pend - pstart);
    }
  }
  if (logMode ()) {
    uint8_t *logbuf = static_cast<uint8_t *> (IOMalloc ((1 << 23) + 4096));
    thread_t logthread = NULL;
    if (logbuf && kernel_thread_start ((thread_continue_t)houjiLogThread, logbuf, &logthread) == KERN_SUCCESS) {
      thread_deallocate (logthread);
      IOLog ("HOUJI-LOG: snapshot thread started\n");
    }
  }
  IOFree (layout, sizeof (RootLayout));
  IOLog ("NativeUfs: fill complete %llu MiB\n", bytes >> 20);
  return true;
}

/*
 * HOUJI-UFS-MD: serve md block I/O directly from a named userdata window, so an APFS container
 * no longer has to be resident in RAM. nx_dev_init refuses any device smaller than the container
 * it describes (error 92), so a truncated ramdisk is not an option on a 12 GB phone with an
 * 8 GiB window; reading through the same window layout the fill uses is.
 */
struct HoujiMdWindow {
  char name[16];
  uint64_t firstLba;      /* absolute 4 KiB LBA of the window start */
  uint64_t size;          /* window length in bytes */
};

static HoujiMdWindow gMdWindows[4];
static unsigned gMdWindowCount = 0;
static IOLock *gMdLock = nullptr;
static uint8_t *gMdCache = nullptr;
static int gMdCacheWin = -1;
static uint64_t gMdCacheOff = 0;
static uint64_t gMdCacheLen = 0;

extern "C" int native_ufs_md_init (void)
{
  const char *why = "";
  if (gMdWindowCount) return 0;
  if (!hostBringUp (&why)) { IOLog ("NativeUfs: md bring-up failed: %s\n", why); return -1; }
  houjiPublishPmgrNub ();
  RootLayout *layout = static_cast<RootLayout *> (IOMalloc (sizeof (RootLayout)));
  if (!layout) return -2;
  if (!findRootLayout (layout, &why) || layout->manifestStatus != 0) {
    IOLog ("NativeUfs: md layout failed: %s status=%u\n", why, layout->manifestStatus);
    IOFree (layout, sizeof (RootLayout));
    return -3;
  }
  unsigned n = layout->windows;
  if (n > 4) n = 4;
  for (unsigned i = 0; i < n; i++) {
    HoujiMdWindow *w = &gMdWindows[i];
    const char *src = layout->window[i].name;
    unsigned j = 0;
    for (; j < 15 && src[j]; j++) w->name[j] = src[j];
    w->name[j] = 0;
    w->firstLba = layout->userdataFirst + layout->window[i].offset / 4096;
    w->size = layout->window[i].size;
    IOLog ("HOUJI-UFS-MD: window %u %s lba=%llu bytes=%llu\n", i, w->name,
        (unsigned long long) w->firstLba, (unsigned long long) w->size);
  }
  gMdWindowCount = n;
  gStoreGeometry.valid = true;
  gStoreGeometry.first = layout->userdataFirst;
  gStoreGeometry.last = layout->userdataLast;
  gStoreGeometry.imageBytes = layout->imageBytes;
  IOLog ("HOUJI-LOG: geometry first=%llu last=%llu image=%llu\n",
      (unsigned long long) gStoreGeometry.first, (unsigned long long) gStoreGeometry.last,
      (unsigned long long) gStoreGeometry.imageBytes);
  gMdLock = IOLockAlloc ();
  gMdCache = static_cast<uint8_t *> (IOMalloc (kDataMax));
  if (!gMdLock || !gMdCache) { IOFree (layout, sizeof (RootLayout)); return -4; }
  IOFree (layout, sizeof (RootLayout));
  IOLog ("HOUJI-UFS-MD: ready windows=%u cache=%u\n", gMdWindowCount, kDataMax);
	if (logMode ()) {
		/* Open and prove the log window here: a silent failure left stale windows on device. */
		uint64_t logFirst = 0, logBlocks = 0;
		const char *logWhy = "";
		if (native_ufs_log_open (&logFirst, &logBlocks, &logWhy) == 0) {
			uint8_t *probeBuf = static_cast<uint8_t *> (IOMalloc ((1 << 23) + 4096));
			int probeRc = probeBuf ? houjiLogWriteSnapshot (probeBuf, 0) : -4;
			if (probeBuf) {
				IOFree (probeBuf, (1 << 23) + 4096);
			}
			IOLog ("HOUJI-LOG: md write %s rc=%d scsi=%x sense=%x result=%x\n",
			    probeRc == 0 ? "ok" : "failed", probeRc,
			    (unsigned)gRootDiagnostic.scsi, (unsigned)gRootDiagnostic.sense,
			    (unsigned)gRootDiagnostic.result);
		} else {
			IOLog ("HOUJI-LOG: md open refused (%s)\n", logWhy ? logWhy : "?");
		}
	}
  if (logMode ()) {
    uint8_t *logbuf = static_cast<uint8_t *> (IOMalloc ((1 << 23) + 4096));
    thread_t logthread = NULL;
    if (logbuf && kernel_thread_start ((thread_continue_t)houjiLogThread, logbuf, &logthread) == KERN_SUCCESS) {
      thread_deallocate (logthread);
      IOLog ("HOUJI-LOG: snapshot thread started (md)\n");
    } else {
      if (logbuf) IOFree (logbuf, (1 << 23) + 4096);
    }
  }
  houjiInstallExit ();
  houjiStartBootGuard ();
  houjiStartHardReboot ();
  return 0;
}

extern "C" uint64_t native_ufs_md_window_bytes (const char *name)
{
  for (unsigned i = 0; i < gMdWindowCount; i++)
    if (!strncmp (gMdWindows[i].name, name, sizeof (gMdWindows[i].name))) return gMdWindows[i].size;
  return 0;
}

/* Copy len bytes at window-relative off into dst. len <= kDataMax, dst any kernel VA. */
static int mdFillCache (int win, uint64_t off)
{
  HoujiMdWindow *w = &gMdWindows[win];
  uint64_t start = off & ~0xFFFULL;
  if (start >= w->size) return -1;
  uint64_t len = w->size - start;
  if (len > kDataMax) len = kDataMax;
  len &= ~0xFFFULL;
  if (!len) return -2;
  uint32_t blocks = (uint32_t) (len / 4096);
  if (hostRead4k (0, w->firstLba + start / 4096, blocks, gMdCache) != kIOReturnSuccess) {
    IOLog ("NativeUfs: md read failed win=%s lba=%llu blocks=%u\n", w->name,
        (unsigned long long) (w->firstLba + start / 4096), blocks);
    return -3;
  }
  gMdCacheWin = win; gMdCacheOff = start; gMdCacheLen = len;
  return 0;
}

extern "C" int native_ufs_md_read (const char *name, uint64_t off, void *dst, uint64_t len)
{
  if (!gMdWindowCount || !gMdCache) return -10;
  int win = -1;
  for (unsigned i = 0; i < gMdWindowCount; i++)
    if (!strncmp (gMdWindows[i].name, name, sizeof (gMdWindows[i].name))) { win = (int) i; break; }
  if (win < 0) return -11;
  if (!len) return 0;
  if (off + len > gMdWindows[win].size) return -12;

  uint8_t *out = static_cast<uint8_t *> (dst);
  IOLockLock (gMdLock);
  while (len) {
    if (gMdCacheWin != win || off < gMdCacheOff || off + 1 > gMdCacheOff + gMdCacheLen) {
      if (mdFillCache (win, off) != 0) { IOLockUnlock (gMdLock); return -13; }
    }
    uint64_t take = gMdCacheOff + gMdCacheLen - off;
    if (take > len) take = len;
    memcpy (out, gMdCache + (off - gMdCacheOff), (size_t) take);
    off += take; out += take; len -= take;
  }
  IOLockUnlock (gMdLock);
  return 0;
}

/*
 * HOUJI-UFS-DATA: write-through for a md window. Only the Data window is written; the first
 * write opens exactly that LBA range with the same bookkeeping the persistent store uses, so
 * hostWrite4k refuses anything outside it. Reads keep going through mdFillCache, whose
 * contents are dropped before and after each write.
 */
static int gMdWriteWin = -1;

extern "C" int native_ufs_md_write (const char *name, uint64_t off, const void *src, uint64_t len)
{
  if (!gMdWindowCount || !gMdLock || !src) return -10;
  int win = -1;
  for (unsigned i = 0; i < gMdWindowCount; i++)
    if (!strncmp (gMdWindows[i].name, name, sizeof (gMdWindows[i].name))) { win = (int) i; break; }
  if (win < 0) return -11;
  if (!len) return 0;
  if (off > gMdWindows[win].size || len > gMdWindows[win].size - off) return -12;
  if (gMdWriteWin < 0) {
    uint64_t blocks = gMdWindows[win].size / 4096;
    if (!hostStoreOpen (gMdWindows[win].firstLba, blocks)) {
      IOLog ("NativeUfs: md write window %s refused lba=%llu blocks=%llu\n", name,
          (unsigned long long) gMdWindows[win].firstLba, (unsigned long long) blocks);
      return -14;
    }
    gMdWriteWin = win;
    IOLog ("NativeUfs: md write window %s open lba=%llu blocks=%llu\n", name,
        (unsigned long long) gMdWindows[win].firstLba, (unsigned long long) blocks);
  }
  if (gMdWriteWin != win) return -15;

  IOLockLock (gMdLock);
  gMdCacheWin = -1; gMdCacheLen = 0;
  IOLockUnlock (gMdLock);

  const uint8_t *p = static_cast<const uint8_t *> (src);
  uint64_t at = off;
  int rc = 0;
  while (len) {
    uint32_t inBlock = (uint32_t) (at & 0xFFF);
    if (inBlock == 0 && len >= 4096) {
      uint32_t chunk = (uint32_t) (len < kDataMax ? len : kDataMax);
      chunk &= ~0xFFFu;
      if (!chunk) chunk = 4096;
      if (hostWrite4k (0, gMdWindows[win].firstLba + (at >> 12), chunk >> 12, p, true) != kIOReturnSuccess) {
        rc = -13; break;
      }
      at += chunk; p += chunk; len -= chunk;
      continue;
    }
    uint8_t *tmp = static_cast<uint8_t *> (IOMalloc (4096));
    uint32_t span = (uint32_t) ((len < (4096 - inBlock)) ? len : (4096 - inBlock));
    if (!tmp) { rc = -16; break; }
    if (native_ufs_md_read (name, at & ~0xFFFULL, tmp, 4096) != 0) { IOFree (tmp, 4096); rc = -17; break; }
    memcpy (tmp + inBlock, p, span);
    bool ok = hostWrite4k (0, gMdWindows[win].firstLba + ((at & ~0xFFFULL) >> 12), 1, tmp, true) == kIOReturnSuccess;
    IOFree (tmp, 4096);
    if (!ok) { rc = -18; break; }
    at += span; p += span; len -= span;
  }

  IOLockLock (gMdLock);
  gMdCacheWin = -1; gMdCacheLen = 0;
  IOLockUnlock (gMdLock);
  return rc;
}

// Step3: fill the second reserved ramdisk (rd2) from the SystemOS window.
extern "C" boolean_t native_ufs_fill2 (vm_offset_t base, vm_size_t size)
{
  if (!base || size < 4096) return true;
  const char *why = "";
  if (!hostBringUp (&why)) { IOLog ("NativeUfs: fill2 bring-up failed: %s\n", why); return false; }
  RootLayout *layout = static_cast<RootLayout *> (IOMalloc (sizeof (RootLayout)));
  if (!layout) return false;
  if (!findRootLayout (layout, &why) || layout->manifestStatus != 0) {
    IOLog ("NativeUfs: fill2 layout failed: %s status=%u\n", why, layout->manifestStatus);
    IOFree (layout, sizeof (RootLayout)); return false;
  }
  const RootWindow *sysos = nullptr;
  for (unsigned i = 0; i < layout->windows; ++i)
    if (!strcmp (layout->window[i].name, "SystemOS")) sysos = &layout->window[i];
  if (!sysos) { IOLog ("NativeUfs: fill2 no SystemOS window\n"); IOFree (layout, sizeof (RootLayout)); return false; }
  uint64_t bytes = sysos->size < size ? sysos->size : (uint64_t)size;
  IOLog ("NativeUfs: fill2 %llu MiB from window %s\n", bytes >> 20, sysos->name);
  const uint32_t chunkBlocks = kDataMax / 4096;
  for (uint64_t done = 0; done < bytes; ) {
    uint32_t blocks = (uint32_t)((bytes - done) / 4096);
    if (blocks > chunkBlocks) blocks = chunkBlocks;
    uint64_t lba = layout->userdataFirst + (sysos->offset + done) / 4096;
    IOReturn r = hostRead4k (0, lba, blocks, (void *)(base + done));
    if (r != kIOReturnSuccess) {
      IOLog ("NativeUfs: fill2 read failed at %llu/%llu (%x)\n", done, bytes, r);
      IOFree (layout, sizeof (RootLayout)); return false;
    }
    done += (uint64_t)blocks * 4096;
    if ((done & ((256ULL << 20) - 1)) == 0) IOLog ("NativeUfs: fill2 %llu/%llu MiB\n", done >> 20, bytes >> 20);
  }
  for (uint64_t off = 0; off < bytes; off += (16ULL << 20)) {
    uint64_t n = bytes - off; if (n > (16ULL << 20)) n = 16ULL << 20;
    flush_dcache ((vm_offset_t)(base + off), (unsigned)n, 0);
  }
  {
    uint32_t crc = crc32 (0, (const void *)base, (size_t)bytes);
    uint64_t head = *(volatile uint64_t *)base;
    uint64_t tail = *(volatile uint64_t *)(base + bytes - 8);
    IOLog ("NativeUfs: fill2 verify crc=%08x head=%016llx tail=%016llx\n", crc, head, tail);
    pmap_protect (kernel_pmap, ((unsigned long long)base) & ~0xFFFULL,
        (((unsigned long long)base) + bytes + 0xFFFULL) & ~0xFFFULL, 1);
  }
  IOFree (layout, sizeof (RootLayout));
  IOLog ("NativeUfs: fill2 complete %llu MiB\n", bytes >> 20);
  return true;
}

bool NativeUfs::start (IOService *provider)
{
  unsigned probe = 0, rootMode = 0;
  PE_parse_boot_argn ("native-ufs-probe", &probe, sizeof (probe));
  PE_parse_boot_argn ("native-ufs-root", &rootMode, sizeof (rootMode));
  native_ufs_probe_requested = probe != 0;
  // Default: match for observability only, never touch the controller. Hardware work runs once,
  // from the root-device personality; the ufshc nub match stays observation-only.
  if ((!probe && !rootMode) || !OSDynamicCast (IOPlatformExpertDevice, provider)) {
    return false;
  }
  unsigned diagnostic = 0;
  PE_parse_boot_argn ("native-ufs-diagnostics", &diagnostic, sizeof (diagnostic));
  gRootDiagnosticEnabled = diagnostic == 1;
  if (probe == 2) {
    inspect ();
  }
  if (probe == 8) {
    inspectContextBanks ();
  }
  if (probe == 7) {
    inspectSmmu ();
  }
  if (probe == 6) {
    dumpFirmwareList ();
  }
  if ((probe >= 3 && probe <= 5) || probe == 9) {
    adoptAndRead (probe);
  }
  if (probe == 15) {
    // QEMU self-test: a synthetic firmware table in ordinary RAM, then the real
    // planner and configure path, then the resulting table.
    volatile uint32_t *fake = static_cast<volatile uint32_t *> (IOMalloc (0x10000));
    if (!fake) panic ("NATIVE_UFS smmu self-test: allocation failed");
    for (unsigned i = 0; i < 0x10000 / 4; i++) fake[i] = 0;
    fake[0x20 / 4] = (1U << 30) | 64;
    fake[0x24 / 4] = (2U << 28) | 8;
    fake[0x28 / 4] = (1U << 12) | (3U << 8) | (3U << 4) | 3U;
    fake[0x800 / 4] = 0x80000060U;
    fake[0xc00 / 4] = 0U;
    char selfBefore[768];
    smmuFormatTable (reinterpret_cast<uintptr_t> (fake), selfBefore, sizeof selfBefore);
    UfsSmmuPlan plan = planUfsSmmu (0x60, 0x80000000ULL, 4096,
      [fake](unsigned offset) { return fake[offset / 4]; });
    const char *result = plan.error ? plan.error : "ok";
    if (!plan.error) {
      result = configureUfsSmmu (plan, 0x60,
        [fake](unsigned offset) { return fake[offset / 4]; },
        [fake](unsigned offset, uint32_t value) { fake[offset / 4] = value; __asm__ volatile ("dsb sy" ::: "memory"); });
      if (!result) result = "configured";
    }
    char selfAfter[768];
    smmuFormatTable (reinterpret_cast<uintptr_t> (fake), selfAfter, sizeof selfAfter);
    panic ("NATIVE_UFS smmu self-test\nplan slot=%u bank=%u reuse=%u adopt=%u relocate=%u->%u result=%s\nbefore %s\nafter %s",
           plan.slot, plan.bank, plan.reuse, plan.adoptBank, plan.relocate, plan.relocateTo, result, selfBefore, selfAfter);
  }
  if (probe == 16) {
    const char *why = "";
    IOLog ("NativeUfs: probe=16 (read-only SM8650 UFS bring-up & GPT discovery)\n");
    if (!hostBringUp (&why)) {
      IOLog ("NativeUfs: probe=16 bring-up failed: %s\n", why);
      return false;
    }
    RootLayout *layout = static_cast<RootLayout *> (IOMalloc (sizeof (RootLayout)));
    if (!layout || !findRootLayout (layout, &why)) {
      IOLog ("NativeUfs: probe=16 GPT scan failed: %s\n", layout ? why : "alloc");
      if (layout) IOFree (layout, sizeof (RootLayout));
      return false;
    }
    IOLog ("NativeUfs: probe=16 PASS first=%llu last=%llu magic=%08x/%08x ext4=%04x manifest=%u windows=%u\n",
           static_cast<unsigned long long> (layout->userdataFirst),
           static_cast<unsigned long long> (layout->userdataLast),
           layout->magic0, layout->magic1, layout->ext4Magic, layout->manifestStatus, layout->windows);
    IOFree (layout, sizeof (RootLayout));
    return true;
  }
  if (probe == 10) {
    // Read-only check before anything is flashed: LUN 0 GPT -> "userdata" -> its first block.
    const char *why = "";
    if (!hostBringUp (&why)) {
      panic ("NATIVE_UFS root check: bring-up failed: %s", why);
    }
    RootLayout *layout = static_cast<RootLayout *> (IOMalloc (sizeof (RootLayout)));
    if (!layout || !findRootLayout (layout, &why)) {
      panic ("NATIVE_UFS root check: %s", why);
    }
    panic ("NATIVE_UFS root check\n"
           "userdata first=%llx last=%llx\n"
           "block0 magic %08x %08x ext4magic=%04x ext4blocks=%u\n"
           "manifest status=%u windows=%u",
           layout->userdataFirst, layout->userdataLast, layout->magic0, layout->magic1,
           layout->ext4Magic, layout->ext4Blocks, layout->manifestStatus, layout->windows);
  }
  if (probe == 11) {
    // After the root image is flashed: manifest, then each window's own GPT (sector 1 of the
    // attached dmg disk image carries "EFI PART"). Read-only.
    const char *why = "";
    if (!hostBringUp (&why)) {
      panic ("NATIVE_UFS root windows: bring-up failed: %s", why);
    }
    RootLayout *layout = static_cast<RootLayout *> (IOMalloc (sizeof (RootLayout)));
    if (!layout || !findRootLayout (layout, &why)) {
      panic ("NATIVE_UFS root windows: %s", why);
    }
    uint32_t sig[4][2] = {};
    uint32_t seen[4] = {};
    for (uint32_t index = 0; index < layout->windows && index < 4; index++) {
      uint64_t absolute = layout->userdataFirst * 4096ULL + layout->window[index].offset;
      if (ensureScratch () && hostRead4k (0, absolute / 4096, 1, gScratch) == kIOReturnSuccess) {
        seen[index] = 1;
        sig[index][0] = le32 (gScratch + 512);
        sig[index][1] = le32 (gScratch + 516);
      }
    }
    panic ("NATIVE_UFS root windows\n"
           "userdata first=%llx last=%llx manifest status=%u windows=%u\n"
           "w0 %s off=%llx size=%llx gpt=%08x %08x read=%u\n"
           "w1 %s off=%llx size=%llx gpt=%08x %08x read=%u\n"
           "w0 sha %08x %08x %08x %08x\n"
           "w1 sha %08x %08x %08x %08x",
           layout->userdataFirst, layout->userdataLast, layout->manifestStatus, layout->windows,
           layout->window[0].name, layout->window[0].offset, layout->window[0].size, sig[0][0], sig[0][1], seen[0],
           layout->window[1].name, layout->window[1].offset, layout->window[1].size, sig[1][0], sig[1][1], seen[1],
           be32w (layout->window[0].sha256), be32w (layout->window[0].sha256 + 4), be32w (layout->window[0].sha256 + 8), be32w (layout->window[0].sha256 + 12),
           be32w (layout->window[1].sha256), be32w (layout->window[1].sha256 + 4), be32w (layout->window[1].sha256 + 8), be32w (layout->window[1].sha256 + 12));
  }
  if (probe == 14) {
    // Immediate memory snapshot at root-device start, before the userspace that triggers jetsam.
    panic ("NATIVE_UFS early memory snapshot\n"
           "pages total=%u free=%u active=%u inactive=%u wired=%u spec=%u purgeable=%u\n"
           "available=%u max_mem=%llx procs=%d",
           vm_page_pages, vm_page_free_count, vm_page_active_count, vm_page_inactive_count,
           vm_page_wire_count, vm_page_speculative_count, vm_page_purgeable_count,
           memorystatus_available_pages, max_mem, nprocs);
  }
#if defined(NATIVE_UFS_ROOT_PUBLICATION) && NATIVE_UFS_ROOT_PUBLICATION
  if (probe == 13) {
    unsigned delay = 12;
    PE_parse_boot_argn ("native-ufs-stats-delay", &delay, sizeof (delay));
    if (!startRoot (provider)) {
      panic ("NATIVE_UFS memory snapshot: root start failed");
    }
    thread_t thread = nullptr;
    if (kernel_thread_start (statsThread, reinterpret_cast<void *> (static_cast<uintptr_t> (delay)), &thread) != KERN_SUCCESS) {
      panic ("NATIVE_UFS memory snapshot: cannot start the thread");
    }
    thread_deallocate (thread);
    return true;
  }
  if (probe == 12) {
    bool published = startRoot (provider);
    if (!published) {
      panic ("NATIVE_UFS media report: root start failed (blocks=%u)", native_ufs_blocks_published);
    }
    thread_t thread = nullptr;
    if (kernel_thread_start (mediaReportThread, nullptr, &thread) != KERN_SUCCESS) {
      panic ("NATIVE_UFS media report: cannot start the report thread");
    }
    thread_deallocate (thread);
    return true;
  }
  if (rootMode && !probe) {
    return startRoot (provider);
  }
#endif
  return false;
}

#if defined(NATIVE_UFS_ROOT_PUBLICATION) && NATIVE_UFS_ROOT_PUBLICATION
// Boot the root image's windows as block devices. Soft-fails (logs, publishes nothing).
bool NativeUfs::startRoot (IOService *provider)
{
  const char *why = "";
  native_ufs_root_step = 1;
  if (!hostBringUp (&why)) {
    rootDiagnosticFailure (why);
    IOLog ("NativeUfs: root bring-up failed: %s\n", why);
    return false;
  }
  native_ufs_root_step = 2;
  houjiPublishPmgrNub ();
  RootLayout *layout = static_cast<RootLayout *> (IOMalloc (sizeof (RootLayout)));
  if (!layout || !findRootLayout (layout, &why)) {
    rootDiagnosticFailure (layout ? why : "root layout allocation failed");
    IOLog ("NativeUfs: root layout failed: %s\n", why);
    if (layout) IOFree (layout, sizeof (RootLayout));
    return false;
  }
  native_ufs_root_step = 3;
  if (layout->manifestStatus != 0) {
    rootDiagnosticFailure ("root manifest rejected");
    IOLog ("NativeUfs: no valid root manifest in userdata (status %u, magic %08x %08x)\n",
           layout->manifestStatus, layout->magic0, layout->magic1);
    IOFree (layout, sizeof (RootLayout));
    return false;
  }
  gStoreGeometry = { true, layout->userdataFirst, layout->userdataLast, layout->imageBytes, layout->gptEntriesLba,
                     layout->gptHeaderCrc, layout->gptEntriesCrc, layout->gptEntryCount };
  const char *names[4] = {};
  for (unsigned i = 0; i < layout->windows; ++i) names[i] = layout->window[i].name;
  if (!ufsBuildRootPlan (names, layout->windows, gPublicationPlan)) {
    rootDiagnosticFailure ("root windows require distinct OS and SystemOS");
    IOFree (layout, sizeof (RootLayout));
    return false;
  }
  if (!IOService::start (provider)) {
    rootDiagnosticFailure ("root IOService start failed");
    IOFree (layout, sizeof (RootLayout));
    return false;
  }
  // Prepare all windows or publish none. Diagnostics never decide policy.
  gPending = 0;
  gPendingProvider = this;
  struct Operations {
    NativeUfs *owner;
    RootLayout *layout;
    bool prepare (unsigned index) {
      gRootDiagnostic.stage = "root window allocation/configuration";
      gRootDiagnostic.publicationPhase = static_cast<unsigned> (UfsRootPhase::Prepare);
      gRootDiagnostic.publicationWindow = index;
      gRootDiagnostic.windowBytes = layout->window[index].size;
      NativeUfsBlock *device = OSTypeAlloc (NativeUfsBlock);
      gPendingDevice[index] = device;
      gPendingAttached[index] = false;
      gPendingUuid[index][0] = 0;
      uint64_t absolute = layout->userdataFirst * 4096ULL + layout->window[index].offset;
      if (!device || !device->init (static_cast<OSDictionary *> (nullptr)) ||
          !device->configure (layout->window[index].name, absolute, layout->window[index].size)) return false;
      gRootDiagnostic.stage = "root window attachment";
      if (!device->attach (owner)) return false;
      gPendingAttached[index] = true;
      ++gPending;
      gRootDiagnostic.prepared = gPending;
      return true;
    }
    bool validate () {
      gRootDiagnostic.stage = "signed window identities";
      gRootDiagnostic.publicationPhase = static_cast<unsigned> (UfsRootPhase::Identity);
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
      for (unsigned i = 0; i < gPending; ++i) {
        gRootDiagnostic.publicationWindow = i;
        if (!gPendingDevice[i]->signedVolumeUuid (gPendingUuid[i])) return false;
        for (unsigned j = 0; j < i; ++j) if (!strcmp (gPendingUuid[i], gPendingUuid[j])) return false;
      }
      return true;
#else
      return true; // Bring-up mode prior to owner .vroot signing.
#endif
    }
    bool schedule () {
      gRootDiagnostic.stage = "root publisher thread";
      gRootDiagnostic.publicationPhase = static_cast<unsigned> (UfsRootPhase::Schedule);
      gRootDiagnostic.publicationWindow = 0xffffffff;
      thread_t thread = nullptr;
      owner->retain ();
      if (kernel_thread_start (publishThread, nullptr, &thread) != KERN_SUCCESS) {
        owner->release ();
        return false;
      }
      thread_deallocate (thread);
      return true;
    }
    void discard (unsigned index) { discardPendingWindow (index); }
  } operations = { this, layout };
  UfsRootPublicationResult result = ufsPrepareRootWindows (operations, layout->windows);
  IOFree (layout, sizeof (RootLayout));
  if (result.phase != UfsRootPhase::Complete) {
    gPending = 0;
    gRootDiagnostic.result = result.phase == UfsRootPhase::Identity ? kIOReturnNotPrivileged :
      result.phase == UfsRootPhase::Schedule ? kIOReturnNoResources : kIOReturnError;
    IOLog ("NativeUfs: root preparation failed phase=%u window=%u; nothing published\n",
           static_cast<unsigned> (result.phase), result.index);
    IOService::stop (provider);
    rootDiagnosticFailure (result.phase == UfsRootPhase::Schedule ? "root publisher thread creation failed" :
                          result.phase == UfsRootPhase::Identity ? "signed window identities rejected" :
                          "root window preparation failed");
    return false;
  }
  if (logMode ()) {
    uint8_t *logbuf = static_cast<uint8_t *> (IOMalloc ((1 << 23) + 4096));
    thread_t logthread = NULL;
    if (logbuf && kernel_thread_start ((thread_continue_t)houjiLogThread, logbuf, &logthread) == KERN_SUCCESS) {
      thread_deallocate (logthread);
      IOLog ("HOUJI-LOG: snapshot thread started (root)\n");
    } else if (logbuf) {
      IOFree (logbuf, (1 << 23) + 4096);
    }
  }
  houjiInstallExit ();
  return true;
}
#endif

void NativeUfs::stop (IOService *provider)
{
  fCmdDesc.reset ();
  fMap.reset ();
  IOService::stop (provider);
}

// HOUJI: resolve an APFS volume's IOMedia by its volume UUID. The kernel mounts a
// volume device, not the container: apfs_vfsop_mount on the whole container ends in
// "invalid fsindex: -1". APFS publishes one IOMedia per volume with the volume UUID
// and a BSD node, so match that and hand back /dev/<bsdname>.
static int native_verified_block_volume_device_once (const char *uuid, dev_t *device, char *path, size_t size)
{
  if (!uuid || !device || !path || size < 6 || strlen (uuid) != 36) return 0;
  *device = NODEV;
  path[0] = 0;
  OSDictionary *matching = IOService::serviceMatching ("IOMedia");
  OSDictionary *properties = OSDictionary::withCapacity (1);
  OSString *wanted = OSString::withCString (uuid);
  if (!matching || !properties || !wanted) {
    if (wanted) wanted->release ();
    if (properties) properties->release ();
    if (matching) matching->release ();
    return 0;
  }
  bool ready = properties->setObject ("UUID", wanted) && matching->setObject ("IOPropertyMatch", properties);
  wanted->release ();
  properties->release ();
  OSIterator *iterator = ready ? IOService::getMatchingServices (matching) : nullptr;
  matching->release ();
  if (!iterator) return 0;
  int found = 0;
  dev_t candidate = NODEV;
  char candidatePath[64] = {};
  while (OSObject *object = iterator->getNextObject ()) {
    IOService *media = OSDynamicCast (IOService, object);
    if (!media) continue;
    OSString *identity = OSDynamicCast (OSString, media->getProperty ("UUID"));
    OSString *name = OSDynamicCast (OSString, media->getProperty (kIOBSDNameKey));
    OSNumber *mjr = OSDynamicCast (OSNumber, media->getProperty (kIOBSDMajorKey));
    OSNumber *mnr = OSDynamicCast (OSNumber, media->getProperty (kIOBSDMinorKey));
    if (!identity || strcmp (identity->getCStringNoCopy (), uuid) || !name || !mjr || !mnr ||
        !name->getLength () || name->getLength () >= sizeof (candidatePath) - 6 ||
        name->getLength () >= size - 6 || mjr->unsigned64BitValue () > 255 ||
        mnr->unsigned64BitValue () > 0xffffff) continue;
    candidate = static_cast<dev_t> (makedev (mjr->unsigned32BitValue (), mnr->unsigned32BitValue ()));
    snprintf (candidatePath, sizeof (candidatePath), "/dev/%s", name->getCStringNoCopy ());
    found++;
  }
  iterator->release ();
  if (!found) return 0;
  *device = candidate;
  strlcpy (path, candidatePath, size);
  IOLog ("NativeUfs: volume device %s at %s dev=%d (matches %d)\n", uuid, path, (int) candidate, found);
  return 1;
}

extern "C" int native_verified_block_volume_device (const char *uuid, dev_t *device, char *path, size_t size)
{
  for (unsigned attempt = 0; attempt < 50; ++attempt) {
    if (native_verified_block_volume_device_once (uuid, device, path, size)) return 1;
    IOSleep (100);
  }
  IOLog ("NativeUfs: volume device %s NOT FOUND after 5s\n", uuid ? uuid : "(null)");
  return 0;
}


#if !defined(NATIVE_VERIFIED_BLOCK) || !NATIVE_VERIFIED_BLOCK
#include <libkern/crypto/sha2.h>
extern "C" int native_verified_block_root_authorized (dev_t dev)
{
  if (dev == NODEV) return 0;
  int skip = 0;
  if (!PE_parse_boot_argn ("houji-rootauth-skip", &skip, sizeof (skip)) || !skip) {
    return 0;
  }
  return 1;
}

extern "C" int native_verified_block_manifest_sha384 (dev_t dev, const char *uuid, uint8_t digest[48])
{
  if (dev == NODEV || !uuid || !uuid[0] || !digest) return 0;
  int skip = 0;
  if (!PE_parse_boot_argn ("houji-rootauth-skip", &skip, sizeof (skip)) || !skip) {
    return 0;
  }
  static const char domain[] = "HoujiBringup.VolumeIdentity.v1";
  SHA384_CTX ctx;
  SHA384_Init (&ctx);
  SHA384_Update (&ctx, domain, sizeof (domain));
  SHA384_Update (&ctx, uuid, strlen (uuid));
  SHA384_Final (digest, &ctx);
  return 1;
}
#endif

extern "C" bool houji_native_ufs_start (IOService *platformDevice)
{
  if (!platformDevice) {
    IOLog ("NativeUfs: houji_native_ufs_start: null platformDevice\n");
    return false;
  }
  NativeUfs *driver = OSTypeAlloc (NativeUfs);
  if (!driver) {
    IOLog ("NativeUfs: OSTypeAlloc failed\n");
    return false;
  }
  if (!driver->init (static_cast<OSDictionary *> (nullptr))) {
    IOLog ("NativeUfs: init failed\n");
    driver->release ();
    return false;
  }
  if (!driver->attach (platformDevice)) {
    IOLog ("NativeUfs: attach failed\n");
    driver->release ();
    return false;
  }
  bool ok = driver->start (platformDevice);
  IOLog ("NativeUfs: start returned %d (blocks_published=%u)\n", ok ? 1 : 0, native_ufs_blocks_published);
  if (!ok) {
    driver->detach (platformDevice);
  }
  driver->release ();
  return ok;
}
