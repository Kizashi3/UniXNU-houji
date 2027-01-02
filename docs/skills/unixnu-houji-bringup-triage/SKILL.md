---
name: unixnu-houji-bringup-triage
description: Evidence-first diagnostic workflow for Snapdragon (SM8650/houji) UEFI, ExitBootServices, XNU arm64e early boot, PAC/FPAC faults, prelinked fileset IOKit C++ vtable mismatches, Device-GRE alignment faults, and NativeUfs/SHNGROOT storage bring-up.
---

# UniXNU (SM8650 / houji) Bring-Up Triage Skill

> **Scope & Accuracy Notice**
> This skill distills recurring diagnostic methods accumulated over a long bring-up timeline across multiple environments, host toolchains, and debugging sessions in `UniXNU-houji`. It is **not exhaustive and not guaranteed to be 100% accurate** for every XNU/OS version (especially when targeting newer XNU trees or macOS vs. iOS prelinked kernelcaches). Treat every rule below as an **offline-first triage checklist**, and always verify against the actual binaries, headers, and ARMv8 architecture specifications for your specific build.

---

## Core Operating Principle: Offline Verification Before Reboot

Never spend a physical boot cycle or write speculative runtime probe patches before exhausting **offline binary/Mach-O/disassembly verification**:

1. **Same PC across builds = deterministic ABI/code/data bug**, never a random hardware glitch or compiler reordering.
2. **Compare two builds** where only your kernel changed size:
   - Addresses that **stay fixed** belong to prebuilt kexts in the fileset.
   - Addresses that **shift** belong to `com.apple.kernel` (your compiled code/vtables).
3. **Never trust runtime probes that can trap** (e.g., calling `ptrauth_auth_function()` on `FEAT_FPAC` CPUs). Inspect raw Mach-O/PE bytes offline first.
4. **Always decode logs carefully**: watch for UART/console ring truncation or double-printed hex digits before interpreting fault addresses.

---

## 1. UEFI / Qualcomm DXE Triage

### 1.1 Isolate Vendor DXE Differences by Chunk Hashing
When a vendor DXE driver (`ClockDxe`, `UFSDxe`, etc.) hangs or asserts while another FD passes:
- Do **not** guess "compiler reordering" or rewrite DEPEX chains blindly.
- Compare PE/COFF sections (`.text`, `.rdata`, `.data`, `.reloc`) against the stock firmware image in `0x400`-byte chunks.
- Disassemble **only** the differing chunks to identify the exact patched instructions.

### 1.2 EDK II `CoreDispatcher` Silent-Skip Rule
- An `EFI_FV_FILETYPE_DRIVER` (`ftype=0x07`) with **no DEPEX section** and **not listed in `APRIORI`** is **silently skipped** by EDK II `CoreDispatcher`.
- Never assume a driver in the FD actually executed without confirming its `Loading driver ...` log or checking `APRIORI` + DEPEX.

### 1.3 Known SM8650 Vendor DXE Pitfalls
- **`ClockDxe` hang in `Clock_InitCESTA`**: Usually caused by missing PMIC/SPMI/RSC stack during per-rail initialization. Patching the rail loop is a **localization workaround**, not a root-cause fix.
- **`UFSDxe` `ASSERT` / `ASC 04/02` (`NOT READY - INITIALIZING COMMAND REQUIRED`)**:
  - ABL may leave UFS suspended before `fastboot boot`; `ufs_open` may need `START STOP UNIT (0x1B, ACTIVE=1)` before `TEST UNIT READY`.
  - `GPTListenerAllocMem` / `RPMBListenerAllocMem` may `ASSERT_EFI_ERROR` on `LocateProtocol(ShmBridge)` if `ShmBridgeDxeLA` is not dispatched.
- **ABL `fastboot boot` rejection (`LoadImageAndAuthVB2`, `Invalid Parameter`)**:
  - Check Android boot header (`header_version`, `page_size`, `os_version`), appended FDT/DTB provenance, and the active slot's stock ABL/vbmeta behavior before debugging DXE.

---

## 2. `ExitBootServices` & XNU Handoff Triage

If `ExitBootServices()` returns `EFI_INVALID_PARAMETER`:
1. **Check `DxeCore.efi` runtime page granularity**:
   - Upstream `mu_basecore` defaults `RUNTIME_PAGE_ALLOCATION_GRANULARITY` to `0x10000` (64 KiB) on AArch64 unless built with `-D __DEPRECATED_AARCH64_4K_RUNTIME_GRANULARITY` (`0x1000`). Check whether `DxeCore.efi` checks `#0xfff` vs `#0xffff`.
2. **Audit the `GetMemoryMap() -> ExitBootServices()` critical section**:
   - **Zero** `Print()`, pool allocations, console writes, or protocol calls may occur between `GetMemoryMap()` and `ExitBootServices()`, or the `MapKey` immediately goes stale.
3. **Audit `EFI_RUNTIME_DRIVER` inventory** and prefer verified upstream `DarwinBoot` + device UEFI patches over custom handoff shims.

---

## 3. ARM64e Pointer Decoding, PAC & `FEAT_FPAC` Rules

### 3.1 Strip PAC Tags Correctly (`xpaci` / TTBR1 Sign-Extension)
- On ARM64e kernel addresses (TTBR1), **bit 55** is the VA-space selector bit. Bits `[63:56]` and `[54:VA_BITS]` carry the PAC tag (not garbage or wild pointers).
- To strip a TTBR1 PAC pointer manually (`xpaci` equivalent for 39-bit/47-bit Apple kernel VA `0xfffffff0...`):
  - Check bit 55 (`(ptr >> 55) & 1 == 1`).
  - Sign-extend bit 55 across the upper PAC tag bits (for `0xfffffff0...` kernel VAs, preserve the lower VA bits and set the upper bits to `1`s).
- **Anti-pattern**: Never report a PAC-signed `lr` (e.g., `0x3aa907700aeb97e4` or `0xffbbb0700c3723cc`) as a corrupted/wild address without stripping PAC first.

### 3.2 SM8650 `FEAT_FPAC` (`ID_AA64ISAR2.APA3 = 5`) Hard Red Line
- Non-Apple ARMv8.6+ CPUs like SM8650 implement QARMA3 PAC with hardware **`FEAT_FPAC` / `FPACCOMBINE`** (`ID_AA64ISAR2_EL1.APA3 = 5`, while `ISAR1.API = 0`).
- **Two mandatory rules**:
  1. XNU feature detection must inspect `ISAR1.APA` and `ISAR2.APA3` (not just Apple's `ISAR1.API`), and `_ml_auth_ptr_unchecked()` must use the FPAC-safe non-trapping path (`native-pac-qarma-fpac`).
  2. **NEVER call raw `ptrauth_auth_function()` (`autia`/`autda`) inside a runtime diagnostic probe on a suspect pointer!** On `FEAT_FPAC` hardware, a mismatch traps **immediately** inside `aut*` and panics before your probe can log the result. To inspect keys at runtime safely, only read and compare the `APIAKey`/`APIBKey`/`APDAKey`/`APDBKey`/`APGAKey` system registers across CPUs without executing trapping `aut*`.

### 3.3 Rule Out Per-CPU Key Mismatch Offline Before Rebooting
Before suspecting that a secondary CPU (e.g., CPU 1) initialized different PAC keys than CPU 0:
1. Check `lr` vs `pc` in the panic dump.
2. Disassemble the ~15 instructions immediately preceding `pc` in the faulting kext/kernel binary.
3. If the **same CPU** just succeeded on an earlier `blraa` (IA key) returning to `lr` and/or `autda` (DA key) on an object's vtable pointer in the same function, that CPU's IA/DA keys are **already proven valid**. Do not waste a boot probing per-CPU PAC keys.

---

## 4. Prelinked Fileset IOKit Vtable & Chained-Fixup Offline Audit

When hitting `PAC failure from kernel with IA key while branching to x8` inside a prebuilt IOKit kext (such as `IOStorageFamily`):

### 4.1 Understand Signing Ownership
- C++ vtables of classes statically linked into `com.apple.kernel` (e.g., `NativeUfsBlock`, `NativeRamBlock`, `IOBlockStorageDevice` adapter) live in `__DATA_CONST` and are signed at early boot by **XNU's arm64e chained-fixup loader** (`LC_DYLD_CHAINED_FIXUPS` / `DYLD_CHAINED_PTR_64_KERNEL_CACHE`).
- `OSMetaClass::preModLoad()` / `postModLoad()` **only** registers runtime `OSMetaClass` inheritance metadata; it **never** modifies or re-signs C++ vtable slots.
- If `x8`'s top 16 bits change on every boot, the chained-fixup loader **is** signing the slot at boot; a failure means either **wrong 16-bit `diversity`**, **wrong `addrDiv`/`key`**, or **vtable slot offset drift** (the slot holds a different neighboring virtual method!).

### 4.2 Offline 4-Step Decisive Check (Run Before Any Reboot)
1. **Resolve symbols** on the unstripped kernel for:
   - `x8` after `xpaci` (target function)
   - `x16` base (vtable slot VA = `(x16 & 0x0000ffffffffffff) | 0xffff000000000000`)
2. **Decode the raw 64-bit `DYLD_CHAINED_PTR_64_KERNEL_CACHE` entry** stored at the file offset of `x16` base inside `kernel.macho`:
   ```python
   is_auth   = (raw >> 63) & 1
   nxt       = (raw >> 51) & 0xfff   # stride 4 bytes
   key       = (raw >> 49) & 3       # 0=IA, 1=IB, 2=DA, 3=DB
   addr_div  = (raw >> 48) & 1       # must be 1 for C++ vtable slots
   diversity = (raw >> 32) & 0xffff  # 16-bit salt expected by caller
   target_va = base_vm + (raw & 0x3fffffff)
   ```
3. **Match the 16-bit salt (`diversity`) using LLVM's `ptrauth_string_discriminator`** (SipHash-2-4, key `b5 d4 c9 eb 79 10 4a 79 6f ec 8b 1b 42 87 81 d4`, `(h % 0xffff) + 1`):
   ```python
   import struct

   def _rotl64(x, b):
       return ((x << b) | (x >> (64 - b))) & 0xffffffffffffffff

   def _sipround(v0, v1, v2, v3):
       v0 = (v0 + v1) & 0xffffffffffffffff; v1 = _rotl64(v1, 13) ^ v0; v0 = _rotl64(v0, 32)
       v2 = (v2 + v3) & 0xffffffffffffffff; v3 = _rotl64(v3, 16) ^ v2
       v0 = (v0 + v3) & 0xffffffffffffffff; v3 = _rotl64(v3, 21) ^ v0
       v2 = (v2 + v1) & 0xffffffffffffffff; v1 = _rotl64(v1, 17) ^ v2; v2 = _rotl64(v2, 32)
       return v0, v1, v2, v3

   def ptrauth_string_discriminator(mangled_symbol: str) -> int:
       key = bytes([0xb5,0xd4,0xc9,0xeb,0x79,0x10,0x4a,0x79,0x6f,0xec,0x8b,0x1b,0x42,0x87,0x81,0xd4])
       k0, k1 = struct.unpack("<QQ", key)
       data = mangled_symbol.encode("ascii")
       v0, v1 = 0x736f6d6570736575 ^ k0, 0x646f72616e646f6d ^ k1
       v2, v3 = 0x6c7967656e657261 ^ k0, 0x7465646279746573 ^ k1
       b = (len(data) & 0xff) << 56
       full = (len(data) // 8) * 8
       for i in range(0, full, 8):
           m = struct.unpack_from("<Q", data, i)[0]
           v3 ^= m
           for _ in range(2): v0, v1, v2, v3 = _sipround(v0, v1, v2, v3)
           v0 ^= m
       for i, byte in enumerate(data[full:]):
           b |= byte << (8 * i)
       v3 ^= b
       for _ in range(2): v0, v1, v2, v3 = _sipround(v0, v1, v2, v3)
       v0 ^= b; v2 ^= 0xff
       for _ in range(4): v0, v1, v2, v3 = _sipround(v0, v1, v2, v3)
       return ((v0 ^ v1 ^ v2 ^ v3) % 0xffff) + 1
   ```
   - **Rule**: Clang hashes the **declaring base class's** mangled name (without leading extra `_` Mach-O prefix), e.g.:
     - `_ZTV15OSMetaClassBase` -> `0xcda1` (vptr DA discriminator for `OSObject`/`IOService`/`IOBlockStorageDevice`)
     - `_ZNK9IOService11getProviderEv` -> `0x93b7`
     - `_ZN20IOBlockStorageDevice18reportRemovabilityEPb` -> `0xa1c8`
4. **Compare slot offset & diversity against the donor prelinked kext**:
   - Search your compiled subclass vtable for the expected `diversity` (e.g., `0xa1c8`). If it exists at `expected_offset ± 8 * N`, you have an **N-slot vtable layout shift** caused by header/macro ABI divergence (`OSObject` / `IORegistryEntry` / `IOService` / `IOBlockStorageDevice`, `TARGET_OS_*`, `DRIVERKIT`, `PRIVATE`, `OSMetaClassDeclareReservedUnused`, etc.).

### 4.3 Mandatory Pre-Boot Vtable & Prelink Gates
- `OSMetaClass::getClassSize()` **only checks instance data size**, never vtable layout. Always diff `com.apple.kernel` vtable slot offsets and 16-bit diversities against the donor kernelcache (`diffs=0`).
- In deferred adapter translation units (e.g., `IOBlockStorageDevice.cpp`), keep the **C++ class name** identical (`IOBlockStorageDevice`) and only rename the runtime `OSMetaClass` string (`"UniXNUBlockStorageDevice"`), so Clang derives matching base-class salts.
- Assert `unresolved=0, stubbed=0` during prelink emission before testing on device.

---

## 5. ARM64 Memory Attributes & Alignment Faults (`FSC=0x21`)

When XNU panics with a **Data Abort Alignment Fault (`FSC=0x21`, e.g., `ESR=0x96000061`)** on an address that *is* 64-byte aligned:
1. Check whether the faulting instruction is **`dc zva`** (used internally by XNU's `bzero()` / `memset(0)` for buffers `>= 64` bytes).
2. Check the memory mapping cache mode: on XNU ARM64, **`kIOMapWriteCombineCache` maps to `VM_WIMG_WCOMB` (`Device-GRE`)**, and `kIOMapInhibitCache` maps to `Device-nGnRnE`.
3. **ARMv8 architectural rule**: `dc zva` **always** raises an Alignment Fault (`FSC=0x21`) on ANY `Device-*` memory type, regardless of address alignment.
4. **Fix**: Never call `bzero()` / `memset(..., 0, ...)` on `Device-*` / write-combine mappings; zero with an explicit scalar store loop (`volatile uint64_t *` / `uint32_t *`) or ensure the descriptor uses `kIOMapDefaultCache` (Normal cacheable) when hardware coherency permits.

---

## 6. `NativeUfs` & `SHNGROOT` Storage Bring-Up

- **GPT partition selection**: Prefer passing `houji-root-partition=<GPT_NAME>` in `boot-args` rather than hardcoding `fallbackNames[]`. If editing `fallbackNames[]` in `RootLayout.h`, remember to update the hardcoded loop bound (`prio < N`).
- **Dedicated partition format**: Even on a dedicated GPT partition (e.g., `ios18` or `unixnu-root`), `NativeUfs` (`RootLayout.h` + `RootPublication.h`) expects a **`SHNGROOT` v1 manifest** at LBA 0 (magic `SHNGROOT`, version `1`, 2–4 windows including `SystemOS` and `OS`, SHA-256 over the first 4064 bytes), **not** a raw whole-partition APFS volume.
- **Boot-args budget**: Keep kernel `boot-args` safely under the platform length limit (`< 980` chars) to avoid silent tail truncation of flags.

---

## 7. Minimum Evidence Packet When Escalating a Blocker

Before asking for help or opening a new issue, collect these offline facts in one pass:
1. **Build identity**: XNU version/commit, donor IPSW build, `kernel.macho` size & SHA-256, active `boot-args`.
2. **Decoded fault state**: `pc`, `lr`, `esr`, `far`, and key operands (`x8`, `x16`, `x17`, `x19`), with `xpaci`-stripped VAs.
3. **Disassembly window**: `±12` instructions around `pc` in the faulting kext/kernel.
4. **Offline Mach-O check** (for PAC/vtable faults): symbol names of `x8` (stripped) and `x16` base, plus the decoded raw 64-bit `DYLD_CHAINED_PTR_64_KERNEL_CACHE` fields (`isAuth`, `key`, `addrDiv`, `diversity`, `target`) at `x16` base.
5. **Two-build delta**: whether `pc`, `x16` base, and `x8` shifted when kernel size changed.
