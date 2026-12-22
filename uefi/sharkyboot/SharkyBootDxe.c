// SPDX-License-Identifier: MIT
// SharkyBootDxe.c — Standalone Dual-Boot Menu DXE Driver for Xiaomi 14 (houji / SM8650)
//   - Retina Inter Display SDF Menu (SharkyBootMenu.h, 1.5x scaled for 1200x2670 portrait)
//   - Physical buttons: SM8650 SPMI Vol+ / Vol- / Power (+ ConIn fallback)
//   - Default: iOS 18.6.2 (10-second countdown), pure black -> direct Apple logo
//   - HyperOS 4: PMK8550 SDAM2 "SHKY" one-shot + cold reset -> direct HyperOS 2nd screen
//   - TWRP Recovery / Fastboot: misc BCB (LBA 1024, preserving bytes 64..4095) + cold reset
//   - Unattended fastboot boot guard: detects secondary HOUJIXNU ramdisk volume & boots it immediately

#include <stdint.h>
#include <stddef.h>

#include "SharkyBootMenu.h"

/* ---------------- Minimal Freestanding C Helpers ---------------- */

static void mem_zero(void *dst, size_t n) {
    volatile uint8_t *p = (volatile uint8_t *)dst;
    for (size_t i = 0; i < n; i++) p[i] = 0;
}

void *memset(void *dst, int c, size_t n) {
    volatile uint8_t *p = (volatile uint8_t *)dst;
    for (size_t i = 0; i < n; i++) p[i] = (uint8_t)c;
    return dst;
}

void *memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; i++) d[i] = s[i];
    return dst;
}

/* ---------------- Minimal UEFI 2.x ABI Definitions (AArch64) ---------------- */

typedef uint64_t EFI_STATUS;
typedef void    *EFI_HANDLE;
typedef void    *EFI_EVENT;
typedef uint16_t CHAR16;
typedef uint8_t  BOOLEAN;
typedef uint64_t EFI_PHYSICAL_ADDRESS;
typedef uint64_t EFI_LBA;

#define EFI_SUCCESS             0ULL
#define EFI_ERROR(s)            (((int64_t)(s)) < 0)
#define EfiLoaderData           2
#define EfiResetCold            0
#define ByProtocol              2
#define EFI_FILE_MODE_READ      0x0000000000000001ULL

#define SCAN_UP                 0x0001
#define SCAN_DOWN               0x0002
#define SCAN_RIGHT              0x0003
#define SCAN_SUSPEND            0x0102

typedef struct {
    uint32_t Data1;
    uint16_t Data2;
    uint16_t Data3;
    uint8_t  Data4[8];
} EFI_GUID;

typedef struct {
    uint64_t Signature;
    uint32_t Revision;
    uint32_t HeaderSize;
    uint32_t CRC32;
    uint32_t Reserved;
} EFI_TABLE_HEADER;

typedef struct {
    uint16_t ScanCode;
    CHAR16   UnicodeChar;
} EFI_INPUT_KEY;

typedef struct _EFI_SIMPLE_TEXT_INPUT_PROTOCOL {
    EFI_STATUS (*Reset)(struct _EFI_SIMPLE_TEXT_INPUT_PROTOCOL *This, BOOLEAN Extended);
    EFI_STATUS (*ReadKeyStroke)(struct _EFI_SIMPLE_TEXT_INPUT_PROTOCOL *This, EFI_INPUT_KEY *Key);
    EFI_EVENT  WaitForKey;
} EFI_SIMPLE_TEXT_INPUT_PROTOCOL;

typedef struct _EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL {
    EFI_STATUS (*Reset)(struct _EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *This, BOOLEAN Extended);
    EFI_STATUS (*OutputString)(struct _EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *This, CHAR16 *String);
    EFI_STATUS (*TestString)(struct _EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *This, CHAR16 *String);
    EFI_STATUS (*QueryMode)(struct _EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *This, size_t Mode, size_t *Cols, size_t *Rows);
    EFI_STATUS (*SetMode)(struct _EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *This, size_t Mode);
    EFI_STATUS (*SetAttribute)(struct _EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *This, size_t Attribute);
    EFI_STATUS (*ClearScreen)(struct _EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *This);
    EFI_STATUS (*SetCursorPosition)(struct _EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *This, size_t Col, size_t Row);
    EFI_STATUS (*EnableCursor)(struct _EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *This, BOOLEAN Visible);
    void       *Mode;
} EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL;

typedef struct {
    EFI_TABLE_HEADER Hdr;
    void *GetTime;
    void *SetTime;
    void *GetWakeupTime;
    void *SetWakeupTime;
    void *SetVirtualAddressMap;
    void *ConvertPointer;
    void *GetVariable;
    void *GetNextVariableName;
    void *SetVariable;
    void *GetNextHighMonotonicCount;
    void (*ResetSystem)(int ResetType, EFI_STATUS ResetStatus, size_t DataSize, void *ResetData);
    void *UpdateCapsule;
    void *QueryCapsuleCapabilities;
    void *QueryVariableInfo;
} EFI_RUNTIME_SERVICES;

typedef struct {
    EFI_TABLE_HEADER Hdr;
    void *RaiseTPL;
    void *RestoreTPL;
    void *AllocatePages;
    void *FreePages;
    void *GetMemoryMap;
    EFI_STATUS (*AllocatePool)(int PoolType, size_t Size, void **Buffer);
    EFI_STATUS (*FreePool)(void *Buffer);
    void *CreateEvent;
    void *SetTimer;
    void *WaitForEvent;
    void *SignalEvent;
    void *CloseEvent;
    void *CheckEvent;
    void *InstallProtocolInterface;
    void *ReinstallProtocolInterface;
    void *UninstallProtocolInterface;
    EFI_STATUS (*HandleProtocol)(EFI_HANDLE Handle, EFI_GUID *Protocol, void **Interface);
    void *Reserved;
    void *RegisterProtocolNotify;
    void *LocateHandle;
    void *LocateDevicePath;
    void *InstallConfigurationTable;
    void *LoadImage;
    void *StartImage;
    void *Exit;
    void *UnloadImage;
    void *ExitBootServices;
    void *GetNextMonotonicCount;
    EFI_STATUS (*Stall)(size_t Microseconds);
    EFI_STATUS (*SetWatchdogTimer)(size_t Timeout, uint64_t WatchdogCode, size_t DataSize, CHAR16 *WatchdogData);
    void *ConnectController;
    void *DisconnectController;
    void *OpenProtocol;
    void *CloseProtocol;
    void *OpenProtocolInformation;
    void *ProtocolsPerHandle;
    EFI_STATUS (*LocateHandleBuffer)(int SearchType, EFI_GUID *Protocol, void *SearchKey, size_t *NoHandles, EFI_HANDLE **Buffer);
    EFI_STATUS (*LocateProtocol)(EFI_GUID *Protocol, void *Registration, void **Interface);
} EFI_BOOT_SERVICES;

typedef struct {
    EFI_TABLE_HEADER                 Hdr;
    CHAR16                          *FirmwareVendor;
    uint32_t                         FirmwareRevision;
    EFI_HANDLE                       ConsoleInHandle;
    EFI_SIMPLE_TEXT_INPUT_PROTOCOL  *ConIn;
    EFI_HANDLE                       ConsoleOutHandle;
    EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *ConOut;
    EFI_HANDLE                       StandardErrorHandle;
    EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *StdErr;
    EFI_RUNTIME_SERVICES            *RuntimeServices;
    EFI_BOOT_SERVICES               *BootServices;
    size_t                           NumberOfTableEntries;
    void                            *ConfigurationTable;
} EFI_SYSTEM_TABLE;

typedef struct {
    uint32_t          Revision;
    EFI_HANDLE        ParentHandle;
    EFI_SYSTEM_TABLE *SystemTable;
    EFI_HANDLE        DeviceHandle;
    void             *FilePath;
    void             *Reserved;
    uint32_t          LoadOptionsSize;
    void             *LoadOptions;
    void             *ImageBase;
    uint64_t          ImageSize;
    int               ImageCodeType;
    int               ImageDataType;
    void             *Unload;
} EFI_LOADED_IMAGE_PROTOCOL;

typedef struct {
    uint32_t Version;
    uint32_t HorizontalResolution;
    uint32_t VerticalResolution;
    uint32_t PixelFormat; /* 0=RGBX, 1=BGRX */
    uint32_t PixelInformation[4];
    uint32_t PixelsPerScanLine;
} EFI_GRAPHICS_OUTPUT_MODE_INFORMATION;

typedef struct {
    uint32_t                              MaxMode;
    uint32_t                              Mode;
    EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *Info;
    size_t                                SizeOfInfo;
    EFI_PHYSICAL_ADDRESS                  FrameBufferBase;
    size_t                                FrameBufferSize;
} EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE;

typedef struct {
    void *QueryMode;
    void *SetMode;
    void *Blt;
    EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE *Mode;
} EFI_GRAPHICS_OUTPUT_PROTOCOL;

typedef struct _EFI_FILE_PROTOCOL {
    uint64_t Revision;
    EFI_STATUS (*Open)(struct _EFI_FILE_PROTOCOL *This, struct _EFI_FILE_PROTOCOL **NewHandle, CHAR16 *FileName, uint64_t OpenMode, uint64_t Attributes);
    EFI_STATUS (*Close)(struct _EFI_FILE_PROTOCOL *This);
    void *Delete;
    EFI_STATUS (*Read)(struct _EFI_FILE_PROTOCOL *This, size_t *BufferSize, void *Buffer);
    void *Write;
    void *GetPosition;
    void *SetPosition;
    EFI_STATUS (*GetInfo)(struct _EFI_FILE_PROTOCOL *This, EFI_GUID *InfoType, size_t *BufferSize, void *Buffer);
    void *SetInfo;
    void *Flush;
} EFI_FILE_PROTOCOL;

typedef struct _EFI_SIMPLE_FILE_SYSTEM_PROTOCOL {
    uint64_t Revision;
    EFI_STATUS (*OpenVolume)(struct _EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *This, EFI_FILE_PROTOCOL **Root);
} EFI_SIMPLE_FILE_SYSTEM_PROTOCOL;

typedef struct {
    uint64_t Size;
    uint64_t FileSize;
    uint64_t PhysicalSize;
    uint8_t  CreateTime[16];
    uint8_t  LastAccessTime[16];
    uint8_t  ModificationTime[16];
    uint64_t Attribute;
    CHAR16   FileName[1];
} EFI_FILE_INFO;

typedef struct {
    uint32_t MediaId;
    BOOLEAN  RemovableMedia;
    BOOLEAN  MediaPresent;
    BOOLEAN  LogicalPartition;
    BOOLEAN  ReadOnly;
    BOOLEAN  WriteCaching;
    uint32_t BlockSize;
    uint32_t IoAlign;
    EFI_LBA  LastBlock;
} EFI_BLOCK_IO_MEDIA;

typedef struct _EFI_BLOCK_IO_PROTOCOL {
    uint64_t            Revision;
    EFI_BLOCK_IO_MEDIA *Media;
    void               *Reset;
    EFI_STATUS (*ReadBlocks)(struct _EFI_BLOCK_IO_PROTOCOL *This, uint32_t MediaId, EFI_LBA Lba, size_t BufferSize, void *Buffer);
    EFI_STATUS (*WriteBlocks)(struct _EFI_BLOCK_IO_PROTOCOL *This, uint32_t MediaId, EFI_LBA Lba, size_t BufferSize, void *Buffer);
    EFI_STATUS (*FlushBlocks)(struct _EFI_BLOCK_IO_PROTOCOL *This);
} EFI_BLOCK_IO_PROTOCOL;

/* ---------------- UniXNU Loader Protocol (DarwinBoot) ---------------- */

typedef struct {
    EFI_HANDLE    Volume;
    const CHAR16 *KernelPath;
    const CHAR16 *BootArgs;
    void         *DeviceTree;
    size_t        DeviceTreeSize;
    void         *Ramdisk;
    size_t        RamdiskSize;
    const void   *Kexts;
    size_t        KextCount;
    void         *InitrdBlockIo;
    uint64_t      InitrdLba;
    uint64_t      InitrdSeg0Bytes;
    uint64_t      InitrdTailLba;
    uint64_t      InitrdTotalBytes;
} UNIXNU_LOADER_BOOT_REQUEST;

typedef struct _UNIXNU_LOADER_PROTOCOL {
    uint32_t Revision;
    EFI_STATUS (*Boot)(struct _UNIXNU_LOADER_PROTOCOL *This, const UNIXNU_LOADER_BOOT_REQUEST *Request);
} UNIXNU_LOADER_PROTOCOL;

static EFI_GUID gGopGuid         = { 0x9042a9de, 0x23dc, 0x4a38, { 0x96, 0xfb, 0x7a, 0xde, 0xd0, 0x80, 0x51, 0x6a } };
static EFI_GUID gSfsGuid         = { 0x964e5b22, 0x6459, 0x11d2, { 0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b } };
static EFI_GUID gFileInfoGuid    = { 0x09576e92, 0x6d3f, 0x11d2, { 0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b } };
static EFI_GUID gBlockIoGuid     = { 0x964e5b21, 0x6459, 0x11d2, { 0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b } };
static EFI_GUID gLoadedImageGuid = { 0x5b1b31a1, 0x9562, 0x11d2, { 0x8e, 0x3f, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b } };
static EFI_GUID gUniXNULoaderGuid= { 0x0f0a492e, 0x5a6a, 0x49f6, { 0xa1, 0xbf, 0x74, 0x3c, 0x87, 0xab, 0x1c, 0xfe } };

static EFI_SYSTEM_TABLE     *gST;
static EFI_BOOT_SERVICES    *gBS;
static EFI_RUNTIME_SERVICES *gRT;

/* ---------------- ARM64 Timer & Cache Helpers ---------------- */

static uint64_t ReadCntFrq(void) {
    uint64_t v;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v));
    return v ? v : 19200000ULL;
}

static uint64_t ReadCntPct(void) {
    uint64_t v;
    __asm__ volatile("isb\nmrs %0, cntpct_el0" : "=r"(v));
    return v;
}

static uint64_t NowMs(uint64_t freq) {
    return (ReadCntPct() * 1000ULL) / freq;
}

static void FlushDcacheRange(uintptr_t addr, size_t len) {
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    size_t line = 4u << ((ctr >> 16) & 0xFu);
    if (line < 16) line = 64;
    uintptr_t start = addr & ~(line - 1u);
    uintptr_t end   = addr + len;
    __asm__ volatile("dsb sy" ::: "memory");
    for (uintptr_t p = start; p < end; p += line) {
        __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static void FlushFbFull(const SHARKY_FB *Fb) {
    if (!Fb || !Fb->Pixels || !Fb->Height || !Fb->Stride) return;
    FlushDcacheRange((uintptr_t)Fb->Pixels, (size_t)Fb->Height * (size_t)Fb->Stride * 4u);
}

static void FlushFbRect(const SHARKY_FB *Fb, int32_t x, int32_t y, int32_t w, int32_t h) {
    if (!Fb || !Fb->Pixels || w <= 0 || h <= 0) return;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > (int32_t)Fb->Width)  w = (int32_t)Fb->Width - x;
    if (y + h > (int32_t)Fb->Height) h = (int32_t)Fb->Height - y;
    if (w <= 0 || h <= 0) return;
    for (int32_t row = y; row < y + h; row++) {
        uintptr_t p = (uintptr_t)(Fb->Pixels + (size_t)row * Fb->Stride + (size_t)x);
        FlushDcacheRange(p, (size_t)w * 4u);
    }
}

/* ---------------- Quiet ConOut Wrapper ---------------- */

static EFI_STATUS QuietOutputString(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *This, CHAR16 *String) {
    (void)This; (void)String;
    return EFI_SUCCESS;
}

/* ---------------- SM8650 SPMI Arbiter v7 (Buttons + PMK8550 SDAM2) ---------------- */

#define SPMI_CORE      0x0C400000ULL
#define SPMI_CNFG      0x0C42D000ULL
#define SPMI_OBSERVER  0x0C440000ULL
#define SPMI_CHNLS     0x0C500000ULL

static inline uint32_t mmio_r32(uint64_t addr) {
    return *(volatile uint32_t *)(uintptr_t)addr;
}

static inline void mmio_w32(uint64_t addr, uint32_t val) {
    *(volatile uint32_t *)(uintptr_t)addr = val;
}

static uint32_t gSpmiCount = 0;

static void SpmiInit(void) {
    uint32_t ver = mmio_r32(SPMI_CORE);
    if ((ver >> 28) != 7u) {
        gSpmiCount = 0;
        return;
    }
    uint32_t cnt = mmio_r32(SPMI_CORE + 4u) & 0x7FFu;
    if (cnt > 1024u) cnt = 0;
    gSpmiCount = cnt;
}

static int SpmiFindApid(uint16_t ppid, int requireEe0) {
    int found = -1;
    for (uint32_t i = 0; i < gSpmiCount; i++) {
        uint32_t m = mmio_r32(SPMI_CORE + 0x2000ULL + (uint64_t)i * 4u);
        if (m != 0u && (((m >> 8) & 0xFFFu) == ppid)) {
            uint32_t owner = mmio_r32(SPMI_CNFG + (uint64_t)i * 4u) & 7u;
            if (owner == 0u) return (int)i;
            if (!requireEe0 && found < 0) found = (int)i;
        }
    }
    return found;
}

static int SpmiReadByte(int apid, uint8_t off, uint8_t *out) {
    if (apid < 0 || (uint32_t)apid >= gSpmiCount) return -1;
    uint64_t base = SPMI_OBSERVER + (uint64_t)apid * 0x20ULL;
    mmio_w32(base, (1u << 27) | ((uint32_t)off << 4));
    __asm__ volatile("dsb sy" ::: "memory");
    for (uint32_t i = 0; i < 2000; i++) {
        uint32_t st = mmio_r32(base + 8u);
        if (st & 1u) {
            if (st & 0x0Eu) return -2;
            *out = (uint8_t)mmio_r32(base + 0x18u);
            return 0;
        }
        gBS->Stall(1);
    }
    return -3;
}

static int SpmiWriteByte(int apid, uint8_t off, uint8_t val) {
    if (apid < 0 || (uint32_t)apid >= gSpmiCount) return -1;
    uint64_t base = SPMI_CHNLS + (uint64_t)apid * 0x1000ULL;
    mmio_w32(base + 0x10u, (uint32_t)val);
    mmio_w32(base, ((uint32_t)off << 4) | 0u); /* EXT_WRITEL, bc=0 (1 byte) */
    __asm__ volatile("dsb sy" ::: "memory");
    for (uint32_t i = 0; i < 65536u; i++) {
        uint32_t st = mmio_r32(base + 8u);
        if (st & 1u) {
            return (st & 0x0Eu) ? -2 : 0;
        }
        gBS->Stall(1);
    }
    return -3;
}

static int SpmiWriteU32(int apid, uint8_t off, uint32_t val) {
    if (apid < 0 || (uint32_t)apid >= gSpmiCount) return -1;
    uint64_t base = SPMI_CHNLS + (uint64_t)apid * 0x1000ULL;
    mmio_w32(base + 0x10u, val);
    mmio_w32(base, ((uint32_t)off << 4) | 3u); /* EXT_WRITEL, bc=3 (4 bytes) */
    __asm__ volatile("dsb sy" ::: "memory");
    for (uint32_t i = 0; i < 65536u; i++) {
        uint32_t st = mmio_r32(base + 8u);
        if (st & 1u) {
            return (st & 0x0Eu) ? -2 : 0;
        }
        gBS->Stall(1);
    }
    return -3;
}

static void WriteSdamHyperOsMagic(void) {
    int apid = SpmiFindApid(0x085u, 1); /* PMK8550 SDAM2, EE0 owned */
    if (apid >= 0) {
        SpmiWriteU32(apid, 0x70u, 0x594B4853u); /* "SHKY" */
    }
}

static void ClearSdamHyperOsMagic(void) {
    int apid = SpmiFindApid(0x085u, 1); /* PMK8550 SDAM2, EE0 owned */
    if (apid >= 0) {
        SpmiWriteU32(apid, 0x70u, 0u);
    }
}

/* PMK8550 SDAM1 (PPID 0x071) reg 0x48 bits [7:1] (qcom,reboot-reason / restart@48):
 *   0 = normal, 1 = recovery (TWRP), 2 = bootloader (Fastboot) */
static void WriteSdamRebootReason(uint8_t reason) {
    int apid = SpmiFindApid(0x071u, 1); /* PMK8550 SDAM1, EE0 owned */
    if (apid < 0) return;
    uint8_t cur = 0;
    if (SpmiReadByte(apid, 0x48u, &cur) != 0) cur = 0;
    uint8_t next = (uint8_t)((cur & 0x01u) | ((reason & 0x7Fu) << 1));
    SpmiWriteByte(apid, 0x48u, next);
}

/* ---------------- Physical Buttons (HoujiKeys.h Port) ---------------- */

typedef struct {
    int      enabled;
    int      armed;
    int      ponApid;
    int      gpioApid;
    uint8_t  stable;
    uint8_t  candidate;
    uint32_t debounce;
} HOUJI_KEYS;

static void KeysInit(HOUJI_KEYS *k) {
    mem_zero(k, sizeof(*k));
    k->ponApid  = SpmiFindApid(0x013u, 0);
    k->gpioApid = SpmiFindApid(0x18du, 0);
    k->candidate = 0xFFu;
    if (k->ponApid >= 0 && k->gpioApid >= 0) {
        uint8_t p = 0, g = 0;
        if (SpmiReadByte(k->ponApid, 0x10u, &p) == 0 &&
            SpmiReadByte(k->gpioApid, 0x10u, &g) == 0) {
            k->enabled = 1;
        }
    }
}

/* Returns: 0=none, 1=UP(Vol+), 2=DOWN(Vol-), 3=CONFIRM(Power) */
static int KeysPoll(HOUJI_KEYS *k) {
    if (k->enabled) {
        uint8_t pon = 0, gpio = 0;
        if (SpmiReadByte(k->ponApid, 0x10u, &pon) == 0 &&
            SpmiReadByte(k->gpioApid, 0x10u, &gpio) == 0) {
            uint8_t state = (((gpio & 1u) == 0u) ? 1u : 0u) |
                            (((pon & 0x40u) != 0u) ? 2u : 0u) |
                            (((pon & 0x80u) != 0u) ? 4u : 0u);
            if (state != k->candidate) {
                k->candidate = state;
                k->debounce = 1u;
            } else {
                if (k->debounce < 2u) k->debounce++;
                if (k->debounce >= 2u) {
                    uint8_t rising = (uint8_t)(state & (uint8_t)~k->stable);
                    k->stable = state;
                    if (!k->armed) {
                        if (state == 0u) k->armed = 1;
                    } else {
                        if (state == 1u && (rising & 1u)) return 1;
                        if (state == 2u && (rising & 2u)) return 2;
                        if (state == 4u && (rising & 4u)) return 3;
                    }
                }
            }
        }
    }
    if (gST->ConIn != NULL) {
        EFI_INPUT_KEY key;
        if (!EFI_ERROR(gST->ConIn->ReadKeyStroke(gST->ConIn, &key))) {
            if (key.ScanCode == SCAN_UP || key.UnicodeChar == L'k') return 1;
            if (key.ScanCode == SCAN_DOWN || key.UnicodeChar == L'j') return 2;
            if (key.UnicodeChar == L'\r' || key.UnicodeChar == L'\n' ||
                key.UnicodeChar == L' ' || key.ScanCode == SCAN_RIGHT ||
                key.ScanCode == SCAN_SUSPEND) return 3;
        }
    }
    return 0;
}

/* ---------------- SM8650 SCM SMC (Clear SDI / DLOAD) + misc BCB ---------------- */

static void ScmCall(uint64_t fid, uint64_t arginfo, uint64_t a1, uint64_t a2) {
    register uint64_t x0 __asm__("x0") = fid;
    register uint64_t x1 __asm__("x1") = arginfo;
    register uint64_t x2 __asm__("x2") = a1;
    register uint64_t x3 __asm__("x3") = a2;
    register uint64_t x4 __asm__("x4") = 0;
    register uint64_t x5 __asm__("x5") = 0;
    register uint64_t x6 __asm__("x6") = 0;
    __asm__ volatile(".inst 0xD4000003" /* smc #0 */
        : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6)
        :: "memory", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17");
}

static void ClearSdiDload(void) {
    ScmCall(0xC2000109ULL, 0x2ULL, 1ULL, 0ULL);                /* Disable SDI */
    ScmCall(0xC2000502ULL, 0x2ULL, 0x01FD9000ULL, 0ULL);       /* TCSR_BOOT_MISC_DETECT = 0 */
    ScmCall(0xC2000110ULL, 0x2ULL, 0ULL, 0ULL);                /* Legacy dload clear */
}

static void WriteMiscBcb(const char *cmd) {
    EFI_HANDLE *handles = NULL;
    size_t count = 0;
    if (EFI_ERROR(gBS->LocateHandleBuffer(ByProtocol, &gBlockIoGuid, NULL, &count, &handles))) {
        return;
    }
    void *raw = NULL;
    /* Allocate 8 KiB and align to 4096 B so Qualcomm UFSDxe IoAlign/DMA always accepts it */
    if (EFI_ERROR(gBS->AllocatePool(EfiLoaderData, 8192u, &raw))) {
        gBS->FreePool(handles);
        return;
    }
    uint8_t *b = (uint8_t *)(((uintptr_t)raw + 4095u) & ~(uintptr_t)4095u);
    for (size_t i = 0; i < count; i++) {
        EFI_BLOCK_IO_PROTOCOL *bio = NULL;
        if (EFI_ERROR(gBS->HandleProtocol(handles[i], &gBlockIoGuid, (void **)&bio)) || !bio || !bio->Media) {
            continue;
        }
        if (!bio->Media->LogicalPartition && bio->Media->MediaPresent && !bio->Media->ReadOnly &&
            bio->Media->BlockSize == 4096u && bio->Media->LastBlock > 10000000ULL) {
            if (!EFI_ERROR(bio->ReadBlocks(bio, bio->Media->MediaId, 1024ULL, 4096u, b))) {
                /* Preserve bytes 64..4095 untouched! Only rewrite command field 0..63. */
                for (size_t k = 0; k < 64; k++) b[k] = 0;
                if (cmd != NULL) {
                    for (size_t k = 0; k < 63 && cmd[k] != '\0'; k++) {
                        b[k] = (uint8_t)cmd[k];
                    }
                }
                FlushDcacheRange((uintptr_t)b, 4096u);
                bio->WriteBlocks(bio, bio->Media->MediaId, 1024ULL, 4096u, b);
                if (bio->FlushBlocks) bio->FlushBlocks(bio);
            }
            break;
        }
    }
    gBS->FreePool(raw);
    gBS->FreePool(handles);
}

/* ---------------- File Reading & ASCII/UTF-16 Helpers ---------------- */

static EFI_STATUS ReadFileFromVolume(EFI_HANDLE Vol, CHAR16 *Path, void **OutBuf, size_t *OutSize) {
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *sfs = NULL;
    EFI_FILE_PROTOCOL *root = NULL, *file = NULL;
    EFI_STATUS st = gBS->HandleProtocol(Vol, &gSfsGuid, (void **)&sfs);
    if (EFI_ERROR(st) || !sfs) return st;
    st = sfs->OpenVolume(sfs, &root);
    if (EFI_ERROR(st) || !root) return st;
    st = root->Open(root, &file, Path, EFI_FILE_MODE_READ, 0);
    if (EFI_ERROR(st) || !file) {
        root->Close(root);
        return st;
    }

    uint8_t info_buf[512];
    size_t info_sz = sizeof(info_buf);
    st = file->GetInfo(file, &gFileInfoGuid, &info_sz, info_buf);
    if (EFI_ERROR(st)) {
        file->Close(file);
        root->Close(root);
        return st;
    }
    size_t fsz = (size_t)((EFI_FILE_INFO *)info_buf)->FileSize;
    void *data = NULL;
    st = gBS->AllocatePool(EfiLoaderData, fsz + 2u, &data);
    if (EFI_ERROR(st) || !data) {
        file->Close(file);
        root->Close(root);
        return st;
    }
    size_t rsz = fsz;
    st = file->Read(file, &rsz, data);
    file->Close(file);
    root->Close(root);
    if (EFI_ERROR(st)) {
        gBS->FreePool(data);
        return st;
    }
    ((uint8_t *)data)[rsz] = 0;
    ((uint8_t *)data)[rsz + 1] = 0;
    *OutBuf = data;
    *OutSize = rsz;
    return EFI_SUCCESS;
}

static void AsciiToChar16Trim(const uint8_t *src, size_t len, CHAR16 *dst, size_t dst_cap) {
    size_t s = 0, e = len;
    while (s < e && (src[s] == ' ' || src[s] == '\t' || src[s] == '\r' || src[s] == '\n')) s++;
    while (e > s && (src[e - 1] == ' ' || src[e - 1] == '\t' || src[e - 1] == '\r' || src[e - 1] == '\n')) e--;
    size_t out = 0;
    for (size_t i = s; i < e && out + 1 < dst_cap; i++) {
        uint8_t c = src[i];
        if (c == '\r' || c == '\n') c = ' ';
        dst[out++] = (CHAR16)c;
    }
    dst[out] = 0;
}

/* Tiny TOML string extractor for fastboot boot RAM-disk unixnu.toml bypass */
static int ExtractTomlQuoted(const char *txt, size_t len, const char *key, char *out, size_t cap) {
    size_t klen = 0;
    while (key[klen]) klen++;
    size_t i = 0;
    while (i < len) {
        size_t ls = i;
        while (i < len && txt[i] != '\n') i++;
        size_t le = i;
        if (i < len && txt[i] == '\n') i++;
        while (ls < le && (txt[ls] == ' ' || txt[ls] == '\t')) ls++;
        if (le - ls <= klen) continue;
        int match = 1;
        for (size_t k = 0; k < klen; k++) if (txt[ls + k] != key[k]) { match = 0; break; }
        if (!match) continue;
        size_t p = ls + klen;
        while (p < le && (txt[p] == ' ' || txt[p] == '\t')) p++;
        if (p >= le || txt[p] != '=') continue;
        p++;
        while (p < le && (txt[p] == ' ' || txt[p] == '\t')) p++;
        if (p >= le || txt[p] != '"') continue;
        p++;
        size_t o = 0;
        while (p < le && txt[p] != '"' && o + 1 < cap) {
            out[o++] = txt[p++];
        }
        out[o] = '\0';
        return 1;
    }
    return 0;
}

static void BuildUniXnuPath16(const char *rel, CHAR16 *dst, size_t cap) {
    static const char prefix[] = "\\EFI\\UniXNU\\";
    size_t o = 0;
    if (rel[0] != '\\' && rel[0] != '/') {
        for (size_t i = 0; prefix[i] && o + 1 < cap; i++) dst[o++] = (CHAR16)prefix[i];
    }
    for (size_t i = 0; rel[i] && o + 1 < cap; i++) {
        char c = rel[i];
        dst[o++] = (CHAR16)((c == '/') ? '\\' : c);
    }
    dst[o] = 0;
}

/* ---------------- Unattended fastboot boot RAM-disk Guard ---------------- */

static void TryBootSecondaryRamdisk(EFI_HANDLE MyEspVol) {
    EFI_HANDLE *handles = NULL;
    size_t count = 0;
    if (EFI_ERROR(gBS->LocateHandleBuffer(ByProtocol, &gSfsGuid, NULL, &count, &handles))) {
        return;
    }
    for (size_t i = 0; i < count; i++) {
        if (handles[i] == MyEspVol) continue;
        void *toml = NULL;
        size_t toml_sz = 0;
        if (EFI_ERROR(ReadFileFromVolume(handles[i], L"\\EFI\\UniXNU\\unixnu.toml", &toml, &toml_sz))) {
            continue;
        }
        char path_a[160], initrd_a[160], args_a[1024];
        path_a[0] = initrd_a[0] = args_a[0] = '\0';
        int has_path = ExtractTomlQuoted((const char *)toml, toml_sz, "path", path_a, sizeof(path_a));
        int has_rd   = ExtractTomlQuoted((const char *)toml, toml_sz, "initrd", initrd_a, sizeof(initrd_a));
        int has_args = ExtractTomlQuoted((const char *)toml, toml_sz, "args", args_a, sizeof(args_a));
        gBS->FreePool(toml);
        if (!has_path) continue;

        UNIXNU_LOADER_PROTOCOL *loader = NULL;
        if (EFI_ERROR(gBS->LocateProtocol(&gUniXNULoaderGuid, NULL, (void **)&loader)) || !loader) {
            break;
        }

        CHAR16 kpath16[192], rdpath16[192], args16[1024];
        BuildUniXnuPath16(path_a, kpath16, 192);
        void *rd_buf = NULL;
        size_t rd_sz = 0;
        if (has_rd) {
            BuildUniXnuPath16(initrd_a, rdpath16, 192);
            ReadFileFromVolume(handles[i], rdpath16, &rd_buf, &rd_sz);
        }
        if (has_args) {
            size_t al = 0; while (args_a[al]) al++;
            AsciiToChar16Trim((const uint8_t *)args_a, al, args16, 1024);
        } else {
            args16[0] = 0;
        }

        UNIXNU_LOADER_BOOT_REQUEST req;
        mem_zero(&req, sizeof(req));
        req.Volume      = handles[i];
        req.KernelPath  = kpath16;
        req.BootArgs    = has_args ? args16 : NULL;
        req.Ramdisk     = rd_buf;
        req.RamdiskSize = rd_sz;

        loader->Boot(loader, &req);
        if (rd_buf) gBS->FreePool(rd_buf);
    }
    gBS->FreePool(handles);
}

/* ---------------- Boot iOS 18 Silently Directly to Apple Logo ---------------- */

static EFI_STATUS BootIos18Silent(EFI_HANDLE EspVol, const SHARKY_FB *Fb) {
    UNIXNU_LOADER_PROTOCOL *loader = NULL;
    EFI_STATUS st = gBS->LocateProtocol(&gUniXNULoaderGuid, NULL, (void **)&loader);
    if (EFI_ERROR(st) || !loader) return st;

    void *rd_buf = NULL;
    size_t rd_sz = 0;
    st = ReadFileFromVolume(EspVol, L"\\EFI\\UniXNU\\Payloads\\data.dbr", &rd_buf, &rd_sz);
    if (EFI_ERROR(st)) {
        st = ReadFileFromVolume(EspVol, L"\\EFI\\UniXNU\\Payloads\\data.dmg", &rd_buf, &rd_sz);
        if (EFI_ERROR(st)) return st;
    }

    void *args_raw = NULL;
    size_t args_raw_sz = 0;
    CHAR16 args16[1024];
    args16[0] = 0;
    if (!EFI_ERROR(ReadFileFromVolume(EspVol, L"\\EFI\\UniXNU\\ios_args.txt", &args_raw, &args_raw_sz))) {
        AsciiToChar16Trim((const uint8_t *)args_raw, args_raw_sz, args16, 1024);
        gBS->FreePool(args_raw);
    }

    /* Clear entire screen to pure solid black (0x00000000) and silence ConOut/StdErr */
    SharkyMenuClearFramebuffer(Fb);
    FlushFbFull(Fb);

    EFI_STATUS (*saved_out)(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *, CHAR16 *) = NULL;
    EFI_STATUS (*saved_err)(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *, CHAR16 *) = NULL;
    if (gST->ConOut) {
        saved_out = gST->ConOut->OutputString;
        gST->ConOut->OutputString = QuietOutputString;
    }
    if (gST->StdErr) {
        saved_err = gST->StdErr->OutputString;
        gST->StdErr->OutputString = QuietOutputString;
    }

    UNIXNU_LOADER_BOOT_REQUEST req;
    mem_zero(&req, sizeof(req));
    req.Volume      = EspVol;
    req.KernelPath  = L"\\EFI\\UniXNU\\Payloads\\kernel.macho";
    req.BootArgs    = (args16[0] != 0) ? args16 : NULL;
    req.Ramdisk     = rd_buf;
    req.RamdiskSize = rd_sz;

    st = loader->Boot(loader, &req);

    /* Only reached if DarwinBoot failed and returned */
    if (gST->ConOut && saved_out) gST->ConOut->OutputString = saved_out;
    if (gST->StdErr && saved_err) gST->StdErr->OutputString = saved_err;
    if (rd_buf) gBS->FreePool(rd_buf);
    return st;
}

/* ---------------- UEFI Driver Entry Point ---------------- */

EFI_STATUS EfiMain(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *SystemTable) {
    gST = SystemTable;
    gBS = SystemTable->BootServices;
    gRT = SystemTable->RuntimeServices;

    gBS->SetWatchdogTimer(0, 0, 0, NULL);

    /* Identify our own ESP volume (sda35 UNIXNUESP) */
    EFI_HANDLE my_vol = NULL;
    EFI_LOADED_IMAGE_PROTOCOL *loaded = NULL;
    if (!EFI_ERROR(gBS->HandleProtocol(ImageHandle, &gLoadedImageGuid, (void **)&loaded)) && loaded) {
        my_vol = loaded->DeviceHandle;
    }

    /* 1. Unattended fastboot boot guard: if a secondary RAM-disk volume (HOUJIXNU) has unixnu.toml, boot it now! */
    TryBootSecondaryRamdisk(my_vol);

    if (my_vol == NULL) {
        EFI_HANDLE *handles = NULL;
        size_t count = 0;
        if (!EFI_ERROR(gBS->LocateHandleBuffer(ByProtocol, &gSfsGuid, NULL, &count, &handles))) {
            for (size_t i = 0; i < count; i++) {
                EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *sfs = NULL;
                EFI_FILE_PROTOCOL *root = NULL, *f = NULL;
                if (!EFI_ERROR(gBS->HandleProtocol(handles[i], &gSfsGuid, (void **)&sfs)) &&
                    !EFI_ERROR(sfs->OpenVolume(sfs, &root)) &&
                    !EFI_ERROR(root->Open(root, &f, L"\\EFI\\UniXNU\\Payloads\\kernel.macho", EFI_FILE_MODE_READ, 0))) {
                    f->Close(f);
                    root->Close(root);
                    my_vol = handles[i];
                    break;
                }
                if (root) root->Close(root);
            }
            gBS->FreePool(handles);
        }
    }

    /* 2. Locate GOP framebuffer */
    EFI_GRAPHICS_OUTPUT_PROTOCOL *gop = NULL;
    if (EFI_ERROR(gBS->LocateProtocol(&gGopGuid, NULL, (void **)&gop)) || !gop || !gop->Mode || !gop->Mode->Info) {
        return EFI_SUCCESS;
    }

    SHARKY_FB fb;
    fb.Pixels = (sharky_u32 *)(uintptr_t)gop->Mode->FrameBufferBase;
    fb.Width  = gop->Mode->Info->HorizontalResolution;
    fb.Height = gop->Mode->Info->VerticalResolution;
    fb.Stride = gop->Mode->Info->PixelsPerScanLine;
    fb.Format = (gop->Mode->Info->PixelFormat == 0u) ? SharkyPixelRgbx : SharkyPixelBgrx;

    static const char *const kLabels[4] = {
        "iOS 18.6.2",
        "HyperOS 4",
        "TWRP Recovery",
        "Fastboot"
    };

    SHARKY_MENU_LAYOUT layout;
    uint32_t selected = 0u;
    int countdown_active = 1;

    /* 3. Render 1.5x Retina SharkyBoot Menu immediately */
    SharkyMenuRenderDynamic(&fb, 4u, kLabels, selected, 1000u, &layout);
    FlushFbFull(&fb);

    /* 4. Initialize SM8650 SPMI (Vol+/Vol-/Power buttons + PMK8550 SDAM1/SDAM2) */
    SpmiInit();
    ClearSdamHyperOsMagic();
    HOUJI_KEYS keys;
    KeysInit(&keys);

    const uint64_t freq = ReadCntFrq();
    const uint64_t timeout_ms = 10000ULL;
    uint64_t start_ms = NowMs(freq);
    uint32_t last_permille = 1000u;

    for (;;) {
        int confirmed = -1;

        /* A. Physical Buttons (SPMI Vol+/Vol-/Power + ConIn fallback) */
        int key_ev = KeysPoll(&keys);
        if (key_ev == 1) {
            selected = (selected == 0u) ? 3u : (selected - 1u);
            countdown_active = 0;
            SharkyMenuRenderCards(&fb, &layout, selected, 0u);
            FlushFbRect(&fb, layout.CardsBounds.X, layout.CardsBounds.Y, layout.CardsBounds.W, layout.CardsBounds.H);
        } else if (key_ev == 2) {
            selected = (selected + 1u) % 4u;
            countdown_active = 0;
            SharkyMenuRenderCards(&fb, &layout, selected, 0u);
            FlushFbRect(&fb, layout.CardsBounds.X, layout.CardsBounds.Y, layout.CardsBounds.W, layout.CardsBounds.H);
        } else if (key_ev == 3) {
            confirmed = (int)selected;
        }

        /* B. 10-Second Auto-Boot Countdown Hairline */
        if (confirmed < 0 && countdown_active) {
            uint64_t elapsed = NowMs(freq) - start_ms;
            if (elapsed >= timeout_ms) {
                confirmed = (int)selected;
            } else {
                uint32_t pm = (uint32_t)(((timeout_ms - elapsed) * 1000ULL) / timeout_ms);
                if (pm != last_permille && (last_permille - pm >= 8u || pm == 0u)) {
                    last_permille = pm;
                    SHARKY_RECT dr;
                    SharkyMenuUpdateHairline(&fb, &layout, selected, pm, &dr);
                    FlushFbRect(&fb, dr.X, dr.Y, dr.W, dr.H);
                }
            }
        }

        /* C. Execute Confirmed Action */
        if (confirmed >= 0) {
            if (confirmed == 0) {
                /* iOS 18.6.2 -> Silent direct Apple logo */
                ClearSdamHyperOsMagic();
                WriteSdamRebootReason(0u);
                BootIos18Silent(my_vol, &fb);
                countdown_active = 0;
                SharkyMenuRenderDynamic(&fb, 4u, kLabels, selected, 0u, &layout);
                FlushFbFull(&fb);
            } else if (confirmed == 1) {
                /* HyperOS 4 -> SDAM2 "SHKY" one-shot + clean reboot_reason/misc + cold reset */
                SharkyMenuClearFramebuffer(&fb);
                FlushFbFull(&fb);
                WriteSdamHyperOsMagic();
                WriteSdamRebootReason(0u);
                WriteMiscBcb(NULL);
                ClearSdiDload();
                gRT->ResetSystem(EfiResetCold, EFI_SUCCESS, 0, NULL);
            } else if (confirmed == 2) {
                /* TWRP Recovery: on houji (Android 14 GKI), recovery_a boots via boot_a's GKI kernel!
                 * Set SDAM2="SHKY" so BootShim hands off to the stock GKI kernel (and consumes "SHKY"),
                 * while SDAM1 0x48=0x02 + misc BCB tells ABL to boot recovery_a (TWRP). */
                SharkyMenuClearFramebuffer(&fb);
                FlushFbFull(&fb);
                WriteSdamHyperOsMagic();
                WriteSdamRebootReason(1u);
                WriteMiscBcb("boot-recovery");
                ClearSdiDload();
                gRT->ResetSystem(EfiResetCold, EFI_SUCCESS, 0, NULL);
            } else if (confirmed == 3) {
                /* Fastboot -> PMK8550 SDAM1 0x48 = bootloader (2<<1=0x04) + misc BCB, SDAM2 cleared */
                SharkyMenuClearFramebuffer(&fb);
                FlushFbFull(&fb);
                ClearSdamHyperOsMagic();
                WriteSdamRebootReason(2u);
                WriteMiscBcb("bootonce-bootloader");
                ClearSdiDload();
                gRT->ResetSystem(EfiResetCold, EFI_SUCCESS, 0, NULL);
            }
        }

        gBS->Stall(10000); /* 10ms = 100 Hz button poll */
    }
}
