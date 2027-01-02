/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * MX350 / PascalGPU modifications (movntiq copy, 6-slot LRU, triple-buffer telemetry,
 * IOAccelPascalBridge) Copyright (c) 2026 meqinxi-hub (https://github.com/meqinxi-hub/mx350-macos-driver).
 */

// PG106Accel: the IOAccelerator for the Pascal GP106 (GTX 1060 Mobile) that the PG106 kext drives.
//
// Two roles, one kext (research/evidence/OFFLOAD-DESIGN.md §3.3 and §3.4):
//   - render offload (always): Metal.framework makes an MTLDevice only for an IOAccelerator that names a Metal plugin
//     (MetalPluginName / MetalPluginClassName). The plugin's -initWithAcceleratorPort: gives that port to Apple's
//     MTLIOAccelDevice, which opens the family's user clients on it. The plugin renders through NVK, whose pg106
//     backend talks to PG106's render user client (nvk/pascal, pascal/bridge), not through the family;
//   - the HDMI display (owner decision 2026-11-08; boot-arg pg106accel_display=0 turns it off): the GP106's HDMI
//     IOFramebuffer (PG106FB, GPL, pascal/fb) gets this accelerator's display pipe, so WindowServer composites that
//     screen on the GP106. The internal panel stays on the Intel HD 630: it is wired there, and the display machine
//     refuses every framebuffer but PG106FB (pga_logic.h pga_fb_decide).
//
// A frame on HDMI: WindowServer composites into an IOSurface on the GP106's Metal device. The plugin's Pascal path
// renders with NVK and copies the result out to the IOSurface's system memory before the command buffer completes,
// and WindowServer waits for that completion before it swaps, since NVK's pg106 backend takes no kernel surface marks.
// The swap is a display-pipe transaction here, and a worker on this kext's own work loop takes it from there:
//   - PG106's copy engine copies the IOSurface (mapped into the accelerator VM) into a VRAM back buffer;
//   - PG106FB flips the base channel to that buffer at the next vblank;
//   - FLIP_DONE completes the transaction (signalTransactionInterrupt).
// The pipe has a ring of three VRAM buffers (on screen, waiting for vblank, being filled). Without PG106's copy
// channel, the CPU does the copy, through BAR1, into the same ring. Without VRAM through the kif (PG106KifABI /
// CAP_VRAM not published yet), the CPU copies into PG106FB's own scanout through its BAR1 address, after a HOME flip
// (pga_choose_path). Each step down is logged and shown in PG106AccelFramePath.
//
// What else is real now, each part as far as PG106 offers it (pg106_kif.h INFO caps):
//   - VRAM: family video memory is VRAM from PG106 (VRAM_ALLOC, BAR1-mapped); tmpTotalVRAM / totalTextureMemory and
//     VRAM,totalMB report the GP106's VRAM;
//   - GPU addresses: the family's GPU VAs come from PG106's accelerator VM (VA_ALLOC), and VRAM maps are committed
//     into its page tables (MAP). A system-memory map is committed when every segment of it is wired; otherwise it
//     keeps an address with no page behind it, as before (nothing on the GP106 uses family addresses but this kext:
//     the plugin renders in NVK's own address space);
//   - event stamps: written by the GPU, with a semaphore release on PG106's copy channel, after every copy queued
//     before it. Family command streams themselves never run on the GP106 (they carry no Pascal methods), and NVK's
//     work is ordered by the plugin, which completes a command buffer only after NVK's fence. If a GPU stamp does not
//     land, eventTimeout writes it from the CPU;
//   - contexts and legacy surfaces: still stubs. Their pure virtual slots are not reconstructed well enough to submit
//     anything through them (re/IOGraphicsAccelerator2.h), and Metal on this GPU does not use them to render.
//
// PG106 coupling: IOKit only (PG106 and PG106FB are GPL-2.0; nothing of them is included or linked here). The I/O
// registry (PG106Ready, PG106RenderUsers, PG106KifABI, PG106FBKifABI) and the pg106_kif.h calls, which are
// callPlatformFunction on the other side's service. pg106_kif.h is MIT (pascal/bridge/include), and it is the only
// file from pascal/ in this build (cross-build.sh checks both).
//   - MetalPluginName stays withheld until a PG106 service on the same PCI device has published *and* reported
//     PG106Ready = true once, and is withdrawn again if that service terminates. In display mode it is held another
//     PGA_FB_WAIT_MS at most for PG106FB, which publishes right after PG106Ready, so that WindowServer's first look at
//     the GP106 already shows PG106AccelDisplay = true (the plugin gives WindowServer a device only then). Readiness
//     is latched: PG106Ready goes false again during D3cold, and PG106 boots the GPU when a session opens. The kernel
//     has no property-change notification, so PG106Ready is polled every 2 s while it is false. A PG106 without the
//     property is taken as ready;
//   - render access follows PG106's policy (PG106RenderUsers / pg106_render_users).
//
// Boot-args: -pg106acceloff (do not attach); pg106accel_display=0 (headless: no framebuffer, as before 2026-11-08);
// pg106accel_ce=0 (CPU copies instead of the copy engine); pg106accel_gpustamps=0 (CPU stamps);
// pg106accel_vram=0 (no family VRAM); pg106accel_aperture=1 (let the family map VRAM through BAR1, off by default
// as in NVAccel).

#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IORangeAllocator.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/IONVRAM.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSDictionary.h>
#include <pexpert/pexpert.h>
#include <kern/clock.h>
#include <mach/kmod.h>
// Reconstructed IOAcceleratorFamily2 headers (Apple ships none). They are NVAccel's, in the same PolyForm tree, and
// shared rather than copied so the two accelerators always agree on the family's layout.
#include "IOAccelerator.h"
#include "IOGraphicsAccelerator2.h"
#include "IOAccelEventMachineFast2.h"
#include "IOAccelLegacyDisplayMachine.h"
#include "IOAccelLegacyDisplayPipe.h"
#include "IOAccelTask.h"
#include "IOAccelMemoryMap.h"
#include "IOAccelResource2.h"
#include "IOAccelSysMemory.h"
#include "IOAccelVidMemory.h"
#include "IOAccelLegacySurface.h"
#include "IOAccelGLContext2.h"
#include "IOAccel2DContext2.h"
#include "IOAccelCLContext2.h"
#include "IOAccelVideoContext2.h"
#include "pga_logic.h"       // decisions, host-tested (tests/test_pga_logic.c); includes pg106_kif.h (MIT)
#include "pga_tahoe_fwd.h"   // macOS 26: inherited slots Apple no longer exports, forwarded through its vtables

#define PGA_LOG(fmt, ...) IOLog("PG106Accel: " fmt "\n", ##__VA_ARGS__)
// Logs that a process or a frame can trigger at will are capped, so nothing can fill the system log.
#define PGA_LOG_CAPPED(counter, cap, fmt, ...) do { if ((counter) < (cap)) { (counter)++; PGA_LOG(fmt, ##__VA_ARGS__); } } while (0)

// kmutil places a kext in a kernel collection only with a _kmod_info symbol (Xcode generates it; these builds do not)
extern "C" kern_return_t _start(kmod_info_t *ki, void *d);
extern "C" kern_return_t _stop(kmod_info_t *ki, void *d);
extern "C" { KMOD_EXPLICIT_DECL(com.nullmoth.PG106Accel, "0.2", _start, _stop) }
extern "C" kern_return_t _start(kmod_info_t *ki, void *d) { return KERN_SUCCESS; }
extern "C" kern_return_t _stop(kmod_info_t *ki, void *d)  { return KERN_SUCCESS; }

// IOSurface and the display-pipe transaction: the few exported methods used here (IOSurface.kext,
// IOAcceleratorFamily2; the same declarations as NVAccel's).
class IOSurface {
public:
    IOMemoryDescriptor *getMemoryDescriptor() const;
    unsigned long long  getWidth() const;
    unsigned long long  getHeight() const;
    unsigned long long  getBytesPerRow() const;
    unsigned int        getPixelFormat() const;
    unsigned int        getSurfaceID() const;
};
class IOAccelDisplayPipeTransaction2 {
public:
    IOSurface *getPlaneIOSurface(unsigned int, unsigned int) const;
};
// IOAccelDisplayPipe::signalTransactionInterrupt(void *): the family re-checks isTransactionComplete
extern "C" void _ZN18IOAccelDisplayPipe26signalTransactionInterruptEPv(void *pipe, void *arg);

// NMIntelFB's Gen9 double-buffered RAM scanout (intelfb-0017 / intelfb-0019). The panel scans out of one of
// two RAM buffers in system memory. nmIntelFBRamPages hands over the back buffer (waiting for the previous flip
// to latch first); nmIntelFBRamFlip points PLANE_SURF at the buffer just written, at the next vblank.
// Same layout as struct NMIntelFBRamPages in intelfb.cpp.
#define NMINTELFB_RAM_VERSION 1u
static const char *const kPgaNmIntelRamFn = "nmIntelFBRamPages";
static const char *const kPgaNmIntelRamFlipFn = "nmIntelFBRamFlip";
struct PgaNmIntelRamPages {
    unsigned int version, pitch;
    const unsigned long long *pages;
    unsigned long long count, length;
    volatile void *kva;
};
// WindowServer kernel waits (NVMTL's nvmtl_ws_kernel_waits): PG106Kif's surface_wait asks PascalGPU whether a
// surface still has a pending GPU mark from WindowServer's commit; the worker waits here before reading it.
static const char *const kPgaSurfWaitFn = "org.helios300.pg106.kif.surface_wait";
struct PgaSurfWait {
    uint32_t abi, size;
    uint32_t surface_id, timeout_ms, result, pad0;
};
// V6.5: Sandbox-safe IOAccelPascalBridge vending via PG106Accel (IOAccelerator).
static const char *const kPgaNewUcFn = "org.helios300.pg106.kif.newuc";
static constexpr uint32_t kPgaBridgeUcMagic = 0x50470000u;
struct PgaNewUc {
    uint32_t abi, size;
    task_t owningTask;
    void *securityID;
    uint32_t type, pad0;
    IOUserClient *outClient;
};
// Row hashes for one copy destination. The panel's two RAM buffers alternate, so each keeps its own table:
// a row is copied (and flushed) only when it differs from what that buffer already holds.
static constexpr uint32_t kPgaMaxHashRows = 2160;
struct PgaRowHash {
    uint64_t row[kPgaMaxHashRows];
    uintptr_t dst;
    uint32_t dpitch, wbytes, h, fmt;
    bool valid;
};
static PgaRowHash gPgaRowHashMain;

static const unsigned kPgaStamps = 4096;        // 16 KB of 32-bit stamps, NVAccel's size
static const unsigned kPgaReadyPollMs = 2000;   // steady-state stats / post-pair tick
static const unsigned kPgaPrePairPollMs = 100;  // 0.3.3: fast 100 ms pre-pair poll to catch NMIntelFBAGDCUp before first WindowServer
static const unsigned kPgaCopyWaitUs = 100000;  // a copy that has not landed in 100 ms: the GPU is stuck, drop the frame
static const unsigned kPgaSrcSlots = 8;
static const uint64_t kPgaPlaceholderTop = 0x1000000000ull;   // 64 GiB: the base of PG106's first VA window         // IOSurfaces kept mapped into the accelerator VM (WindowServer cycles a few)

class PG106Accel;
static PG106Accel *gPga;                   // one GP106 per machine
static void pgaWriteStamp(int index, unsigned int value);
extern "C" boolean_t preemption_enabled(void);      // Mach KPI
extern "C" boolean_t ml_at_interrupt_context(void); // Libkern KPI

// ---- counters (registry PG106AccelStats, refreshed by the 2 s timer) -------------------------------------------
enum {
    kStFrames, kStFlips, kStCopiesCE, kStCopiesCPU, kStCpuFB, kStDropBusy, kStDropGeom, kStDropCopy, kStDropFlip,
    kStFlipLate, kStFlipAborted, kStFlipTimeout, kStStampsGPU, kStStampsCPU, kStStampTimeouts, kStVramAllocs,
    kStVramRefused, kStVaKif, kStVaPlaceholder, kStMapVram, kStMapSys, kStMapSysSkipped, kStMapBudget, kStKifLost, kStDropGpuOff,
    kStFramesRam, kStFramesH0, kStFramesH1, kStRamWaitUs, kStRamCopyUs, kStRamFlipUs, kStRamFmt, kStCount
};
static const char *const kStNames[kStCount] = {
    "frames", "flips", "copies_ce", "copies_cpu", "frames_cpu_fb", "dropped_busy", "dropped_geometry",
    "dropped_copy", "dropped_flip", "flip_busy", "flip_aborted", "flip_done_timeout", "stamps_gpu", "stamps_cpu",
    "stamp_timeouts", "vram_allocs", "vram_refused", "va_kif", "va_placeholder", "maps_vram", "maps_sysmem",
    "maps_sysmem_unwired", "maps_over_budget", "kif_lost", "dropped_gpu_off", "frames_ramflip",
    "frames_h0", "frames_h1", "ram_wait_us", "ram_copy_us", "ram_flip_us", "ram_fmt"
};
static SInt64 gSt[kStCount];
#define PGA_COUNT(k) OSAddAtomic64(1, &gSt[k])

// The kif epoch: bumped on EVENT LOST. PG106 then rebuilds its accelerator VM, VA allocator and map table, and its
// VA_FREE / UNMAP work by address, so an address from an older epoch must never be freed or unmapped: it may belong to
// a new allocation by then (VRAM handles never repeat, so those are safe). Every address PG106Accel holds carries the
// epoch it was allocated in.
static volatile SInt32 gKifEpoch;
// System sleep (pg106_kif.h PG106_KIF_MSG_GPU_OFF / _ON, from PG106's messageClients): while the GP106 is off no CPU
// copy may write through BAR1. gPgaCpuCopies counts the copies in flight so the GPU_OFF handler can wait them out.
// The handshake is Dekker's: the copier raises the count, then reads the flag; GPU_OFF raises the flag, then reads the
// count. Both sides are sequentially consistent (__atomic SEQ_CST: a locked instruction or xchg on x86), because x86
// lets a plain load pass an earlier plain store, and OSSynchronizeIO is no barrier there (it is empty on x86): with
// plain accesses both sides could miss each other, and PG106 would power the GPU down under a running copy.
static volatile bool gPgaGpuOff;
static volatile SInt32 gPgaCpuCopies;
static inline bool pgaGpuOff() { return __atomic_load_n(&gPgaGpuOff, __ATOMIC_SEQ_CST); }
static inline void pgaCopyLeave() { __atomic_sub_fetch(&gPgaCpuCopies, 1, __ATOMIC_SEQ_CST); }
// Enter a CPU copy through BAR1: false (nothing counted) when the GPU is off or going off.
static inline bool pgaCopyEnter()
{
    __atomic_add_fetch(&gPgaCpuCopies, 1, __ATOMIC_SEQ_CST);
    if (!pgaGpuOff()) return true;   // GPU_OFF, from here on, waits for our pgaCopyLeave
    pgaCopyLeave();
    return false;
}
static inline uint32_t pgaEpoch() { return (uint32_t)gKifEpoch; }
// PG106's tables are fixed (PG106_kif.cpp: 128 VRAM allocations, 256 maps). The family's resources get a share of them,
// so they cannot crowd out the HDMI ring (3 VRAM allocations) and the IOSurface + stamp maps (9 maps).
static const SInt32 kPgaFamilyVramMax = 96, kPgaFamilyMapsMax = 192;
static volatile SInt32 gFamilyVram, gFamilyMaps;
static bool pgaTake(volatile SInt32 *n, SInt32 max)
{
    if (OSIncrementAtomic(n) >= max) { OSDecrementAtomic(n); return false; }
    return true;
}

// ---- pg106_kif.h calls -----------------------------------------------------------------------------------------
template <class T> static inline void pgaKifInit(T &r) { bzero(&r, sizeof r); r.abi = PG106_KIF_ABI; r.size = sizeof r; }
static const OSSymbol *pgaCachedSym(const char *fn)
{
    static IOLock *sLock = nullptr;
    static const char *sKeys[12] = {};
    static const OSSymbol *sSyms[12] = {};
    static unsigned sCount = 0;
    if (!sLock) {
        IOLock *l = IOLockAlloc();
        if (l && !OSCompareAndSwapPtr(nullptr, l, (void *volatile *)&sLock)) IOLockFree(l);
    }
    if (!sLock) return OSSymbol::withCString(fn);
    IOLockLock(sLock);
    for (unsigned i = 0; i < sCount; i++) {
        if (strcmp(sKeys[i], fn) == 0) {
            const OSSymbol *sym = sSyms[i];
            sym->retain();
            IOLockUnlock(sLock);
            return sym;
        }
    }
    const OSSymbol *sym = OSSymbol::withCString(fn);
    if (sym && sCount < 12) {
        sKeys[sCount] = fn;
        sSyms[sCount] = sym;
        sym->retain();
        sCount++;
    }
    IOLockUnlock(sLock);
    return sym;
}

static IOReturn pgaKif(IOService *svc, const char *fn, void *req)
{
    if (!svc) return kIOReturnNotAttached;
    // Every kif call takes PG106's (or PG106FB's) gate and may sleep. The family's calling contexts are not all
    // reconstructed, so a call from where sleeping is not allowed is refused here, and the caller takes its fallback.
    // PG106FB_KIF_FN_INFO on NMIntelFB only fills a caller struct and never sleeps; allow it from the pre-pair poll
    // timer so boot-time pairing never gets permanently stuck if the context guard flags it.
    const bool isFbInfo = (strcmp(fn, PG106FB_KIF_FN_INFO) == 0);
    const bool badCtx = (!preemption_enabled() || ml_at_interrupt_context());
    if (badCtx && !isFbInfo) return kIOReturnNotPermitted;
    if (badCtx && isFbInfo) {
        static unsigned ctxLogs;
        if (ctxLogs < 4) { ctxLogs++; PGA_LOG("pgaKif %s bypassing context guard (preempt=%d intr=%d)", fn, preemption_enabled() ? 1 : 0, ml_at_interrupt_context() ? 1 : 0); }
    }
    const OSSymbol *sym = pgaCachedSym(fn);
    if (!sym) return kIOReturnNoMemory;
    IOReturn r = svc->callPlatformFunction(sym, false, req, (void *)(uintptr_t)PG106_KIF_ABI, nullptr, nullptr);
    sym->release();
    return r;
}
static bool pgaReadAbi(IOService *svc, const char *key, uint32_t *abi)
{
    OSObject *o = svc ? svc->copyProperty(key) : nullptr;
    OSNumber *n = OSDynamicCast(OSNumber, o);
    if (n) *abi = n->unsigned32BitValue();
    if (o) o->release();
    return n != nullptr;
}
static bool pgaBootArg(const char *name, uint32_t *v)
{
    uint32_t x = 0;
    if (!PE_parse_boot_argn(name, &x, sizeof x)) return false;
    *v = x;
    return true;
}
static uint64_t pgaNowUs()
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000;
}

// ---- event machine: GPU stamps through PG106's copy channel, CPU stamps otherwise ------------------------------
class PG106AccelEventMachine : public IOAccelEventMachineFast2 {
    OSDeclareDefaultStructors(PG106AccelEventMachine)
    PGA_FWD(PG106AccelEventMachine)
public:
    unsigned fLogged = 0;
    void writeStamp(int s, vendevtCommandRec *r, unsigned int v) APPLE_KEXT_OVERRIDE { (void)r; pgaWriteStamp(s, v); }
    void prepareBarrier(vendevtBarrierRec *) APPLE_KEXT_OVERRIDE {}
    void completeBarrier(vendevtBarrierRec *) APPLE_KEXT_OVERRIDE {}
    void writeBarrierElement(vendevtBarrierRec *, int, unsigned int) APPLE_KEXT_OVERRIDE {}
    bool checkGPUProgress() APPLE_KEXT_OVERRIDE { return true; }
    bool checkChannelProgress(int) APPLE_KEXT_OVERRIDE { return true; }
    void *eventTimeout(int stamp) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(PG106AccelEventMachine, IOAccelEventMachineFast2)

// ---- display machine: only the GP106's HDMI framebuffer joins this accelerator ----------------------------------
static char gPgaTrail[512];
// Stage 3 debugging: the trail goes to NVRAM ("pga-stage3-trail"), written and synced at each step like
// intelfb.cpp's nullmoth-intelfb-trail, so a boot that hard-freezes still shows the last step reached.
static void pgaTrail(const char *tag)
{
    if (!tag || !*tag) return;
    size_t cur = strlen(gPgaTrail), add = strlen(tag);
    if (cur + add + 2 >= sizeof(gPgaTrail)) return;
    if (cur) gPgaTrail[cur++] = ' ';
    memcpy(gPgaTrail + cur, tag, add + 1);
    IODTNVRAM *n = OSDynamicCast(IODTNVRAM, IORegistryEntry::fromPath("/options", gIODTPlane));
    if (!n) return;
    if (OSData *d = OSData::withBytes(gPgaTrail, (unsigned)strlen(gPgaTrail))) {
        const OSSymbol *k = OSSymbol::withCString("pga-stage3-trail");
        if (k) { n->setProperty(k, d); k->release(); }
        n->sync();
        d->release();
    }
    n->release();
}

// IOAccelDisplayMachine::start(IOPCIDevice *) sweeps the PCI device for framebuffers and adds each one through the
// virtual found_framebuffer (vtable +0x8d8, cross-build check 5); PG106Accel itself offers PG106FB the same way when
// it publishes. Both land here, and pga_fb_decide says yes to one PG106FB on this PCI device and to nothing else.
static bool pgaFramebufferAcceptable(IOFramebuffer *fb, bool log);
class PG106AccelDisplayMachine : public IOAccelLegacyDisplayMachine {
    OSDeclareDefaultStructors(PG106AccelDisplayMachine)
    PGA_FWD(PG106AccelDisplayMachine)
public:
    bool displayModeWillChange() APPLE_KEXT_OVERRIDE { return true; }
    bool displayModeDidChange() APPLE_KEXT_OVERRIDE;
    void found_framebuffer(IOFramebuffer *fb) APPLE_KEXT_OVERRIDE {
        if (!pgaFramebufferAcceptable(fb, true)) return;
        pgaTrail("ff-enter");
        IOAccelLegacyDisplayMachine::found_framebuffer(fb);
        pgaTrail("ff-done");
    }
};
OSDefineMetaClassAndStructors(PG106AccelDisplayMachine, IOAccelLegacyDisplayMachine)

// ---- GPU addresses ---------------------------------------------------------------------------------------------
// The family's own IOAccelTask::allocate picks one of the task's range allocators by an index stored in the memory
// map (+0x78), so it is replaced here (NVAccel overrides the same two methods, with RM). Addresses come from PG106's
// accelerator VM when it offers one (VA_ALLOC), else from a private placeholder range that is never in any page table.


static IORangeAllocator *pgaVaRange();
static uint64_t pgaKifVaAlloc(uint64_t bytes, uint64_t align, uint32_t *epoch);
static void pgaKifVaFree(uint64_t va, uint64_t bytes, uint32_t epoch);
static void pgaKifUnmap(uint64_t va, uint64_t bytes, uint32_t epoch);
class PG106AccelMemoryMap;
class PG106AccelTask : public IOAccelTask {
    OSDeclareDefaultStructors(PG106AccelTask)
    PGA_FWD(PG106AccelTask)
public:
    unsigned fLogged = 0;
    unsigned long long allocate(const IOAccelMemoryMap *map) APPLE_KEXT_OVERRIDE;
    void deallocate(const IOAccelMemoryMap *map, unsigned long long addr) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(PG106AccelTask, IOAccelTask)

class PG106AccelMemoryMap : public IOAccelMemoryMap {
    OSDeclareDefaultStructors(PG106AccelMemoryMap)
    PGA_FWD(PG106AccelMemoryMap)
public:
    IOAccelMemory *fMem = nullptr;
    bool fKifVa = false;        // the address came from PG106's VA_ALLOC
    uint32_t fEpoch = 0;        // ... in this kif epoch
    bool fBudget = false;       // holds one of the family's map slots
    uint64_t fVa = 0, fVaBytes = 0;
    bool fMapped = false;       // PTEs written by PG106 (MAP)
    IOMemoryDescriptor *fSysMd = nullptr;   // MAP_SYSMEM: the physical ranges, prepared until UNMAP
    bool init(IOGraphicsAccelerator2 *a, IOAccelTask *t, IOAccelMemory *m, unsigned int o) APPLE_KEXT_OVERRIDE {
        if (!IOAccelMemoryMap::init(a, t, m, o)) return false;
        fMem = m;
        if (fMem) fMem->retain();
        return true;
    }
    void free() APPLE_KEXT_OVERRIDE {
        releaseFromGPUPageTable();
        if (fMem) { fMem->release(); fMem = nullptr; }
        IOAccelMemoryMap::free();
    }
    bool commitIntoGPUPageTable() APPLE_KEXT_OVERRIDE;
    void releaseFromGPUPageTable() APPLE_KEXT_OVERRIDE;
    bool updateGPUPageTable() APPLE_KEXT_OVERRIDE { return true; }
};
OSDefineMetaClassAndStructors(PG106AccelMemoryMap, IOAccelMemoryMap)

unsigned long long PG106AccelTask::allocate(const IOAccelMemoryMap *map)
{
    if (!map) return 0;
    PG106AccelMemoryMap *mm = OSDynamicCast(PG106AccelMemoryMap, (OSObject *)map);
    const unsigned long long rawLen = ((IOAccelMemoryMap *)map)->getLength();
    const unsigned long long len = rawLen ? rawLen : 4096ull;
    // alignment: the family's own allocate passes the map's +0x80 to IORangeAllocator::allocate
    const unsigned long long align = *(const volatile unsigned long long *)((const unsigned char *)map + 0x80);
    if (mm) {
        const uint64_t bytes = (len + 4095) & ~4095ull;
        uint32_t ep = 0;
        if (uint64_t va = pgaKifVaAlloc(bytes, align, &ep)) {
            mm->fKifVa = true; mm->fVa = va; mm->fVaBytes = bytes; mm->fEpoch = ep;
            PGA_COUNT(kStVaKif);
            return va;
        }
    }
    IORangeAllocator *ra = pgaVaRange();
    IORangeScalar at = 0;
    if (!ra || !ra->allocate(len, &at, align)) {
        PGA_LOG_CAPPED(fLogged, 8, "no GPU address for %llu bytes (align %llu)", len, align);
        return 0;
    }
    PGA_COUNT(kStVaPlaceholder);
    return at;
}
void PG106AccelTask::deallocate(const IOAccelMemoryMap *map, unsigned long long addr)
{
    if (!map || !addr) return;
    PG106AccelMemoryMap *mm = OSDynamicCast(PG106AccelMemoryMap, (OSObject *)map);
    if (mm && mm->fKifVa) {
        mm->releaseFromGPUPageTable();
        pgaKifVaFree(mm->fVa, mm->fVaBytes, mm->fEpoch);
        mm->fKifVa = false; mm->fVa = mm->fVaBytes = 0;
        return;
    }
    IORangeAllocator *ra = pgaVaRange();
    if (ra) {
        const unsigned long long rawLen = ((IOAccelMemoryMap *)map)->getLength();
        ra->deallocate(addr, rawLen ? rawLen : 4096ull);
    }
}

// ---- memory and resources ------------------------------------------------------------------------------------
class PG106AccelSysMemory : public IOAccelSysMemory {
    OSDeclareDefaultStructors(PG106AccelSysMemory)
    PGA_FWD(PG106AccelSysMemory)
};
OSDefineMetaClassAndStructors(PG106AccelSysMemory, IOAccelSysMemory)

// Family video memory: VRAM from PG106, mapped through BAR1 (the family's physical segment is the BAR1 address, as
// in NVAccel). Refused, as before, when PG106 offers no VRAM or BAR1, or with pg106accel_vram=0.
static bool pgaKifVramAlloc(uint64_t bytes, uint32_t flags, struct pg106_kif_vram *out);
static void pgaKifVramFree(uint64_t handle);
static unsigned gPgaVramLogs;
class PG106AccelVidMemory : public IOAccelVidMemory {
    OSDeclareDefaultStructors(PG106AccelVidMemory)
    PGA_FWD(PG106AccelVidMemory)
public:
    uint64_t fHandle = 0, fVramOffset = 0, fBar1 = 0, fBytes = 0, fCookie = 0;
    void *fKva = nullptr;
    // intelfb-0022 / RTX-15: a scanout vidmem stands for another GPU's panel (NMIntelFB on the Intel aperture). It is
    // already backed by that physical memory: allocPhysical only records the address, deallocPhysical forgets it, and
    // nothing is allocated or freed through PG106's kif. The display pipe needs this non-NULL resource to become active.
    bool fScanout = false;
    uint64_t fScanoutPhys = 0, fScanoutBytes = 0;
    bool allocPhysical() APPLE_KEXT_OVERRIDE {
        if (fScanout) {
            if (!fScanoutPhys || !fScanoutBytes) return false;
            fBar1 = fScanoutPhys; fBytes = fScanoutBytes;
            *(volatile unsigned long long *)((unsigned char *)this + 0xc8) = fBar1;
            return true;
        }
        if (fHandle) return false;   // already backed (AMD's and NVAccel's answer)
        const unsigned long long want = *(const volatile unsigned long long *)((const unsigned char *)this + 0x40);
        if (!want) return true;      // 0-byte IOSurface device cache: no VRAM needed
        struct pg106_kif_vram v;
        const bool budget = want && pgaTake(&gFamilyVram, kPgaFamilyVramMax);
        if (!budget || !pgaKifVramAlloc(want, PG106_KIF_VRAM_CPU, &v)) {
            if (budget) OSDecrementAtomic(&gFamilyVram);
            PGA_COUNT(kStVramRefused);
            PGA_LOG_CAPPED(gPgaVramLogs, 8, "video memory of %llu bytes refused (PG106 offers no VRAM/BAR1 now, or it is full); "
                           "the family keeps the resource in system memory", want);
            return false;
        }
        fHandle = v.handle; fVramOffset = v.vram_offset; fBar1 = v.bar1_phys; fBytes = v.actual_bytes; fCookie = v.cookie;
        fKva = (void *)(uintptr_t)v.kva;
        *(volatile unsigned long long *)((unsigned char *)this + 0xc8) = fBar1;
        PGA_COUNT(kStVramAllocs);
        return true;
    }
    void deallocPhysical() APPLE_KEXT_OVERRIDE {
        if (fScanout) {
            fBar1 = fBytes = 0;
            *(volatile unsigned long long *)((unsigned char *)this + 0xc8) = 0;
            return;
        }
        if (!fHandle) return;
        pgaKifVramFree(fHandle);
        OSDecrementAtomic(&gFamilyVram);
        fHandle = fVramOffset = fBar1 = fBytes = fCookie = 0; fKva = nullptr;
        *(volatile unsigned long long *)((unsigned char *)this + 0xc8) = 0;
    }
    void free() APPLE_KEXT_OVERRIDE { deallocPhysical(); IOAccelVidMemory::free(); }
    uint64_t getPhysicalSegment(unsigned long long off, unsigned long long *len) APPLE_KEXT_OVERRIDE {
        const unsigned long long total = *(const volatile unsigned long long *)((const unsigned char *)this + 0x40);
        if (!fBar1 || off >= total) { if (len) *len = 0; return 0; }
        if (len) *len = total - off;
        return fBar1 + off;
    }
};
OSDefineMetaClassAndStructors(PG106AccelVidMemory, IOAccelVidMemory)

static bool gPgaAperture;   // pg106accel_aperture=1
class PG106AccelResource : public IOAccelResource2 {
    OSDeclareDefaultStructors(PG106AccelResource)
    PGA_FWD(PG106AccelResource)
public:
    IOMemoryDescriptor *fApDesc = nullptr;
    void rebuildPagingBuffer() APPLE_KEXT_OVERRIDE {}
    // Mip/slice offsets inside the resource's backing, from the family's own layout fields (NVAccel's NVResource
    // reads the same ones: +0xb8 pitch, +0xc0 backing pitch, +0xae base level, +0xd0 slice size).
    uint64_t getLevelOffset(unsigned char slice, unsigned char level, int *pitch) APPLE_KEXT_OVERRIDE {
        return levelOffset(slice, level, pitch, 0xb8);
    }
    uint64_t getBackingLevelOffset(unsigned char slice, unsigned char level, int *pitch) APPLE_KEXT_OVERRIDE {
        return levelOffset(slice, level, pitch, 0xc0);
    }
    // No VRAM copy of an IOSurface is made on this GPU: the plugin's Pascal path renders into the IOSurface's own
    // system memory, and the display pipe copies from there.
    uint64_t calculateIOSurfaceDeviceCacheVRAMBytes(unsigned long long *bytes, unsigned long long *count) APPLE_KEXT_OVERRIDE {
        if (bytes) *bytes = 0;
        if (count) *count = 0;
        return 0;
    }
    // The BAR1 aperture onto a resource's VRAM: closed by default, as NVAccel's (pg106accel_aperture=1 opens it).
    bool addToAperture() APPLE_KEXT_OVERRIDE { PG106AccelVidMemory *m = vidmem(); return m && m->fScanout ? false : (gPgaAperture && m && m->fBar1); }
    void removeFromAperture() APPLE_KEXT_OVERRIDE {}
    void *getApertureMemoryDescriptor(unsigned long long *off) APPLE_KEXT_OVERRIDE {
        if (off) *off = 0;
        PG106AccelVidMemory *m = vidmem();
        if (m && m->fScanout) return nullptr;   // another GPU's panel: never hand its aperture to this GPU
        if (!gPgaAperture) return nullptr;
        if (fApDesc) return fApDesc;
        if (!m || !m->fBar1 || !m->fBytes) return nullptr;
        fApDesc = IODeviceMemory::withRange((IOPhysicalAddress)m->fBar1, (IOPhysicalLength)m->fBytes);
        return fApDesc;
    }
    void free() APPLE_KEXT_OVERRIDE { if (fApDesc) { fApDesc->release(); fApDesc = nullptr; } IOAccelResource2::free(); }
private:
    PG106AccelVidMemory *vidmem() { return OSDynamicCast(PG106AccelVidMemory, *(OSObject **)((unsigned char *)this + 0x88)); }
    uint64_t levelOffset(unsigned char slice, unsigned char level, int *pitch, unsigned pitchField) {
        const unsigned char *r = (const unsigned char *)this;
        if (pitch) {
            const unsigned long long p = *(const volatile unsigned long long *)(r + pitchField);
            const unsigned base = r[0xae];
            *pitch = (int)(p >> ((level >= base) ? (unsigned)(level - base) : 0u));
        }
        return (unsigned long long)slice * *(const volatile unsigned long long *)(r + 0xd0);
    }
};
OSDefineMetaClassAndStructors(PG106AccelResource, IOAccelResource2)

// ---- the display pipe: WindowServer's swaps for the HDMI screen --------------------------------------------------
class PG106AccelDisplayPipe : public IOAccelLegacyDisplayPipe {
    OSDeclareDefaultStructors(PG106AccelDisplayPipe)
    PGA_FWD(PG106AccelDisplayPipe)
public:
    // intelfb-0022 / RTX-15: the family only activates a display pipe (active flag +0x298) when initFramebufferResource
    // returns a non-NULL vidmem. The default (none) left the pipe inactive and every WindowServer transaction was refused
    // ("Fallback GPU Display Pipe transaction submission failed", RTX-14). Build a scanout vidmem over NMIntelFB's panel
    // (its Intel-aperture physical address, published as NMIntelFBScanoutPhys/Bytes); frames still reach the panel through
    // performTransaction's CPU copy into the framebuffer's own scanout (PGA_PATH_CPU_FB).
    IOAccelMemory *initFramebufferResource(unsigned int index, IOAccelResource2 *res) APPLE_KEXT_OVERRIDE;
    IOReturn validateTransaction(IOAccelDisplayPipeTransaction2 *) APPLE_KEXT_OVERRIDE { return kIOReturnSuccess; }
    IOReturn performTransaction(IOAccelDisplayPipeTransaction2 *txn) APPLE_KEXT_OVERRIDE;
    bool isTransactionComplete(IOAccelDisplayPipeTransaction2 *) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(PG106AccelDisplayPipe, IOAccelLegacyDisplayPipe)

// ---- surfaces and contexts: present only because the family declares their factories pure ----------------------
// Legacy surfaces are WindowServer's (GL-era) drawables and the contexts are the family's command submission. Neither
// can submit anything here: their slots are not reconstructed well enough, and the plugin draws with Vulkan through
// PG106. Each refuses or does nothing, and says so in the log (capped).
static unsigned gPgaStubLogs;
#define PGA_STUB(what) PGA_LOG_CAPPED(gPgaStubLogs, 32, "%s: not supported on the GP106 (no family command stream)", what)
class PG106AccelSurface : public IOAccelLegacySurface {
    OSDeclareDefaultStructors(PG106AccelSurface)
    PGA_FWD(PG106AccelSurface)
public:
    void setSyncCommand(unsigned int *, unsigned int &, unsigned int &, _AMDSurfaceSwapSyncOptions const &) const APPLE_KEXT_OVERRIDE { PGA_STUB("surface setSyncCommand"); }
    void _pure335() APPLE_KEXT_OVERRIDE { PGA_STUB("surface slot 335"); }
    bool copyFromBuffer(int, int, int, int, unsigned int, unsigned int, IOAccelEvent *, IOAccelResource2 *, IOAccelSysMemory *, unsigned int, unsigned long long, unsigned int) APPLE_KEXT_OVERRIDE { PGA_STUB("surface copyFromBuffer"); return false; }
    bool copyToBuffer(int, int, int, int, unsigned int, unsigned int, IOAccelEvent *, IOAccelResource2 *, IOAccelSysMemory *, unsigned int, unsigned long long, unsigned int) APPLE_KEXT_OVERRIDE { PGA_STUB("surface copyToBuffer"); return false; }
    void submitSwapCopy(IOAccelEvent *, IOAccelResource2 *, IOAccelResource2 *) APPLE_KEXT_OVERRIDE { PGA_STUB("surface submitSwapCopy"); }
    void shapeSurface(unsigned int, unsigned short, unsigned short) APPLE_KEXT_OVERRIDE { PGA_STUB("surface shapeSurface"); }
    uint32_t getDirtyBufferBitsFromPrivateModeBits(unsigned long long) APPLE_KEXT_OVERRIDE { return 0; }
};
OSDefineMetaClassAndStructors(PG106AccelSurface, IOAccelLegacySurface)

class PG106AccelGLContext : public IOAccelGLContext2 {
    OSDeclareDefaultStructors(PG106AccelGLContext)
    PGA_FWD(PG106AccelGLContext)
public:
    void _pure362() APPLE_KEXT_OVERRIDE { PGA_STUB("GL context slot 362"); }
    void _pure363() APPLE_KEXT_OVERRIDE { PGA_STUB("GL context slot 363"); }
    void _pure364() APPLE_KEXT_OVERRIDE { PGA_STUB("GL context slot 364"); }
    void _pure367() APPLE_KEXT_OVERRIDE { PGA_STUB("GL context slot 367"); }
};
OSDefineMetaClassAndStructors(PG106AccelGLContext, IOAccelGLContext2)

class PG106Accel2DContext : public IOAccel2DContext2 {
    OSDeclareDefaultStructors(PG106Accel2DContext)
    PGA_FWD(PG106Accel2DContext)
public:
    void _pure362() APPLE_KEXT_OVERRIDE { PGA_STUB("2D context slot 362"); }
    void _pure363() APPLE_KEXT_OVERRIDE { PGA_STUB("2D context slot 363"); }
};
OSDefineMetaClassAndStructors(PG106Accel2DContext, IOAccel2DContext2)

class PG106AccelCLContext : public IOAccelCLContext2 {
    OSDeclareDefaultStructors(PG106AccelCLContext)
    PGA_FWD(PG106AccelCLContext)
};
OSDefineMetaClassAndStructors(PG106AccelCLContext, IOAccelCLContext2)

class PG106AccelVideoContext : public IOAccelVideoContext2 {
    OSDeclareDefaultStructors(PG106AccelVideoContext)
    PGA_FWD(PG106AccelVideoContext)
};
OSDefineMetaClassAndStructors(PG106AccelVideoContext, IOAccelVideoContext2)

// ---- the accelerator -------------------------------------------------------------------------------------------
class PG106Accel : public IOGraphicsAccelerator2 {
    OSDeclareDefaultStructors(PG106Accel)
    PGA_FWD(PG106Accel)
public:
    IOBufferMemoryDescriptor *fStamps = nullptr;
    unsigned int fStampWant[kPgaStamps] = {};   // the last value asked for each stamp (eventTimeout writes it)
    // Placeholder addresses (no PG106 VM): one range for every task. The family takes an array of allocators.
    enum { kRanges = 32 };
    IORangeAllocator *fVa = nullptr;
    IORangeAllocator *fRanges[kRanges] = {};
    IOPCIDevice *fPCI = nullptr;
    OSObject *fMetalPlugin = nullptr;      // the personality's MetalPluginName, held back until PG106 is ready
    IOLock *fLock = nullptr;               // fPG106, fOffered, fFB*, the kif state
    IOService *fPG106 = nullptr;           // the PG106 service on fPCI, retained while it is published
    IONotifier *fPubNote = nullptr, *fTermNote = nullptr;
    IONotifier *fPgInterest = nullptr;     // general interest on fPG106: PG106_KIF_MSG_GPU_OFF / _ON
    IOWorkLoop *fPollLoop = nullptr;       // our own loop: the poll must not take the family's gate
    IOTimerEventSource *fPoll = nullptr;   // PG106Ready while false; then the HDMI pairing wait and the stats
    bool fOffered = false;                 // MetalPluginName is set (readiness seen once for this fPG106)
    bool fReady = false;                   // readiness seen once
    uint64_t fReadyAtUs = 0;
    uint64_t fPollTicks = 0;               // 0.3.3: evaluateReady() invocation counter for diagnostics
    bool fWaitLogged = false;
    unsigned fUcLogged = 0;
    // boot-args
    bool fModeDisplay = true, fCeAllowed = true, fGpuStampsAllowed = true, fVramAllowed = true;
    // PG106 kernel interface (pg106_kif.h)
    bool fKifOK = false;                   // PG106 publishes a compatible PG106KifABI and INFO answered ready
    struct pg106_kif_info fInfo = {};
    uint64_t fChan = 0;                    // our copy-engine channel
    bool fChanDead = false;                // EVENT LOST seen
    uint64_t fStampVa = 0;                 // the stamp page in the accelerator VM
    uint32_t fStampEpoch = 0;
    IOMemoryDescriptor *fStampMapped = nullptr;
    unsigned fKifLogs = 0;
    uint32_t fLoggedCaps = 0;
    static constexpr unsigned kPgaMaxHeads = 2;
    // the HDMI/panel framebuffers (up to 2 heads: head 0 = eDP Pipe A, head 1 = HDMI Pipe B)
    IONotifier *fFBPubNote = nullptr, *fFBTermNote = nullptr;
    IONotifier *fPanelPubNote = nullptr, *fPanelTermNote = nullptr;
    IOService *fFBCand[kPgaMaxHeads] = {}; // published NMIntelFB/PG106FB candidates, retained
    IOService *fFB[kPgaMaxHeads] = {};     // paired framebuffers with display pipes
    IOLock *fPairLock = nullptr;           // serialises pairing (found_framebuffer may sleep in the family)
    bool fFBDecided[kPgaMaxHeads] = {};
    unsigned fPairAttempts[kPgaMaxHeads] = {};   // bounded retries for transient boot-time pairLocked failures
    bool fPairFailed = false;
    enum pga_fb_verdict fFBVerdict = PGA_FB_NOT_READY;
    IOAccelDisplayMachine *fDM = nullptr;
    void *fPipe[kPgaMaxHeads] = {};        // the family's display pipe for fFB[h]

    // ---- the family's vendor interface (the pure virtuals in re/IOGraphicsAccelerator2.h) ----
    uint64_t getStampMemory(unsigned int *count) APPLE_KEXT_OVERRIDE {
        if (!fStamps) {
            fStamps = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous,
                                                                  kPgaStamps * 4, 4096);
            if (fStamps) { fStamps->prepare(); bzero(fStamps->getBytesNoCopy(), kPgaStamps * 4); }
        }
        if (count) *count = fStamps ? kPgaStamps : 0;
        return (uint64_t)fStamps;
    }
    OSObject *newEventMachine() APPLE_KEXT_OVERRIDE { return OSTypeAlloc(PG106AccelEventMachine); }
    OSObject *newGPUTask() {
        PG106AccelTask *t = OSTypeAlloc(PG106AccelTask);
        if (t && !t->init(this, 1, fRanges)) { t->release(); t = nullptr; }
        if (!t) PGA_LOG("GPU task creation failed");
        return t;
    }
    OSObject *createUserGPUTask() APPLE_KEXT_OVERRIDE { return newGPUTask(); }
    OSObject *createKernelGPUTask() APPLE_KEXT_OVERRIDE { return newGPUTask(); }
    // IOAccelConfig: NVAccel's values, which the plugin's MTLIOAccelDevice has run with on every NVIDIA GPU so far.
    // The framebuffer count (+0x28) is 1 in display mode (the HDMI head; NVAccel writes its head count there) and the
    // family's own default in headless mode.
    void populateAccelConfig(IOAccelConfig *c) APPLE_KEXT_OVERRIDE {
        uint8_t *p = reinterpret_cast<uint8_t *>(c);
        if (!p || ((uintptr_t)p & 0xFFF) + 0x70 > 0x1000) { PGA_LOG("populateAccelConfig(%p): not touching it", p); return; }
        *(uint64_t *)(p + 0x00) = (uint64_t)(uintptr_t)"NVIDIAAccelerator";
        *(uint32_t *)(p + 0x08) = 0x30844300u;
        *(uint32_t *)(p + 0x0c) = 15u;
        *(uint32_t *)(p + 0x18) = 8u;
        if (fModeDisplay) *(uint32_t *)(p + 0x28) = PE_parse_boot_argn("pga_panel", nullptr, 0) ? kPgaMaxHeads : 1u;
        *(uint32_t *)(p + 0x30) = 0x40004000u;   // 16384 x 16384 textures (the GP106 limit; NVK reports the same)
        *(uint32_t *)(p + 0x34) = 0x00008000u;
        *(uint32_t *)(p + 0x38) = 0x00008000u;
        *(uint8_t  *)(p + 0x44) = 0;
        *(uint8_t  *)(p + 0x46) = 1;
        *(uint8_t  *)(p + 0x47) = 1;
        *(uint64_t *)(p + 0x48) = 0x0000001F0000000FULL;
        *(uint64_t *)(p + 0x50) = 0x7FFFFFFF0000001FULL;
        *(uint64_t *)(p + 0x58) = 0x0000000C00000000ULL;
        *(uint32_t *)(p + 0x64) = 0x4Bu;
        PGA_LOG("accelerator config written (framebuffer count %u)", *(const uint32_t *)(p + 0x28));
    }
    // PG106 owns the PCI device (BARs, bus mastering, power): this kext touches none of it.
    bool configureDevice(IOPCIDevice *) APPLE_KEXT_OVERRIDE { return true; }
    void teardownDevice(IOPCIDevice *) APPLE_KEXT_OVERRIDE {}
    OSObject *newDisplayMachine() APPLE_KEXT_OVERRIDE {
        PG106AccelDisplayMachine *d = OSTypeAlloc(PG106AccelDisplayMachine);
        fDM = d;
        return d;
    }
    OSObject *newDisplayPipe() APPLE_KEXT_OVERRIDE { return OSTypeAlloc(PG106AccelDisplayPipe); }
    OSObject *newGLContext() APPLE_KEXT_OVERRIDE { return OSTypeAlloc(PG106AccelGLContext); }
    OSObject *newCLContext() APPLE_KEXT_OVERRIDE { return OSTypeAlloc(PG106AccelCLContext); }
    OSObject *newSurface() APPLE_KEXT_OVERRIDE { return OSTypeAlloc(PG106AccelSurface); }
    OSObject *new2DContext() APPLE_KEXT_OVERRIDE { return OSTypeAlloc(PG106Accel2DContext); }
    OSObject *newVideoContext() APPLE_KEXT_OVERRIDE { return OSTypeAlloc(PG106AccelVideoContext); }
    OSObject *newSysMemory() APPLE_KEXT_OVERRIDE { return OSTypeAlloc(PG106AccelSysMemory); }
    OSObject *newVidMemory() APPLE_KEXT_OVERRIDE { return OSTypeAlloc(PG106AccelVidMemory); }
    OSObject *newResource() APPLE_KEXT_OVERRIDE { return OSTypeAlloc(PG106AccelResource); }
    OSObject *newMemoryMap() APPLE_KEXT_OVERRIDE { return OSTypeAlloc(PG106AccelMemoryMap); }
    // The GP106's VRAM, once PG106 has said how much there is (the family's default before that).
    uint64_t tmpTotalVRAM() APPLE_KEXT_OVERRIDE { return fInfo.vram_bytes ? fInfo.vram_bytes : IOGraphicsAccelerator2::tmpTotalVRAM(); }
    uint64_t totalTextureMemory() APPLE_KEXT_OVERRIDE {
        return fInfo.vram_bytes ? fInfo.vram_bytes : IOGraphicsAccelerator2::totalTextureMemory();
    }

    // ---- render access: PG106's policy ----
    bool renderUsersOpen() {
        uint32_t v = 0;
        if (PE_parse_boot_argn("pg106_render_users", &v, sizeof v)) return v != 0;
        IOService *pg = copyPG106();
        bool open = true;   // the owner's default (2026-11-07)
        if (pg) {
            OSObject *p = pg->copyProperty("PG106RenderUsers");
            open = p != kOSBooleanFalse;
            if (p) p->release();
            pg->release();
        }
        return open;
    }
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler) APPLE_KEXT_OVERRIDE {
        if (!renderUsersOpen() &&
            IOUserClient::clientHasPrivilege(owningTask, kIOClientPrivilegeAdministrator) != kIOReturnSuccess) {
            PGA_LOG_CAPPED(fUcLogged, 16, "user client type %u refused: GP106 rendering is for administrators "
                           "(pg106_render_users=0 / PG106RenderUsers)", (unsigned)type);
            return kIOReturnNotPrivileged;
        }
        if ((type & 0xFFFF0000u) == kPgaBridgeUcMagic) {
            IOService *pg = copyPG106();
            if (!pg) return kIOReturnNotAttached;
            const OSSymbol *fn = OSSymbol::withCStringNoCopy(kPgaNewUcFn);
            if (!fn) { pg->release(); return kIOReturnNoMemory; }
            PgaNewUc req = { 0x00010000u, (uint32_t)sizeof(req), owningTask, securityID, type & 0xFFFFu, 0u, nullptr };
            IOReturn r = pg->callPlatformFunction(fn, false, &req, (void *)(uintptr_t)0x00010000u, nullptr, nullptr);
            fn->release();
            pg->release();
            if (r != kIOReturnSuccess || !req.outClient) return r ? r : kIOReturnNoResources;
            IOUserClient *uc = req.outClient;
            if (!uc->attach(this)) { uc->release(); return kIOReturnInternalError; }
            if (!uc->start(this))  { uc->detach(this); uc->release(); return kIOReturnNoResources; }
            *handler = uc;
            return kIOReturnSuccess;
        }
        return IOGraphicsAccelerator2::newUserClient(owningTask, securityID, type, handler);
    }
    IOService *copyPG106() {
        IOLockLock(fLock);
        IOService *pg = fPG106;
        if (pg) pg->retain();
        IOLockUnlock(fLock);
        return pg;
    }
    IOService *copyFB(unsigned head = 0) {
        if (head >= kPgaMaxHeads) return nullptr;
        IOLockLock(fLock);
        IOService *fb = fFB[head];
        if (fb) fb->retain();
        IOLockUnlock(fLock);
        return fb;
    }
    int headForPipe(void *pipe) {
        if (!pipe) return 0;
        IOLockLock(fLock);
        int found = -1;
        for (unsigned i = 0; i < kPgaMaxHeads; i++) if (fPipe[i] == pipe) { found = (int)i; break; }
        if (found < 0) {
            IOService *pfb = *(IOService *const volatile *)((const uint8_t *)pipe + 0x98);
            for (unsigned i = 0; i < kPgaMaxHeads; i++) if (fFB[i] == pfb) { found = (int)i; break; }
        }
        IOLockUnlock(fLock);
        return found >= 0 ? found : 0;
    }
    bool hasAnyFB() {
        IOLockLock(fLock);
        bool any = (fFB[0] != nullptr || fFB[1] != nullptr);
        IOLockUnlock(fLock);
        return any;
    }

    // ---- calls from PG106 / PG106FB (pg106_kif.h, the PG106ACCEL_KIF_FN_* names) ----
    IOReturn callPlatformFunction(const OSSymbol *fn, bool wait, void *p1, void *p2, void *p3, void *p4) APPLE_KEXT_OVERRIDE;

    // ---- PG106 kernel interface ----
    void kifAttach();
    void kifDetach();
    bool kifUsable(uint32_t caps) {
        IOLockLock(fLock);
        const bool ok = fKifOK && (fInfo.caps & caps) == caps;
        IOLockUnlock(fLock);
        return ok;
    }
    bool chanUsable() {
        IOLockLock(fLock);
        const bool ok = fKifOK && fChan && !fChanDead;
        IOLockUnlock(fLock);
        return ok;
    }
    void publishVram();

    // ---- the HDMI framebuffer ----
    bool fbAcceptable(IOFramebuffer *fb, bool log);
    void fbPublished(IOService *fb);
    void pollFbCandidate();
    void fbTerminated(IOService *fb);
    void tryPair(const char *why);
    bool pairLocked(IOService *fb, enum pga_path *outPath = nullptr);
    enum pga_path framePath(bool *fbKva = nullptr);
    void setDisplayProps(bool attached, const char *path);

    // ---- PG106 publication and readiness ----
    void setState(const char *st) { setProperty("PG106AccelState", st); }
    void onPublished(IOService *pg) {
        IOLockLock(fLock);
        const bool now = !fPG106;
        if (now) { pg->retain(); fPG106 = pg; fWaitLogged = false; }
        IOLockUnlock(fLock);
        if (now && !fPgInterest) fPgInterest = pg->registerInterest(gIOGeneralInterest, &PG106Accel::pgMessage, this, nullptr);
        evaluateReady();
    }
    // PG106::setPowerState(0) sends GPU_OFF before it quiesces, off its gate; the wake thread call sends GPU_ON once
    // PG106Ready is true again. Neither may block for long nor take PG106's gate (pg106_kif.h).
    static IOReturn pgMessage(void *target, void *, UInt32 type, IOService *, void *, vm_size_t);
    void evaluateReady();
    void offerMetal(const char *why);
    void publishStats();
    static void pollFired(OSObject *owner, IOTimerEventSource *) { ((PG106Accel *)owner)->evaluateReady(); }
    void withdrawMetal(IOService *pg);
    bool isOurs(IOService *s) { return s && s->getProvider() == fPCI; }
    bool fbIsOurs(IOService *fb) {
        IOService *p = fb ? fb->getProvider() : nullptr;
        return p && (p == fPCI || p->getProvider() == fPCI);
    }
    static bool pg106Published(void *target, void *, IOService *s, IONotifier *) {
        PG106Accel *me = (PG106Accel *)target;
        if (me && me->isOurs(s)) me->onPublished(s);
        return true;
    }
    static bool pg106Terminated(void *target, void *, IOService *s, IONotifier *) {
        PG106Accel *me = (PG106Accel *)target;
        if (me) me->withdrawMetal(s);
        return true;
    }
    static bool fbPublishedCb(void *target, void *, IOService *s, IONotifier *) {
        PG106Accel *me = (PG106Accel *)target;
        if (me) me->fbPublished(s);
        return true;
    }
    static bool fbTerminatedCb(void *target, void *, IOService *s, IONotifier *) {
        PG106Accel *me = (PG106Accel *)target;
        if (me) me->fbTerminated(s);
        return true;
    }

    // ---- lifecycle ----
    IOService *probe(IOService *provider, SInt32 *score) APPLE_KEXT_OVERRIDE {
        int off = 0;
        if (PE_parse_boot_argn("-pg106acceloff", &off, sizeof off)) { PGA_LOG("-pg106acceloff: not attaching"); return nullptr; }
        off = 0; // safe mode (-x, OpenCore Shift+Enter): a bad build is bypassed from the boot menu
        if (PE_parse_boot_argn("-x", &off, sizeof off)) { PGA_LOG("safe mode (-x): not attaching"); return nullptr; }
        return IOGraphicsAccelerator2::probe(provider, score);
    }
    bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
    void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
    void free() APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(PG106Accel, IOGraphicsAccelerator2)

// Pre-flight data for macos_helios300 tools/kc-audit.py: sizeof() of every
// IOAcceleratorFamily2 class this kext subclasses, as compiled from the
// reconstructed headers; the audit compares each with the classSize the
// real family's MetaClass constructor passes OSMetaClass on the target Mac.
struct KcAuditParentSize { const char *name; uint64_t size; };
extern "C" {
__attribute__((used)) const KcAuditParentSize kKcAuditParentSizes[] = {
	{ "IOGraphicsAccelerator2", sizeof(IOGraphicsAccelerator2) },
	{ "IOAccelEventMachineFast2", sizeof(IOAccelEventMachineFast2) },
	{ "IOAccelLegacyDisplayMachine", sizeof(IOAccelLegacyDisplayMachine) },
	{ "IOAccelTask", sizeof(IOAccelTask) },
	{ "IOAccelMemoryMap", sizeof(IOAccelMemoryMap) },
	{ "IOAccelSysMemory", sizeof(IOAccelSysMemory) },
	{ "IOAccelVidMemory", sizeof(IOAccelVidMemory) },
	{ "IOAccelResource2", sizeof(IOAccelResource2) },
	{ "IOAccelLegacyDisplayPipe", sizeof(IOAccelLegacyDisplayPipe) },
	{ "IOAccelLegacySurface", sizeof(IOAccelLegacySurface) },
	{ "IOAccelGLContext2", sizeof(IOAccelGLContext2) },
	{ "IOAccel2DContext2", sizeof(IOAccel2DContext2) },
	{ "IOAccelCLContext2", sizeof(IOAccelCLContext2) },
	{ "IOAccelVideoContext2", sizeof(IOAccelVideoContext2) },
	{ nullptr, 0 },
};
}

static IORangeAllocator *pgaVaRange() { return gPga ? gPga->fVa : nullptr; }

// ---- the frame worker: one per accelerator, on its own work loop ------------------------------------------------
// performTransaction (WindowServer's thread) hands a surface over and returns; the worker copies it into the ring and
// flips, and only when the flip has reached the screen (FLIP_DONE) or failed is the transaction complete. One frame is
// in flight at a time; a frame WindowServer presents while one is in flight past PGA's bound replaces the one queued
// behind it (NVAccel's async swap, kexts/NVRM/accel).
struct PgaSrcMap { IOSurface *surf; IOMemoryDescriptor *md; unsigned id; uint64_t bytes, va; uint64_t use; uint32_t epoch; };
static constexpr unsigned kPgaCpuSrcSlots = 4;   // 4-slot retained-IOSurface LRU per head (independent per-head worker threads)
static constexpr uint64_t kPgaCpuSrcIdleUs = 2000000ULL;   // 2 s TTL auto-eviction
struct PgaCpuSrcMap { IOSurface *surf; IOMemoryDescriptor *md; IOMemoryMap *map; unsigned id; uint64_t bytes; uint64_t use; uint64_t lastUs; };
struct PgaRingBuf { struct pg106_kif_vram v; };
struct PgaHeadSlot {
    IOWorkLoop *loop = nullptr;
    IOTimerEventSource *kick = nullptr;
    IOTimerEventSource *cpuSweep = nullptr;
    bool busy = false;
    IOSurface *cur = nullptr, *next = nullptr;   // retained
    void *pipe = nullptr;
    struct pg106fb_kif_info info = {};
    bool infoValid = false;
    PgaCpuSrcMap cpuSrc[kPgaCpuSrcSlots] = {};
    uint64_t cpuSrcTick = 0;
    uint32_t cpuSrcPurgeSeen = 0;
    volatile uint32_t cpuSrcWantPurge = 0;
    const unsigned long long *ramPages[3] = {};
    PgaRowHash ramHash[3] = {};
    unsigned ramLogs = 0;
    bool ramAnnounced = false;
};
struct PgaWorker {
    IOLock *lock = nullptr;
    IOWorkLoop *loop = nullptr;
    IOTimerEventSource *kick = nullptr;
    // per-head state (0 = eDP Pipe A, 1 = HDMI Pipe B)
    PgaHeadSlot h[PG106Accel::kPgaMaxHeads] = {};
    struct pga_ring ring;
    bool flipPending = false;        // a FLIP succeeded and its FLIP_DONE has not arrived
    uint64_t flipCookie = 0;
    uint32_t flipStatus = 0;
    uint32_t seq = 0;
    bool homeFront = true;           // PG106FB's own scanout is on screen (no ring buffer is)
    // worker-only
    PgaRingBuf buf[PGA_RING] = {};
    uint32_t ringEpoch = 0;
    uint32_t ringW = 0, ringH = 0, ringPitch = 0;
    uint32_t ringFlags = 0;
    struct pg106fb_kif_info info = {};
    bool infoValid = false;
    PgaSrcMap src[kPgaSrcSlots] = {};
    uint64_t srcTick = 0;
    PgaCpuSrcMap cpuSrc[kPgaCpuSrcSlots] = {};
    uint64_t cpuSrcTick = 0;
    IOMemoryMap *fbMap = nullptr; uint64_t fbMapPhys = 0, fbMapBytes = 0;   // PG106FB's scanout through BAR1
    enum pga_path lastPath = PGA_PATH_NONE;
    unsigned logs = 0, ringStuck = 0;
    unsigned surfLogs = 0;
    unsigned waitLogs = 0;
};
static PgaWorker gW;

// PG106's system sleep messages (see the class).
IOReturn PG106Accel::pgMessage(void *target, void *, UInt32 type, IOService *, void *, vm_size_t)
{
    PG106Accel *me = (PG106Accel *)target;
    if (type == PG106_KIF_MSG_GPU_OFF) {
        __atomic_store_n(&gPgaGpuOff, true, __ATOMIC_SEQ_CST);
        // Every copy that saw the GPU on is counted now. PG106 powers the GPU down when this returns, so this waits
        // for all of them, however long: pgaCpuCopy re-reads the flag before every row, so a copy in flight stops
        // within one row (microseconds); the log lines say if one ever takes longer.
        unsigned waited = 0;
        while (__atomic_load_n(&gPgaCpuCopies, __ATOMIC_SEQ_CST) > 0) {
            IOSleep(1);
            if (++waited == 200 || waited % 1000 == 0)
                PGA_LOG("PG106: GPU going to sleep: still waiting for %d CPU copy(ies) through BAR1 (%u ms)",
                        (int)__atomic_load_n(&gPgaCpuCopies, __ATOMIC_SEQ_CST), waited);
        }
        gW.infoValid = false;
        for (unsigned i = 0; i < PG106Accel::kPgaMaxHeads; i++) {
            gW.h[i].infoValid = false;
            __atomic_fetch_add(&gW.h[i].cpuSrcWantPurge, 1u, __ATOMIC_RELEASE);
            if (gW.h[i].cpuSweep) gW.h[i].cpuSweep->setTimeoutMS(1);
        }
        if (me) me->setState("GPU asleep (system sleep): frames dropped until PG106 is ready again");
        PGA_LOG("PG106: GPU going to sleep: no BAR1 access until it is back (waited %u ms for CPU copies)", waited);
        return kIOReturnSuccess;
    }
    if (type == PG106_KIF_MSG_GPU_ON) {
        gW.infoValid = false;
        for (unsigned i = 0; i < PG106Accel::kPgaMaxHeads; i++) gW.h[i].infoValid = false;
        __atomic_store_n(&gPgaGpuOff, false, __ATOMIC_SEQ_CST);
        if (me) { me->setState("GPU awake"); if (me->fPoll) me->fPoll->setTimeoutMS(1); }   // re-attach the kif now
        PGA_LOG("PG106: GPU awake and ready again");
        return kIOReturnSuccess;
    }
    return kIOReturnUnsupported;
}

static void pgaRetainSurface(IOSurface *s) { ((OSObject *)s)->retain(); }
static void pgaReleaseSurface(IOSurface *s) { if (s) ((OSObject *)s)->release(); }

static bool pgaFbInfo(IOService *fb, struct pg106fb_kif_info *out)
{
    pgaKifInit(*out);
    pgaTrail("info-enter");
    const IOReturn rc = pgaKif(fb, PG106FB_KIF_FN_INFO, out);
    const bool ok = rc == kIOReturnSuccess;
    if (!ok) {
        static unsigned failLogs;
        if (failLogs++ < 8)
            PGA_LOG("pgaFbInfo(%s) failed rc=0x%x (preempt=%d intr=%d size=%u abi=0x%x online=%u kva=0x%llx bar1=0x%llx %ux%u)",
                    fb ? fb->getName() : "?", (unsigned)rc, preemption_enabled() ? 1 : 0, ml_at_interrupt_context() ? 1 : 0,
                    (unsigned)out->size, (unsigned)out->abi, (unsigned)out->online, (unsigned long long)out->kva,
                    (unsigned long long)out->bar1_phys, (unsigned)out->width, (unsigned)out->height);
    }
    pgaTrail(ok ? "info-ok" : "info-fail");
    return ok;
}

// FLIP and wait for its FLIP_DONE, at most two frame periods and 50 ms. kIOReturnSuccess = on screen.
static IOReturn pgaFlipAndWait(IOService *fb, const struct pg106fb_kif_flip *f0, uint32_t refreshUs)
{
    struct pg106fb_kif_flip f = *f0;
    IOLockLock(gW.lock);
    gW.flipPending = true; gW.flipCookie = f.cookie; gW.flipStatus = 0;
    IOLockUnlock(gW.lock);
    IOReturn r = pgaKif(fb, PG106FB_KIF_FN_FLIP, &f);
    if (r != kIOReturnSuccess) {
        IOLockLock(gW.lock); gW.flipPending = false; IOLockUnlock(gW.lock);
        return r;
    }
    uint64_t deadline = 0;
    clock_interval_to_deadline(2 * (refreshUs ? refreshUs : 16667) + 50000, kMicrosecondScale, &deadline);
    IOLockLock(gW.lock);
    while (gW.flipPending && mach_absolute_time() < deadline)
        IOLockSleepDeadline(gW.lock, (event_t)&gW.flipPending, deadline, THREAD_UNINT);
    const bool timedOut = gW.flipPending;
    const IOReturn st = timedOut ? kIOReturnTimeout : (IOReturn)gW.flipStatus;
    IOLockUnlock(gW.lock);
    if (timedOut) PGA_COUNT(kStFlipTimeout);
    return st;
}

// FLIP_DONE, from PG106FB on PG106's work loop: record it and wake the worker; call nothing.
static void pgaFlipDone(const struct pg106accel_kif_flip_done *d)
{
    if (!gW.lock) return;
    IOLockLock(gW.lock);
    const unsigned b = pga_cookie_buf(d->cookie);
    const bool ok = d->status == kIOReturnSuccess;
    if (b == PGA_COOKIE_HOME) { if (ok) { pga_ring_home_done(&gW.ring); gW.homeFront = true; } }
    else { pga_ring_done(&gW.ring, (int)b, ok); if (ok) gW.homeFront = false; }
    if (!ok) PGA_COUNT(kStFlipAborted);
    if (gW.flipPending && gW.flipCookie == d->cookie) {
        gW.flipPending = false; gW.flipStatus = d->status;
        IOLockWakeup(gW.lock, (event_t)&gW.flipPending, false);
    }
    IOLockUnlock(gW.lock);
}

// Put PG106FB's own scanout back on screen (before the ring is freed or a CPU frame is written there).
static bool pgaFlipHome(IOService *fb)
{
    IOLockLock(gW.lock);
    const bool home = gW.homeFront && !pga_ring_count(&gW.ring, PGA_BUF_QUEUED);
    const uint32_t seq = ++gW.seq;
    IOLockUnlock(gW.lock);
    if (home) return true;
    struct pg106fb_kif_flip f; pgaKifInit(f);
    f.flags = PG106FB_KIF_FLIP_HOME; f.generation = gW.info.generation; f.client = gPga; f.format = PG106_KIF_FMT_BGRA;
    f.cookie = pga_cookie(gW.info.generation, seq, PGA_COOKIE_HOME);
    for (int tries = 0; tries < 3; tries++) {
        IOReturn r = pgaFlipAndWait(fb, &f, gW.info.refresh_us);
        if (r == kIOReturnSuccess) return true;
        if (r != kIOReturnBusy) { PGA_LOG_CAPPED(gW.logs, 32, "HOME flip refused (0x%x)", (unsigned)r); return false; }
        IOSleep(gW.info.refresh_us / 1000 + 1);
    }
    return false;
}

static void pgaRingFree(IOService *fb)
{
    bool idle;
    IOLockLock(gW.lock); idle = pga_ring_idle(&gW.ring); IOLockUnlock(gW.lock);
    if (!idle && fb) {
        pgaFlipHome(fb);
        IOLockLock(gW.lock); idle = pga_ring_idle(&gW.ring); IOLockUnlock(gW.lock);
    }
    if (!idle && fb) {
        // still on screen: freeing it would let PG106 hand that VRAM to someone else while the head scans it
        PGA_LOG_CAPPED(gW.logs, 32, "ring still on screen after a HOME flip: keeping its VRAM");
        return;
    }
    for (int i = 0; i < PGA_RING; i++) if (gW.buf[i].v.handle) { pgaKifVramFree(gW.buf[i].v.handle); bzero(&gW.buf[i], sizeof gW.buf[i]); }
    IOLockLock(gW.lock); pga_ring_init(&gW.ring); gW.homeFront = true; IOLockUnlock(gW.lock);
    gW.ringW = gW.ringH = gW.ringPitch = 0; gW.ringFlags = 0;
}

static bool pgaRingEnsure(IOService *fb, uint32_t w, uint32_t h, uint32_t flags)
{
    if (gW.buf[0].v.handle && gW.ringEpoch != pgaEpoch()) {
        // PG106 lost the GPU since the ring was made: its VRAM is gone (VRAM_FREE of the old handles is a no-op), and
        // the head was powered off with it (PG106FB aborted any flip), so the ring is forgotten, not flipped away from
        for (int i = 0; i < PGA_RING; i++) {
            if (gW.buf[i].v.handle) pgaKifVramFree(gW.buf[i].v.handle);
            bzero(&gW.buf[i], sizeof gW.buf[i]);
        }
        IOLockLock(gW.lock); pga_ring_init(&gW.ring); gW.homeFront = true; IOLockUnlock(gW.lock);
        gW.ringW = gW.ringH = gW.ringPitch = 0; gW.ringFlags = 0;
    }
    if (gW.ringW == w && gW.ringH == h && gW.ringFlags == flags && gW.buf[0].v.handle) return true;
    pgaRingFree(fb);
    if (gW.buf[0].v.handle) return false;
    const uint64_t bytes = pga_scanout_bytes(w, h);
    gW.ringEpoch = pgaEpoch();
    for (int i = 0; i < PGA_RING; i++) {
        if (!pgaKifVramAlloc(bytes, PG106_KIF_VRAM_SCANOUT | flags, &gW.buf[i].v) ||
            (gW.buf[i].v.vram_offset & 4095) || ((flags & PG106_KIF_VRAM_GPU_VA) && !gW.buf[i].v.gpu_va) ||
            ((flags & PG106_KIF_VRAM_CPU) && !gW.buf[i].v.kva)) {
            PGA_LOG_CAPPED(gW.logs, 32, "scanout ring: VRAM buffer %d of %llu bytes refused or unusable", i, bytes);
            for (int k = 0; k <= i; k++) if (gW.buf[k].v.handle) { pgaKifVramFree(gW.buf[k].v.handle); bzero(&gW.buf[k], sizeof gW.buf[k]); }
            return false;
        }
    }
    gW.ringW = w; gW.ringH = h; gW.ringPitch = pga_scanout_pitch(w); gW.ringFlags = flags;
    PGA_LOG("scanout ring: %d x %llu bytes of VRAM for %ux%u (pitch %u) at 0x%llx 0x%llx 0x%llx", PGA_RING, bytes, w, h,
            gW.ringPitch, gW.buf[0].v.vram_offset, gW.buf[1].v.vram_offset, gW.buf[2].v.vram_offset);
    return true;
}

// noinline: inlined into pgaSrcVa's loop, clang's xnu fortify check of the bzero below fails to fold (an invalid
// ud1l trap operand), although the index is bounded
__attribute__((noinline)) static void pgaSrcDrop(PgaSrcMap *e)
{
    if (!e->md) return;
    pgaKifUnmap(e->va, e->bytes, e->epoch);
    pgaKifVaFree(e->va, e->bytes, e->epoch);
    e->md->complete(); e->md->release();
    if (e->surf) reinterpret_cast<OSObject *>(e->surf)->release();
    bzero(e, sizeof *e);
}
__attribute__((noinline)) static void pgaCpuSrcDropSlot(PgaCpuSrcMap *e)
{
    if (!e) return;
    if (e->map) { e->map->release(); e->map = nullptr; }
    if (e->md) { e->md->complete(); e->md->release(); e->md = nullptr; }
    if (e->surf) { reinterpret_cast<OSObject *>(e->surf)->release(); e->surf = nullptr; }
    bzero(e, sizeof *e);
}
static void pgaSrcDropHead(unsigned head)
{
    if (head >= PG106Accel::kPgaMaxHeads) return;
    PgaHeadSlot &hs = gW.h[head];
    for (unsigned i = 0; i < kPgaCpuSrcSlots; i++) pgaCpuSrcDropSlot(&hs.cpuSrc[i]);
    hs.cpuSrcPurgeSeen = __atomic_load_n(&hs.cpuSrcWantPurge, __ATOMIC_ACQUIRE);
}
static void pgaSrcDropAll()
{
    for (unsigned i = 0; i < kPgaSrcSlots; i++) pgaSrcDrop(&gW.src[i]);
    for (unsigned i = 0; i < kPgaCpuSrcSlots; i++) pgaCpuSrcDropSlot(&gW.cpuSrc[i]);
    for (unsigned h = 0; h < PG106Accel::kPgaMaxHeads; h++) pgaSrcDropHead(h);
    if (gW.fbMap) { gW.fbMap->release(); gW.fbMap = nullptr; gW.fbMapPhys = gW.fbMapBytes = 0; }
}
// Safe 4-slot per-head retained-IOSurface CPU mapping LRU (serialized on hs.loop).
// Retains both IOSurface* and IOMemoryDescriptor* so backing pages cannot be reclaimed while mapped,
// and auto-evicts slots after 2 s idle or on mode-change / GPU_OFF / stop().
static bool pgaCpuSrcCacheOn()
{
    static int sOn = -1;
    if (sOn < 0) { uint32_t v = 1; pgaBootArg("pga_cpusrc_cache", &v); sOn = v ? 1 : 0; }
    return sOn != 0;
}
static void pgaCpuSrcSweepHead(unsigned head, bool forceAll)
{
    if (head >= PG106Accel::kPgaMaxHeads) return;
    PgaHeadSlot &hs = gW.h[head];
    const uint32_t want = __atomic_load_n(&hs.cpuSrcWantPurge, __ATOMIC_ACQUIRE);
    if (forceAll || want != hs.cpuSrcPurgeSeen) {
        pgaSrcDropHead(head);
        return;
    }
    const uint64_t nowUs = pgaNowUs();
    bool anyLeft = false;
    for (unsigned i = 0; i < kPgaCpuSrcSlots; i++) {
        PgaCpuSrcMap &e = hs.cpuSrc[i];
        if (!e.map) continue;
        if (nowUs >= e.lastUs && (nowUs - e.lastUs) >= kPgaCpuSrcIdleUs) pgaCpuSrcDropSlot(&e);
        else anyLeft = true;
    }
    if (anyLeft && hs.cpuSweep) hs.cpuSweep->setTimeoutMS(1000);
}
static void pgaCpuSweepRun0(OSObject *, IOTimerEventSource *) { pgaCpuSrcSweepHead(0, false); }
static void pgaCpuSweepRun1(OSObject *, IOTimerEventSource *) { pgaCpuSrcSweepHead(1, false); }
static const uint8_t *pgaCpuSrcAcquire(unsigned head, IOSurface *s, IOMemoryDescriptor *md, uint64_t need)
{
    if (head >= PG106Accel::kPgaMaxHeads || !s || !md || md->getLength() < need) return nullptr;
    PgaHeadSlot &hs = gW.h[head];
    const uint32_t want = __atomic_load_n(&hs.cpuSrcWantPurge, __ATOMIC_ACQUIRE);
    if (want != hs.cpuSrcPurgeSeen) pgaSrcDropHead(head);
    const unsigned sid = s->getSurfaceID();
    const uint64_t nowUs = pgaNowUs();
    PgaCpuSrcMap *victim = &hs.cpuSrc[0];
    for (unsigned i = 0; i < kPgaCpuSrcSlots; i++) {
        PgaCpuSrcMap &e = hs.cpuSrc[i];
        if (e.map && e.surf == s && e.md == md && e.id == sid && e.bytes >= need) {
            e.use = ++hs.cpuSrcTick;
            e.lastUs = nowUs;
            return (const uint8_t *)e.map->getVirtualAddress();
        }
        if (e.map && nowUs >= e.lastUs && (nowUs - e.lastUs) >= kPgaCpuSrcIdleUs) pgaCpuSrcDropSlot(&e);
        if (!e.map) { victim = &e; }
        else if (victim->map && e.use < victim->use) { victim = &e; }
    }
    pgaCpuSrcDropSlot(victim);
    if (md->prepare() != kIOReturnSuccess) return nullptr;
    IOMemoryMap *m = md->map(kIOMapReadOnly);
    if (!m) { md->complete(); return nullptr; }
    reinterpret_cast<OSObject *>(s)->retain();
    md->retain();
    victim->surf = s;
    victim->md = md;
    victim->map = m;
    victim->id = sid;
    victim->bytes = md->getLength();
    victim->use = ++hs.cpuSrcTick;
    victim->lastUs = nowUs;
    return (const uint8_t *)m->getVirtualAddress();
}
// The IOSurface's pages in the accelerator VM (read-only), kept for the next frames that use the same surface.
static uint64_t pgaSrcVa(IOSurface *s, IOMemoryDescriptor *md, uint64_t need)
{
    const unsigned id = s->getSurfaceID();
    const uint32_t page = gPga->fInfo.page_bytes ? gPga->fInfo.page_bytes : 4096;
    const uint64_t bytes = (need + page - 1) & ~(uint64_t)(page - 1);
    PgaSrcMap *victim = &gW.src[0];
    for (unsigned i = 0; i < kPgaSrcSlots; i++) {
        PgaSrcMap *e = &gW.src[i];
        if (e->md && e->epoch != pgaEpoch()) { pgaSrcDrop(e); }   // its address died with the last LOST
        if (e->md == md && e->id == id && e->bytes >= bytes) { e->use = ++gW.srcTick; return e->va; }
        if (!e->md) victim = e;
        else if (victim->md && e->use < victim->use) victim = e;
    }
    pgaSrcDrop(victim);
    if (md->getLength() < need || md->prepare() != kIOReturnSuccess) return 0;
    uint32_t ep = 0;
    const uint64_t va = pgaKifVaAlloc(bytes, 0, &ep);
    if (!va) { md->complete(); return 0; }
    struct pg106_kif_map m; pgaKifInit(m);
    m.gpu_va = va; m.bytes = bytes; m.kind = PG106_KIF_MAP_SYSMEM; m.flags = PG106_KIF_MAP_READONLY; m.md = md;
    IOService *pg = gPga->copyPG106();
    const IOReturn mr = pgaKif(pg, PG106_KIF_FN_MAP, &m);
    if (pg) pg->release();
    if (mr != kIOReturnSuccess) { pgaKifVaFree(va, bytes, ep); md->complete(); return 0; }
    reinterpret_cast<OSObject *>(s)->retain(); md->retain();
    victim->surf = s; victim->md = md; victim->id = id; victim->bytes = bytes; victim->va = va; victim->use = ++gW.srcTick; victim->epoch = ep;
    return va;
}
struct PgaScopedCpuSrc {
    IOMemoryDescriptor *md = nullptr;
    IOMemoryMap *map = nullptr;
    const uint8_t *ptr = nullptr;
    PgaScopedCpuSrc(IOMemoryDescriptor *d, uint64_t need) {
        if (!d || d->getLength() < need) return;
        if (d->prepare() != kIOReturnSuccess) return;
        IOMemoryMap *m = d->map(kIOMapReadOnly);
        if (!m) { d->complete(); return; }
        md = d; map = m; ptr = (const uint8_t *)m->getVirtualAddress();
    }
    ~PgaScopedCpuSrc() {
        if (map) { map->release(); map = nullptr; }
        if (md) { md->complete(); md = nullptr; }
    }
    PgaScopedCpuSrc(const PgaScopedCpuSrc &) = delete;
    PgaScopedCpuSrc &operator=(const PgaScopedCpuSrc &) = delete;
};
// PG106FB's own scanout for the CPU: its kva when it gives one, else its BAR1 address mapped here (write-combined).
// PG106FB publishes the BAR1 address only while its scanout is mapped through BAR1 (not in its shadow-copy mode).
static volatile uint8_t *pgaFbCpu()
{
    if (gW.info.kva) return (volatile uint8_t *)(uintptr_t)gW.info.kva;
    if (!gW.info.bar1_phys || !gW.info.vram_bytes) return nullptr;
    if (gW.fbMap && gW.fbMapPhys == gW.info.bar1_phys && gW.fbMapBytes == gW.info.vram_bytes)
        return (volatile uint8_t *)gW.fbMap->getVirtualAddress();
    if (gW.fbMap) { gW.fbMap->release(); gW.fbMap = nullptr; }
    IODeviceMemory *dm = IODeviceMemory::withRange((IOPhysicalAddress)gW.info.bar1_phys, (IOPhysicalLength)gW.info.vram_bytes);
    if (!dm) return nullptr;
    gW.fbMap = dm->map(kIOMapWriteCombineCache);
    dm->release();
    if (!gW.fbMap) return nullptr;
    gW.fbMapPhys = gW.info.bar1_phys; gW.fbMapBytes = gW.info.vram_bytes;
    return (volatile uint8_t *)gW.fbMap->getVirtualAddress();
}

// Between pgaCopyEnter and pgaCopyLeave. Stops before the next row once GPU_OFF raised the flag (false: not all copied),
// so the GPU_OFF handler's wait is one row at most.
static bool pgaHasClflushopt()
{
    static int sHas = -1;
    if (sHas < 0) {
        uint32_t a = 7, b = 0, c = 0, d = 0;
        __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
        sHas = (b & (1u << 23)) ? 1 : 0;
    }
    return sHas != 0;
}

static inline void pgaFlushRange(const void *p, uint32_t len)
{
    const uint8_t *b = (const uint8_t *)p;
    if (pgaHasClflushopt()) {
        for (uint32_t o = 0; o < len; o += 64)
            __asm__ volatile(".byte 0x66; clflush %0" : : "m"(b[o]));
    } else {
        for (uint32_t o = 0; o < len; o += 64)
            __asm__ volatile("clflush %0" : : "m"(b[o]));
    }
}

static inline void pgaCopyRowNt(uint8_t *dst, const uint8_t *src, uint32_t len)
{
    // 64-byte unrolled scalar non-temporal stores (8 x movntiq per cache line): zero SSE/AVX state,
    // fills write-combining line-fill buffers in bursts and avoids WB RFO + clflushopt overhead.
    uint32_t o = 0;
    if ((((uintptr_t)dst & 7u) == 0u) && (((uintptr_t)src & 7u) == 0u)) {
        const uint32_t n64 = len & ~63u;
        for (; o < n64; o += 64u) {
            const uint64_t *s64 = (const uint64_t *)(src + o);
            uint64_t *d64 = (uint64_t *)(dst + o);
            const uint64_t v0 = s64[0], v1 = s64[1], v2 = s64[2], v3 = s64[3];
            const uint64_t v4 = s64[4], v5 = s64[5], v6 = s64[6], v7 = s64[7];
            __asm__ volatile("movntiq %1, %0" : "=m"(d64[0]) : "r"(v0));
            __asm__ volatile("movntiq %1, %0" : "=m"(d64[1]) : "r"(v1));
            __asm__ volatile("movntiq %1, %0" : "=m"(d64[2]) : "r"(v2));
            __asm__ volatile("movntiq %1, %0" : "=m"(d64[3]) : "r"(v3));
            __asm__ volatile("movntiq %1, %0" : "=m"(d64[4]) : "r"(v4));
            __asm__ volatile("movntiq %1, %0" : "=m"(d64[5]) : "r"(v5));
            __asm__ volatile("movntiq %1, %0" : "=m"(d64[6]) : "r"(v6));
            __asm__ volatile("movntiq %1, %0" : "=m"(d64[7]) : "r"(v7));
        }
        const uint32_t n8 = len & ~7u;
        for (; o < n8; o += 8u) {
            const uint64_t v = *(const uint64_t *)(src + o);
            __asm__ volatile("movntiq %1, %0" : "=m"(*(uint64_t *)(dst + o)) : "r"(v));
        }
    }
    if (o < len) {
        bcopy(src + o, dst + o, len - o);
        pgaFlushRange(dst + o, len - o);
    }
}

static uint64_t gPgaRowsCopied = 0, gPgaRowsSkipped = 0;

static inline uint64_t pgaHashRow64(const uint8_t *row, uint32_t wbytes)
{
    // 4-way independent integer accumulators over cached kernel src RAM (breaks serial imul latency, zero SSE/AVX).
    uint64_t h0 = 0x243f6a8885a308d3ULL ^ (uint64_t)wbytes;
    uint64_t h1 = 0x13198a2e03707344ULL;
    uint64_t h2 = 0xa4093822299f31d0ULL;
    uint64_t h3 = 0x082efa98ec4e6c89ULL;
    const uint64_t *p = (const uint64_t *)row;
    const uint32_t n64 = wbytes >> 3;
    uint32_t i = 0;
    for (; i + 3 < n64; i += 4) {
        h0 = (h0 ^ p[i])     * 0x9e3779b97f4a7c15ULL;
        h1 = (h1 ^ p[i + 1]) * 0xbf58476d1ce4e5b9ULL;
        h2 = (h2 ^ p[i + 2]) * 0x94d049bb133111ebULL;
        h3 = (h3 ^ p[i + 3]) * 0xd6e8feb86659fd93ULL;
    }
    uint64_t h = (h0 ^ ((h1 << 17) | (h1 >> 47))) ^ (((h2 << 31) | (h2 >> 33)) ^ ((h3 << 47) | (h3 >> 17)));
    for (; i < n64; i++) {
        h ^= p[i];
        h *= 0x9e3779b97f4a7c15ULL;
    }
    for (uint32_t b = n64 << 3; b < wbytes; b++) {
        h ^= (uint64_t)row[b] << ((b & 7u) << 3);
    }
    return h ^ (h >> 30);
}

static bool pgaCpuCopy(volatile uint8_t *dst, uint32_t dpitch, const uint8_t *src, uint64_t spitch, uint32_t wbytes, uint32_t h, uint32_t fmt = PG106_KIF_FMT_BGRA,
                       PgaRowHash *hs = &gPgaRowHashMain, bool flush = false)
{
    const uint32_t nw = wbytes / 4;
    const bool canHash = (h <= kPgaMaxHashRows) && (((uintptr_t)src & 7u) == 0u);
    const bool reuse = canHash && hs->valid &&
        hs->dst == (uintptr_t)dst && hs->dpitch == dpitch &&
        hs->wbytes == wbytes && hs->h == h && hs->fmt == fmt;
    uint32_t copiedRows = 0;
    for (uint32_t y = 0; y < h; y++) {
        if ((y & 15u) == 0u && __atomic_load_n(&gPgaGpuOff, __ATOMIC_RELAXED)) {
            hs->valid = false;
            return false;
        }
        if (canHash) {
            const uint64_t rh = pgaHashRow64(src + (uint64_t)y * spitch, wbytes);
            if (reuse && hs->row[y] == rh) {
                __atomic_fetch_add(&gPgaRowsSkipped, 1, __ATOMIC_RELAXED);
                continue;
            }
            hs->row[y] = rh;
        }
        __atomic_fetch_add(&gPgaRowsCopied, 1, __ATOMIC_RELAXED);
        copiedRows++;
        uint8_t *db = (uint8_t *)(uintptr_t)(dst + (uint64_t)y * dpitch);
        const uint32_t *sp = (const uint32_t *)(src + (uint64_t)y * spitch);
        bool didNt = false;
        if (fmt == 0x6c313072u || fmt == 0x5231306bu || fmt == 0x77333072u) {
            // 10-bit ARGB2101010 (l10r / R10k / w30r): keep top 8 bits of each 10-bit channel (fixes dark/high-contrast
            // login & lock screen gamma on Tahoe) and emit scalar movntiq when flushing to skip 129,600 clflushopt/frame.
            const bool useNt = flush && (((uintptr_t)db & 7u) == 0u);
            uint64_t *d64 = (uint64_t *)db;
            uint32_t x = 0;
            for (; x + 1 < nw; x += 2) {
                const uint32_t p0 = sp[x];
                const uint32_t p1 = sp[x + 1];
                const uint32_t o0 = 0xff000000u | ((p0 >> 6) & 0x00ff0000u) | ((p0 >> 4) & 0x0000ff00u) | ((p0 >> 2) & 0x000000ffu);
                const uint32_t o1 = 0xff000000u | ((p1 >> 6) & 0x00ff0000u) | ((p1 >> 4) & 0x0000ff00u) | ((p1 >> 2) & 0x000000ffu);
                const uint64_t out64 = (uint64_t)o0 | ((uint64_t)o1 << 32);
                if (useNt) __asm__ volatile("movntiq %1, %0" : "=m"(d64[x >> 1]) : "r"(out64));
                else d64[x >> 1] = out64;
            }
            if (x < nw) {
                const uint32_t p0 = sp[x];
                ((uint32_t *)db)[x] = 0xff000000u | ((p0 >> 6) & 0x00ff0000u) | ((p0 >> 4) & 0x0000ff00u) | ((p0 >> 2) & 0x000000ffu);
                if (useNt) pgaFlushRange(&((uint32_t *)db)[x], 4u);
            }
            didNt = useNt;
        } else if (flush) {
            pgaCopyRowNt(db, (const uint8_t *)sp, wbytes);
            didNt = true;
        } else {
            bcopy(sp, db, wbytes);
        }
        if (flush && !didNt) {
            // The display does not snoop CPU caches (intelfb.cpp ramMap): push every copied row to DRAM via pipelined clflushopt.
            pgaFlushRange(db, wbytes);
        }
    }
    if (flush && copiedRows) {
        __asm__ volatile("sfence" ::: "memory");
    }
    if (canHash) {
        hs->dst = (uintptr_t)dst;
        hs->dpitch = dpitch;
        hs->wbytes = wbytes;
        hs->h = h;
        hs->fmt = fmt;
        hs->valid = true;
    } else {
        hs->valid = false;
    }
    return true;
}

// WindowServer kernel waits: NVMTL marks the surfaces of a composite command buffer pending in PascalGPU when it
// commits, and its completion thread releases them after the GPU finished and published the surfaces. The worker
// waits for that mark before reading the surface, so WindowServer's own thread returns from commit once the
// composite is scheduled instead of waiting for every composite itself. A 100 ms bound matches NVAccel's.
static bool pgaWaitSurface(IOSurface *s)
{
    PG106Accel *a = gPga;
    if (!a || !s) return true;
    static int sSurfWait = -1;
    if (sSurfWait < 0) { uint32_t enabled = 1; pgaBootArg("pga_surfwait", &enabled); sSurfWait = enabled ? 1 : 0; }
    if (!sSurfWait) return true;
    IOService *pg = a->copyPG106();
    if (!pg) return true;
    struct PgaSurfWait w;
    bzero(&w, sizeof w); w.abi = PG106_KIF_ABI; w.size = sizeof w;
    w.surface_id = s->getSurfaceID();
    w.timeout_ms = 100;
    const uint64_t t0 = pgaNowUs();
    const IOReturn r = pgaKif(pg, kPgaSurfWaitFn, &w);
    pg->release();
    if (r != kIOReturnSuccess) return true;
    const uint64_t us = pgaNowUs() - t0;
    if (w.result != 0) {
        static unsigned timeouts = 0;
        PGA_LOG_CAPPED(timeouts, 8, "surface %u: GPU mark still pending after %llu us (timeout)", w.surface_id, (unsigned long long)us);
        return false;
    } else if (us > 4000) {
        PGA_LOG_CAPPED(gW.surfLogs, 8, "surface %u: GPU composite published after %llu us", w.surface_id, (unsigned long long)us);
    }
    return true;
}

// One frame onto head 0 (eDP) or head 1 (HDMI). Returns when it is on screen, or was dropped (counted).
static void pgaPresent(unsigned head, IOSurface *s)
{
    static bool oncePres; if (!oncePres) { oncePres = true; pgaTrail("present0"); }
    PG106Accel *a = gPga;
    if (!a || head >= PG106Accel::kPgaMaxHeads) return;
    IOService *fb = a->copyFB(head);
    if (!fb) return;
    PgaHeadSlot &hs = gW.h[head];
    PGA_COUNT(kStFrames);
    if (pgaGpuOff()) { PGA_COUNT(kStDropGpuOff); hs.infoValid = false; fb->release(); return; }
    if (!hs.infoValid || !hs.info.online) {
        hs.infoValid = pgaFbInfo(fb, &hs.info);
        if (head == 0 && hs.infoValid) { gW.info = hs.info; gW.infoValid = true; }
    }
    bool fbKva = false;
    const enum pga_path path = a->framePath(&fbKva);
    if (path != gW.lastPath) {
        PGA_LOG("HDMI frames: %s", pga_path_str(path));
        a->setProperty("PG106AccelFramePath", pga_path_str(path));
        if (gW.lastPath == PGA_PATH_CE_RING) pgaSrcDropAll();
        gW.lastPath = path;
    }
    const uint32_t W = hs.info.width, H = hs.info.height;
    IOMemoryDescriptor *md = s->getMemoryDescriptor();
    const uint64_t sw = s->getWidth(), sh = s->getHeight(), sp = s->getBytesPerRow();
    const enum pga_src_verdict sv = hs.infoValid && hs.info.online && md
        ? pga_src_check(s->getPixelFormat(), sw, sh, sp, md->getLength(), W, H) : PGA_SRC_SIZE;
    if (sv != PGA_SRC_OK || path == PGA_PATH_NONE) {
        PGA_COUNT(kStDropGeom);
        PGA_LOG_CAPPED(gW.logs, 32, "frame kept off head %u: surface 0x%x %llux%llu pitch %llu fmt 0x%08x vs mode %ux%u online %u "
                       "(verdict %d, path %s)", head, s->getSurfaceID(), sw, sh, sp, s->getPixelFormat(), W, H, hs.info.online,
                       (int)sv, pga_path_str(path));
        hs.infoValid = false;   // re-read the mode for the next frame
        fb->release();
        return;
    }
    const uint64_t need = sh * sp;
    const uint64_t tWait0 = pgaNowUs();
    const bool surfReady = pgaWaitSurface(s);
    const uint64_t waitUs = pgaNowUs() - tWait0;
    // NMIntelFB panel/HDMI (pga_panel): prefer its Gen9 RAM scanout (mode 3 triple-buffer mailbox, or mode 2 double-buffer).
    const bool isBridge = (fb->getProperty("PascalBridgePanel") == kOSBooleanTrue);
    if (path == PGA_PATH_CPU_FB && isBridge) {
        static int sRamPath = -1;
        if (sRamPath < 0) { uint32_t ramPath = 1; pgaBootArg("pga_rampath", &ramPath); sRamPath = ramPath ? 1 : 0; }
        if (sRamPath) {
            struct PgaNmIntelRamPages rp;
            bzero(&rp, sizeof rp); rp.version = NMINTELFB_RAM_VERSION;
            const uint64_t tFlip0 = pgaNowUs();
            const IOReturn rr = pgaKif(fb, kPgaNmIntelRamFn, &rp);
            const uint64_t getUs = pgaNowUs() - tFlip0;
            if (rr == kIOReturnSuccess && rp.kva && rp.pages && rp.count &&
                (uint64_t)rp.pitch >= (uint64_t)W * 4 && rp.length >= (uint64_t)rp.pitch * H) {
                int slot = -1;
                for (int i = 0; i < 3; i++) if (hs.ramPages[i] == rp.pages) { slot = i; break; }
                if (slot < 0) { for (int i = 0; i < 3; i++) if (!hs.ramPages[i]) { hs.ramPages[i] = rp.pages; slot = i; break; } }
                if (slot < 0) {
                    // NMIntelFB reallocated scanout buffers (e.g. mode switch / hotplug): recycle slots cleanly.
                    for (int i = 0; i < 3; i++) { hs.ramPages[i] = 0; hs.ramHash[i].valid = false; }
                    pgaSrcDropHead(head);
                    hs.ramPages[0] = rp.pages;
                    slot = 0;
                }
                if (slot >= 0) {
                    const uint64_t tCopy0 = pgaNowUs();
                    const uint32_t pixFmt = s->getPixelFormat();
                    bool done = false;
                    if (pgaCpuSrcCacheOn()) {
                        const uint8_t *src = pgaCpuSrcAcquire(head, s, md, need);
                        if (src && pgaCopyEnter()) {
                            if (!surfReady) hs.ramHash[slot].valid = false;
                            done = pgaCpuCopy((volatile uint8_t *)(uintptr_t)rp.kva, rp.pitch, src, sp, W * 4, H,
                                              pixFmt, &hs.ramHash[slot], true);
                            if (!surfReady) hs.ramHash[slot].valid = false;
                            pgaCopyLeave();
                        }
                    } else {
                        PgaScopedCpuSrc srcGuard(md, need); const uint8_t *src = srcGuard.ptr;
                        if (src && pgaCopyEnter()) {
                            if (!surfReady) hs.ramHash[slot].valid = false;
                            done = pgaCpuCopy((volatile uint8_t *)(uintptr_t)rp.kva, rp.pitch, src, sp, W * 4, H,
                                              pixFmt, &hs.ramHash[slot], true);
                            if (!surfReady) hs.ramHash[slot].valid = false;
                            pgaCopyLeave();
                        }
                    }
                    const uint64_t copyUs = pgaNowUs() - tCopy0;
                    if (done) {
                        const uint64_t tFlip1 = pgaNowUs();
                        const IOReturn fr = pgaKif(fb, kPgaNmIntelRamFlipFn, (void *)(uintptr_t)rp.pages);
                        const uint64_t flipUs = getUs + (pgaNowUs() - tFlip1);
                        OSAddAtomic64((SInt64)waitUs, &gSt[kStRamWaitUs]);
                        OSAddAtomic64((SInt64)copyUs, &gSt[kStRamCopyUs]);
                        OSAddAtomic64((SInt64)flipUs, &gSt[kStRamFlipUs]);
                        gSt[kStRamFmt] = (SInt64)pixFmt;
                        if (fr == kIOReturnSuccess) {
                            if (!hs.ramAnnounced) {
                                hs.ramAnnounced = true;
                                PGA_LOG("head %u frames: panel RAM flip (%u bytes, pitch %u)", head, (unsigned)rp.length, rp.pitch);
                                a->setProperty("PG106AccelFramePath", "panel RAM flip (CPU copy into RAM back buffer + vblank flip)");
                            }
                            PGA_COUNT(kStFramesRam);
                            PGA_COUNT(head == 0 ? kStFramesH0 : kStFramesH1);
                            PGA_COUNT(kStFlips);
                            fb->release();
                            return;
                        }
                        PGA_LOG_CAPPED(hs.ramLogs, 4, "head %u panel RAM flip refused (0x%x)", head, (unsigned)fr);
                    } else {
                        PGA_COUNT(kStDropCopy);
                        fb->release();
                        return;
                    }
                }
            } else if (rr != kIOReturnSuccess) {
                PGA_LOG_CAPPED(hs.ramLogs, 2, "head %u panel RAM scanout not ready (0x%x); frames use the aperture path", head, (unsigned)rr);
            }
        }
    }
    if (path == PGA_PATH_CPU_FB) {
        PgaScopedCpuSrc srcGuard(md, need); const uint8_t *src = srcGuard.ptr;
        volatile uint8_t *dst = pgaFbCpu();
        if (!src || !dst || gW.info.pitch < W * 4 || (uint64_t)gW.info.pitch * H > gW.info.vram_bytes) { PGA_COUNT(kStDropCopy); fb->release(); return; }
        if (!pgaFlipHome(fb)) { PGA_COUNT(kStDropFlip); fb->release(); return; }
        bool done = false;
        if (pgaCopyEnter()) { done = pgaCpuCopy(dst, gW.info.pitch, src, sp, W * 4, H, s->getPixelFormat()); pgaCopyLeave(); }
        if (!done) { PGA_COUNT(kStDropGpuOff); fb->release(); return; }
        PGA_COUNT(kStCpuFB);
        fb->release();
        return;
    }
    const uint32_t flags = path == PGA_PATH_CE_RING ? PG106_KIF_VRAM_GPU_VA : PG106_KIF_VRAM_CPU;
    if (!pgaRingEnsure(fb, W, H, flags)) { PGA_COUNT(kStDropCopy); fb->release(); return; }
    IOLockLock(gW.lock);
    const int b = pga_ring_acquire(&gW.ring);
    const uint32_t seq = ++gW.seq;
    IOLockUnlock(gW.lock);
    if (b < 0) {
        // Every buffer is on screen or waiting for a FLIP_DONE that has not come (pgaFlipAndWait timed out). After two
        // such frames the ring is reset behind a HOME flip: a late FLIP_DONE then finds no queued buffer and changes
        // nothing, and the worst case is one torn frame, never a buffer freed while scanned out (the VRAM is kept).
        PGA_COUNT(kStDropBusy);
        if (++gW.ringStuck >= 2 && pgaFlipHome(fb)) {
            IOLockLock(gW.lock); pga_ring_init(&gW.ring); gW.homeFront = true; IOLockUnlock(gW.lock);
            gW.ringStuck = 0;
            PGA_LOG_CAPPED(gW.logs, 32, "scanout ring reset: FLIP_DONE never came for its queued buffers");
        }
        fb->release();
        return;
    }
    gW.ringStuck = 0;
    bool copied = false;
    if (path == PGA_PATH_CE_RING) {
        const uint64_t sva = pgaSrcVa(s, md, need);
        IOService *pg = a->copyPG106();
        IOLockLock(a->fLock); const uint64_t chan = a->fChan; IOLockUnlock(a->fLock);
        struct pg106_kif_copy c; pgaKifInit(c);
        c.chan = chan; c.src_va = sva; c.dst_va = gW.buf[b].v.gpu_va; c.src_pitch = (uint32_t)sp;
        c.dst_pitch = gW.ringPitch; c.width_bytes = W * 4; c.height = H;
        if (pg && chan && sva && pgaKif(pg, PG106_KIF_FN_COPY, &c) == kIOReturnSuccess) {
            struct pg106_kif_fence f; pgaKifInit(f);
            f.chan = chan; f.op = PG106_KIF_FENCE_WAIT; f.timeout_us = kPgaCopyWaitUs; f.seqno = c.seqno;
            copied = pgaKif(pg, PG106_KIF_FN_FENCE, &f) == kIOReturnSuccess;
        }
        if (pg) pg->release();
        if (copied) PGA_COUNT(kStCopiesCE);
    } else {
        PgaScopedCpuSrc srcGuard(md, need); const uint8_t *src = srcGuard.ptr;
        if (src && pgaCopyEnter()) {
            copied = pgaCpuCopy((volatile uint8_t *)(uintptr_t)gW.buf[b].v.kva, gW.ringPitch, src, sp, W * 4, H);
            pgaCopyLeave();
            if (copied) PGA_COUNT(kStCopiesCPU);
        }
    }
    if (!copied) {
        IOLockLock(gW.lock); pga_ring_abandon(&gW.ring, b); IOLockUnlock(gW.lock);
        PGA_COUNT(kStDropCopy);
        PGA_LOG_CAPPED(gW.logs, 32, "frame dropped: the %s copy of surface 0x%x did not land", path == PGA_PATH_CE_RING ? "copy-engine" : "CPU",
                       s->getSurfaceID());
        fb->release();
        return;
    }
    struct pg106fb_kif_flip f; pgaKifInit(f);
    f.vram_offset = gW.buf[b].v.vram_offset; f.width = W; f.height = H; f.pitch = gW.ringPitch; f.format = PG106_KIF_FMT_BGRA;
    f.generation = gW.info.generation; f.client = a; f.cookie = pga_cookie(gW.info.generation, seq, (unsigned)b);
    if (!pga_flip_ok(f.vram_offset, W, H, f.pitch, f.format, W, H)) {
        IOLockLock(gW.lock); pga_ring_abandon(&gW.ring, b); IOLockUnlock(gW.lock);
        PGA_COUNT(kStDropFlip); fb->release(); return;
    }
    // FLIP_DONE may arrive before FLIP returns: the buffer is queued first, and abandoned again if FLIP refuses
    IOLockLock(gW.lock); pga_ring_queued(&gW.ring, b); IOLockUnlock(gW.lock);
    const IOReturn r = pgaFlipAndWait(fb, &f, gW.info.refresh_us);
    if (r == kIOReturnSuccess) { PGA_COUNT(kStFlips); fb->release(); return; }
    if (r == kIOReturnTimeout) { fb->release(); return; }   // the FLIP_DONE will still come; the buffer stays queued
    IOLockLock(gW.lock);
    if (gW.ring.st[b] == PGA_BUF_QUEUED) gW.ring.st[b] = PGA_BUF_FREE;   // FLIP refused: nothing was queued
    IOLockUnlock(gW.lock);
    if (r == kIOReturnBusy) PGA_COUNT(kStFlipLate);
    else {
        PGA_COUNT(kStDropFlip);
        if (r == kIOReturnNotReady) gW.infoValid = false;
        PGA_LOG_CAPPED(gW.logs, 32, "flip of surface 0x%x refused (0x%x)", s->getSurfaceID(), (unsigned)r);
    }
    fb->release();
}

static void pgaWorkerRunHead(unsigned head)
{
    if (head >= PG106Accel::kPgaMaxHeads) return;
    PgaHeadSlot &hs = gW.h[head];
    for (;;) {
        IOLockLock(gW.lock);
        IOSurface *s = hs.cur; hs.cur = nullptr;
        void *pipe = hs.pipe;
        IOLockUnlock(gW.lock);
        if (s) { pgaPresent(head, s); pgaReleaseSurface(s); }
        IOLockLock(gW.lock);
        if (hs.next) {
            hs.cur = hs.next; hs.next = nullptr;
            IOLockUnlock(gW.lock);
            if (pipe) _ZN18IOAccelDisplayPipe26signalTransactionInterruptEPv(pipe, nullptr);
            continue;
        }
        hs.busy = false;
        IOLockWakeup(gW.lock, (event_t)&hs.busy, false);
        IOLockUnlock(gW.lock);
        if (hs.cpuSweep) hs.cpuSweep->setTimeoutMS(2100);
        if (pipe) _ZN18IOAccelDisplayPipe26signalTransactionInterruptEPv(pipe, nullptr);
        return;
    }
}
static void pgaWorkerRun0(OSObject *, IOTimerEventSource *) { pgaWorkerRunHead(0); }
static void pgaWorkerRun1(OSObject *, IOTimerEventSource *) { pgaWorkerRunHead(1); }

IOAccelMemory *PG106AccelDisplayPipe::initFramebufferResource(unsigned int index, IOAccelResource2 *res)
{
    pgaTrail("fbres-enter");
    PG106Accel *a = gPga;
    if (!a || !res) { pgaTrail("fbres-noaccel"); return nullptr; }
    // Read the framebuffer bound to THIS display pipe (offset +0x98, verified in pairLocked).
    IOService *pipeFb = *(IOService *const volatile *)((const uint8_t *)this + 0x98);
    IOService *fb = pipeFb ? pipeFb : a->copyFB(0);
    if (pipeFb) fb->retain();
    if (!fb) { pgaTrail("fbres-nofb"); return nullptr; }
    uint64_t phys = 0, bytes = 0;
    if (OSNumber *n = OSDynamicCast(OSNumber, fb->getProperty("NMIntelFBScanoutPhys"))) phys = n->unsigned64BitValue();
    if (OSNumber *n = OSDynamicCast(OSNumber, fb->getProperty("NMIntelFBScanoutBytes"))) bytes = n->unsigned64BitValue();
    fb->release();
    if (!phys || !bytes) { pgaTrail("fbres-nophys"); return nullptr; }
    OSObject *o = a->createVidMemory(nullptr, res, bytes, nullptr);
    PG106AccelVidMemory *m = OSDynamicCast(PG106AccelVidMemory, o);
    if (!m) { pgaTrail("fbres-novidmem"); if (o) o->release(); return nullptr; }
    m->fScanout = true; m->fScanoutPhys = phys; m->fScanoutBytes = bytes;
    m->fBar1 = phys; m->fBytes = bytes;
    *(volatile unsigned long long *)((unsigned char *)m + 0xc8) = phys;
    PGA_LOG("initFramebufferResource(index %u): scanout vidmem %p over phys 0x%llx (%llu bytes)", index, m,
            (unsigned long long)phys, (unsigned long long)bytes);
    pgaTrail("fbres-ok");
    return (IOAccelMemory *)m;
}

IOReturn PG106AccelDisplayPipe::performTransaction(IOAccelDisplayPipeTransaction2 *txn)
{
    static bool onceTxn; if (!onceTxn) { onceTxn = true; pgaTrail("perf-txn"); }
    PG106Accel *a = gPga;
    if (!a || !txn || !gW.lock) return kIOReturnNotReady;
    IOSurface *s = txn->getPlaneIOSurface(0, 0);
    if (!s) {
        // Tahoe sends display gamma / Night Shift calibration as plane-less display-pipe transactions.
        // Forward to IOAccelDisplayPipe base so it calls NMIntelFB::setGammaTable -> LGC_PALETTE.
        const IOReturn br = IOAccelDisplayPipe::performTransaction(txn);
        static unsigned emptyTxn;
        if (emptyTxn++ < 8) {
            pgaTrail("perf-empty");
            PGA_LOG("iop: plane-less transaction -> 0x%x (base)", (unsigned)br);
        }
        return br;
    }
    const unsigned head = (unsigned)a->headForPipe(this);
    PgaHeadSlot &hs = gW.h[head < PG106Accel::kPgaMaxHeads ? head : 0];
    if (!hs.kick) return kIOReturnNotReady;
    // WindowServer's next present waits here for the frame in flight, for a frame period and a quarter at most
    const uint32_t refresh = hs.info.refresh_us ? hs.info.refresh_us : 16667;
    uint64_t end = 0;
    clock_interval_to_deadline(refresh + refresh / 4, kMicrosecondScale, &end);
    IOLockLock(gW.lock);
    while (hs.busy && mach_absolute_time() < end) IOLockSleepDeadline(gW.lock, (event_t)&hs.busy, end, THREAD_UNINT);
    pgaRetainSurface(s);
    if (hs.busy) {
        IOSurface *old = hs.next; hs.next = s;   // follows the frame in flight; an older queued frame is dropped
        IOLockUnlock(gW.lock);
        if (old) { PGA_COUNT(kStDropBusy); pgaReleaseSurface(old); }
        return kIOReturnSuccess;
    }
    hs.busy = true; hs.cur = s; hs.pipe = this;
    IOLockUnlock(gW.lock);
    hs.kick->setTimeoutUS(1);
    return kIOReturnSuccess;
}
bool PG106AccelDisplayPipe::isTransactionComplete(IOAccelDisplayPipeTransaction2 *)
{
    PG106Accel *a = gPga;
    if (!a || !gW.lock) return true;
    const unsigned head = (unsigned)a->headForPipe(this);
    PgaHeadSlot &hs = gW.h[head < PG106Accel::kPgaMaxHeads ? head : 0];
    IOLockLock(gW.lock);
    const bool done = !hs.busy || hs.pipe != this;
    IOLockUnlock(gW.lock);
    return done;
}
bool PG106AccelDisplayMachine::displayModeDidChange()
{
    gW.infoValid = false;
    for (unsigned i = 0; i < PG106Accel::kPgaMaxHeads; i++) {
        gW.h[i].infoValid = false;
        __atomic_fetch_add(&gW.h[i].cpuSrcWantPurge, 1u, __ATOMIC_RELEASE);
        if (gW.h[i].cpuSweep) gW.h[i].cpuSweep->setTimeoutMS(1);
    }
    return true;
}

// ---- PG106 kernel interface ----------------------------------------------------------------------------------
static bool pgaKifVramAlloc(uint64_t bytes, uint32_t flags, struct pg106_kif_vram *out)
{
    PG106Accel *a = gPga;
    if (!a || !a->fVramAllowed) return false;
    uint32_t need = PG106_KIF_CAP_VRAM;
    if (flags & PG106_KIF_VRAM_CPU) need |= PG106_KIF_CAP_BAR1;
    if (flags & PG106_KIF_VRAM_GPU_VA) need |= PG106_KIF_CAP_VM;
    if (!a->kifUsable(need)) return false;
    IOService *pg = a->copyPG106();
    if (!pg) return false;
    pgaKifInit(*out);
    out->bytes = bytes; out->align = 4096; out->flags = flags;
    const IOReturn r = pgaKif(pg, PG106_KIF_FN_VRAM_ALLOC, out);
    pg->release();
    return r == kIOReturnSuccess && out->handle && out->actual_bytes >= bytes;
}
static void pgaKifVramFree(uint64_t handle)
{
    PG106Accel *a = gPga;
    IOService *pg = a ? a->copyPG106() : nullptr;
    if (!pg || !handle) { if (pg) pg->release(); return; }
    struct pg106_kif_vram v; pgaKifInit(v); v.handle = handle;
    pgaKif(pg, PG106_KIF_FN_VRAM_FREE, &v);
    pg->release();
}
static uint64_t pgaKifVaAlloc(uint64_t bytes, uint64_t align, uint32_t *epoch)
{
    PG106Accel *a = gPga;
    if (!a || !a->kifUsable(PG106_KIF_CAP_VM)) return 0;
    IOService *pg = a->copyPG106();
    if (!pg) return 0;
    const uint32_t ep = pgaEpoch();
    struct pg106_kif_va v; pgaKifInit(v); v.bytes = bytes; v.align = align;
    const IOReturn r = pgaKif(pg, PG106_KIF_FN_VA_ALLOC, &v);
    pg->release();
    if (r != kIOReturnSuccess || ep != pgaEpoch()) return 0;   // LOST during the call: the address is not ours to keep
    if (epoch) *epoch = ep;
    return v.gpu_va;
}
static void pgaKifVaFree(uint64_t va, uint64_t bytes, uint32_t epoch)
{
    if (!va || epoch != pgaEpoch()) return;   // an older epoch's address may be someone else's now
    PG106Accel *a = gPga;
    IOService *pg = a ? a->copyPG106() : nullptr;
    if (!pg) return;
    struct pg106_kif_va v; pgaKifInit(v); v.gpu_va = va; v.bytes = bytes;
    pgaKif(pg, PG106_KIF_FN_VA_FREE, &v);
    pg->release();
}
static void pgaKifUnmap(uint64_t va, uint64_t bytes, uint32_t epoch)
{
    if (!va || epoch != pgaEpoch()) return;
    PG106Accel *a = gPga;
    IOService *pg = a ? a->copyPG106() : nullptr;
    if (!pg) return;
    struct pg106_kif_map m; pgaKifInit(m); m.gpu_va = va; m.bytes = bytes;
    pgaKif(pg, PG106_KIF_FN_UNMAP, &m);
    pg->release();
}

bool PG106AccelMemoryMap::commitIntoGPUPageTable()
{
    if (fMapped || !fKifVa) return true;   // a placeholder address: nothing to commit, as before
    if (fEpoch != pgaEpoch()) return true;  // allocated before the last LOST: the address is dead
    if (!fBudget) {
        if (!pgaTake(&gFamilyMaps, kPgaFamilyMapsMax)) { PGA_COUNT(kStMapBudget); return true; }
        fBudget = true;
    }
    PG106Accel *a = gPga;
    IOService *pg = a ? a->copyPG106() : nullptr;
    if (!pg) return true;
    struct pg106_kif_map m; pgaKifInit(m);
    m.gpu_va = fVa; m.bytes = fVaBytes;
    if (PG106AccelVidMemory *vm = OSDynamicCast(PG106AccelVidMemory, fMem)) {
        if (vm->fHandle && vm->fBytes >= fVaBytes) {
            m.kind = PG106_KIF_MAP_VRAM; m.vram_handle = vm->fHandle;
            fMapped = pgaKif(pg, PG106_KIF_FN_MAP, &m) == kIOReturnSuccess;
            if (fMapped) PGA_COUNT(kStMapVram);
        }
    } else if (fMem) {
        // System memory: its physical segments, when every one of them is wired now
        enum { kMaxSeg = 64 };
        IOAddressRange r[kMaxSeg]; unsigned n = 0; uint64_t off = 0;
        const uint64_t len = fMem->getLength();
        while (off < len && n < kMaxSeg) {
            unsigned long long sl = 0;
            const uint64_t pa = fMem->getPhysicalSegment(off, &sl);
            if (!pa || !sl) break;
            if (sl > len - off) sl = len - off;
            if (n && r[n - 1].address + r[n - 1].length == pa) r[n - 1].length += sl;
            else { r[n].address = pa; r[n].length = sl; n++; }
            off += sl;
        }
        if (off >= len && len >= fVaBytes - 4095) {
            IOMemoryDescriptor *md = IOMemoryDescriptor::withAddressRanges(r, n, kIODirectionInOut | kIOMemoryTypePhysical64, nullptr);
            if (md && md->prepare() == kIOReturnSuccess) {
                m.kind = PG106_KIF_MAP_SYSMEM; m.md = md; m.bytes = (len + 4095) & ~4095ull;
                if (m.bytes > fVaBytes) m.bytes = fVaBytes;
                fMapped = pgaKif(pg, PG106_KIF_FN_MAP, &m) == kIOReturnSuccess;
                if (fMapped) { fSysMd = md; md = nullptr; PGA_COUNT(kStMapSys); }
                else md->complete();
            }
            if (md) md->release();
        } else {
            PGA_COUNT(kStMapSysSkipped);
        }
    }
    pg->release();
    if (!fMapped && fBudget) { OSDecrementAtomic(&gFamilyMaps); fBudget = false; }
    return true;   // the family's mapping stands either way: nothing on the GP106 but this kext uses family addresses
}
void PG106AccelMemoryMap::releaseFromGPUPageTable()
{
    if (!fMapped) return;
    pgaKifUnmap(fVa, fVaBytes, fEpoch);
    fMapped = false;
    if (fBudget) { OSDecrementAtomic(&gFamilyMaps); fBudget = false; }
    if (fSysMd) { fSysMd->complete(); fSysMd->release(); fSysMd = nullptr; }
}

void PG106Accel::kifAttach()
{
    IOService *pg = copyPG106();
    if (!pg) return;
    IOLockLock(fLock);
    const bool lost = fChanDead;
    IOLockUnlock(fLock);
    if (lost) {
        // after EVENT LOST every handle is dead; close them (PG106 accepts that and does nothing) and start over
        kifDetach();
        IOLockLock(fLock); fChanDead = false; IOLockUnlock(fLock);
    }
    uint32_t abi = 0;
    bool ok = false;
    struct pg106_kif_info info; pgaKifInit(info);
    if (!pgaReadAbi(pg, "PG106KifABI", &abi)) {
        PGA_LOG_CAPPED(fKifLogs, 4, "PG106 publishes no PG106KifABI: no VRAM, copy engine or GPU addresses from it yet");
    } else if (!pga_kif_accepts(abi, PG106_KIF_ABI)) {
        PGA_LOG_CAPPED(fKifLogs, 4, "PG106KifABI 0x%08x is incompatible with 0x%08x: not using it", abi, PG106_KIF_ABI);
    } else if (pgaKif(pg, PG106_KIF_FN_INFO, &info) != kIOReturnSuccess || !info.ready) {
        PGA_LOG_CAPPED(fKifLogs, 4, "PG106 kif INFO: not ready (caps 0x%x)", info.caps);
    } else {
        ok = true;
    }
    if (!ok) { pg->release(); return; }
    IOLockLock(fLock);
    const bool had = fKifOK;
    fInfo = info; fKifOK = true;
    IOLockUnlock(fLock);
    if (!had || info.caps != fLoggedCaps) PGA_LOG("PG106 kif 0x%08x: caps 0x%x, VRAM %u MB (%u MB free), BAR1 %u MB, VA window 0x%llx + %u MB",
                      abi, info.caps, pga_mb(info.vram_bytes), pga_mb(info.vram_avail_bytes), pga_mb(info.bar1_bytes),
                      info.va_base, pga_mb(info.va_bytes));
    fLoggedCaps = info.caps;
    publishVram();
    // the copy channel: frames, and GPU stamps
    if (!fChan && (info.caps & (PG106_KIF_CAP_COPY | PG106_KIF_CAP_VM)) == (PG106_KIF_CAP_COPY | PG106_KIF_CAP_VM)) {
        struct pg106_kif_chan c; pgaKifInit(c);
        c.kind = PG106_KIF_CHAN_COPY; c.client = this; c.client_tag = 1;
        if (pgaKif(pg, PG106_KIF_FN_CHAN_OPEN, &c) == kIOReturnSuccess && c.chan) {
            IOLockLock(fLock); fChan = c.chan; fChanDead = false; IOLockUnlock(fLock);
            PGA_LOG("copy channel 0x%llx open", c.chan);
        } else {
            PGA_LOG_CAPPED(fKifLogs, 8, "copy channel refused: frames are copied by the CPU, stamps written by it");
        }
    }
    // the stamp page in the accelerator VM, for GPU-written stamps
    if (fChan && !fStampVa && fStamps && fGpuStampsAllowed && (info.caps & PG106_KIF_CAP_RELEASE)) {
        uint32_t ep = 0;
        const uint64_t va = pgaKifVaAlloc(kPgaStamps * 4, 4096, &ep);
        struct pg106_kif_map m; pgaKifInit(m);
        m.gpu_va = va; m.bytes = kPgaStamps * 4; m.kind = PG106_KIF_MAP_SYSMEM; m.md = fStamps;
        if (va && pgaKif(pg, PG106_KIF_FN_MAP, &m) == kIOReturnSuccess) {
            fStamps->retain(); fStampMapped = fStamps;
            IOLockLock(fLock); fStampVa = va; fStampEpoch = ep; IOLockUnlock(fLock);
            PGA_LOG("event stamps: written by the GPU (semaphore releases on the copy channel), stamp page at 0x%llx", va);
        } else if (va) {
            pgaKifVaFree(va, kPgaStamps * 4, ep);
        }
    }
    pg->release();
}

void PG106Accel::kifDetach()
{
    IOService *pg = copyPG106();
    IOLockLock(fLock);
    const uint64_t chan = fChan, sva = fStampVa;
    const uint32_t sep = fStampEpoch;
    fChan = 0; fStampVa = 0; fKifOK = false;
    IOLockUnlock(fLock);
    pgaKifUnmap(sva, kPgaStamps * 4, sep);    // skipped for an address from before the last LOST
    pgaKifVaFree(sva, kPgaStamps * 4, sep);
    if (fStampMapped) { fStampMapped->release(); fStampMapped = nullptr; }
    if (pg && chan) { struct pg106_kif_chan c; pgaKifInit(c); c.chan = chan; pgaKif(pg, PG106_KIF_FN_CHAN_CLOSE, &c); }
    if (pg) pg->release();
}

void PG106Accel::publishVram()
{
    if (!fInfo.vram_bytes) return;
    setProperty("VRAM,totalMB", pga_mb(fInfo.vram_bytes), 32);
    setProperty("PG106AccelVRAMBytes", fInfo.vram_bytes, 64);
}

IOReturn PG106Accel::callPlatformFunction(const OSSymbol *fn, bool wait, void *p1, void *p2, void *p3, void *p4)
{
    if (fn && fn->isEqualTo(PG106ACCEL_KIF_FN_FLIP_DONE)) {
        const struct pg106accel_kif_flip_done *d = (const struct pg106accel_kif_flip_done *)p1;
        if (!d || !pga_kif_accepts(PG106_KIF_ABI, (uint32_t)(uintptr_t)p2) || d->size < sizeof *d) return kIOReturnUnsupported;
        pgaFlipDone(d);
        return kIOReturnSuccess;
    }
    if (fn && fn->isEqualTo(PG106ACCEL_KIF_FN_EVENT)) {
        const struct pg106accel_kif_event *e = (const struct pg106accel_kif_event *)p1;
        if (!e || !pga_kif_accepts(PG106_KIF_ABI, (uint32_t)(uintptr_t)p2) || e->size < sizeof *e) return kIOReturnUnsupported;
        if (e->event == PG106_KIF_EVENT_LOST) {
            // every handle is dead: frames and stamps fall back to the CPU until PG106 is ready again
            IOLockLock(fLock);
            const bool first = !fChanDead;
            fChanDead = true; fKifOK = false; fStampVa = 0;   // stamps go to the CPU at once
            IOLockUnlock(fLock);
            if (first) { OSIncrementAtomic(&gKifEpoch); PGA_COUNT(kStKifLost); }
            PGA_LOG("PG106 kif: channel 0x%llx LOST (epoch %u), CPU fallback until PG106 is ready again", e->chan, pgaEpoch());
        }
        // PROGRESS: nothing to do, FENCE WAIT and the family's stamp polling see the progress themselves
        return kIOReturnSuccess;
    }
    return IOGraphicsAccelerator2::callPlatformFunction(fn, wait, p1, p2, p3, p4);
}

// ---- stamps ----------------------------------------------------------------------------------------------------
static void pgaWriteStamp(int index, unsigned int value)
{
    PG106Accel *a = gPga;
    if (!a || !a->fStamps || index < 0 || index >= (int)kPgaStamps) return;
    a->fStampWant[index] = value;
    // The family's calling context for writeStamp is not reconstructed. A GPU release takes PG106's gate, so it is
    // only made from a thread that may block; anywhere else the CPU writes the stamp, as before.
    if (!preemption_enabled() || ml_at_interrupt_context()) {
        volatile unsigned int *b = (volatile unsigned int *)a->fStamps->getBytesNoCopy();
        if (b) b[index] = value;
        PGA_COUNT(kStStampsCPU);
        return;
    }
    IOLockLock(a->fLock);
    const uint64_t va = a->fStampVa, chan = a->fChan;
    const bool gpu = pga_gpu_stamps(chan && !a->fChanDead && a->fKifOK, va, a->fGpuStampsAllowed);
    IOService *pg = gpu ? a->fPG106 : nullptr;
    if (pg) pg->retain();
    IOLockUnlock(a->fLock);
    if (pg) {
        struct pg106_kif_release r; pgaKifInit(r);
        r.chan = chan; r.gpu_va = va + 4ull * (unsigned)index; r.value = value;
        const IOReturn rr = pgaKif(pg, PG106_KIF_FN_RELEASE, &r);
        pg->release();
        if (rr == kIOReturnSuccess) { PGA_COUNT(kStStampsGPU); return; }
    }
    volatile unsigned int *base = (volatile unsigned int *)a->fStamps->getBytesNoCopy();
    if (base) base[index] = value;
    PGA_COUNT(kStStampsCPU);
}
void *PG106AccelEventMachine::eventTimeout(int stamp)
{
    PG106Accel *a = gPga;
    if (a && a->fStamps && stamp >= 0 && stamp < (int)kPgaStamps) {
        volatile unsigned int *base = (volatile unsigned int *)a->fStamps->getBytesNoCopy();
        // A GPU release that never landed: the family's event is completed from the CPU instead of hanging
        if (base && (int)(a->fStampWant[stamp] - base[stamp]) > 0) {
            base[stamp] = a->fStampWant[stamp];
            PGA_COUNT(kStStampTimeouts);
            PGA_LOG_CAPPED(fLogged, 8, "event timeout on stamp %d: GPU release did not land, written by the CPU", stamp);
        }
    }
    return nullptr;
}

// ---- the HDMI framebuffer ------------------------------------------------------------------------------------
enum pga_path PG106Accel::framePath(bool *fbKva)
{
    const bool kva = (gW.infoValid && (gW.info.kva || gW.info.bar1_phys)) ||
                     (gW.h[0].infoValid && (gW.h[0].info.kva || gW.h[0].info.bar1_phys)) ||
                     (gW.h[1].infoValid && (gW.h[1].info.kva || gW.h[1].info.bar1_phys));
    if (fbKva) *fbKva = kva;
    IOLockLock(fLock);
    const bool kifOk = fKifOK;
    uint32_t caps = fInfo.caps;
    if (!fChan || fChanDead) caps &= ~PG106_KIF_CAP_COPY;   // no channel: no copy engine
    IOLockUnlock(fLock);
    return pga_choose_path(kifOk && fVramAllowed, caps, fCeAllowed, kva);
}

static bool pgaFramebufferAcceptable(IOFramebuffer *fb, bool log)
{
    return gPga && gPga->fbAcceptable(fb, log);
}
bool PG106Accel::fbAcceptable(IOFramebuffer *fbp, bool log)
{
    IOService *fb = (IOService *)fbp;
    struct pga_fb_facts f; bzero(&f, sizeof f);
    const bool panelTest = PE_parse_boot_argn("pga_panel", nullptr, 0);
    f.is_pg106fb = fb && (fb->metaCast("PG106FB") != nullptr ||
                          (panelTest && fb->metaCast("NMIntelFB") != nullptr &&
                           fb->getProperty("PascalBridgePanel") == kOSBooleanTrue));
    f.same_pci = fbIsOurs(fb);
    f.has_abi = pgaReadAbi(fb, "PG106FBKifABI", &f.abi);
    f.mode_display = fModeDisplay;
    IOLockLock(fLock);
    f.pg106_ready = fReady;
    const unsigned maxH = panelTest ? kPgaMaxHeads : 1u;
    bool alreadyThis = false;
    unsigned pairedCount = 0;
    for (unsigned i = 0; i < maxH; i++) {
        if (fFB[i]) { pairedCount++; if (fFB[i] == fb) alreadyThis = true; }
    }
    f.already_paired = alreadyThis || (pairedCount >= maxH);
    IOLockUnlock(fLock);
    if (f.is_pg106fb && f.same_pci && f.has_abi) {
        // a frame path needs either PG106 VRAM or a CPU mapping of PG106FB's own scanout (its kva or BAR1 address)
        struct pg106fb_kif_info info;
        const bool kva = pgaFbInfo(fb, &info) && info.online &&
                         (info.kva || info.bar1_phys) &&
                         info.width > 0 && info.height > 0 &&
                         info.pitch >= info.width * 4;
        IOLockLock(fLock);
        uint32_t caps = fInfo.caps;
        const bool kifOk = fKifOK && fVramAllowed;
        if (!fChan || fChanDead) caps &= ~PG106_KIF_CAP_COPY;
        IOLockUnlock(fLock);
        f.frame_path = pga_choose_path(kifOk, caps, fCeAllowed, kva) != PGA_PATH_NONE;
        // Ordered bring-up: for the real Intel panel, do not expose the accelerator
        // display pipe until NMIntelFB's AGDC is up (avoids WindowServer seeing a
        // pipe without a matching AGDC capability table).
        if (panelTest && fb->getProperty("NMIntelFBAGDCUp") != kOSBooleanTrue) f.frame_path = false;
        // Strict head ordering: Head 1 (HDMI) must NEVER enter fDM before Head 0 (eDP),
        // otherwise fDM pipe[0] binds to Head 1 while AGDC framebuffer[0] is Head 0,
        // swapping left/right display content vs mouse hit-testing!
        if (panelTest) {
            OSNumber *hn = OSDynamicCast(OSNumber, fb->getProperty("NMIntelFBHead"));
            if (hn && hn->unsigned32BitValue() == 1) {
                IOLockLock(fLock);
                const bool head0Ready = (fFB[0] != nullptr);
                IOLockUnlock(fLock);
                if (!head0Ready) f.frame_path = false;
            }
        }
    }
    const enum pga_fb_verdict v = pga_fb_decide(&f);
    for (unsigned i = 0; i < kPgaMaxHeads; i++) {
        if (fb && fb == fFBCand[i]) { fFBVerdict = v; fFBDecided[i] = !pga_fb_retry_later(v); }
    }
    static unsigned logs;
    if (log && v != PGA_FB_ACCEPT)
        PGA_LOG_CAPPED(logs, 16, "framebuffer %s (%p) refused: %s", fb ? fb->getName() : "?", fb, pga_fb_verdict_str(v));
    return v == PGA_FB_ACCEPT;
}

void PG106Accel::setDisplayProps(bool attached, const char *path)
{
    setProperty("PG106AccelDisplay", attached ? kOSBooleanTrue : kOSBooleanFalse);
    if (path) setProperty("PG106AccelFramePath", path);
    if (attached) {
        if (OSDictionary *caps = OSDictionary::withCapacity(2)) {
            caps->setObject("DisplayPipeSupported", kOSBooleanTrue);
            caps->setObject("TransactionsSupported", kOSBooleanTrue);
            setProperty("IOAccelDisplayPipeCapabilities", caps);
            caps->release();
        }
    } else {
        removeProperty("IOAccelDisplayPipeCapabilities");
    }
}

// The family adds the framebuffer and stores its pipe at display machine +0x88 + 8 * index, with the framebuffer at
// pipe +0x98 (NVAccel's registerPendingLocked checks the same offsets on macOS 26).
bool PG106Accel::pairLocked(IOService *fb, enum pga_path *outPath)
{
    if (!fDM) { PGA_LOG("pairing: no display machine"); return false; }
    // Determine head slot (prefer NMIntelFBHead property if present, else first free slot)
    int slot = -1;
    if (OSNumber *hn = OSDynamicCast(OSNumber, fb->getProperty("NMIntelFBHead"))) {
        unsigned hv = hn->unsigned32BitValue();
        if (hv < kPgaMaxHeads && !fFB[hv]) slot = (int)hv;
    }
    if (slot < 0) {
        for (unsigned i = 0; i < kPgaMaxHeads; i++) if (!fFB[i]) { slot = (int)i; break; }
    }
    if (slot < 0) return false;
    pgaTrail("pair-enter");
    uint8_t *dm = (uint8_t *)fDM;
    const unsigned before = fDM->getFramebufferCount();
    // Check if the family ALREADY added this framebuffer via IOAccelLegacyDisplayMachine::start()
    void *pipe = nullptr;
    unsigned dmIdx = before;
    for (unsigned k = 0; k < before && k < 16; k++) {
        void *p = *(void *const volatile *)(dm + 0x88 + 8 * k);
        if (p && *(IOService *const volatile *)((const uint8_t *)p + 0x98) == fb) {
            pipe = p; dmIdx = k;
            break;
        }
    }
    if (!pipe) {
        fDM->found_framebuffer((IOFramebuffer *)fb);
        pgaTrail("pair-fb");   // through our filter (PG106AccelDisplayMachine)
        const unsigned after = fDM->getFramebufferCount();
        if (after != before + 1) {
            PGA_LOG("pairing %s: the family did not add it (count %u -> %u)", fb->getName(), before, after);
            return false;
        }
        pipe = before < 16 ? *(void *const volatile *)(dm + 0x88 + 8 * before) : nullptr;
        if (!pipe || *(IOService *const volatile *)((const uint8_t *)pipe + 0x98) != fb) {
            if (!pipe) *(volatile uint32_t *)(dm + 0x108) = before;   // NVAccel: a NULL pipe must not be counted
            PGA_LOG("pairing %s: pipe %p does not drive it; no display pipe this boot", fb->getName(), pipe);
            return false;
        }
        dmIdx = before;
    }
    fb->retain();
    IOLockLock(fLock); fFB[slot] = fb; fPipe[slot] = pipe; IOLockUnlock(fLock);
    fDM->display_mode_will_change(dmIdx);
    fDM->display_mode_did_change(dmIdx);
    gW.h[slot].infoValid = pgaFbInfo(fb, &gW.h[slot].info);
    if (slot == 0) { gW.info = gW.h[0].info; gW.infoValid = gW.h[0].infoValid; }
    pgaTrail("pair-fp");
    const enum pga_path path = framePath();
    if (outPath) *outPath = path;
    pgaTrail("pair-ok");
    PGA_LOG("HDMI: %s paired on slot %d (dm idx %u) pipe %p (head %u, %ux%u, online %u); frames: %s",
            fb->getName(), slot, before, pipe, gW.h[slot].info.head,
            gW.h[slot].info.width, gW.h[slot].info.height, gW.h[slot].info.online, pga_path_str(path));
    return true;
}

void PG106Accel::tryPair(const char *why)
{
    if (!fPairLock) return;
    bool anyPaired = false;
    enum pga_path pairedPath = PGA_PATH_NONE;
    IOLockLock(fPairLock);
    for (unsigned i = 0; i < kPgaMaxHeads; i++) {
        IOLockLock(fLock);
        IOService *cand = fFBCand[i]; if (cand) cand->retain();
        bool paired = false;
        for (unsigned j = 0; j < kPgaMaxHeads; j++) if (cand && fFB[j] == cand) { paired = true; break; }
        const bool head0Ready = (fFB[0] != nullptr);
        IOLockUnlock(fLock);
        // Never pair slot 1 before slot 0 is paired into fDM index 0
        if (i == 1 && !head0Ready) { if (cand) cand->release(); continue; }
        if (cand && !paired && fbAcceptable((IOFramebuffer *)cand, true)) {
            PGA_LOG("pairing %s with framebuffer[%u] (%s)", why, i, cand->getName());
            enum pga_path p = PGA_PATH_NONE;
            if (!pairLocked(cand, &p)) {
                if (++fPairAttempts[i] < 50) {
                    static unsigned retryLogs;
                    if (retryLogs++ < 4) PGA_LOG("pairing %s with framebuffer[%u] failed transiently (attempt %u), will retry",
                                                 why, i, fPairAttempts[i]);
                } else { fFBDecided[i] = true; fPairFailed = true; }
            } else { anyPaired = true; pairedPath = p; }
        }
        if (cand) cand->release();
    }
    IOLockUnlock(fPairLock);
    // 0.3.1: publish IOKit display properties OUTSIDE fPairLock to prevent synchronous re-entrancy deadlock
    if (anyPaired) {
        pgaTrail("pair-sd");
        setDisplayProps(true, pga_path_str(pairedPath));
        pgaTrail("pair-sd-ok");
    }
    setProperty("PG106AccelFBVerdict", fPairFailed ? "accepted, but the family gave it no display pipe (see the log)"
                                                   : pga_fb_verdict_str(fFBVerdict));
}

void PG106Accel::fbPublished(IOService *fb)
{
    pgaTrail("fbp-enter");
    const bool virtualBridge = PE_parse_boot_argn("pga_panel", nullptr, 0) &&
                               fb && fb->metaCast("NMIntelFB") &&
                               fb->getProperty("PascalBridgePanel") == kOSBooleanTrue;
    if (!fb) { pgaTrail("fbp-null"); return; }
    if (!fb->metaCast("PG106FB") && !virtualBridge) { pgaTrail("fbp-notours"); return; }
    if (!fbIsOurs(fb)) { pgaTrail("fbp-otherpci"); return; }
    pgaTrail("fbp-accept");
    IOService *old = nullptr;
    IOLockLock(fLock);
    bool exists = false;
    for (unsigned i = 0; i < kPgaMaxHeads; i++) if (fFBCand[i] == fb) { exists = true; break; }
    if (!exists) {
        int slot = -1;
        if (OSNumber *hn = OSDynamicCast(OSNumber, fb->getProperty("NMIntelFBHead"))) {
            unsigned hv = hn->unsigned32BitValue();
            if (hv < kPgaMaxHeads) slot = (int)hv;
        }
        if (slot < 0) {
            for (unsigned i = 0; i < kPgaMaxHeads; i++) if (!fFBCand[i]) { slot = (int)i; break; }
        }
        if (slot >= 0) {
            old = fFBCand[slot];
            fb->retain(); fFBCand[slot] = fb; fFBDecided[slot] = false; fPairAttempts[slot] = 0;
        }
    }
    IOLockUnlock(fLock);
    if (old) old->release();
    PGA_LOG("PG106FB/NMIntelFB %s published on %s", fb->getName(), fPCI->getName());
    tryPair("at publish");
    evaluateReady();
}

// Poll for all NMIntelFB instances that are already published (head 0 = eDP, head 1 = HDMI).
// Collect all candidates first, then call tryPair once so head 0 always pairs before head 1.
void PG106Accel::pollFbCandidate()
{
    const bool panelTest = PE_parse_boot_argn("pga_panel", nullptr, 0);
    if (!panelTest) return;
    IOLockLock(fLock);
    const bool full = (fFBCand[0] != nullptr && fFBCand[1] != nullptr);
    IOLockUnlock(fLock);
    if (full) return;
    OSDictionary *m = serviceMatching("NMIntelFB");
    if (!m) return;
    bool addedAny = false;
    if (OSIterator *it = getMatchingServices(m)) {
        while (OSObject *o = it->getNextObject()) {
            IOService *fb = OSDynamicCast(IOService, o);
            if (!fb) continue;
            if (!fbIsOurs(fb) || fb->getProperty("PascalBridgePanel") != kOSBooleanTrue) continue;
            IOLockLock(fLock);
            bool seen = (fFBCand[0] == fb || fFBCand[1] == fb);
            if (!seen) {
                int slot = -1;
                if (OSNumber *hn = OSDynamicCast(OSNumber, fb->getProperty("NMIntelFBHead"))) {
                    unsigned hv = hn->unsigned32BitValue();
                    if (hv < kPgaMaxHeads) slot = (int)hv;
                }
                if (slot < 0) {
                    for (unsigned i = 0; i < kPgaMaxHeads; i++) if (!fFBCand[i]) { slot = (int)i; break; }
                }
                if (slot >= 0 && !fFBCand[slot]) {
                    fb->retain(); fFBCand[slot] = fb; fFBDecided[slot] = false; fPairAttempts[slot] = 0;
                    addedAny = true;
                }
            }
            IOLockUnlock(fLock);
        }
        it->release();
    }
    m->release();
    if (addedAny) {
        pgaTrail("poll-found");
        tryPair("poll");
    }
}

void PG106Accel::fbTerminated(IOService *fb)
{
    IOService *paired = nullptr, *cand = nullptr;
    unsigned pairedHead = kPgaMaxHeads;
    IOLockLock(fLock);
    for (unsigned i = 0; i < kPgaMaxHeads; i++) {
        if (fFB[i] == fb) { paired = fFB[i]; pairedHead = i; fFB[i] = nullptr; fPipe[i] = nullptr; }
        if (fFBCand[i] == fb) { cand = fFBCand[i]; fFBCand[i] = nullptr; }
    }
    const bool anyLeft = (fFB[0] != nullptr || fFB[1] != nullptr);
    IOLockUnlock(fLock);
    if (paired) {
        if (pairedHead < kPgaMaxHeads && gW.h[pairedHead].loop) {
            gW.h[pairedHead].loop->runAction([](OSObject *, void *a0, void *, void *, void *) -> IOReturn {
                const unsigned h = (unsigned)(uintptr_t)a0;
                pgaSrcDropHead(h);
                gW.h[h].infoValid = false;
                for (int k = 0; k < 3; k++) { gW.h[h].ramPages[k] = 0; gW.h[h].ramHash[k].valid = false; }
                return kIOReturnSuccess; }, this, (void *)(uintptr_t)pairedHead);
        }
        if (!anyLeft) {
            if (gW.loop) gW.loop->runAction([](OSObject *, void *, void *, void *, void *) -> IOReturn {
                pgaSrcDropAll(); pgaRingFree(nullptr); gW.infoValid = false;
                for (unsigned i = 0; i < kPgaMaxHeads; i++) gW.h[i].infoValid = false;
                return kIOReturnSuccess; }, this);
            setDisplayProps(false, "none");
        }
        PGA_LOG("framebuffer %s terminated: display pipe gone", fb->getName());
        paired->release();
    }
    if (cand) cand->release();
}

// ---- readiness, Metal, stats -------------------------------------------------------------------------------------
void PG106Accel::evaluateReady()
{
    IOService *pg = copyPG106();
    if (!pg) return;
    OSObject *p = pg->copyProperty("PG106Ready");
    const bool ready = p ? p == kOSBooleanTrue : true;   // no property: a PG106 older than PG106Ready
    if (p) p->release();
    pg->release();
    IOLockLock(fLock);
    const bool offered = fOffered, first = ready && !fReady;
    if (first) { fReady = true; fReadyAtUs = pgaNowUs(); }
    const bool latched = fReady;
    IOLockUnlock(fLock);
    if (!latched) {
        setState("waiting for PG106Ready");
        if (!fWaitLogged) { fWaitLogged = true; PGA_LOG("PG106 published on %s, bring-up not finished (PG106Ready false): "
                                                        "Metal is not offered yet, re-checking every %u ms", fPCI->getName(), kPgaReadyPollMs); }
        if (fPoll) fPoll->setTimeoutMS(kPgaReadyPollMs);
        return;
    }
    // ready (now or before): attach the kernel interface and the HDMI framebuffer as far as they go. INFO is read
    // again on every tick: PG106 sets its cap bits as each piece starts to work.
    IOLockLock(fPairLock);
    kifAttach();
    IOLockUnlock(fPairLock);
    if (fModeDisplay) {
        pollFbCandidate();
        IOLockLock(fLock);
        bool retry = false;
        for (unsigned i = 0; i < kPgaMaxHeads; i++) {
            if (fFBCand[i] && !fFB[i] && !fFBDecided[i]) { retry = true; break; }
        }
        IOLockUnlock(fLock);
        if (retry || first) tryPair(first ? "at PG106Ready" : "retry");
    }
    if (!offered) {
        const bool panelTest = PE_parse_boot_argn("pga_panel", nullptr, 0);
        IOLockLock(fLock);
        const bool paired = (fFB[0] != nullptr || fFB[1] != nullptr);
        const bool hasCand = (fFBCand[0] != nullptr || fFBCand[1] != nullptr);
        const bool decided = paired || (fFBCand[0] && fFBDecided[0]);
        IOLockUnlock(fLock);
        const uint32_t waited = (uint32_t)((pgaNowUs() - fReadyAtUs) / 1000);
        if (panelTest && fModeDisplay) {
            // Real Intel panel: publish MetalPluginName only after the display pipe is paired,
            // so WindowServer's first look at PG106AccelDisplay is true and NVMTL allows it.
            if (paired) offerMetal("HDMI framebuffer paired");
            else setState(hasCand ? "waiting for display pipe" : "waiting for PG106FB");
        } else if (pga_offer_now(fModeDisplay, decided, waited)) {
            offerMetal(decided ? "HDMI framebuffer decided" : fModeDisplay ? "no PG106FB in time" : "headless");
        } else setState("waiting for PG106FB");
    }
    publishStats();
    // 0.3.3: expose poll tick counter & candidate/AGDC state for live diagnostics, and poll at 100 ms until paired
    // so PG106Accel catches NMIntelFBAGDCUp immediately and beats WindowServer's first CGXMappedDisplayStart.
    IOLockLock(fLock);
    const uint64_t ticks = ++fPollTicks;
    const bool pairedNow = (fFB[0] != nullptr || fFB[1] != nullptr);
    const bool c0 = (fFBCand[0] != nullptr), fb0 = (fFB[0] != nullptr), dec0 = fFBDecided[0];
    const bool c1 = (fFBCand[1] != nullptr), fb1 = (fFB[1] != nullptr), dec1 = fFBDecided[1];
    IOService *cand0Ref = fFBCand[0]; if (cand0Ref) cand0Ref->retain();
    const bool offNow = fOffered;
    const bool more = fModeDisplay || !fOffered || !fKifOK || !fChan;
    IOLockUnlock(fLock);
    const bool agdc0 = cand0Ref && (cand0Ref->getProperty("NMIntelFBAGDCUp") == kOSBooleanTrue);
    if (cand0Ref) cand0Ref->release();
    setProperty("PG106AccelPollTicks", (unsigned long long)ticks, 64);
    {
        char ps[160];
        snprintf(ps, sizeof ps, "ticks=%llu ready=%d offered=%d c0=%d fb0=%d dec0=%d agdc0=%d c1=%d fb1=%d dec1=%d",
                 (unsigned long long)ticks, latched ? 1 : 0, offNow ? 1 : 0,
                 c0 ? 1 : 0, fb0 ? 1 : 0, dec0 ? 1 : 0, agdc0 ? 1 : 0,
                 c1 ? 1 : 0, fb1 ? 1 : 0, dec1 ? 1 : 0);
        setProperty("PG106AccelPollState", ps);
    }
    if (fPoll && more) fPoll->setTimeoutMS((fModeDisplay && !pairedNow) ? kPgaPrePairPollMs : kPgaReadyPollMs);
}

void PG106Accel::offerMetal(const char *why)
{
    IOLockLock(fLock);
    const bool first = fPG106 && !fOffered;
    if (first) fOffered = true;
    const bool display = (fFB[0] != nullptr || fFB[1] != nullptr);
    IOLockUnlock(fLock);
    if (!first) return;
    if (fMetalPlugin) setProperty("MetalPluginName", fMetalPlugin);
    if (!display) setDisplayProps(false, nullptr);
    pgaTrail(display ? "offer-disp" : "offer-head");
    setState(display ? "Metal offered, HDMI display attached" : "Metal offered, headless");
    PGA_LOG("PG106 ready on %s: MetalPluginName set (%s; %s; render users: %s)", fPCI->getName(), why,
            display ? "WindowServer may composite HDMI on the GP106" : "apps only", renderUsersOpen() ? "everyone" : "administrators");
}

void PG106Accel::publishStats()
{
    OSDictionary *d = OSDictionary::withCapacity(kStCount);
    if (!d) return;
    for (unsigned i = 0; i < kStCount; i++) {
        OSNumber *n = OSNumber::withNumber((unsigned long long)gSt[i], 64);
        if (n) { d->setObject(kStNames[i], n); n->release(); }
    }
    setProperty("PG106AccelStats", d);
    d->release();
}

void PG106Accel::withdrawMetal(IOService *pg)
{
    IOService *old = nullptr;
    bool wasOffered = false;
    IOLockLock(fLock);
    if (fPG106 == pg) { old = fPG106; wasOffered = fOffered; fOffered = false; fReady = false; }
    IOLockUnlock(fLock);
    if (!old) return;
    if (fPgInterest) { fPgInterest->remove(); fPgInterest = nullptr; }
    if (fPoll) fPoll->cancelTimeout();
    removeProperty("MetalPluginName");
    kifDetach();   // its handles die with it (CHAN_CLOSE etc. are accepted and do nothing)
    IOLockLock(fLock); fPG106 = nullptr; IOLockUnlock(fLock);
    setState("waiting for PG106");
    old->release();
    PGA_LOG("PG106 terminated: %s", wasOffered ? "MetalPluginName withdrawn (processes that already made a device keep "
                                                 "it until they exit)" : "Metal was not offered");
}

// ---- lifecycle -----------------------------------------------------------------------------------------------
bool PG106Accel::start(IOService *provider)
{
    fPCI = OSDynamicCast(IOPCIDevice, provider);
    if (!fPCI || gPga) { PGA_LOG("start: %s", fPCI ? "a PG106Accel is already running" : "provider is not a PCI device"); return false; }
    uint32_t v = 0;
    fModeDisplay = pga_mode_display(pgaBootArg("pg106accel_display", &v), v);
    const bool panelArg = PE_parse_boot_argn("pga_panel", nullptr, 0);
    uint32_t pgaStage = 0;
    PE_parse_boot_argn("pga_stage", &pgaStage, sizeof(pgaStage));
    // Stage 1: panel claim only; 2: add AGDC; 3: pair PG106Accel display pipe.
    if (panelArg) fModeDisplay = pgaStage >= 3;
    if (panelArg) setProperty("PGAStage", pgaStage, 32);
    v = 1; pgaBootArg("pg106accel_ce", &v); fCeAllowed = v != 0;
    v = 1; pgaBootArg("pg106accel_gpustamps", &v); fGpuStampsAllowed = v != 0;
    v = 1; pgaBootArg("pg106accel_vram", &v); fVramAllowed = v != 0;
    v = 0; pgaBootArg("pg106accel_aperture", &v); gPgaAperture = v != 0;
    fLock = IOLockAlloc();
    fPairLock = IOLockAlloc();
    gW.lock = IOLockAlloc();
    // Placeholder addresses stay below 64 GiB, under every window PG106's VA_ALLOC can hand out (64 GiB windows from
    // 0x10_0000_0000, one per kif epoch, PG106_kif.cpp c551906), so no task ever holds the same address twice.
    fVa = IORangeAllocator::withRange(kPgaPlaceholderTop, 4096, 0, IORangeAllocator::kLocking);
    if (!fLock || !fPairLock || !gW.lock || !fVa) { PGA_LOG("start: out of memory"); return false; }
    pga_ring_init(&gW.ring);
    fVa->allocateRange(0, 0x100000);   // no placeholder address below 1 MB, so none is ever 0
    for (unsigned i = 0; i < kRanges; i++) fRanges[i] = fVa;
    // Held back before the family registers anything, so no process sees a Metal plugin before PG106 is there.
    if (OSObject *mp = getProperty("MetalPluginName")) { mp->retain(); fMetalPlugin = mp; removeProperty("MetalPluginName"); }
    setState("waiting for PG106");
    setProperty("PG106AccelDisplay", kOSBooleanFalse);
    setProperty("PG106AccelMode", fModeDisplay ? "display-attached (HDMI) + render offload" : "headless (pg106accel_display=0)");
    gPga = this;
    if (!IOGraphicsAccelerator2::start(provider)) { PGA_LOG("IOGraphicsAccelerator2::start failed"); gPga = nullptr; return false; }
    enableAccelerator();
    fPollLoop = IOWorkLoop::workLoop();
    fPoll = IOTimerEventSource::timerEventSource(this, &PG106Accel::pollFired);
    if (!fPollLoop || !fPoll || fPollLoop->addEventSource(fPoll) != kIOReturnSuccess) {
        PGA_LOG("start: no readiness poll (out of memory)");
        if (fPoll) { fPoll->release(); fPoll = nullptr; }
    } else {
        fPoll->enable();
    }
    if (fModeDisplay) {
        IOTimerEventSource::Action actions[kPgaMaxHeads] = { &pgaWorkerRun0, &pgaWorkerRun1 };
        IOTimerEventSource::Action sweeps[kPgaMaxHeads]  = { &pgaCpuSweepRun0, &pgaCpuSweepRun1 };
        bool ok = true;
        for (unsigned i = 0; i < kPgaMaxHeads; i++) {
            gW.h[i].loop = IOWorkLoop::workLoop();
            gW.h[i].kick = IOTimerEventSource::timerEventSource(this, actions[i]);
            gW.h[i].cpuSweep = IOTimerEventSource::timerEventSource(this, sweeps[i]);
            if (!gW.h[i].loop || !gW.h[i].kick || gW.h[i].loop->addEventSource(gW.h[i].kick) != kIOReturnSuccess) {
                ok = false;
                if (gW.h[i].kick) { gW.h[i].kick->release(); gW.h[i].kick = nullptr; }
            }
            if (gW.h[i].loop && gW.h[i].cpuSweep && gW.h[i].loop->addEventSource(gW.h[i].cpuSweep) == kIOReturnSuccess) {
                gW.h[i].cpuSweep->enable();
            } else if (gW.h[i].cpuSweep) {
                gW.h[i].cpuSweep->release(); gW.h[i].cpuSweep = nullptr;
            }
        }
        gW.loop = gW.h[0].loop;
        gW.kick = gW.h[0].kick;
        if (!ok) {
            PGA_LOG("start: no frame worker (out of memory): headless");
            fModeDisplay = false;
        }
    }
    registerService();
    if (fModeDisplay) {
        if (panelArg) {
            if (OSDictionary *m = serviceMatching("NMIntelFB")) {
                fPanelTermNote = addMatchingNotification(gIOTerminatedNotification, m, &PG106Accel::fbTerminatedCb, this, nullptr, 0);
                fPanelPubNote = addMatchingNotification(gIOFirstPublishNotification, m, &PG106Accel::fbPublishedCb, this, nullptr, 0);
                m->release();
            }
        }
        if (OSDictionary *m = serviceMatching("PG106FB")) {
            fFBTermNote = addMatchingNotification(gIOTerminatedNotification, m, &PG106Accel::fbTerminatedCb, this, nullptr, 0);
            fFBPubNote = addMatchingNotification(gIOFirstPublishNotification, m, &PG106Accel::fbPublishedCb, this, nullptr, 0);
            m->release();
        }
    }
    if (OSDictionary *m = serviceMatching("PascalGPU")) {
        fTermNote = addMatchingNotification(gIOTerminatedNotification, m, &PG106Accel::pg106Terminated, this, nullptr, 0);
        // delivered at once for a PG106 that published before this kext started
        fPubNote = addMatchingNotification(gIOPublishNotification, m, &PG106Accel::pg106Published, this, nullptr, 0);
        m->release();
    }
    // 0.3.3: guarantee the poll workloop is armed immediately even if early notifications raced
    if (fPoll && fModeDisplay) fPoll->setTimeoutMS(kPgaPrePairPollMs);
    PGA_LOG("up on %s %04x:%04x, %s; %s", fPCI->getName(), fPCI->configRead16(0x00), fPCI->configRead16(0x02),
            fModeDisplay ? "display-attached mode (HDMI via PG106FB) + render offload" : "headless (pg106accel_display=0)",
            getProperty("MetalPluginName") ? "Metal offered" : "Metal not offered yet (waiting for PG106 / PG106Ready)");
    return true;
}

void PG106Accel::stop(IOService *provider)
{
    if (fPubNote) { fPubNote->remove(); fPubNote = nullptr; }
    if (fTermNote) { fTermNote->remove(); fTermNote = nullptr; }
    if (fPgInterest) { fPgInterest->remove(); fPgInterest = nullptr; }
    if (fPanelPubNote) { fPanelPubNote->remove(); fPanelPubNote = nullptr; }
    if (fPanelTermNote) { fPanelTermNote->remove(); fPanelTermNote = nullptr; }
    if (fFBPubNote) { fFBPubNote->remove(); fFBPubNote = nullptr; }
    if (fFBTermNote) { fFBTermNote->remove(); fFBTermNote = nullptr; }
    if (fPoll) {
        fPoll->cancelTimeout();
        if (fPollLoop) fPollLoop->removeEventSource(fPoll);
        fPoll->release(); fPoll = nullptr;
    }
    if (fPollLoop) { fPollLoop->release(); fPollLoop = nullptr; }
    for (unsigned i = 0; i < kPgaMaxHeads; i++) {
        if (gW.h[i].cpuSweep) {
            gW.h[i].cpuSweep->cancelTimeout();
            if (gW.h[i].loop) gW.h[i].loop->removeEventSource(gW.h[i].cpuSweep);
            gW.h[i].cpuSweep->release(); gW.h[i].cpuSweep = nullptr;
        }
        if (gW.h[i].kick) {
            gW.h[i].kick->cancelTimeout();
            if (gW.h[i].loop) gW.h[i].loop->removeEventSource(gW.h[i].kick);
            gW.h[i].kick->release(); gW.h[i].kick = nullptr;
        }
    }
    gW.kick = nullptr;
    IOService *fb = copyFB();
    pgaSrcDropAll();
    pgaRingFree(fb);
    if (fb) fb->release();
    for (unsigned i = 0; i < kPgaMaxHeads; i++) {
        if (gW.h[i].loop) { gW.h[i].loop->release(); gW.h[i].loop = nullptr; }
    }
    gW.loop = nullptr;
    if (gW.lock) {
        for (unsigned i = 0; i < kPgaMaxHeads; i++) {
            IOLockLock(gW.lock);
            IOSurface *c = gW.h[i].cur, *n = gW.h[i].next;
            gW.h[i].cur = gW.h[i].next = nullptr; gW.h[i].busy = false; gW.h[i].pipe = nullptr;
            IOLockUnlock(gW.lock);
            pgaReleaseSurface(c); pgaReleaseSurface(n);
        }
    }
    removeProperty("MetalPluginName");
    setDisplayProps(false, "none");
    kifDetach();
    IOService *pg = nullptr, *f[kPgaMaxHeads] = {}, *cand[kPgaMaxHeads] = {};
    if (fLock) {
        IOLockLock(fLock);
        pg = fPG106; fPG106 = nullptr; fOffered = false;
        for (unsigned i = 0; i < kPgaMaxHeads; i++) {
            f[i] = fFB[i]; fFB[i] = nullptr; fPipe[i] = nullptr;
            cand[i] = fFBCand[i]; fFBCand[i] = nullptr;
        }
        IOLockUnlock(fLock);
    }
    if (pg) pg->release();
    for (unsigned i = 0; i < kPgaMaxHeads; i++) {
        if (f[i]) f[i]->release();
        if (cand[i]) cand[i]->release();
    }
    IOGraphicsAccelerator2::stop(provider);
    if (gPga == this) gPga = nullptr;
}

void PG106Accel::free()
{
    if (fStamps) { fStamps->complete(); fStamps->release(); fStamps = nullptr; }
    if (fVa) { fVa->release(); fVa = nullptr; }
    if (fMetalPlugin) { fMetalPlugin->release(); fMetalPlugin = nullptr; }
    if (fLock) { IOLockFree(fLock); fLock = nullptr; }
    if (fPairLock) { IOLockFree(fPairLock); fPairLock = nullptr; }
    if (gW.lock && !gPga) { IOLockFree(gW.lock); gW.lock = nullptr; }
    IOGraphicsAccelerator2::free();
}

PGA_FWD_DEFS
