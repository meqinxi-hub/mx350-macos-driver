// SPDX-License-Identifier: GPL-3.0-only
// Based on NMIntelFB from nullmoth/nvidia-macos-driver (Copyright (c) 2026 NullMoth Systems).
// Modifications Copyright (c) 2026 meqinxi-hub (https://github.com/meqinxi-hub/mx350-macos-driver)
//   (Gen9 Comet Lake 2K HDMI GMBUS/DPLL2, Hardware Gamma LUT, 128x128 HW cursor,
//    triple-buffer RAM scanout, S3 backlight fade-in, and 0.2.3 one-shot boot guard).
//
// NMIntelFB: framebuffer for the built-in panel of laptops whose panel is wired to an Intel GPU macOS has no driver for
// (display versions 12-20: Tiger Lake, Rocket Lake, Alder Lake, Raptor Lake, Meteor Lake, Arrow Lake, Lunar Lake).
//
// Phase 1 takes over the mode the firmware already lit: it finds the pipe whose primary plane is scanning out, checks
// that the plane is linear 32-bit XRGB, and publishes that surface (through the graphics aperture, BAR2 + the plane's GGTT
// offset) as an IOFramebuffer with the panel's real size and refresh. Nothing is written to the display engine, so a
// laptop it does not understand keeps exactly the screen it had: start() fails, every reason is logged, and the firmware
// framebuffer (IONDRVFramebuffer) takes the device as before.
//
// Register layout: Linux i915/xe display headers (MIT). Plane 1 of pipe P: PLANE_CTL 0x70180 + P*0x1000, STRIDE +0x08,
// SIZE +0x10, SURF +0x1C. Transcoder T timings at 0x60000 + T*0x1000, TRANSCONF at 0x70008 + P*0x1000, PIPESRC 0x6001C.

#include <IOKit/IOLib.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/graphics/IOFramebuffer.h>
#include <IOKit/graphics/IOFramebufferShared.h>
#include <IOKit/graphics/IODisplay.h>
#include <IOKit/ndrvsupport/IOMacOSVideo.h>
#include <libkern/OSAtomic.h>
#include "nvrm_vram_abi.h"
#include "pg106_kif.h"
// intelfb-0011: NVKMS's kernel API (open-gpu-kernel-modules 610.57.04 headers, fetched by tools/intelfb/build.sh) and
// the RM-handles call NVAccel makes to its primary framebuffer (same ABI as kexts/NVRM/nvrm_gpuva_abi.h)
extern "C" {
#include "nvkms-kapi.h"
}
#include "AppleGraphicsDeviceControl_re.h"   // nullmoth's reconstructed header (kexts/NVRMAGDC), intelfb-0014
#include "nvrm-agdc-k5.h"                     // nullmoth's AGDC link/plane-scaler answers (kexts/NVRMAGDC), intelfb-0015
#define NVRM_GPUVA_ABI_VERSION 1u
#define NVRM_GPUVA_FN_HANDLES  "nvRmHandles"
struct NVRMRmHandles { unsigned int version; void *kapiDevice; unsigned int hClient, hDevice, hSubDevice; };
// intelfb-0017: the panel's scan-out pages in RAM, for NVAccel's copy engine (same layout in nmx-accel's nvrm-accel.cpp)
#define NMINTELFB_RAM_VERSION 1u
#define NMINTELFB_FN_RAM      "nmIntelFBRamPages"
#define NMINTELFB_FN_RAM_FLIP "nmIntelFBRamFlip"   // intelfb-0019: p1 = the pages NVAccel just wrote
static bool ifbHasClflushopt()
{
    static int sHas = -1;
    if (sHas < 0) {
        uint32_t a = 7, b = 0, c = 0, d = 0;
        __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
        sHas = (b & (1u << 23)) ? 1 : 0;
    }
    return sHas != 0;
}

static inline void ifbFlushRange(const void *p, size_t len)
{
    const uint8_t *b = (const uint8_t *)p;
    if (ifbHasClflushopt()) {
        for (size_t o = 0; o < len; o += 64)
            __asm__ volatile(".byte 0x66; clflush %0" : : "m"(b[o]));
    } else {
        for (size_t o = 0; o < len; o += 64)
            __asm__ volatile("clflush %0" : : "m"(b[o]));
    }
}

static volatile SInt64 gIfbFlips, gIfbFlipWaits, gIfbFlipWaitUs, gIfbFlipLate;
struct NMIntelFBRamPages { unsigned int version, pitch; const unsigned long long *pages; unsigned long long count, length; volatile void *kva; };
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <kern/thread_call.h>
#include <kern/sched_prim.h>
#include <sys/sysctl.h>

#define IFBLOG(fmt, ...) IOLog("NMIntelFB: " fmt "\n", ##__VA_ARGS__)

// nmx-intel: a trail of the steps in NVRAM ("nullmoth-intelfb-trail"), written and synced at each step, so a boot that
// freezes before the log is saved still shows the last step reached (`nvram nullmoth-intelfb-trail`). And a boot guard:
// "nullmoth-intelfb-attaching" is set while start() runs and removed when it returns; found at probe, the last start
// never returned, so this boot leaves the panel to the firmware framebuffer. To try again: sudo nvram -d
// nullmoth-intelfb-attaching
#include <IOKit/IONVRAM.h>
static IODTNVRAM *ifb_nvram()
{
    IORegistryEntry *e = IORegistryEntry::fromPath("/options", gIODTPlane);
    IODTNVRAM *n = OSDynamicCast(IODTNVRAM, e);
    if (n == nullptr && e != nullptr) e->release();
    return n;
}
static void ifb_nv_set(const char *key, const char *val)
{
    IODTNVRAM *n = ifb_nvram();
    if (!n) return;
    const OSSymbol *k = OSSymbol::withCString(key);
    if (k) {
        if (val) { if (OSData *d = OSData::withBytes(val, (unsigned)strlen(val))) { n->setProperty(k, d); d->release(); } }
        else n->removeProperty(k);
        k->release();
    }
    n->sync();
    n->release();
}
static bool ifb_nv_has(const char *key)
{
    IODTNVRAM *n = ifb_nvram();
    if (!n) return false;
    OSObject *o = n->copyProperty(key);
    bool has = o != nullptr;
    if (o) o->release();
    n->release();
    return has;
}
static char gIfbTrail[900];   // intelfb-0004: room for the first-call tokens
// Per-channel display gamma scale, 16.16 fixed point (1.0 unless WindowServer sets another value).
// CoreDisplay queries these at the login window; unanswered, it skips display calibration until unlock.
static uintptr_t gIfbGammaScale[3] = { 0x10000, 0x10000, 0x10000 };
static uintptr_t gIfbGammaScaleConn[4] = { 0x10000, 0x10000, 0x10000, 0x10000 };   // rgsc, ggsc, bgsc, gsc
static unsigned gIfbGammaSetCount, gIfbGammaGetCount, gIfbGammaTableCount;
static unsigned gIfbConnGammaSetCount, gIfbConnGammaGetCount;
static inline int ifbConnGammaIdx(IOSelect a)
{
    return a == kConnectionRedGammaScale ? 0 : (a == kConnectionGreenGammaScale ? 1 :
           (a == kConnectionBlueGammaScale ? 2 : (a == kConnectionGammaScale ? 3 : -1)));
}
// Built-in eDP physical panel size in mm (default 345x194 mm = 15.6" 16:9; override via ifb_mm_w / ifb_mm_h boot-args).
static void ifbEdpPanelMm(uint32_t *wMm, uint32_t *hMm)
{
    static uint32_t sW = 0, sH = 0;
    if (!sW) {
        uint32_t w = 345u, h = 194u;
        (void)PE_parse_boot_argn("ifb_mm_w", &w, sizeof w);
        (void)PE_parse_boot_argn("ifb_mm_h", &h, sizeof h);
        if (w < 100u || w > 2000u) w = 345u;
        if (h < 60u || h > 1500u) h = 194u;
        sW = w; sH = h;
    }
    if (wMm) *wMm = sW;
    if (hMm) *hMm = sH;
}
static void ifb_trail(const char *step)
{
    if (strlen(gIfbTrail) + strlen(step) + 2 >= sizeof(gIfbTrail)) return;
    if (gIfbTrail[0]) strlcat(gIfbTrail, " ", sizeof(gIfbTrail));
    strlcat(gIfbTrail, step, sizeof(gIfbTrail));
    IFBLOG("trail: %s", step);
    ifb_nv_set("nullmoth-intelfb-trail", gIfbTrail);
}
// intelfb-0021: true when nullmoth's boot guard has NVRM off this boot (same test as nvrm_driver_off, minus -nvoff,
// which ifb_pci_ok checks first) and no NVRM instance is attached anywhere
static bool ifb_nvrm_guard_off()
{
    IODTNVRAM *n = ifb_nvram();
    if (!n) return false;   // NVRAM not published: NVRM cannot read the guard either
    OSObject *flag = n->copyProperty("nullmoth-remove");
    OSData *d = OSDynamicCast(OSData, n->copyProperty("nullmoth-nv-starts"));
    const unsigned starts = (d && d->getLength() >= 1) ? *(const unsigned char *)d->getBytesNoCopy() : 0;
    if (d) d->release();
    n->release();
    const bool removing = flag != nullptr;
    if (flag) flag->release();
    const bool off = removing || starts >= 2;
    if (!off) return false;
    bool nvrm = false;
    if (IORegistryIterator *it = IORegistryIterator::iterateOver(gIOServicePlane, kIORegistryIterateRecursively)) {
        while (IORegistryEntry *e = it->getNextObject()) if (strcmp(e->getMetaClass()->getClassName(), "NVRM") == 0) { nvrm = true; break; }
        it->release();
    }
    IFBLOG("boot guard: nullmoth-remove %s, nullmoth-nv-starts %u, NVRM %s", removing ? "set" : "unset", starts, nvrm ? "attached" : "absent");
    return !nvrm;
}
static uint32_t ifb_knob(const char *key, uint32_t def)
{
    IODTNVRAM *n = ifb_nvram();
    if (!n) return def;
    uint32_t v = def;
    if (OSData *d = OSDynamicCast(OSData, n->copyProperty(key))) {
        char b[12] = {}; unsigned len = d->getLength() < 11 ? d->getLength() : 11;
        memcpy(b, d->getBytesNoCopy(), len);
        if (b[0] >= '0' && b[0] <= '9') { v = 0; for (unsigned i = 0; i < len && b[i] >= '0' && b[i] <= '9'; i++) v = v * 10 + (uint32_t)(b[i] - '0'); }
        d->release();
    }
    n->release();
    return v;
}

// kmutil places a kext in a kernel collection only with a _kmod_info symbol (Xcode generates it; this build does not)
#include <mach/kmod.h>
extern "C" kern_return_t _start(kmod_info_t *ki, void *d); extern "C" kern_return_t _stop(kmod_info_t *ki, void *d);
#ifdef NMINTELFB_VIRTUAL
extern "C" { KMOD_EXPLICIT_DECL(com.nullmoth.NMIntelFBVirtual, "0.1", _start, _stop) }
#else
extern "C" { KMOD_EXPLICIT_DECL(com.nullmoth.NMIntelFB, "0.1", _start, _stop) }
#endif
extern "C" kern_return_t _start(kmod_info_t *ki, void *d) { return KERN_SUCCESS; }
extern "C" kern_return_t _stop(kmod_info_t *ki, void *d)  { return KERN_SUCCESS; }

// nmx-intel (intelfb-0004): the first call of each IOFramebuffer method, and the first of each attribute, in the trail,
// so a freeze after start() shows the last call macOS made into this framebuffer
// intelfb-0006: every call (not only the first) leaves its tag in gIfbLast for the heartbeat
static const char *volatile gIfbLast = "none";
static volatile SInt32 gIfbCalls, gIfbVbl;
static char gIfbLastAttr[24];
#define IFB_ONCE(tag) do { gIfbLast = tag; OSIncrementAtomic(&gIfbCalls); static bool _ifbDone; if (!_ifbDone) { _ifbDone = true; ifb_trail(tag); } } while (0)

// intelfb-0006: heartbeat every second for three minutes after start(): "nullmoth-intelfb-beat" = ms since start, VBL
// calls, framebuffer calls and the last call made. A freeze leaves the last beat: whether VBLs still ran, and the call
// intelfb-0007: a kernel thread of its own. As a thread_call it shared the HIGH group (one thread) with the VBL timer
// and stopped when the VBL callback blocked (RTX-5: ms=21450 vbl=2). At two minutes it also disarms the boot guard.
static uint64_t gIfbT0;
static void ifb_beat(void *, wait_result_t)
{
    uint32_t nvBeat = 0;
    PE_parse_boot_argn("ifbbeatnv", &nvBeat, sizeof nvBeat);
    for (;;) {
        IOSleep(1000);
        uint64_t ns; absolutetime_to_nanoseconds(mach_absolute_time() - gIfbT0, &ns);
        if (nvBeat) {
            char b[96];
            snprintf(b, sizeof b, "ms=%llu vbl=%d calls=%d last=%s", ns / 1000000ull, (int)gIfbVbl, (int)gIfbCalls, (const char *)gIfbLast);
            ifb_nv_set("nullmoth-intelfb-beat", b);
        }
        static bool alive;
        // 0.2.3: disarm boot guard after 20s of healthy operation (was 120s, which falsely tripped on quick reboots)
        if (!alive && ns >= 20ull * 1000000000ull) {
            alive = true;
            ifb_trail("alive");
            ifb_nv_set("nullmoth-intelfb-attaching", nullptr);
            if (!nvBeat) break;
        }
        if (ns >= 180ull * 1000000000ull) break;
    }
    thread_terminate(current_thread());
}
static void ifb_attr(const char *pfx, uint32_t a)
{
    OSIncrementAtomic(&gIfbCalls);
    snprintf(gIfbLastAttr, sizeof gIfbLastAttr, "%s:%x", pfx, a);
    gIfbLast = gIfbLastAttr;
    static uint32_t seen[40]; static unsigned n;
    uint32_t key = a ^ ((uint32_t)(uint8_t)pfx[0] << 1) ^ ((uint32_t)(uint8_t)pfx[1] << 9);
    for (unsigned i = 0; i < n; i++) if (seen[i] == key) return;
    if (n < 40) seen[n++] = key; else return;
    char c[5] = { (char)(a >> 24), (char)(a >> 16), (char)(a >> 8), (char)a, 0 }, t[24];
    bool printable = true;
    for (int i = 0; i < 4; i++) if (c[i] < 0x20 || c[i] > 0x7e || c[i] == ' ') printable = false;
    if (printable) snprintf(t, sizeof t, "%s:%s", pfx, c); else snprintf(t, sizeof t, "%s:%x", pfx, a);
    ifb_trail(t);
}

namespace {
// display version by PCI device ID, from Linux include/drm/intel/pciids.h (MIT); 0 = not ours
struct Id { uint16_t id; uint8_t ver; };
const Id kIds[] = {
#include "display_ids.inc"
};

uint8_t displayVersion(uint16_t dev)
{
    for (const Id &e : kIds) if (e.id == dev) return e.ver;
    return 0;
}

constexpr uint32_t PLANE_CTL(int p)    { return 0x70180u + (uint32_t)p * 0x1000u; }
constexpr uint32_t PLANE_STRIDE(int p) { return 0x70188u + (uint32_t)p * 0x1000u; }
constexpr uint32_t PLANE_SIZE(int p)   { return 0x70190u + (uint32_t)p * 0x1000u; }
constexpr uint32_t PLANE_SURF(int p)   { return 0x7019Cu + (uint32_t)p * 0x1000u; }
constexpr uint32_t CUR_CTL(int p)      { return 0x70080u + (uint32_t)p * 0x1000u; }
constexpr uint32_t CUR_BASE(int p)     { return 0x70084u + (uint32_t)p * 0x1000u; }
constexpr uint32_t CUR_POS(int p)      { return 0x70088u + (uint32_t)p * 0x1000u; }
constexpr uint32_t TRANSCONF(int p)    { return 0x70008u + (uint32_t)p * 0x1000u; }
constexpr uint32_t HTOTAL(int t)       { return 0x60000u + (uint32_t)t * 0x1000u; }
constexpr uint32_t VTOTAL(int t)       { return 0x6000Cu + (uint32_t)t * 0x1000u; }
constexpr uint32_t HBLANK(int t)       { return 0x60004u + (uint32_t)t * 0x1000u; }
constexpr uint32_t HSYNC(int t)        { return 0x60008u + (uint32_t)t * 0x1000u; }
constexpr uint32_t VBLANK(int t)       { return 0x60010u + (uint32_t)t * 0x1000u; }
constexpr uint32_t VSYNC(int t)        { return 0x60014u + (uint32_t)t * 0x1000u; }
// one count per vblank (Linux PIPE_FRMCOUNT_G4X, 0x70040 + pipe): counting it is how the real refresh is known without
// reading the PLL and M/N values back
constexpr uint32_t FRMCOUNT(int p)     { return 0x70040u + (uint32_t)p * 0x1000u; }
constexpr uint32_t PIPE_DSL(int p)     { return 0x70000u + (uint32_t)p * 0x1000u; }

// PLANE_CTL (display 11+): enable bit 31, format bits 27:23 (8 = XRGB 8:8:8:8, Linux PLANE_CTL_FORMAT_XRGB_8888 on
// ICL+), tiling bits 12:10 (0 = linear)
constexpr uint32_t kEnable = 1u << 31;
// the two power states NVRMFB registers: off, and on + usable
IOPMPowerState kPowerStates[2] = {
    { kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
    { kIOPMPowerStateVersion1, kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
};
constexpr uint32_t kTransEdp = 0x6F000u, kEdpConf = 0x7F008u, kEdpDdiCtl = 0x6F400u;
constexpr uint32_t fmtOf(uint32_t ctl)  { return (ctl >> 23) & 0x1F; }
constexpr uint32_t tileOf(uint32_t ctl) { return (ctl >> 10) & 0x7; }
}

static volatile bool gIfbHdmiLive = false;
static IOService *gIfbNubFBs[2] = {};    // dual-head: [0]=eDP Pipe A, [1]=HDMI Pipe B
static uint8_t  gIfbHdmiEdid[256] = {};
static uint32_t gIfbHdmiEdidBlocks = 0;

class NMIntelFB : public IOFramebuffer {
    OSDeclareDefaultStructors(NMIntelFB)
    IOPCIDevice *fPCI = nullptr;
    IOMemoryMap *fMMIO = nullptr;
    IODeviceMemory *fAperture = nullptr;   // retained PCI BAR2 (GMADR) device memory object for safe withSubRange()
    IOMemoryMap *fSurfMap = nullptr;   // write-combined CPU view of the scan-out surface (NVIDIA frames land here)
    // WindowServer paces an accelerated display on its VBL interrupt: the NVIDIA display pipe completes each frame on it.
    // Without one the first frame never completed and WindowServer stalled every display (in testing, the
    // virtual panel froze the Mac). A 60 Hz timer is the VBL, as NVRMFB's fallback is.
    struct Irq { IOFBInterruptProc proc = nullptr; OSObject *target = nullptr; void *ref = nullptr; };
    Irq fVbl, fConnect;
    // intelfb-0007: the VBL runs on a kernel thread of its own, and only while IOFramebuffer has the VBL interrupt
    // enabled (setInterruptState). As a thread_call it ran in the HIGH group, which has one thread: the second VBL
    // callback blocked there (called before open() enabled it) and every HIGH thread_call in the kernel stopped behind
    // it (RTX-5: vbl=2, the heartbeat stopped at 21 s, then the Mac froze)
    uint64_t fVblNext = 0, fVblCalls = 0;
    volatile bool fStopping = false, fVblOn = false, fVblRunning = false;
    bool fOwnGroup = false;   // intelfb-0009: own IOFBDependentID, index 4 for NVAccel until open(), 0 for IOGraphics after
    // intelfb-0012: the VBL fires whenever it is registered, as NVRMFB's does (its setInterruptState is a no-op).
    // IOGraphics treats a registered VBL as enabled and never switched it on, and NVAccel's registration switched it
    // off (RTX-10 trail "is vbl-off"): vbl=0 in every test, and the accelerated display pipe got no vsync.
    bool fVblAlways = true;
    // intelfb-0011: as head 0 this panel is NVAccel's primary framebuffer, which NVAccel asks for RM handles and VRAM
    // (NVRMFB answers on a machine with an NVIDIA display; here no NVRMFB starts). An NVKMS device of our own answers.
    struct NvKmsKapiFunctionsTable *fKms = nullptr;
    struct NvKmsKapiDevice *fDev = nullptr;
    NvU64 (*fPhysForVa)(const void *) = nullptr;
    uint64_t fVramBudget = 0, fVramBytes = 0, fVramCookie = 0;
    unsigned fVramLogged = 0;
    IOLock *fVramLock = nullptr;
    NVRMVramRequest fScanRes = {};   // intelfb-0016: the VRAM block that stands for this panel's scanout
    // intelfb-0017 (stage 4a): the panel scans out of a buffer in RAM instead of stolen memory, so NVAccel's copy engine
    // can write each frame there (stolen memory is fenced from other devices). Same GGTT offset, PLANE_SURF and
    // aperture view; only the GGTT entries change. sysctl debug.nmintelfb_ram=1 / 0.
    // intelfb-0019 (stage 4b): mode 2 adds a second buffer at its own GGTT offset; NVAccel writes the one the plane is
    // not showing and asks for a flip (PLANE_SURF, latched at the next vblank), so a frame is never shown half-written.
    IOBufferMemoryDescriptor *fRam[3] = {};
    unsigned long long *fRamPages[3] = {}, *fOldPte[3] = {};
    uint32_t fRamGgtt[3] = {};
    unsigned fRamCount = 0;
    volatile int fRamMode = 0;        // 0 firmware pages, 1 one RAM buffer, 2 two RAM buffers flipped
    volatile unsigned fFront = 0;     // the buffer PLANE_SURF was last set to
    uint32_t fSurfLow = 0;            // PLANE_SURF's non-address bits, kept on every flip
    // Intel Gen9+ 128x128 ARGB8888 hardware cursor plane (CUR_CTL/CUR_BASE/CUR_POS).
    // cursorImage in setCursorImage() is NOT a pointer: it is the shared-memory cursor frame index (0/1), which Apple's
    // IOFramebuffer::convertCursorImage() passes through as (void *)(uintptr_t)frame (same as NVRMFB does). Passing it
    // to convertCursorImage() is also required during IOFramebuffer::postOpen()'s "testingCursor" probe: that call is
    // how the driver's supported descriptor gets into the IOFBCursorInfo property WindowServer reads to decide whether
    // to use the hardware cursor at all.
    IOBufferMemoryDescriptor *fCurBuf = nullptr;
    uint32_t *fCurTmp = nullptr;   // 64 KiB conversion staging for convertCursorImage()
    unsigned long long fCurPages[16] = {}, fCurOldPte[16] = {};
    uint32_t fCurGgtt = 0;
    bool fCurReady = false;
    bool fCurVisible = false;
    bool fCurPlaneOn = false;
    bool fCurDdbOk = false;
    uint32_t fCurDdbStart = 0, fCurDdbEnd = 0;
    SInt32 fCurX = 0, fCurY = 0;
    uint32_t fCurImgW = 0, fCurImgH = 0, fCurHotX = 0, fCurHotY = 0, fCurPrevH = 128;
    volatile SInt64 fCurStateCnt = 0, fCurImgCnt = 0, fCurFailCnt = 0;
    void curPtes(bool ours);
    bool curInit();
    void curFree();
    void curApplyStateToHw();
    void curApplyPlane(bool on);
    // Gen9 Pipe B HDMI mirror / extended desktop support (Comet Lake-U / SKL/KBL/CFL DDI-B/C/D + DPLL1 + GMBUS EDID)
public:
    struct HdmiTiming {
        uint32_t pclkKhz;
        uint32_t hActive, hSyncStart, hSyncEnd, hTotal;
        uint32_t vActive, vSyncStart, vSyncEnd, vTotal;
        bool hSyncPos, vSyncPos;
    };
private:
    int fHeadIdx = 0;             // 0 = built-in eDP (Pipe A), 1 = external HDMI (Pipe B)
    bool fIsHdmi = false;         // true for the second NMIntelFB instance driving Pipe B independently
    int fHdmiPipe = 1;            // Pipe B (0=A, 1=B, 2=C)
    int fHdmiPort = -1;
    int fHdmiDpll = 1;           // 1=DDI-B, 2=DDI-C, 3=DDI-D
    int fHdmiGmbusPin = -1;       // GMBUS pin pair that responded to EDID
    bool fHdmiOn = false;
    bool fHdmiEdidValid = false;
    bool fHdmiDdbSplit = false;
    volatile bool fHdmiPollRunning = false;
    uint8_t fHdmiEdid[128] = {};
    char fHdmiName[16] = {};
    uint32_t fHdmiEdidW = 0, fHdmiEdidH = 0, fHdmiEdidPclkKhz = 0;
    HdmiTiming fHdmiTim = {};
    uint32_t fSavedPipeADdb = 0, fSavedPipeACurDdb = 0;
    uint32_t fSavedPipeAWm[8] = {}, fSavedPipeAWmTrans = 0;
    uint32_t fSavedCurDdbStart = 0, fSavedCurDdbEnd = 0;
    char fHdmiLastErr[96] = "not probed";
    bool hdmiPowerWell(int port, bool on);
    bool hdmiGmbusReadEdid(int pin, uint8_t out[128]);
    bool hdmiProbePort(int *outPort, int *outPin, HdmiTiming *outTim);
    bool hdmiCalcWrpll(uint32_t pclkKhz, uint32_t *cfgcr1, uint32_t *cfgcr2) const;
    bool hdmiProgramDpll1(int port, uint32_t pclkKhz);
    void hdmiDisableDpll1(int port);
    void hdmiSplitDdb(bool split);
    void hdmiWriteAviInfoframe(const HdmiTiming &t);
    void hdmiCurSync();
    void ramPtes(unsigned b, bool ours);
    int ramMap(unsigned b);
    bool flipLatched(unsigned wantUs);
    void wr(uint32_t off, uint32_t v) { *(volatile uint32_t *)(fRegs + off) = v; }
    class NMIntelFBBacklight *fBacklight = nullptr;   // intelfb-0020: the panel's brightness control
    uint32_t fSavedBlcCtl = 0;
    uint32_t fSavedBlcFreq = 0;
    uint32_t fSavedBlcDuty = 0;
    bool     fBlcAsleep = false;
    bool     fHdmiWasOnSleep = false;
    IODisplayModeID fCurMode = 1;
    void publishBacklight();
    void blSetDisplayPower(bool on) {
        if (!fRegs) return;
        uint32_t ctl = rd(kBlcCtl), f = rd(kBlcFreq);
        if (!on) {
            if (f && (ctl & (1u << 31))) {
                const uint32_t offDuty = (ctl & (1u << 29)) ? f : 0u;
                if (!fBlcAsleep) {
                    fSavedBlcCtl  = ctl;
                    fSavedBlcFreq = f;
                    fSavedBlcDuty = rd(kBlcDuty);
                    fBlcAsleep = true;
                }
                wr(kBlcDuty, offDuty);
                (void)rd(kBlcDuty);
            }
        } else if (fBlcAsleep) {
            fBlcAsleep = false;
            // S3 wake: if firmware reset PWM registers, restore FREQ and CTL first
            if ((!f || !(ctl & (1u << 31))) && fSavedBlcFreq && (fSavedBlcCtl & (1u << 31))) {
                wr(kBlcFreq, fSavedBlcFreq);
                wr(kBlcCtl,  fSavedBlcCtl);
                (void)rd(kBlcCtl);
                ctl = rd(kBlcCtl);
                f   = rd(kBlcFreq);
            }
            if (!f || !(ctl & (1u << 31))) return;
            const uint32_t offDuty = (ctl & (1u << 29)) ? f : 0u;
            const uint32_t targetDuty = (fSavedBlcDuty <= f && fSavedBlcDuty != offDuty)
                ? fSavedBlcDuty
                : ((ctl & (1u << 29)) ? (f / 4u) : ((f * 3u) / 4u));
            // Smooth 10-step (~40 ms) fade-in to avoid blinding post-S3 flash
            const uint32_t curDuty = rd(kBlcDuty);
            if (curDuty == offDuty || curDuty != targetDuty) {
                for (uint32_t step = 1; step <= 10; step++) {
                    uint32_t d;
                    if (targetDuty >= offDuty) d = offDuty + ((targetDuty - offDuty) * step) / 10u;
                    else                       d = offDuty - ((offDuty - targetDuty) * step) / 10u;
                    wr(kBlcDuty, d);
                    (void)rd(kBlcDuty);
                    IODelay(4000);
                }
            }
        }
    }
public:
    // intelfb-0020: BXT_BLC_PWM_CTL1/FREQ1/DUTY1 (0xC8250/54/58), the PWM the firmware left driving the panel (RTX-22)
    static constexpr uint32_t kBlcCtl = 0xC8250, kBlcFreq = 0xC8254, kBlcDuty = 0xC8258;
    int backlightPercent() {
        const uint32_t f = rd(kBlcFreq), d = rd(kBlcDuty);
        if (!f) return -1;
        const uint32_t on = (rd(kBlcCtl) & (1u << 29)) ? f - d : d;   // bit 29: inverted polarity
        return (int)(((uint64_t)on * 100 + f / 2) / f);
    }
    bool setBacklightPercent(unsigned pct) {
        const uint32_t f = rd(kBlcFreq);
        if (!f || !(rd(kBlcCtl) & (1u << 31))) return false;   // PWM off (after S3): nothing to drive
        const uint32_t on = (uint32_t)(((uint64_t)f * pct + 50) / 100);
        wr(kBlcDuty, (rd(kBlcCtl) & (1u << 29)) ? f - on : on);
        return true;
    }
    IOReturn getAppleSense(IOIndex connectIndex, UInt32 *senseType, UInt32 *primary, UInt32 *extended, UInt32 *displayType) override;
    int ramSet(int mode);
    int hdmiSet(int mode);
    bool hdmiEnabled() const { return fHdmiOn; }
    void hdmiInfoInto(char *b, size_t n);
    void hdmiNotifyHead1(bool connected);
    void hdmiStartHotplugPoll();
    static void hdmiHotplugThread(void *p0, wait_result_t);
    bool curPlaneEnabled() const { return fCurPlaneOn; }
    void setCurPlane(bool on) { curApplyPlane(on); }
    void curRegsInto(char *b, size_t n) {
        if (!fRegs || fPipe < 0) { snprintf(b, n, "no registers"); return; }
        const uint32_t pb = 0x7027Cu + (uint32_t)fPipe * 0x1000u;
        const uint32_t wb = 0x70140u + (uint32_t)fPipe * 0x1000u;
        const uint32_t *cp = fCurBuf ? (const uint32_t *)fCurBuf->getBytesNoCopy() : nullptr;
        unsigned nz = 0;
        if (cp) for (unsigned i = 0; i < 16384; i++) if (cp[i]) nz++;
        snprintf(b, n, "ready %d plane %d ddbok %d ddb %u..%u img %ux%u hot %u,%u vis %d at %d,%d pcfg %08x curcfg %08x wm0 %08x wmt %08x ctl %08x pos %08x base %08x live %08x pixnz %u p0 %08x p1 %08x",
                 fCurReady ? 1 : 0, fCurPlaneOn ? 1 : 0, fCurDdbOk ? 1 : 0, fCurDdbStart, fCurDdbEnd,
                 fCurImgW, fCurImgH, fCurHotX, fCurHotY, fCurVisible ? 1 : 0, (int)fCurX, (int)fCurY,
                 rd(pb), rd(wb + 0x3Cu), rd(wb), rd(wb + 0x28u), rd(CUR_CTL(fPipe)), rd(CUR_POS(fPipe)),
                 rd(CUR_BASE(fPipe)), rd(0x700ACu + (uint32_t)fPipe * 0x1000u), nz, cp ? cp[0] : 0, cp ? cp[1] : 0);
        size_t l = strlen(b);
        const StdFBShmem_t *sh = (const StdFBShmem_t *)priv;
        if (l < n) {
            if (sh) {
                const unsigned f = sh->frame & 3;
                snprintf(b + l, n - l, " | cnt s=%lld i=%lld f=%lld | sh cap %u act %u show %d obsc %d shld %u shflag %d frame %u sz %ux%u hot %u,%u",
                         (long long)fCurStateCnt, (long long)fCurImgCnt, (long long)fCurFailCnt,
                         (unsigned)sh->hardwareCursorCapable, (unsigned)sh->hardwareCursorActive,
                         (int)sh->cursorShow, (int)sh->cursorObscured, (unsigned)sh->hardwareCursorShields,
                         (int)sh->shieldFlag, (unsigned)sh->frame,
                         (unsigned)sh->cursorSize[f].width, (unsigned)sh->cursorSize[f].height,
                         (unsigned)sh->hotSpot[f].x, (unsigned)sh->hotSpot[f].y);
            } else snprintf(b + l, n - l, " | sh NULL");
        }
    }
    // intelfb-0018: the display registers that say whether the panel is lit (pipe, plane, panel power, PWM backlight,
    // first scan-out PTE): logged at sleep and wake, and read on demand through sysctl debug.nmintelfb_regs
    void regsInto(char *b, size_t n) {
        if (!fRegs || fPipe < 0) { snprintf(b, n, "no registers"); return; }
        unsigned pxnz = 0;
        if (fRamMode > 0 && fFront < (unsigned)fRamMode && fRam[fFront]) {
            const uint32_t *px = (const uint32_t *)fRam[fFront]->getBytesNoCopy();
            const size_t totalPx = (size_t)fRam[fFront]->getLength() / 4u;
            if (px && totalPx >= 64u) {
                const size_t step = totalPx / 64u;
                for (unsigned i = 0; i < 64u; i++) {
                    if ((px[i * step] & 0x00FFFFFFu) != 0u) pxnz++;
                }
            }
        }
        snprintf(b, n, "edp %08x edpddi %08x ddiA %08x c1 %08x c2 %08x frmA %u plane %08x surf %08x pp %08x/%08x blc %08x/%08x/%08x pxnz %u/64",
                 rd(kEdpConf), rd(kEdpDdiCtl), rd(0x64000u), rd(0x6C058u), rd(0x6C05Cu), rd(FRMCOUNT(fPipe)),
                 rd(PLANE_CTL(fPipe)), rd(PLANE_SURF(fPipe)), rd(0xC7200), rd(0xC7204),
                 rd(0xC8250), rd(0xC8254), rd(0xC8258), pxnz);
    }
private:
    void kapiInit();
    void kapiFree();
    IOReturn vramGrant(NVRMVramRequest *r);
    IOReturn vramRelease(NVRMVramRequest *r);
    static void vblThread(void *p0, wait_result_t) {
        NMIntelFB *me = (NMIntelFB *)p0;
        uint64_t period; nanoseconds_to_absolutetime(me->fFrameNs, &period);
        uint64_t step250us; nanoseconds_to_absolutetime(250000ull, &step250us);
        uint64_t idle100ms; nanoseconds_to_absolutetime(100000000ull, &idle100ms);
        uint64_t next = mach_absolute_time() + period;
        while (!me->fStopping) {
            // 0.2.6: Park unplugged HDMI VBL thread at 10 Hz instead of spinning 10x200us/frame on frozen FRMCOUNT
            if (me->fIsHdmi && !gIfbHdmiLive) {
                assert_wait_deadline((event_t)&me->fVblNext, THREAD_INTERRUPTIBLE, mach_absolute_time() + idle100ms);
                thread_block(THREAD_CONTINUE_NULL);
                next = mach_absolute_time() + period;
                continue;
            }
            bool hwLocked = false;
#ifndef NMINTELFB_VIRTUAL
            if (me->fVblOn && me->fRegs && me->fPipe >= 0 && me->fVT > me->fHeight && me->fHeight > 0) {
                const uint32_t dsl = me->rd(PIPE_DSL(me->fPipe)) & 0x1FFFu;
                const uint32_t fc0 = me->rd(FRMCOUNT(me->fPipe));
                if (dsl < me->fVT) {
                    hwLocked = true;
                    const uint32_t linesToVbl = (dsl < me->fHeight)
                        ? (me->fHeight - dsl)
                        : ((me->fVT - dsl) + me->fHeight);
                    uint64_t waitNs = (me->fFrameNs * (uint64_t)linesToVbl) / (uint64_t)me->fVT;
                    if (waitNs > 250000ull) {
                        uint64_t sleepAbs;
                        nanoseconds_to_absolutetime(waitNs - 250000ull, &sleepAbs);
                        assert_wait_deadline((event_t)&me->fVblNext, THREAD_INTERRUPTIBLE, mach_absolute_time() + sleepAbs);
                        thread_block(THREAD_CONTINUE_NULL);
                        if (me->fStopping) break;
                    }
                    // 0.2.6: Align to hardware FRMCOUNT tick with tightened 4x250us cap (max ~1 ms, fewer wakeups/frame)
                    for (unsigned tries = 0; tries < 4 && !me->fStopping; tries++) {
                        if (me->rd(FRMCOUNT(me->fPipe)) != fc0) break;
                        const uint32_t curDsl = me->rd(PIPE_DSL(me->fPipe)) & 0x1FFFu;
                        if (curDsl >= me->fHeight && curDsl < me->fVT && dsl < me->fHeight) break;
                        assert_wait_deadline((event_t)&me->fVblNext, THREAD_INTERRUPTIBLE, mach_absolute_time() + step250us);
                        thread_block(THREAD_CONTINUE_NULL);
                    }
                }
            }
#endif
            if (!hwLocked) {
                assert_wait_deadline((event_t)&me->fVblNext, THREAD_INTERRUPTIBLE, next);
                thread_block(THREAD_CONTINUE_NULL);
            }
            if (me->fStopping) break;
            if (me->fVblOn) {
                IOFBInterruptProc proc = __atomic_load_n(&me->fVbl.proc, __ATOMIC_ACQUIRE);
                if (proc) {
                    OSIncrementAtomic(&gIfbVbl);
                    static bool _v1; if (!_v1) { _v1 = true; ifb_trail("vbl1"); }
                    proc(me->fVbl.target, me->fVbl.ref); me->fVblCalls++;
                }
            }
            uint64_t now = mach_absolute_time();
            next += period; if (next <= now) next = now + period;
        }
        me->fVblRunning = false;
        thread_terminate(current_thread());
    }
    void armVbl() {
        thread_t t = nullptr;
        fVblRunning = true;
        if (kernel_thread_start(vblThread, this, &t) == KERN_SUCCESS) thread_deallocate(t); else fVblRunning = false;
        IFBLOG("vbl thread %s", fVblRunning ? "started (runs while the VBL interrupt is enabled)" : "FAILED");
    }
#ifdef NMINTELFB_VIRTUAL
    IOBufferMemoryDescriptor *fVBuf = nullptr;
    IOTimerEventSource *fTimer = nullptr;
    unsigned fSamples = 0;
    // 64 pixels across the buffer: how many are non-black and how many differ from the first, published in the registry
public:
    // 64 pixels across the buffer, read on demand through sysctl debug.nmintelfb_sample (the registry property the
    // timer set never showed up)
    void sampleInto(char *b, size_t n) {
        if (!fSurfMap) { snprintf(b, n, "no surface"); return; }
        const volatile uint32_t *px = (const volatile uint32_t *)fSurfMap->getVirtualAddress();
        unsigned nz = 0, varied = 0; uint32_t first = px[0] & 0xFFFFFF;
        for (unsigned i = 0; i < 8; i++) for (unsigned j = 0; j < 8; j++) {
            uint32_t v = px[(fHeight * (2 * i + 1) / 16) * (fRowBytes / 4) + fWidth * (2 * j + 1) / 16] & 0xFFFFFF;
            if (v) nz++; if (v != first) varied++; }
        snprintf(b, n, "sample %u: nonzero %u/64 varied %u/64 first 0x%06x", ++fSamples, nz, varied, first);
    }
    void sample() { char b[96]; sampleInto(b, sizeof b); setProperty("NMIntelFBSample", b); }
private:
#endif   // write-combined CPU view of the scan-out surface (NVIDIA frames land here)
    volatile uint8_t *fRegs = nullptr;
    IOPhysicalAddress fApertureBase = 0;
    IOPhysicalLength fApertureLen = 0;
    uint32_t fWidth = 0, fHeight = 0, fRowBytes = 0, fSurf = 0, fRefresh16 = 60 << 16;
    uint64_t fFrameNs = 16666667ull;   // vblank period; measured from the pipe's frame counter on real hardware
    // transcoder timing (active, total, sync start/end) for getTimingInfoForDisplayMode
    uint32_t fHT = 0, fVT = 0, fHSS = 0, fHSE = 0, fVSS = 0, fVSE = 0;
    uint64_t fPclk = 0;
    int fPipe = -1;
    uint8_t fVer = 0;

    uint32_t rd(uint32_t off) const { return *(volatile uint32_t *)(fRegs + off); }
    bool edpFeedsPipe(int p) const {
        if (fVer >= 12) return false;
        uint32_t c = rd(kEdpDdiCtl);
        if (!(c & (1u << 31))) return false;
        uint32_t in = (c >> 12) & 7;
        return in == 0 ? p == 0 : (in >= 4 && in <= 6 && (int)(in - 4) == p);
    }
    bool isXrgb8888(uint32_t ctl) const {
        return fVer >= 11 ? ((ctl >> 23) & 0x1F) == 8 : ((ctl >> 24) & 0xF) == 4;
    }
    bool adoptFirmwareMode();

public:
    IOService *probe(IOService *provider, SInt32 *score) override;
    bool start(IOService *provider) override;
    bool startReal(IOService *provider);
    void stop(IOService *provider) override;

    IOReturn enableController() override { IFB_ONCE("ec"); return kIOReturnSuccess; }
    // intelfb-0009: IOGraphics reads IOFBDependentIndex only in open() (controller->fFbs[index] = this) and walks fFbs[]
    // from 0 up to the first NULL; kIOFBWSStartAttribute dereferences fFbs[0]. Alone in its group at index 4, fFbs[0] is
    // NULL (the RTX-2..7 freezes). NVAccel took its head number from the same property at publish time, which is over by
    // now, so the panel becomes index 0 of its own controller here.
    IOReturn open() override {
        if (fOwnGroup && !fIsHdmi) { setProperty("IOFBDependentIndex", 0ull, 32); IFB_ONCE("open-idx0"); }
        return IOFramebuffer::open();
    }
    bool isConsoleDevice() override { IFB_ONCE("con"); return !fIsHdmi; }
    IODeviceMemory *getApertureRange(IOPixelAperture aperture) override;
    const char *getPixelFormats() override { return IO32BitDirectPixels "\0"; }
    bool hasHiDpiMode() const { return fWidth >= 1920u && fHeight >= 1080u; }
    IOItemCount getDisplayModeCount() override { IFB_ONCE("dmc"); return hasHiDpiMode() ? 2 : 1; }
    IOReturn getDisplayModes(IODisplayModeID *modes) override {
        IFB_ONCE("dms");
        if (!modes) return kIOReturnBadArgument;
        modes[0] = 1;
        if (hasHiDpiMode()) modes[1] = 2;
        return kIOReturnSuccess;
    }
    IOReturn getInformationForDisplayMode(IODisplayModeID mode, IODisplayModeInformation *info) override;
    UInt64 getPixelFormatsForDisplayMode(IODisplayModeID, IOIndex) override { return 0; }
    IOReturn getPixelInformation(IODisplayModeID mode, IOIndex depth, IOPixelAperture aperture, IOPixelInformation *pi) override;
    IOReturn getCurrentDisplayMode(IODisplayModeID *mode, IOIndex *depth) override {
        IFB_ONCE("cdm");
        if (!mode || !depth) return kIOReturnBadArgument;
        if (fCurMode == 1 && hasHiDpiMode() && PE_parse_boot_argn("ifb_hidpi", nullptr, 0)) fCurMode = 2;
        *mode = (fCurMode == 2 && hasHiDpiMode()) ? 2 : 1;
        *depth = 0;
        return kIOReturnSuccess;
    }
    IOReturn getStartupDisplayMode(IODisplayModeID *mode, IOIndex *depth) override { IFB_ONCE("sdm"); return getCurrentDisplayMode(mode, depth); }
    // WindowServer showed the panel at 0.00 Hz without this (virtual panel)
    IOReturn getTimingInfoForDisplayMode(IODisplayModeID mode, IOTimingInformation *info) override {
        IFB_ONCE("tim");
        if ((mode != 1 && !(mode == 2 && hasHiDpiMode())) || !info) return kIOReturnUnsupportedMode;
        bzero(info, sizeof(*info));
        info->appleTimingID = kIOTimingIDInvalid;
        if (!fPclk || fHT <= fWidth || fVT <= fHeight) return kIOReturnSuccess;
        IODetailedTimingInformationV2 &d = info->detailedInfo.v2;
        d.pixelClock = d.minPixelClock = d.maxPixelClock = fPclk;
        d.horizontalActive = fWidth; d.horizontalBlanking = fHT - fWidth;
        d.horizontalSyncOffset = fHSS > fWidth ? fHSS - fWidth : 0; d.horizontalSyncPulseWidth = fHSE > fHSS ? fHSE - fHSS : 0;
        d.verticalActive = fHeight; d.verticalBlanking = fVT - fHeight;
        d.verticalSyncOffset = fVSS > fHeight ? fVSS - fHeight : 0; d.verticalSyncPulseWidth = fVSE > fVSS ? fVSE - fVSS : 0;
        info->flags = kIODetailedTimingValid;
        return kIOReturnSuccess;
    }
    IOReturn setDisplayMode(IODisplayModeID mode, IOIndex depth) override {
        IFB_ONCE("setdm");
        if (depth != 0 || (mode != 1 && !(mode == 2 && hasHiDpiMode()))) return kIOReturnUnsupported;
        fCurMode = mode;
        return kIOReturnSuccess;
    }
    void buildEdpEdid(UInt8 edid[128]) const {
        bzero(edid, 128);
        edid[0] = 0x00; edid[1] = 0xFF; edid[2] = 0xFF; edid[3] = 0xFF;
        edid[4] = 0xFF; edid[5] = 0xFF; edid[6] = 0xFF; edid[7] = 0x00;
        // Manufacturer "NMI" (N=14, M=13, I=9 -> 0x39A9)
        edid[8] = 0x39; edid[9] = 0xA9;
        edid[10] = 0x10; edid[11] = 0x01; // Product ID 0x0110
        edid[12] = 0x01; edid[16] = 0x01; edid[17] = 36; // 2026
        edid[18] = 0x01; edid[19] = 0x03; // EDID 1.3
        uint32_t mmW = 345u, mmH = 194u;
        ifbEdpPanelMm(&mmW, &mmH);
        edid[20] = 0x80; // Digital input
        edid[21] = (UInt8)((mmW + 5u) / 10u); edid[22] = (UInt8)((mmH + 5u) / 10u); // physical size (cm)
        edid[23] = 120; // gamma 2.2
        edid[24] = 0x0A; // RGB + preferred timing mode
        // Standard sRGB chromaticity
        edid[25] = 0xEE; edid[26] = 0x91; edid[27] = 0xA3; edid[28] = 0x54;
        edid[29] = 0x4C; edid[30] = 0x99; edid[31] = 0x26; edid[32] = 0x0F;
        edid[33] = 0x50; edid[34] = 0x54;
        // Detailed Timing Descriptor #1 (bytes 54..71)
        const uint32_t hAct = fWidth ? fWidth : 1920u;
        const uint32_t vAct = fHeight ? fHeight : 1080u;
        const uint32_t hBlk = (fHT > hAct) ? (fHT - hAct) : 160u;
        const uint32_t vBlk = (fVT > vAct) ? (fVT - vAct) : 45u;
        const uint32_t hSo  = (fHSS > hAct) ? (fHSS - hAct) : 48u;
        const uint32_t hSw  = (fHSE > fHSS) ? (fHSE - fHSS) : 32u;
        const uint32_t vSo  = (fVSS > vAct) ? (fVSS - vAct) : 3u;
        const uint32_t vSw  = (fVSE > fVSS) ? (fVSE - fVSS) : 6u;
        uint32_t pclk10k = (uint32_t)(fPclk / 10000ull);
        if (!pclk10k) pclk10k = (uint32_t)(((uint64_t)(hAct + hBlk) * (vAct + vBlk) * 60ull) / 10000ull);
        if (pclk10k > 0xFFFFu) pclk10k = 0xFFFFu;
        UInt8 *d = edid + 54;
        d[0] = (UInt8)(pclk10k & 0xFFu); d[1] = (UInt8)((pclk10k >> 8) & 0xFFu);
        d[2] = (UInt8)(hAct & 0xFFu); d[3] = (UInt8)(hBlk & 0xFFu);
        d[4] = (UInt8)(((hAct >> 4) & 0xF0u) | ((hBlk >> 8) & 0x0Fu));
        d[5] = (UInt8)(vAct & 0xFFu); d[6] = (UInt8)(vBlk & 0xFFu);
        d[7] = (UInt8)(((vAct >> 4) & 0xF0u) | ((vBlk >> 8) & 0x0Fu));
        d[8] = (UInt8)(hSo & 0xFFu); d[9] = (UInt8)(hSw & 0xFFu);
        d[10] = (UInt8)(((vSo & 0x0Fu) << 4) | (vSw & 0x0Fu));
        d[11] = (UInt8)((((hSo >> 8) & 3u) << 6) | (((hSw >> 8) & 3u) << 4) | (((vSo >> 4) & 3u) << 2) | ((vSw >> 4) & 3u));
        d[12] = (UInt8)(mmW & 0xFFu); d[13] = (UInt8)(mmH & 0xFFu);
        d[14] = (UInt8)(((mmW >> 4) & 0xF0u) | ((mmH >> 8) & 0x0Fu));
        d[17] = 0x18; // digital separate sync
        // Monitor Name Descriptor (bytes 72..89)
        static const char kName[13] = "Built-in eDP";
        edid[75] = 0xFC;
        memcpy(edid + 77, kName, 12); edid[89] = 0x0A;
        // Checksum
        uint32_t sum = 0;
        for (int i = 0; i < 127; i++) sum += edid[i];
        edid[127] = (UInt8)((256u - (sum & 0xFFu)) & 0xFFu);
    }
    bool hasDDCConnect(IOIndex connectIndex) override {
        if (connectIndex != 0) return false;
        if (fIsHdmi) return gIfbHdmiLive && gIfbHdmiEdidBlocks > 0;
        return fWidth > 0 && fHeight > 0;
    }
    IOReturn getDDCBlock(IOIndex connectIndex, UInt32 blockNumber, IOSelect blockType, IOOptionBits options, UInt8 *data, IOByteCount *length) override {
        (void)blockType; (void)options;
        if (connectIndex != 0 || !data || !length) return kIOReturnBadArgument;
        if (fIsHdmi) {
            if (!gIfbHdmiLive || gIfbHdmiEdidBlocks == 0) return kIOReturnUnsupported;
            if (blockNumber < 1 || blockNumber > gIfbHdmiEdidBlocks) return kIOReturnBadArgument;
            const IOByteCount copyLen = (*length < 128u) ? *length : 128u;
            memcpy(data, gIfbHdmiEdid + (blockNumber - 1u) * 128u, copyLen);
            *length = copyLen;
            return kIOReturnSuccess;
        }
        if (blockNumber != 1 || fWidth == 0 || fHeight == 0) return kIOReturnBadArgument;
        UInt8 edid[128];
        buildEdpEdid(edid);
        const IOByteCount copyLen = (*length < 128u) ? *length : 128u;
        memcpy(data, edid, copyLen);
        *length = copyLen;
        return kIOReturnSuccess;
    }
    IOItemCount getConnectionCount() override { IFB_ONCE("cc"); return 1; }
    IOReturn callPlatformFunction(const OSSymbol *fn, bool wait, void *p1, void *p2, void *p3, void *p4) override;
    IOReturn registerForInterruptType(IOSelect type, IOFBInterruptProc proc, OSObject *target, void *ref, void **iref) override {
        ifb_attr("ri", (uint32_t)type);
        if (type == kIOFBVBLInterruptType) { fVbl = { proc, target, ref }; __atomic_thread_fence(__ATOMIC_RELEASE); fVblOn = fVblOn || fVblAlways; if (iref) *iref = &fVbl; return kIOReturnSuccess; }
        if (type == kIOFBConnectInterruptType) { fConnect = { proc, target, ref }; if (iref) *iref = &fConnect; return kIOReturnSuccess; }
        return kIOReturnUnsupported;
    }
    IOReturn unregisterInterrupt(void *ref) override {
        if (ref == &fVbl) {
            fVblOn = false;
            __atomic_store_n(&fVbl.proc, (IOFBInterruptProc)nullptr, __ATOMIC_RELEASE);
            fVbl.target = nullptr; fVbl.ref = nullptr;
        } else if (ref == &fConnect) {
            __atomic_store_n(&fConnect.proc, (IOFBInterruptProc)nullptr, __ATOMIC_RELEASE);
            fConnect.target = nullptr; fConnect.ref = nullptr;
        }
        return kIOReturnSuccess;
    }
    IOReturn setInterruptState(void *ref, UInt32 state) override {
        IFB_ONCE("is");
        if (ref == &fVbl) { fVblOn = fVblAlways || state != 0; static int n; if (n++ < 4) ifb_trail(state ? "vbl-on" : "vbl-off"); }
        return kIOReturnSuccess;
    }
    IOReturn applyGen9Gamma(UInt32 channelCount, UInt32 dataCount, UInt32 dataWidth, void *data) {
        if (!fRegs || !data || dataCount == 0 || (channelCount != 1 && channelCount != 3)) return kIOReturnSuccess;
        if (fIsHdmi && !gIfbHdmiLive) return kIOReturnSuccess;
        const uint32_t palBase = 0x4A000u + (uint32_t)fPipe * 0x800u;
        auto sample8 = [&](UInt32 ch, UInt32 idx) -> uint32_t {
            const UInt32 srcIdx = (dataCount == 256u) ? idx : ((idx * (dataCount - 1u)) / 255u);
            const UInt32 off = (channelCount == 3u ? ch * dataCount : 0u) + srcIdx;
            if (dataWidth <= 8u)  return ((const uint8_t *)data)[off];
            if (dataWidth <= 16u) return ((const uint16_t *)data)[off] >> (dataWidth - 8u);
            return ((const uint32_t *)data)[off] >> (dataWidth - 8u);
        };
        const unsigned gt = gIfbGammaTableCount++;
        if (gt < 16) IFBLOG("gamma-table #%u: ch=%u n=%u w=%u r=[%u %u %u] gmid=%u bmid=%u pipe=%u hdmi=%u",
                            gt + 1, channelCount, dataCount, dataWidth, sample8(0, 0), sample8(0, dataCount / 2), sample8(0, dataCount - 1),
                            sample8(1, dataCount / 2), sample8(2, dataCount / 2), fPipe, fIsHdmi ? 1u : 0u);
        for (UInt32 i = 0; i < 256u; i++) {
            uint32_t r = sample8(0, i) & 0xffu;
            uint32_t g = sample8(1, i) & 0xffu;
            uint32_t b = sample8(2, i) & 0xffu;
            wr(palBase + i * 4u, (r << 16) | (g << 8) | b);
        }
        return kIOReturnSuccess;
    }
    IOReturn setGammaTable(UInt32 ch, UInt32 cnt, UInt32 width, void *data) override { IFB_ONCE("gam"); return applyGen9Gamma(ch, cnt, width, data); }
    IOReturn setGammaTable(UInt32 ch, UInt32 cnt, UInt32 width, void *data, bool) override { IFB_ONCE("gam2"); return applyGen9Gamma(ch, cnt, width, data); }
    IOReturn setCLUTWithEntries(IOColorEntry *, UInt32, UInt32, IOOptionBits) override { IFB_ONCE("clut"); return kIOReturnSuccess; }
    IOReturn setApertureEnable(IOPixelAperture, IOOptionBits) override { IFB_ONCE("ape"); return kIOReturnSuccess; }
    IOReturn setStartupDisplayMode(IODisplayModeID, IOIndex) override { return kIOReturnSuccess; }
    // Power and connection handling copied from NVRMFB, which shares this controller (same IOFBDependentID). Left to
    // IOFramebuffer's base class, a power change queues on the shared controller thread and waits for an acknowledge
    // (IOFramebuffer::setPowerState returns a 45 s timeout, checkPowerWork -> setAttribute(kIOPowerStateAttribute));
    // NVRMFB acknowledges at once and answers the power attributes itself. With NMIntelFB under NVRM the
    // first WindowServer restart froze every display.
    IOReturn setPowerState(unsigned long ordinal, IOService *) override {
        if (fIsHdmi) {
            for (unsigned b = 0; ordinal && b < (unsigned)fRamMode; b++) ramPtes(b, true);
            if (ordinal && fCurReady) { curPtes(true); if (fCurPlaneOn) curApplyPlane(true); else setCursorState(fCurX, fCurY, fCurVisible); }
            handleEvent(ordinal ? kIOFBNotifyDidPowerOn : kIOFBNotifyWillPowerOff);
            return kIOPMAckImplied;
        }
        ifb_trail(ordinal ? "sp1" : "sp0");
        { char r[200]; regsInto(r, sizeof r); IFBLOG("power %lu: %s", ordinal, r); }
        if (!ordinal) {
            fHdmiWasOnSleep = fHdmiOn;
            blSetDisplayPower(false);
            if (fHdmiOn) hdmiSet(0);
        }
        for (unsigned b = 0; ordinal && b < (unsigned)fRamMode; b++) ramPtes(b, true);   // intelfb-0017: in case the GGTT was rewritten while asleep
        if (ordinal && fRegs) {
            const uint32_t surf = (fRamMode > 0 && fFront < (unsigned)fRamMode) ? fRamGgtt[fFront] : fSurf;
            wr(PLANE_SURF(fPipe), surf | fSurfLow);
            (void)rd(PLANE_SURF(fPipe));
        }
        if (ordinal && fCurReady) { curPtes(true); if (fCurPlaneOn) curApplyPlane(true); else setCursorState(fCurX, fCurY, fCurVisible); }
        if (ordinal) {
            blSetDisplayPower(true);
            if (fHdmiWasOnSleep) {
                fHdmiWasOnSleep = false;
                if (hdmiSet(1) > 0 && fHdmiOn) {
                    if (NMIntelFB *h1 = OSDynamicCast(NMIntelFB, gIfbNubFBs[1])) h1->hdmiNotifyHead1(true);
                }
            }
        }
        handleEvent(ordinal ? kIOFBNotifyDidPowerOn : kIOFBNotifyWillPowerOff);
        ifb_trail("sp-done");
        return kIOPMAckImplied;
    }
    IOReturn setAttribute(IOSelect attribute, uintptr_t value) override {
        ifb_attr("sa", (uint32_t)attribute);
        if (attribute == kIOFBRedGammaScaleAttribute || attribute == kIOFBGreenGammaScaleAttribute || attribute == kIOFBBlueGammaScaleAttribute) {
            const unsigned c = attribute == kIOFBRedGammaScaleAttribute ? 0 : (attribute == kIOFBGreenGammaScaleAttribute ? 1 : 2);
            gIfbGammaScale[c] = value;
            if (gIfbGammaSetCount++ < 12) IFBLOG("gamma-scale set %c = 0x%lx (#%u)", "rgb"[c], (unsigned long)value, gIfbGammaSetCount);
            return kIOReturnSuccess;
        }
        if (attribute == kIOWindowServerActiveAttribute) {
            static unsigned nwsa; if (nwsa++ < 16) IFBLOG("wsa: set value 0x%lx (#%u)", (unsigned long)value, nwsa);
            return kIOReturnSuccess;
        }
        if (attribute == kIOPowerAttribute) {
            if (value) { IOReturn r = IOFramebuffer::setAttribute(attribute, value); if (!fIsHdmi) blSetDisplayPower(true); handleEvent(kIOFBNotifyDidPowerOn);
                         return r == kIOReturnUnsupported ? kIOReturnSuccess : r; }
            if (!fIsHdmi) blSetDisplayPower(false);
            handleEvent(kIOFBNotifyWillPowerOff);
            IOReturn r = IOFramebuffer::setAttribute(attribute, value);
            return r == kIOReturnUnsupported ? kIOReturnSuccess : r;
        }
        return IOFramebuffer::setAttribute(attribute, value);
    }
    IOReturn setAttributeForConnection(IOIndex idx, IOSelect attribute, uintptr_t value) override {
        ifb_attr("sc", (uint32_t)attribute);
        const int cg = ifbConnGammaIdx(attribute);
        if (cg >= 0) {
            gIfbGammaScaleConn[cg] = value;
            if (gIfbConnGammaSetCount++ < 12) IFBLOG("conn gamma-scale set %c = 0x%lx (#%u)", "rgb "[cg], (unsigned long)value, gIfbConnGammaSetCount);
            return IOFramebuffer::setAttributeForConnection(idx, attribute, value);
        }
        switch (attribute) {
        case kConnectionPower: case kConnectionColorModesSupported: case kConnectionColorDepthsSupported:
        case kConnectionControllerColorDepth: case kConnectionControllerDepthsSupported: case kConnectionColorMode:
        case kConnectionDisplayFlags: case kConnectionFlags:
            return kIOReturnSuccess;
        default: return IOFramebuffer::setAttributeForConnection(idx, attribute, value);
        }
    }
    IOReturn connectFlags(IOIndex, IODisplayModeID, IOOptionBits *flags) override {
        IFB_ONCE("cf");
        if (flags) *flags = kDisplayModeValidFlag | kDisplayModeSafeFlag | kDisplayModeDefaultFlag;
        return kIOReturnSuccess;
    }
    IODeviceMemory *getVRAMRange() override { IFB_ONCE("vram"); return getApertureRange(kIOFBSystemAperture); }
    IOReturn getAttribute(IOSelect attribute, uintptr_t *value) override {
        ifb_attr("ga", (uint32_t)attribute);
        if (attribute == kIOFBRedGammaScaleAttribute || attribute == kIOFBGreenGammaScaleAttribute || attribute == kIOFBBlueGammaScaleAttribute) {
            const unsigned c = attribute == kIOFBRedGammaScaleAttribute ? 0 : (attribute == kIOFBGreenGammaScaleAttribute ? 1 : 2);
            if (value) *value = gIfbGammaScale[c];
            if (gIfbGammaGetCount++ < 12) IFBLOG("gamma-scale get %c -> 0x%lx (#%u)", "rgb"[c], (unsigned long)gIfbGammaScale[c], gIfbGammaGetCount);
            return kIOReturnSuccess;
        }
        if (attribute == kIOWindowServerActiveAttribute) { if (value) *value = 1; return kIOReturnSuccess; }
        if (attribute == kIOHardwareCursorAttribute) {
            static unsigned ngc; if (ngc++ < 8) IFBLOG("hwcursor: getAttribute crsr -> %d (#%u)", fCurReady ? 1 : 0, ngc);
            if (value) *value = fCurReady ? 1 : 0; return kIOReturnSuccess;
        }
        if (attribute == kIOCursorControlAttribute) {
            static int n; if (n++ < 4) IFBLOG("hwcursor: getAttribute crsc #%d", n + 1);
        }
        return IOFramebuffer::getAttribute(attribute, value);
    }
    IOReturn setCursorImage(void *cursorImage) override;
    IOReturn setCursorState(SInt32 x, SInt32 y, bool visible) override;
    void flushCursor() override;
    void curLogState(const char *tag);
    IOReturn getAttributeForConnection(IOIndex idx, IOSelect attr, uintptr_t *value) override;
};

OSDefineMetaClassAndStructors(NMIntelFB, IOFramebuffer)

// intelfb-0020: panel brightness, as NVRMFB does it for a panel on the NVIDIA GPU (nullmoth 60dc7c8). macOS gives the
// brightness keys and slider to an AppleBacklightDisplay, which IOGraphics makes for a built-in connection whose
// getAppleSense() says LCD, provided a service named "backlight" existed when the first framebuffer opened. This
// handler is that service, attached below the framebuffer before IOFramebuffer::start(); IODisplay finds it and sends
// "brightness"/"linear-brightness" (0-100) here. Applied from a thread call: IODisplay holds the framebuffer lock.
static const SInt32 kIfbMinBacklight = 5;   // never 0: some panels switch the backlight off completely
static const OSSymbol *gIfbBrightnessProbeKey = nullptr;
static const OSSymbol *gIfbLinearBrightnessProbeKey = nullptr;
class NMIntelFBBacklight : public IODisplayParameterHandler {
    OSDeclareDefaultStructors(NMIntelFBBacklight)
    NMIntelFB *fFB = nullptr;
    thread_call_t fApply = nullptr;
    volatile SInt32 fPending = -1;
    SInt32 fLevel = 100;
    OSDictionary *fParameters = nullptr;
    static void applyFire(thread_call_param_t me, thread_call_param_t);
public:
    static NMIntelFBBacklight *withFB(NMIntelFB *fb, int level);
    bool setDisplay(IODisplay *display) override;
    bool doIntegerSet(OSDictionary *params, const OSSymbol *paramName, UInt32 value) override;
    bool doDataSet(const OSSymbol *, OSData *) override { return false; }
    bool doUpdate() override { return true; }
    void free() override;
};
OSDefineMetaClassAndStructors(NMIntelFBBacklight, IODisplayParameterHandler)

NMIntelFBBacklight *NMIntelFBBacklight::withFB(NMIntelFB *fb, int level)
{
    NMIntelFBBacklight *h = OSTypeAlloc(NMIntelFBBacklight);
    if (!h || !h->init()) { OSSafeReleaseNULL(h); return nullptr; }
    h->fFB = fb;   // not retained: the framebuffer owns the handler and detaches it in stop()
    h->fApply = thread_call_allocate(applyFire, h);
    h->fLevel = level < 0 ? 100 : level > 100 ? 100 : level;
    if (!h->fApply) { h->release(); return nullptr; }
    return h;
}

void NMIntelFBBacklight::free()
{
    if (fApply) { thread_call_cancel(fApply); while (!thread_call_free(fApply)) { thread_call_cancel(fApply); IOSleep(1); } fApply = nullptr; }
    OSSafeReleaseNULL(fParameters);
    IODisplayParameterHandler::free();
}

// NMIntelFB reports no display parameters of its own, so IODisplayParameters may lack these; IODisplay::setProperties()
// only accepts parameters listed there
bool NMIntelFBBacklight::setDisplay(IODisplay *display)
{
    if (!display) return false;
    OSObject *old = display->copyProperty(gIODisplayParametersKey);
    OSDictionary *cur = OSDynamicCast(OSDictionary, old);
    OSDictionary *params = cur ? OSDictionary::withDictionary(cur) : OSDictionary::withCapacity(4);
    OSSafeReleaseNULL(old);
    if (!params) return false;
    if (!gIfbBrightnessProbeKey) gIfbBrightnessProbeKey = OSSymbol::withCString("brightness-probe");
    if (!gIfbLinearBrightnessProbeKey) gIfbLinearBrightnessProbeKey = OSSymbol::withCString("linear-brightness-probe");
    const OSSymbol *keys[4] = { gIODisplayBrightnessKey, gIODisplayLinearBrightnessKey, gIfbBrightnessProbeKey, gIfbLinearBrightnessProbeKey };
    for (unsigned i = 0; i < 4; i++) {
        if (!keys[i]) continue;
        IODisplay::addParameter(params, keys[i], 0, 100);
        IODisplay::setParameter(params, keys[i], fLevel);
    }
    display->setProperty(gIODisplayParametersKey, params);
    OSSafeReleaseNULL(fParameters);
    fParameters = params;
    IFBLOG("backlight: brightness parameters on %s, panel at %d%%", display->getName(), (int)fLevel);
    ifb_trail("bl-display");
    return true;
}

bool NMIntelFBBacklight::doIntegerSet(OSDictionary *params, const OSSymbol *paramName, UInt32 value)
{
    (void)params;
    const bool probe = (paramName == gIfbBrightnessProbeKey || paramName == gIfbLinearBrightnessProbeKey);
    if (!probe && paramName != gIODisplayBrightnessKey && paramName != gIODisplayLinearBrightnessKey) return false;
    const UInt32 v = value > 100 ? 100 : value;
    if (probe) {
        if (!fParameters) return false;
        const OSSymbol *other = (paramName == gIfbBrightnessProbeKey) ? gIfbLinearBrightnessProbeKey : gIfbBrightnessProbeKey;
        return other ? IODisplay::setParameter(fParameters, other, (SInt32)v) : false;
    }
    fPending = (SInt32)v;
    thread_call_enter(fApply);
    if (fParameters) {
        const OSSymbol *other = (paramName == gIODisplayBrightnessKey) ? gIODisplayLinearBrightnessKey : gIODisplayBrightnessKey;
        IODisplay::setParameter(fParameters, other, (SInt32)v);
    }
    return true;
}

void NMIntelFBBacklight::applyFire(thread_call_param_t p, thread_call_param_t)
{
    NMIntelFBBacklight *me = (NMIntelFBBacklight *)p;
    SInt32 v;
    do { v = me->fPending; } while (!OSCompareAndSwap((UInt32)v, (UInt32)-1, (volatile UInt32 *)&me->fPending));
    if (v < 0) return;
    const unsigned pct = (unsigned)(v < kIfbMinBacklight ? kIfbMinBacklight : v);
    if (me->fFB->setBacklightPercent(pct)) me->fLevel = v;
    else IFBLOG("backlight: setting %u%% failed (PWM off)", pct);
    static unsigned n; if (n < 8) { n++; IFBLOG("backlight: %d%% -> duty %u%%", (int)v, pct); }
}

// intelfb-0020: only when the PWM the firmware left is running (it always is at boot here; nullmoth-intelfb-backlight=0
// leaves brightness out)
void NMIntelFB::publishBacklight()
{
    if (!ifb_knob("nullmoth-intelfb-backlight", 1)) { ifb_trail("bl-off"); return; }
    const int level = backlightPercent();
    if (level < 0 || !(rd(kBlcCtl) & (1u << 31))) { IFBLOG("backlight: PWM 1 not running (ctl 0x%x) - no brightness control", rd(kBlcCtl)); return; }
    fBacklight = NMIntelFBBacklight::withFB(this, level);
    if (!fBacklight) { IFBLOG("backlight: handler allocation failed"); return; }
    fBacklight->setName("backlight");
    if (!fBacklight->attach(this)) { OSSafeReleaseNULL(fBacklight); IFBLOG("backlight: handler attach failed"); return; }
    fBacklight->registerService(kIOServiceSynchronous);
    IFBLOG("backlight: panel at %d%% - brightness keys and slider through AppleBacklightDisplay", level);
    ifb_trail("bl");
}

// AppleBacklightDisplay::probe takes only an LCD connection
IOReturn NMIntelFB::getAppleSense(IOIndex connectIndex, UInt32 *senseType, UInt32 *primary, UInt32 *extended, UInt32 *displayType)
{
    if (connectIndex != 0 || !fBacklight) return kIOReturnUnsupported;
    if (senseType) *senseType = 0;
    if (primary) *primary = 0;
    if (extended) *extended = 0;
    if (displayType) *displayType = kGenericLCD;
    return kIOReturnSuccess;
}
#ifdef NMINTELFB_VIRTUAL
static NMIntelFB *gVirt;
static int nmintelfb_sample_sysctl SYSCTL_HANDLER_ARGS
{
    char b[128] = "no panel";
    if (gVirt) gVirt->sampleInto(b, sizeof b);
    return sysctl_handle_string(oidp, b, sizeof b, req);
}
SYSCTL_PROC(_debug, OID_AUTO, nmintelfb_sample, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
            nmintelfb_sample_sysctl, "A", "64 pixels of the virtual panel: non-black and varied counts");
#endif

// intelfb-0013: the Intel GPU whose panel this driver shows, kept by NMIntelFBClaim when the framebuffer sits under NVRM
static IOPCIDevice *gIfbPCI = nullptr;
static IOService *gIfbNubFB = nullptr;   // intelfb-0014: head 0 framebuffer on the nub
static uint32_t gIfbK5[NVK5_TIMING_WORDS];   // intelfb-0015: head 0 timing
static uint32_t gIfbK5s[2][NVK5_TIMING_WORDS];
static NMIntelFB::HdmiTiming gIfbHdmiTim = {};
static int gIfbHdmiPipeShared = 1;
// 0.2.4: dynamic Head 1 (HDMI) GGTT base placed cleanly past Head 0's 3-slot RAM + cursor span
static uint32_t gIfbHead0GgttEnd = 0x02000000u;
static volatile bool gIfbHdmiOwnedByHead1 = false;
static volatile bool gIfbHdmiNubPublished = false;
static volatile bool gIfbHead1Ready = false;
static void ifb_publish_hdmi_nub(IOService *head0);
static void ifb_agdc_register(bool on);
static void ifb_agdc_up(void *, wait_result_t);
static void ifb_agdc_auto(void *, wait_result_t);
static int gIfbAgdcState = 0;   // 0 off, 2 starting, 1 up, < 0 failed
static void ifb_ram_register(NMIntelFB *fb);
static NMIntelFB *volatile gIfbRamFB;   // intelfb-0017: the panel debug.nmintelfb_ram acts on
static bool ifb_pci_ok(IOPCIDevice *pci, uint8_t *ver);

IOService *NMIntelFB::probe(IOService *provider, SInt32 *score)
{
#ifdef NMINTELFB_VIRTUAL
    if (!provider->getProperty("nm-intel-panel")) return nullptr;   // only the nub the loader published
    // test build: a virtual 1920x1080 "panel" in system memory, so the NVIDIA -> Intel frame path can be proven on a
    // machine with no Intel GPU (frames composited on the NVIDIA card must arrive in this buffer)
    fVer = 0xFF; return IOFramebuffer::probe(provider, score);
#endif
    // intelfb-0013: the Intel-panel nub NMIntelFBClaim publishes under NVRM (the PCI checks ran in the claim's probe)
    if (provider->getProperty("nm-intel-panel") && gIfbPCI) {
        fVer = displayVersion(gIfbPCI->configRead16(kIOPCIConfigDeviceID));
        if (!fVer) return nullptr;
        if (provider->getProperty("PascalDisplayPanel") &&
            !PE_parse_boot_argn("pga_panel", nullptr, 0)) return nullptr;
        return IOFramebuffer::probe(provider, score);
    }
    IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider);
    if (!pci) return nullptr;
    return ifb_pci_ok(pci, &fVer) ? IOFramebuffer::probe(provider, score) : nullptr;
}

// The checks that decide whether this driver takes the Intel panel at all (NMIntelFB's own probe before intelfb-0013)
static bool ifb_pci_ok(IOPCIDevice *pci, uint8_t *ver)
{
    uint8_t &fVer = *ver;
    // This PascalGPU port is opt-in for the real-panel experiment only.
    if (!PE_parse_boot_argn("pga_panel", nullptr, 0)) return false;
    if (PE_parse_boot_argn("-nmintelfboff", nullptr, 0)) { IFBLOG("off by boot-arg"); return false; }
    // nmx-intel: "Start once without NVIDIA driver" (-nvoff) also leaves the panel to the firmware framebuffer, so a
    // hang never needs the Recovery; and with the AMD/Intel test driver on (nmxintel=1) i915 owns this GPU's display
    if (PE_parse_boot_argn("-nvoff", nullptr, 0)) { IFBLOG("off: -nvoff"); return false; }
    { uint32_t nmx = 0; if (PE_parse_boot_argn("nmxintel", &nmx, sizeof nmx) && nmx) { IFBLOG("off: nmxintel=1 (NMXGPU drives this GPU)"); return false; } }
    uint16_t dev = pci->configRead16(kIOPCIConfigDeviceID);
    IFBLOG("probe: real/config device 8086:%04x pga_panel=%d", dev,
           PE_parse_boot_argn("pga_panel", nullptr, 0) ? 1 : 0);
    fVer = displayVersion(dev);
    if (!fVer) { IFBLOG("probe: display version unknown for 8086:%04x", dev); return false; }
    uint32_t noGuard = 0;
    PE_parse_boot_argn("ifb_noguard", &noGuard, sizeof noGuard);
    if (!noGuard && ifb_nv_has("nullmoth-intelfb-attaching")) {
        // 0.2.3: one-shot boot guard — leave this boot on firmware screen for recovery, then auto-clear
        // so the very next reboot automatically restores NMIntelFB + dGPU without manual nvram -d.
        IFBLOG("the last start never returned (one-shot boot guard) - leaving firmware screen and auto-clearing guard for next boot");
        ifb_nv_set("nullmoth-intelfb-trail", "guard: one-shot firmware fallback (auto-cleared)");
        ifb_nv_set("nullmoth-intelfb-attaching", nullptr);
        return false;
    }
    if (ifb_knob("nullmoth-intelfb", 1) == 0) { IFBLOG("off: nullmoth-intelfb=0"); return false; }
    // intelfb-0021: nullmoth's boot guard (NVRM/nvrm_off.h) turns NVRM off after two starts that never lit a display, or
    // while "nullmoth-remove" is set. Then no NVRMDisplay ever comes, and a claim held here only keeps IONDRVFramebuffer
    // off this GPU: WindowServer loops on a black screen instead of the firmware desktop. The counter is read before
    // looking for NVRM: an NVRM already attached has passed its own check (it is on, and its increment is in the value),
    // and with none attached yet the value read is the one NVRM's probe will judge. Undo: nullmoth-intelfb-guard=0
    if (ifb_knob("nullmoth-intelfb-guard", 1) && ifb_nvrm_guard_off()) {
        IFBLOG("off: nullmoth's boot guard turned NVRM off - leaving the firmware screen; sudo nvram -d nullmoth-nv-starts");
        ifb_nv_set("nullmoth-intelfb-trail", "guard: NVRM off (nullmoth-nv-starts/nullmoth-remove)");
        return false;
    }
    IFBLOG("8086:%04x display version %u", dev, fVer);
    return true;
}

bool NMIntelFB::adoptFirmwareMode()
{
    // the panel is on whichever pipe the firmware used; take the first pipe whose transcoder and plane 1 are both on
    for (int p = 0; p < 4; p++) {
        const bool edp = edpFeedsPipe(p);
        uint32_t conf = rd(edp ? kEdpConf : TRANSCONF(p)), ctl = rd(PLANE_CTL(p));
        if (!(conf & kEnable) || !(ctl & kEnable)) continue;
        if (!isXrgb8888(ctl)) { IFBLOG("pipe %c: plane format is not XRGB8888 (ctl 0x%08x) - leaving the firmware screen", 'A' + p, ctl); return false; }
        if (tileOf(ctl) != 0) { IFBLOG("pipe %c: plane is tiled (%u) - leaving the firmware screen", 'A' + p, tileOf(ctl)); return false; }
        uint32_t size = rd(PLANE_SIZE(p)), stride = rd(PLANE_STRIDE(p)) & 0x7FF;
        fWidth = (size & 0xFFFF) + 1; fHeight = ((size >> 16) & 0xFFFF) + 1;
        fRowBytes = stride * 64;                     // linear planes count the stride in 64-byte units
        fSurf = rd(PLANE_SURF(p)) & ~0xFFFu;         // GGTT offset of the surface, 4 KiB aligned
        if (fWidth < 320 || fHeight < 200 || fRowBytes < fWidth * 4) {
            IFBLOG("pipe %c: plane %ux%u stride %u is not a usable surface", 'A' + p, fWidth, fHeight, fRowBytes); return false;
        }
        if ((uint64_t)fSurf + (uint64_t)fRowBytes * fHeight > fApertureLen) {
            IFBLOG("pipe %c: surface at 0x%x is past the %llu MiB aperture", 'A' + p, fSurf, (unsigned long long)(fApertureLen >> 20)); return false;
        }
        const uint32_t tb = edp ? kTransEdp : 0x60000u + (uint32_t)p * 0x1000u;
        fHT = (rd(tb + 0x00) >> 16) + 1; fVT = (rd(tb + 0x0C) >> 16) + 1;
        fHSS = (rd(tb + 0x08) & 0xFFFF) + 1; fHSE = (rd(tb + 0x08) >> 16) + 1;
        fVSS = (rd(tb + 0x14) & 0xFFFF) + 1; fVSE = (rd(tb + 0x14) >> 16) + 1;
        // refresh: count vblanks for 250 ms (a 30-240 Hz panel gives 7-60 counts); fall back to 60 Hz if it does not move
        uint32_t f0 = rd(FRMCOUNT(p)); uint64_t t0 = mach_absolute_time();
        IOSleep(250);
        uint32_t f1 = rd(FRMCOUNT(p)); uint64_t t1 = mach_absolute_time(), ns = 0;
        absolutetime_to_nanoseconds(t1 - t0, &ns);
        uint32_t frames = f1 - f0;
        if (frames >= 5 && frames <= 100 && ns) {
            fFrameNs = ns / frames;
            uint64_t mhz = (uint64_t)frames * 1000000000000ull / ns;   // refresh in milli-Hz
            fRefresh16 = (uint32_t)((mhz << 16) / 1000);
            fPclk = (uint64_t)fHT * fVT * mhz / 1000;
        } else fPclk = (uint64_t)fHT * fVT * 60;
        fPipe = p;
        IFBLOG("pipe %c: %ux%u stride %u surface 0x%x totals %ux%u, %u vblanks in %llu ms -> %u.%02u Hz, pclk %llu", 'A' + p,
               fWidth, fHeight, fRowBytes, fSurf, fHT, fVT, frames, (unsigned long long)(ns / 1000000),
               fRefresh16 >> 16, ((fRefresh16 & 0xFFFF) * 100) >> 16, (unsigned long long)fPclk);
        return true;
    }
    IFBLOG("no pipe is scanning out - the firmware left the panel off; leaving it to the firmware framebuffer");
    return false;
}

bool NMIntelFB::start(IOService *provider)
{
#ifdef NMINTELFB_VIRTUAL
    fWidth = 1920; fHeight = 1080; fRowBytes = 7680; fSurf = 0; fPipe = 0;
    fHT = 2200; fVT = 1125; fHSS = 2008; fHSE = 2052; fVSS = 1084; fVSE = 1089; fPclk = 148500000ull;   // CEA 1080p60
    fVBuf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous,
                                                             (mach_vm_size_t)fRowBytes * fHeight, 0xFFFFFFFFFFFFF000ull);
    if (!fVBuf || fVBuf->prepare() != kIOReturnSuccess) { IFBLOG("virtual: no contiguous buffer"); OSSafeReleaseNULL(fVBuf); return false; }
    bzero(fVBuf->getBytesNoCopy(), fVBuf->getLength());
    fApertureBase = fVBuf->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone); fApertureLen = fVBuf->getLength();
    if (!IOFramebuffer::start(provider)) { fVBuf->complete(); OSSafeReleaseNULL(fVBuf); return false; }
    fSurfMap = fVBuf->map();
    setProperty("IOFBDependentID", 0x4E56524D00000001ull, 64);
    setProperty("IOFBDependentIndex", 4ull, 32);
    if (IOWorkLoop *wl = getWorkLoop()) {
        fTimer = IOTimerEventSource::timerEventSource(this, [](OSObject *o, IOTimerEventSource *t) {
            ((NMIntelFB *)o)->sample(); t->setTimeoutMS(2000); });
        if (fTimer && wl->addEventSource(fTimer) == kIOReturnSuccess) fTimer->setTimeoutMS(2000);
    }
    armVbl();
    registerPowerDriver(this, kPowerStates, 2);
    gVirt = this; sysctl_register_oid(&sysctl__debug_nmintelfb_sample);
    IFBLOG("virtual panel published (1920x1080 at phys 0x%llx)", (unsigned long long)fApertureBase);
    return true;
#endif
    const bool isHdmiNub = (provider && provider->getProperty("nm-intel-hdmi") == kOSBooleanTrue);
    if (isHdmiNub) {
        return startReal(provider);
    }
    gIfbTrail[0] = 0;
    ifb_nv_set("nullmoth-intelfb-attaching", "1");
    ifb_trail("start");
    // intelfb-0008: nullmoth-intelfb-delay=<s> waits before taking the panel, so the boot log reaches the disk and the
    // NVIDIA stack (NVRM auto-go, NVAccel) has started before this framebuffer exists. The firmware screen stays meanwhile
    if (uint32_t w = ifb_knob("nullmoth-intelfb-delay", 0)) {
        if (w > 120) w = 120;
        IFBLOG("waiting %u s before taking the panel (nullmoth-intelfb-delay)", w);
        ifb_trail("wait");
        IOSleep(w * 1000);
        ifb_trail("go");
    }
    bool ok = startReal(provider);
    ifb_trail(ok ? "ok" : "declined");
    // intelfb-0005: RTX-3 froze after start() returned, so the boot guard stays armed until the Mac has lived two
    // minutes with this framebuffer; a freeze before that leaves the panel to the firmware on the next boot
    if (ok) {
        gIfbT0 = mach_absolute_time();
        thread_t bt = nullptr;
        if (kernel_thread_start(ifb_beat, nullptr, &bt) == KERN_SUCCESS) thread_deallocate(bt);
        else ifb_nv_set("nullmoth-intelfb-attaching", nullptr);
    } else ifb_nv_set("nullmoth-intelfb-attaching", nullptr);
    return ok;
}

bool NMIntelFB::startReal(IOService *provider)
{
    fIsHdmi = (provider && provider->getProperty("nm-intel-hdmi") == kOSBooleanTrue);
    fHeadIdx = fIsHdmi ? 1 : 0;
    fPCI = OSDynamicCast(IOPCIDevice, provider);
    if (!fPCI) {
        fPCI = gIfbPCI;
        if (!fIsHdmi) { gIfbNubFB = this; gIfbNubFBs[0] = this; }
        else { gIfbNubFBs[1] = this; }
    }
    if (!fPCI) return false;
    fPCI->setMemoryEnable(true);
    fMMIO = fPCI->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);
    IODeviceMemory *ap = fPCI->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress2);
    if (!fMMIO || !ap) { IFBLOG("BAR0 or BAR2 is not mapped - leaving the firmware screen"); OSSafeReleaseNULL(fMMIO); return false; }
    fRegs = (volatile uint8_t *)fMMIO->getVirtualAddress();
    if (!fIsHdmi) ifb_trail("mmio");
    OSSafeReleaseNULL(fAperture);
    fAperture = ap;
    fAperture->retain();
    fApertureLen = ap->getLength();
    {
        // 0.2.8: Under VT-d (DisableIoMapper=False), ap->getPhysicalAddress() may return a dynamic/rebased
        // address colliding with ordinary system DRAM (causing pmap_recycle_page panics when passed to
        // IODeviceMemory::withRange). Read the true PCI BAR2 bus address from config space for telemetry/
        // NMIntelFBScanoutPhys, and always slice fAperture via withSubRange() instead of withRange().
        const uint32_t bar2Lo = fPCI->configRead32(kIOPCIConfigBaseAddress2);
        uint64_t pciBar2 = (uint64_t)(bar2Lo & ~0xFu);
        if ((bar2Lo & 0x6u) == 0x4u)
            pciBar2 |= ((uint64_t)fPCI->configRead32(kIOPCIConfigBaseAddress2 + 4) << 32);
        const IOPhysicalAddress apPhys = ap->getPhysicalAddress();
        fApertureBase = pciBar2 ? (IOPhysicalAddress)pciBar2 : apPhys;
        if (!fIsHdmi && (uint64_t)apPhys != pciBar2) {
            IFBLOG("bar2: pci=0x%llx ap=0x%llx len=%llu MiB (using withSubRange on BAR2)",
                   (unsigned long long)pciBar2, (unsigned long long)apPhys, (unsigned long long)(fApertureLen >> 20));
        }
    }
    if (fIsHdmi) {
        uint32_t noHdmi = 0;
        PE_parse_boot_argn("ifb_nohdmi", &noHdmi, sizeof noHdmi);
        if (noHdmi) {
            IFBLOG("hdmi-head1: disabled by ifb_nohdmi=1");
            OSSafeReleaseNULL(fMMIO); fRegs = nullptr;
            if (gIfbNubFBs[1] == this) gIfbNubFBs[1] = nullptr;
            return false;
        }
        fPipe = gIfbHdmiPipeShared;
        fWidth = gIfbHdmiTim.hActive ? gIfbHdmiTim.hActive : 1920u;
        fHeight = gIfbHdmiTim.vActive ? gIfbHdmiTim.vActive : 1080u;
        fRowBytes = (fWidth * 4u + 63u) & ~63u;
        fSurf = gIfbHead0GgttEnd > 0x02000000u ? gIfbHead0GgttEnd : 0x02000000u;
        if ((uint64_t)fSurf + (uint64_t)fRowBytes * fHeight > fApertureLen) {
            IFBLOG("hdmi-head1: GGTT base 0x%x + %llu B exceeds %llu MiB aperture",
                   fSurf, (unsigned long long)fRowBytes * fHeight, (unsigned long long)(fApertureLen >> 20));
            OSSafeReleaseNULL(fMMIO); fRegs = nullptr;
            if (gIfbNubFBs[1] == this) gIfbNubFBs[1] = nullptr;
            return false;
        }
        fHT = gIfbHdmiTim.hTotal ? gIfbHdmiTim.hTotal : 2200u;
        fVT = gIfbHdmiTim.vTotal ? gIfbHdmiTim.vTotal : 1125u;
        fHSS = gIfbHdmiTim.hSyncStart ? gIfbHdmiTim.hSyncStart : 2008u;
        fHSE = gIfbHdmiTim.hSyncEnd ? gIfbHdmiTim.hSyncEnd : 2052u;
        fVSS = gIfbHdmiTim.vSyncStart ? gIfbHdmiTim.vSyncStart : 1084u;
        fVSE = gIfbHdmiTim.vSyncEnd ? gIfbHdmiTim.vSyncEnd : 1089u;
        fPclk = gIfbHdmiTim.pclkKhz ? ((uint64_t)gIfbHdmiTim.pclkKhz * 1000ull) : 148500000ull;
        fFrameNs = (fHT && fVT && fPclk) ? ((uint64_t)fHT * fVT * 1000000000ull / fPclk) : 16666667ull;
        fRefresh16 = (uint32_t)(((1000000000ull << 16) + fFrameNs / 2) / fFrameNs);
        IFBLOG("hdmi-head1: Pipe %c %ux%u stride %u GGTT base 0x%x pclk %llu", 'A' + fPipe, fWidth, fHeight, fRowBytes, fSurf, (unsigned long long)fPclk);
        { char t[40]; snprintf(t, sizeof t, "h1-s%x", fSurf); ifb_trail(t); }
    } else {
        if (!adoptFirmwareMode()) { OSSafeReleaseNULL(fMMIO); fRegs = nullptr; return false; }
        {
            const uint64_t fbPages = ((uint64_t)fRowBytes * fHeight + 4095ull) & ~4095ull;
            const uint64_t ram1 = ((uint64_t)fSurf + fbPages + 0x1FFFFFull) & ~0x1FFFFFull;
            const uint64_t ram2 = (ram1 + fbPages + 0x1FFFFFull) & ~0x1FFFFFull;
            const uint64_t curEnd = ((ram2 + fbPages + 0x1FFFFFull) & ~0x1FFFFFull) + 65536ull;
            const uint64_t h1Base = (curEnd + 0x00FFFFFFull) & ~0x00FFFFFFull; // 16 MiB aligned past Head 0
            gIfbHead0GgttEnd = (h1Base > 0x02000000ull && h1Base <= 0xF0000000ull) ? (uint32_t)h1Base : 0x02000000u;
        }
        { char t[64]; snprintf(t, sizeof t, "mode-%c-%ux%u-s%x-h1%x", 'A' + fPipe, fWidth, fHeight, fSurf, gIfbHead0GgttEnd); ifb_trail(t); }
    }
    // Head 4 of the NVIDIA accelerator (NVAccel): WindowServer composites this panel on the NVIDIA card and the
    // display pipe copies each frame into fSurfMap. Without NVAccel the panel stays a plain framebuffer.
    // 0.2.8: slice fAperture via withSubRange() so XNU VM never treats a VT-d/rebased address as system DRAM.
    if (IODeviceMemory *sm = fAperture
            ? IODeviceMemory::withSubRange(fAperture, fSurf, (IOPhysicalLength)fRowBytes * fHeight)
            : IODeviceMemory::withRange(fApertureBase + fSurf, (IOPhysicalLength)fRowBytes * fHeight)) {
        fSurfMap = sm->map(kIOMapWriteCombineCache); sm->release();
    }
    ifb_trail(fSurfMap ? "surf" : "surf-fail");
    // intelfb-0022: publish the scanout's CPU physical address and size so PG106Accel's display pipe can build a
    // framebuffer resource over it (initFramebufferResource). Without one the family keeps the pipe inactive and
    // refuses every WindowServer transaction (RTX-14: "Fallback GPU Display Pipe transaction submission failed").
    if (fSurfMap) {
        setProperty("NMIntelFBScanoutPhys", (unsigned long long)(fApertureBase + fSurf), 64);
        setProperty("NMIntelFBScanoutBytes", (unsigned long long)fRowBytes * fHeight, 64);
    }
    // nmx-intel (RTX-2 hung in registerPowerDriver with these set after IOFramebuffer::start): the dependent ID decides
    // the controller IOFramebuffer::start builds, so it goes in before, as NVRMFB does. nullmoth-intelfb-dep=0
    // publishes a plain framebuffer, without joining NVAccel as head 4.
    // intelfb-0009: on a laptop with nothing on the NVIDIA ports no NVRMFB head ever starts (NVRM "heads 0x0"), so in
    // NVRM's group this panel sat alone at index 4 with fFbs[0] NULL. Default (dep=1): a controller of its own (see
    // open()); dep=2 keeps NVRM's group as before. Index 4 at publish is what makes NVAccel treat it as head 4.
    if (!fIsHdmi) publishBacklight();   // intelfb-0020: before IOFramebuffer::start(), whose open() looks for "backlight"
    uint32_t dep = fSurfMap ? ifb_knob("nullmoth-intelfb-dep", 1) : 0;
    if (dep) {
        fOwnGroup = dep != 2;
        setProperty("IOFBDependentID", fOwnGroup ? 0x4E4D494E00000001ull : 0x4E56524D00000001ull, 64);
        if (fIsHdmi) {
            setProperty("IOFBDependentIndex", 1ull, 32);
        } else {
            uint32_t head = fOwnGroup ? ifb_knob("nullmoth-intelfb-head", 0) : 4;
            setProperty("IOFBDependentIndex", head == 4 ? 4ull : 0ull, 32);
            ifb_trail(!fOwnGroup ? "dep-nvrm" : head == 4 ? "dep-own-h4" : "dep-own-h0");
        }
    } else IFBLOG("the surface would not map write-combined, or nullmoth-intelfb-dep=0: NVIDIA rendering stays off for this panel");
    if (PE_parse_boot_argn("pga_panel", nullptr, 0)) {
        setProperty("PG106FBKifABI", (unsigned long long)PG106_KIF_ABI, 32);
        setProperty("PascalBridgePanel", kOSBooleanTrue);
    }
    if (curInit()) {
        setProperty("NMIntelFBHwCursor", kOSBooleanTrue);
        setProperty("NMIntelFBHwCursorGgtt", (unsigned long long)fCurGgtt, 32);
    } else {
        setProperty("NMIntelFBHwCursor", kOSBooleanFalse);
    }
    if (!IOFramebuffer::start(provider)) { curFree(); if (!fIsHdmi) ifb_trail("fb-start-failed"); if (fBacklight) { fBacklight->detach(this); OSSafeReleaseNULL(fBacklight); } OSSafeReleaseNULL(fSurfMap); OSSafeReleaseNULL(fMMIO); fRegs = nullptr; if (fIsHdmi && gIfbNubFBs[1] == this) gIfbNubFBs[1] = nullptr; return false; }
    if (!fIsHdmi) ifb_trail("fb-started");
    curLogState("after-fb-start");
    setProperty("NMIntelFBPipe", fPipe, 32);
    setProperty("NMIntelFBDisplayVersion", fVer, 32);
    setProperty("NMIntelFBHead", (unsigned long long)fHeadIdx, 32);
    if (!fIsHdmi) setProperty("built-in", kOSBooleanTrue);   // only head 0 is the laptop's built-in panel
    fVblAlways = ifb_knob("nullmoth-intelfb-vbl", 1) != 0;
    armVbl();
    if (!fIsHdmi) ifb_trail(fVblAlways ? "vbl-always" : "vbl");
    if (!fIsHdmi && fOwnGroup && ifb_knob("nullmoth-intelfb-head", 0) != 4 &&
        !PE_parse_boot_argn("pga_panel", nullptr, 0)) kapiInit();
    // nmx-intel: nullmoth-intelfb-pm=0 leaves power management out (RTX-2 hung inside this call)
    if (ifb_knob("nullmoth-intelfb-pm", 1)) {
        if (!fIsHdmi) ifb_trail("pm");
        registerPowerDriver(this, kPowerStates, 2);
        if (!fIsHdmi) ifb_trail("power");
    } else if (!fIsHdmi) ifb_trail("no-pm");
    if (fIsHdmi) {
        const uint32_t k5[NVK5_TIMING_WORDS] = { NVK5_TIMING_TAG, (uint32_t)fPclk, fWidth, fHSS, fHSE, fHT, fHeight, fVSS, fVSE, fVT,
                                                 (uint32_t)(((uint64_t)fRefresh16 * 1000) >> 16), 1, 1 };
        memcpy(gIfbK5s[1], k5, sizeof k5);
        if (OSData *d = OSData::withBytes(k5, sizeof k5)) { setProperty("NVRMTiming", d); d->release(); }
        if (PE_parse_boot_argn("pga_panel", nullptr, 0)) {
            int rm = ramSet(3);
            if (rm >= 1) {
                gIfbHdmiOwnedByHead1 = true;
                if (gIfbHdmiLive) {
                    wr(PLANE_STRIDE(fPipe), (fRowBytes / 64u) & 0x7FFu);
                    wr(PLANE_SIZE(fPipe), ((fHeight - 1u) << 16) | (fWidth - 1u));
                    wr(PLANE_SURF(fPipe), fRamGgtt[0] | fSurfLow);
                    fFront = 0;
                    if (fCurReady) curApplyPlane(true);
                }
            }
            setProperty("NMIntelFBAGDCUp", gIfbAgdcState == 1 ? kOSBooleanTrue : kOSBooleanFalse);
            gIfbHead1Ready = true;
            IFBLOG("hdmi-head1: external HDMI display published (%ux%u, ramMode=%d, live=%d, owned=%d)",
                   fWidth, fHeight, rm, gIfbHdmiLive ? 1 : 0, gIfbHdmiOwnedByHead1 ? 1 : 0);
        }
        return true;
    }
    if (gIfbNubFB == this) {
        // intelfb-0015: the timing NVRMFB publishes as NVRMTiming (refresh in mHz, positive syncs as eDP panels use)
        const uint32_t k5[NVK5_TIMING_WORDS] = { NVK5_TIMING_TAG, (uint32_t)fPclk, fWidth, fHSS, fHSE, fHT, fHeight, fVSS, fVSE, fVT,
                                                 (uint32_t)(((uint64_t)fRefresh16 * 1000) >> 16), 1, 1 };
        memcpy(gIfbK5, k5, sizeof k5);
        memcpy(gIfbK5s[0], k5, sizeof k5);
        if (OSData *d = OSData::withBytes(k5, sizeof k5)) { setProperty("NVRMTiming", d); d->release(); }
        int bad = nvk5_timing_bad(gIfbK5, sizeof gIfbK5);
        IFBLOG("K5 timing: pclk %u %ux%u h %u-%u/%u v %u-%u/%u %u mHz%s", k5[1], fWidth, fHeight, fHSS, fHSE, fHT, fVSS, fVSE, fVT,
               k5[10], bad ? " - REJECTED by nvk5_timing_bad" : "");
        ifb_agdc_register(true);
        bool launchAgdc = false;
        if (PE_parse_boot_argn("pga_panel", nullptr, 0)) {
            uint32_t stage = 1;
            PE_parse_boot_argn("pga_stage", &stage, sizeof(stage));
            setProperty("PGAStage", stage, 32);
            setProperty("NMIntelFBAGDCUp", kOSBooleanFalse);
            if (stage >= 2 && gIfbAgdcState == 0) {
                gIfbAgdcState = 2;
                launchAgdc = true;
            }
        }
        ifb_ram_register(this);
        if (launchAgdc) {
            thread_t agdcThread = nullptr;
            if (kernel_thread_start(ifb_agdc_auto, nullptr, &agdcThread) == KERN_SUCCESS)
                thread_deallocate(agdcThread);
            else
                gIfbAgdcState = -5;
        }
    } else {
        ifb_ram_register(this);
    }
    IFBLOG("built-in panel published (%ux%u)", fWidth, fHeight);
    return true;
}

void NMIntelFB::stop(IOService *provider)
{
    fStopping = true;
    // 0.2.3: normal shutdown/restart cleanly disarms boot guard even if uptime < 20s
    if (!fIsHdmi) ifb_nv_set("nullmoth-intelfb-attaching", nullptr);
#ifdef NMINTELFB_VIRTUAL
    if (gVirt == this) { sysctl_unregister_oid(&sysctl__debug_nmintelfb_sample); gVirt = nullptr; }
#endif
    // intelfb-0007: wake the VBL thread and wait until it has left
    fVblOn = false;
    thread_wakeup((event_t)&fVblNext);
    while (fVblRunning) IOSleep(5);
    while (fHdmiPollRunning) IOSleep(10);
    if (gIfbNubFB == this) { ifb_agdc_register(false); gIfbNubFB = nullptr; gIfbNubFBs[0] = nullptr; }
    if (fIsHdmi && gIfbNubFBs[1] == this) { gIfbHdmiOwnedByHead1 = false; gIfbHead1Ready = false; gIfbNubFBs[1] = nullptr; }
    if (gIfbRamFB == this) ifb_ram_register(nullptr);
    if (!fIsHdmi) hdmiSet(0);
    curFree();
    ramSet(0);
    for (unsigned b = 0; b < 3; b++) {
        if (fRam[b]) { fRam[b]->complete(); OSSafeReleaseNULL(fRam[b]); }
        if (fRamPages[b]) IODelete(fRamPages[b], unsigned long long, fRamCount);
        if (fOldPte[b]) IODelete(fOldPte[b], unsigned long long, fRamCount);
        fRamPages[b] = fOldPte[b] = nullptr;
    }
    kapiFree();
    if (fBacklight) { fBacklight->detach(this); OSSafeReleaseNULL(fBacklight); }
    OSSafeReleaseNULL(fSurfMap); OSSafeReleaseNULL(fAperture); OSSafeReleaseNULL(fMMIO); fRegs = nullptr;
    IOFramebuffer::stop(provider);
}

// intelfb-0011. The table of VRAM blocks handed to NVAccel (one NMIntelFB per machine).
struct IfbVram { struct NvKmsKapiMemory *m; void *k; uint64_t n, cookie; };
static IfbVram gIfbVram[2048];

static void ifb_kapi_event(const struct NvKmsKapiEvent *) {}

// The NVRMDisplay nubs NVRM publishes carry the NVKMS function table, the GPU id and RM's VA-to-physical lookup
// (what NVRMFB starts from). Ownership is not grabbed: it is for mode sets, and NVRMFB may still hold it.
void NMIntelFB::kapiInit()
{
    if (!ifb_knob("nullmoth-intelfb-kapi", 1)) { ifb_trail("kapi-off"); return; }
    fVramLock = IOLockAlloc();
    OSDictionary *m = IOService::serviceMatching("NVRMDisplay");
    IOService *nub = m ? IOService::waitForMatchingService(m, 20ull * NSEC_PER_SEC) : nullptr;
    OSSafeReleaseNULL(m);
    if (!nub || !fVramLock) { ifb_trail("kapi-none"); IFBLOG("kapi: no NVRMDisplay nub - NVAccel gets no VRAM from this panel"); OSSafeReleaseNULL(nub); return; }
    OSNumber *k = OSDynamicCast(OSNumber, nub->getProperty("nvkms-kapi"));
    OSNumber *g = OSDynamicCast(OSNumber, nub->getProperty("gpu-id"));
    OSNumber *pv = OSDynamicCast(OSNumber, nub->getProperty("phys-for-va"));
    fKms = k ? (struct NvKmsKapiFunctionsTable *)(uintptr_t)k->unsigned64BitValue() : nullptr;
    fPhysForVa = pv ? (NvU64 (*)(const void *))(uintptr_t)pv->unsigned64BitValue() : nullptr;
    uint64_t bar = 0;
    IOService *rm = nub->getProvider();
    // intelfb-0012: the first range of at least 256 MB, as NVRMFB's surveyBar1 finds BAR1 (NVRM replaces the device
    // memory list when it places BAR1; the register lookup gave 64 MB of an 8 GB BAR1 in RTX-10)
    if (IOPCIDevice *pci = rm ? OSDynamicCast(IOPCIDevice, rm->getProvider()) : nullptr)
        for (IOItemCount i = 0; i < pci->getDeviceMemoryCount() && !bar; i++)
            if (IODeviceMemory *d = pci->getDeviceMemoryWithIndex(i)) if (d->getLength() >= (256ull << 20)) bar = d->getLength();
    // NVRMFB's budget (nvrmVramBudget): half of a resizable BAR1, three quarters of a smaller one
    fVramBudget = bar >= (4ull << 30) ? bar / 2 : bar / 4 * 3;
    if (!fKms || !g || !fPhysForVa || !fKms->allocateDevice || !fVramBudget) {
        ifb_trail("kapi-none"); IFBLOG("kapi: nub lacks nvkms-kapi/gpu-id/phys-for-va or BAR1 (%llu)", bar); nub->release(); return;
    }
    struct NvKmsKapiAllocateDeviceParams ap = {};
    ap.gpuId = g->unsigned32BitValue(); ap.privateData = this; ap.eventCallback = ifb_kapi_event;
    nub->release();
    fDev = fKms->allocateDevice(&ap);
    ifb_trail(fDev ? "kapi-dev" : "kapi-fail");
    IFBLOG("kapi: allocateDevice(gpu 0x%x) -> %p, VRAM budget %llu MB of BAR1 %llu MB", ap.gpuId, fDev,
           fVramBudget >> 20, bar >> 20);
}

void NMIntelFB::kapiFree()
{
    if (!fKms || !fDev) return;
    IOLockLock(fVramLock);
    for (IfbVram &e : gIfbVram) {
        if (!e.m) continue;
        fKms->unmapMemory(fDev, e.m, NVKMS_KAPI_MAPPING_TYPE_KERNEL, e.k);
        fKms->freeMemory(fDev, e.m);
        e = {};
    }
    fKms->freeDevice(fDev); fDev = nullptr; fVramBytes = 0;
    IOLockUnlock(fVramLock);
}

// NVRMFB's vramGrant without its NVIDIA-display parts (no NVIDIA scanout or console to keep clear of here)
IOReturn NMIntelFB::vramGrant(NVRMVramRequest *r)
{
    r->phys = 0; r->kva = nullptr; r->handle = nullptr; r->actualSize = 0; r->mappedTotal = 0;
    if (!fKms || !fDev) return kIOReturnNotReady;
    const NvU64 want = (r->size + 0xFFFFull) & ~0xFFFFull;
    if (!want) return kIOReturnBadArgument;
    IOLockLock(fVramLock);
    IfbVram *slot = nullptr;
    for (IfbVram &e : gIfbVram) if (!e.m) { slot = &e; break; }
    if (!slot || fVramBytes + want > fVramBudget) {
        IOLockUnlock(fVramLock);
        IFBLOG("nvAllocVram(%llu): refused (%s, %llu of %llu bytes)", want, slot ? "budget" : "table full", fVramBytes, fVramBudget);
        return kIOReturnNoMemory;
    }
    struct NvKmsKapiAllocateMemoryParams mp = {};
    NvU8 compressible = 0;
    mp.layout = NvKmsSurfaceMemoryLayoutPitch; mp.type = NVKMS_KAPI_ALLOCATION_TYPE_SCANOUT;
    mp.size = want; mp.useVideoMemory = NV_TRUE; mp.compressible = &compressible;
    struct NvKmsKapiMemory *m = fKms->allocateMemory(fDev, &mp);
    void *k = nullptr;
    NvU64 p = 0;
    if (m && fKms->mapMemory(fDev, m, NVKMS_KAPI_MAPPING_TYPE_KERNEL, &k) && k) p = fPhysForVa(k);
    bool live = false;
    if (p) {
        bzero(k, (size_t)want);
        volatile NvU64 *q = (volatile NvU64 *)k;
        q[0] = 0x5A5AA5A5C0FFEE01ull; live = q[0] == 0x5A5AA5A5C0FFEE01ull; q[0] = 0;
    }
    if (!live) {
        if (k) fKms->unmapMemory(fDev, m, NVKMS_KAPI_MAPPING_TYPE_KERNEL, k);
        if (m) fKms->freeMemory(fDev, m);
        IOLockUnlock(fVramLock);
        IFBLOG("nvAllocVram(%llu): %s", want, !m ? "allocateMemory failed" : !k ? "mapMemory failed" : !p ? "no physical address" : "the mapping is not live");
        return kIOReturnNoMemory;
    }
    *slot = { m, k, want, ++fVramCookie };
    fVramBytes += want;
    r->handle = m; r->kva = k; r->phys = p; r->actualSize = want; r->mappedTotal = fVramBytes;
    r->allocationCookie = slot->cookie;
    IOLockUnlock(fVramLock);
    if (fVramLogged < 16) { fVramLogged++; IFBLOG("nvAllocVram: %llu bytes VRAM, phys 0x%llx (%llu MB in use)", want, p, fVramBytes >> 20); }
    if (fVramLogged == 1) ifb_trail("vram1");
    return kIOReturnSuccess;
}

IOReturn NMIntelFB::vramRelease(NVRMVramRequest *r)
{
    if (!fKms || !fDev || !r->handle) return kIOReturnBadArgument;
    IOLockLock(fVramLock);
    for (IfbVram &e : gIfbVram) {
        if (e.m != r->handle || e.cookie != r->allocationCookie) continue;
        fKms->unmapMemory(fDev, e.m, NVKMS_KAPI_MAPPING_TYPE_KERNEL, e.k);
        fKms->freeMemory(fDev, e.m);
        fVramBytes -= e.n;
        e = {};
        IOLockUnlock(fVramLock);
        r->handle = nullptr; r->kva = nullptr; r->phys = 0; r->actualSize = 0; r->allocationCookie = 0;
        return kIOReturnSuccess;
    }
    IOLockUnlock(fVramLock);
    return kIOReturnBadArgument;
}

IODeviceMemory *NMIntelFB::getApertureRange(IOPixelAperture aperture)
{
    IFB_ONCE("apr");
    if (aperture != kIOFBSystemAperture) return nullptr;
    if (fAperture) return IODeviceMemory::withSubRange(fAperture, fSurf, (IOPhysicalLength)fRowBytes * fHeight);
    return IODeviceMemory::withRange(fApertureBase + fSurf, (IOPhysicalLength)fRowBytes * fHeight);
}

IOReturn NMIntelFB::getInformationForDisplayMode(IODisplayModeID mode, IODisplayModeInformation *info)
{
    IFB_ONCE("info");
    if ((mode != 1 && !(mode == 2 && hasHiDpiMode())) || !info) return kIOReturnBadArgument;
    bzero(info, sizeof(*info));
    info->maxDepthIndex = 0;
    const bool hidpiDef = hasHiDpiMode() && PE_parse_boot_argn("ifb_hidpi", nullptr, 0);
    if (mode == 2) {
        info->nominalWidth  = fWidth / 2u;
        info->nominalHeight = fHeight / 2u;
        info->flags = kDisplayModeValidFlag | kDisplayModeSafeFlag | (hidpiDef ? kDisplayModeDefaultFlag : 0u);
    } else {
        info->nominalWidth  = fWidth;
        info->nominalHeight = fHeight;
        info->flags = kDisplayModeValidFlag | kDisplayModeSafeFlag | kDisplayModeNativeFlag | (hidpiDef ? 0u : kDisplayModeDefaultFlag);
    }
    info->refreshRate = fRefresh16;
    if (!fIsHdmi) {
        uint32_t mmW = 345u, mmH = 194u;
        ifbEdpPanelMm(&mmW, &mmH);
        info->imageWidth = (UInt16)mmW;
        info->imageHeight = (UInt16)mmH;
    }
    return kIOReturnSuccess;
}

IOReturn NMIntelFB::getPixelInformation(IODisplayModeID mode, IOIndex depth, IOPixelAperture aperture, IOPixelInformation *pi)
{
    IFB_ONCE("pix");
    if ((mode != 1 && !(mode == 2 && hasHiDpiMode())) || depth != 0 || aperture != kIOFBSystemAperture || !pi) return kIOReturnUnsupportedMode;
    bzero(pi, sizeof(*pi));
    pi->bytesPerRow = fRowBytes; pi->bytesPerPlane = 0; pi->bitsPerPixel = 32; pi->pixelType = kIORGBDirectPixels;
    pi->componentCount = 3; pi->bitsPerComponent = 8;
    pi->componentMasks[0] = 0x00FF0000; pi->componentMasks[1] = 0x0000FF00; pi->componentMasks[2] = 0x000000FF;
    strlcpy(pi->pixelFormat, IO32BitDirectPixels, sizeof(pi->pixelFormat));
    pi->activeWidth = fWidth; pi->activeHeight = fHeight;
    return kIOReturnSuccess;
}

IOReturn NMIntelFB::getAttributeForConnection(IOIndex idx, IOSelect attr, uintptr_t *value)
{
    ifb_attr("gc", (uint32_t)attr);
    if (idx != 0) return kIOReturnBadArgument;
    // IODisplay::readFramebufferEDID() calls kConnectionSupportsHLDDCSense/LLDDCSense with value == NULL.
    if (!value && attr != kConnectionSupportsLLDDCSense && attr != kConnectionSupportsHLDDCSense) return kIOReturnBadArgument;
    switch (attr) {
    case kConnectionRedGammaScale: case kConnectionGreenGammaScale: case kConnectionBlueGammaScale: case kConnectionGammaScale: {
        const int cg = ifbConnGammaIdx(attr);
        value[0] = gIfbGammaScaleConn[cg]; value[1] = 0; value[2] = (uintptr_t)(1u << 16);
        if (gIfbConnGammaGetCount++ < 12) IFBLOG("conn gamma-scale get %c -> value=0x%lx min=0 max=0x10000 (#%u)", "rgb "[cg], (unsigned long)value[0], gIfbConnGammaGetCount);
        return kIOReturnSuccess;
    }
    case kConnectionEnable: *value = fIsHdmi ? (gIfbHdmiLive ? 1 : 0) : 1; return kIOReturnSuccess;
    case kConnectionCheckEnable: *value = fIsHdmi ? (gIfbHdmiLive ? 1 : 0) : 1; return kIOReturnSuccess;
    case kConnectionFlags: *value = fIsHdmi ? 0 : kIOConnectionBuiltIn; return kIOReturnSuccess;
    case kConnectionSupportsLLDDCSense: case kConnectionSupportsHLDDCSense:
        return (fIsHdmi ? true : (fWidth > 0 && fHeight > 0)) ? kIOReturnSuccess : kIOReturnUnsupported;
    // the colour answers NVRMFB gives (RGB, 8 bits per component), which WindowServer asks before compositing
    case kConnectionColorModesSupported: case kConnectionColorMode: *value = 0x00000001; return kIOReturnSuccess;
    case kConnectionColorDepthsSupported: case kConnectionControllerColorDepth: case kConnectionControllerDepthsSupported:
        *value = 0x00000002; return kIOReturnSuccess;
    default: return IOFramebuffer::getAttributeForConnection(idx, attr, value);
    }
}

// NVAccel's display pipe asks every head for its scan-out (NVRM_VRAM_FN_SCANOUT). This head answers with a CPU mapping and
// no VRAM address: phys 0 keeps NVAccel from treating Intel memory as NVIDIA VRAM (it is not in the NVIDIA card's BAR1),
// so frames reach the panel only through the copy into kva.
IOReturn NMIntelFB::callPlatformFunction(const OSSymbol *fn, bool wait, void *p1, void *p2, void *p3, void *p4)
{
    if (PE_parse_boot_argn("pga_panel", nullptr, 0) && fn && fn->isEqualTo(PG106FB_KIF_FN_INFO)) {
        auto *info = static_cast<struct pg106fb_kif_info *>(p1);
        if (!info || info->size < sizeof(*info)) return kIOReturnBadArgument;
        info->abi = PG106_KIF_ABI;
        info->head = (uint32_t)fHeadIdx;
        info->online = 1;
        info->width = fWidth;
        info->height = fHeight;
        info->pitch = fRowBytes;
        info->format = PG106_KIF_FMT_BGRA;
        info->vram_offset = 0;
        info->vram_bytes = (uint64_t)fRowBytes * fHeight;
        info->bar1_phys = 0;
        info->kva = fSurfMap ? (uint64_t)(uintptr_t)fSurfMap->getVirtualAddress() : 0;
        info->refresh_us = (uint32_t)(fFrameNs / 1000);
        info->generation = 1;
        return info->kva ? kIOReturnSuccess : kIOReturnNotReady;
    }
    if (PE_parse_boot_argn("pga_panel", nullptr, 0) && fn && fn->isEqualTo(PG106FB_KIF_FN_FLIP)) {
        auto *flip = static_cast<struct pg106fb_kif_flip *>(p1);
        if (!flip || flip->size < sizeof(*flip)) return kIOReturnBadArgument;
        if (!fSurfMap) return kIOReturnNotReady;
        struct pg106accel_kif_flip_done done = {};
        done.abi = PG106_KIF_ABI;
        done.size = sizeof(done);
        done.cookie = flip->cookie;
        done.status = kIOReturnSuccess;
        if (flip->client) {
            const OSSymbol *out = OSSymbol::withCString(PG106ACCEL_KIF_FN_FLIP_DONE);
            if (out) {
                static_cast<IOService *>(flip->client)->callPlatformFunction(
                    out, false, &done, (void *)(uintptr_t)PG106_KIF_ABI, nullptr, nullptr);
                out->release();
            }
        }
        return kIOReturnSuccess;
    }

    if (fn && fn->isEqualTo(NVRM_VRAM_FN_SCANOUT)) {
        IFB_ONCE("scan");
        NVRMVramRequest *r = (NVRMVramRequest *)p1;
        if (!r || r->version != NVRM_VRAM_ABI_VERSION) return kIOReturnBadArgument;
        if (!fSurfMap) return kIOReturnNotReady;
        r->kva = (void *)fSurfMap->getVirtualAddress();
        r->phys = 0; r->actualSize = 0;
        // intelfb-0016: with phys 0 NVAccel gave the display pipe no framebuffer resource, and WindowServer's every
        // transaction failed before reaching NVAccel ("Fallback GPU Display Pipe transaction submission failed", 186
        // times in RTX-14; nullmoth's copy path was only ever tried beside a real NVIDIA head). A VRAM block of our
        // own the size of the panel stands for the scanout, so the pipe gets a resource as an NVIDIA head's does; kva
        // stays the Intel surface, where performTransaction copies each frame. nullmoth-intelfb-scanres=0: phys 0.
        if (fDev && ifb_knob("nullmoth-intelfb-scanres", 1)) {
            if (!fScanRes.phys) {
                NVRMVramRequest q = {};
                q.version = NVRM_VRAM_ABI_VERSION; q.size = (unsigned long long)fRowBytes * fHeight;
                if (vramGrant(&q) == kIOReturnSuccess) { fScanRes = q; ifb_trail("scanres"); IFBLOG("scanout resource: VRAM phys 0x%llx (%llu bytes)", q.phys, q.actualSize); }
                else ifb_trail("scanres-fail");
            }
            if (fScanRes.phys) { r->phys = fScanRes.phys; r->actualSize = fScanRes.actualSize; r->handle = fScanRes.handle; }
        }
        r->width = fWidth; r->height = fHeight; r->pitch = fRowBytes;
        return kIOReturnSuccess;
    }
    if (fn && fn->isEqualTo(NMINTELFB_FN_RAM)) {
        NMIntelFBRamPages *r = (NMIntelFBRamPages *)p1;
        if (!r || r->version != NMINTELFB_RAM_VERSION) return kIOReturnBadArgument;
        const int mode = fRamMode;
        if (!mode) return kIOReturnNotReady;
        // mode 2: double-buffer (waits for previous flip latch); mode 3: zero-wait triple-buffer mailbox
        unsigned b = 0;
        if (mode == 2) {
            b = fFront ^ 1u;
            flipLatched(20000);
        } else if (mode == 3) {
            const uint32_t live = rd(PLANE_SURF(fPipe) + 0x10) & ~0xFFFu;
            b = (fFront + 1u) % 3u;
            if (fRamGgtt[b] == live) b = (fFront + 2u) % 3u;
        }
        r->pitch = fRowBytes; r->pages = fRamPages[b]; r->count = fRamCount; r->length = (unsigned long long)fRowBytes * fHeight;
        r->kva = fRam[b]->getBytesNoCopy();
        return kIOReturnSuccess;
    }
    // intelfb-0019: NVAccel wrote the buffer whose page list is p1; show it from the next vblank
    if (fn && fn->isEqualTo(NMINTELFB_FN_RAM_FLIP)) {
        const int mode = fRamMode;
        if (mode < 2) return kIOReturnSuccess;
        unsigned b = (unsigned)mode;
        for (unsigned i = 0; i < (unsigned)mode; i++) {
            if (p1 == (void *)fRamPages[i]) { b = i; break; }
        }
        if (b >= (unsigned)mode) return kIOReturnSuccess;
        if (fIsHdmi && !gIfbHdmiLive) return kIOReturnSuccess;
        wr(PLANE_SURF(fPipe), fRamGgtt[b] | fSurfLow);
        if (!fIsHdmi && fHdmiOn && !gIfbHdmiOwnedByHead1) wr(PLANE_SURF(fHdmiPipe), fRamGgtt[b] | fSurfLow);
        fFront = b;
        OSIncrementAtomic64(&gIfbFlips);
        return kIOReturnSuccess;
    }
    // intelfb-0011: what NVAccel asks its primary framebuffer for, answered from our NVKMS device
    if (fn && fn->isEqualTo(NVRM_GPUVA_FN_HANDLES)) {
        NVRMRmHandles *h = (NVRMRmHandles *)p1;
        if (!h || h->version != NVRM_GPUVA_ABI_VERSION) return kIOReturnBadArgument;
        if (!fDev) return kIOReturnNotReady;
        IFB_ONCE("rmh");
        h->kapiDevice = fDev; h->hClient = 0; h->hDevice = 0; h->hSubDevice = 0;
        return kIOReturnSuccess;
    }
    const bool alloc = fn && fn->isEqualTo(NVRM_VRAM_FN_ALLOC), release = fn && fn->isEqualTo(NVRM_VRAM_FN_FREE);
    if (alloc || release) {
        NVRMVramRequest *r = (NVRMVramRequest *)p1;
        if (!r || r->version != NVRM_VRAM_ABI_VERSION) return kIOReturnBadArgument;
        return alloc ? vramGrant(r) : vramRelease(r);
    }
    return IOFramebuffer::callPlatformFunction(fn, wait, p1, p2, p3, p4);
}

// intelfb-0013. CoreDisplay pairs a framebuffer with the GPU above it in the registry: under the Intel GPU the panel
// had no display pipe ("System set to use IOP but no display pipes are present", RTX-11) while NVAccel's pipes sat on
// the NVIDIA GPU with no framebuffer. NMIntelFBClaim holds the Intel GPU's framebuffer match category (so no
// IONDRVFramebuffer takes it, as NVRMFBClaim does on the NVIDIA GPU) and publishes an NVRMDisplay nub marked as the
// Intel panel under NVRM; NMIntelFB starts on that nub, as in nullmoth's virtual build, and drives the Intel GPU from
// gIfbPCI. nullmoth-intelfb-nvparent=0: no claim, NMIntelFB on the Intel GPU as before.
class NMIntelFBClaim : public IOService {
    OSDeclareDefaultStructors(NMIntelFBClaim)
public:
    IOService *probe(IOService *provider, SInt32 *score) override;
    bool start(IOService *provider) override;
    static void publishThread(void *, wait_result_t);
};
OSDefineMetaClassAndStructors(NMIntelFBClaim, IOService)

IOService *NMIntelFBClaim::probe(IOService *provider, SInt32 *score)
{
    IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider);
    uint8_t ver = 0;
    if (!PE_parse_boot_argn("pga_panel", nullptr, 0)) return nullptr;
    if (!pci || ifb_knob("nullmoth-intelfb-nvparent", 1) == 0 || !ifb_pci_ok(pci, &ver)) return nullptr;
    return IOService::probe(provider, score);
}

bool NMIntelFBClaim::start(IOService *provider)
{
    IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider);
    if (!pci || !IOService::start(provider)) return false;
    pci->retain(); gIfbPCI = pci;
    ifb_trail("claim");
    thread_t t = nullptr;
    if (kernel_thread_start(publishThread, nullptr, &t) != KERN_SUCCESS) { ifb_trail("claim-nothread"); return true; }
    thread_deallocate(t);
    return true;
}

// NVRM publishes its NVRMDisplay nubs some seconds into the boot; wait for nub 0 and add the Intel panel's beside it
void NMIntelFBClaim::publishThread(void *, wait_result_t)
{
    IOService *parent = nullptr;
    OSDictionary *m = IOService::serviceMatching("PascalGPU");
    if (m) {
        IOService *gpu = IOService::copyMatchingService(m);
        if (gpu) { parent = gpu->getProvider(); if (parent) parent->retain(); gpu->release(); }
        m->release();
    }
    IOService *nub = parent ? OSTypeAlloc(IOService) : nullptr;
    bool ok = nub && nub->init();
    if (ok) {
        nub->setName("PascalDisplay");
        nub->setProperty("PascalDisplayPanel", kOSBooleanTrue);
        nub->setProperty("nm-intel-panel", kOSBooleanTrue);
        nub->setProperty("fb-index", 0ull, 32);
        ok = nub->attach(parent);
        if (ok) nub->registerService();
    }
    ifb_trail(ok ? "pascal-nub" : "pascal-nub-fail");
    IFBLOG("claim: PascalDisplay nub %s", ok ? "published under MX350 PCI" : "failed (no PascalGPU provider)");
    OSSafeReleaseNULL(nub); OSSafeReleaseNULL(parent);
    thread_terminate(current_thread());
}

// intelfb-0014. WindowServer builds one display pipe per framebuffer that the GPU's AppleGraphicsDeviceControl lists
// in its reply to command 0x980 (nullmoth's NVRMAGDC); without an AGDC, IOPresentment logged "Unable to get AGDC
// information ... Unable to acquire map" and CoreDisplay "System set to use IOP but no display pipes are present"
// (RTX-12, with the panel already under the NVIDIA GPU). NVRMAGDC lists only NVRMFB framebuffers, so this one lists
// the panel: vendor info (1) and the framebuffer table (0x980), as NVRMAGDC answers them. Started by sysctl
// debug.nmintelfb_agdc=1 (tools/intelfb/enable.sh), in the order NVRM's auto-go uses: accelerator, AGDC, iop.
#pragma pack(push, 1)
struct IfbAgdcVendorInfo { uint32_t version; char vendor[0x20]; uint32_t vendorID, vendorClass; };
struct IfbAgdcGPUCapability {
    uint64_t portMask, portFeatureA, portFeatureB, portFeatureC;
    uint32_t countA, countB, countC, countD, maxFramebuffers;
    IOService *pciDevice;
    IOService *framebuffer[20];
};
#pragma pack(pop)
static_assert(sizeof(IfbAgdcVendorInfo) == 0x2c, "AGDCVendorInfo_t is 0x2c");
static_assert(sizeof(IfbAgdcGPUCapability) == 0xdc, "AGDCGPUCapability_t is 0xdc");

class NMIntelFBAGDC : public AppleGraphicsDeviceControl {
    OSDeclareDefaultStructors(NMIntelFBAGDC)
public:
    IOService *fPci = nullptr;
    IOService *fFBs[2] = {};
    unsigned fNumFBs = 0;
    using AppleGraphicsDeviceControl::vendor_doDeviceAttribute;
    IOReturn vendor_doDeviceAttribute(unsigned int cmd, unsigned long *in, unsigned long inSize, unsigned long *out,
                                      unsigned long *outSize, IOExternalMethodArguments *args) override;
};
OSDefineMetaClassAndStructors(NMIntelFBAGDC, AppleGraphicsDeviceControl)

static unsigned gIfbAgdcLogged = 0;

IOReturn NMIntelFBAGDC::vendor_doDeviceAttribute(unsigned int cmd, unsigned long *in, unsigned long inSize,
                                                 unsigned long *out, unsigned long *outSize, IOExternalMethodArguments *)
{
    if (cmd == 1) {
        if (!out || !outSize || *outSize != sizeof(IfbAgdcVendorInfo)) return kIOReturnBadArgument;
        IfbAgdcVendorInfo *v = (IfbAgdcVendorInfo *)out; bzero(v, sizeof *v);
        v->version = 0x30000; strlcpy(v->vendor, "NVIDIA", sizeof v->vendor); v->vendorID = 0x10de; v->vendorClass = 2;
        return kIOReturnSuccess;
    }
    if (cmd == 0x980) {
        if (!out || !outSize || *outSize != sizeof(IfbAgdcGPUCapability)) return kIOReturnBadArgument;
        IfbAgdcGPUCapability *c = (IfbAgdcGPUCapability *)out; bzero(c, sizeof *c);
        const unsigned nh = fNumFBs >= 2 ? 2u : 1u;
        c->portMask = (nh >= 2u) ? ((1ull << 1) | (1ull << 2)) : (1ull << 1);
        c->countA = c->countB = c->countC = c->countD = nh;
        c->maxFramebuffers = nh; c->pciDevice = fPci;
        for (unsigned i = 0; i < nh; i++) c->framebuffer[i] = fFBs[i];
        IFB_ONCE("agdc-980");
        return kIOReturnSuccess;
    }
    // intelfb-0015: kAGDCLinkConfig (0x921) and the plane-scaler capability (0x711)
    if (cmd == NVK5_CMD_LINKCONFIG || cmd == NVK5_CMD_FBCAPEX) {
        int why = 0;
        int32_t idxOut = -1;
        const unsigned nh = fNumFBs >= 2 ? 2u : 1u;
        struct nvk5_head hs[2] = {
            { gIfbK5s[0], sizeof gIfbK5s[0] },
            { gIfbK5s[1], sizeof gIfbK5s[1] }
        };
        int r = nvk5_answer_heads(cmd, in, inSize, out, outSize ? *outSize : 0, hs, nh, &why, &idxOut);
        if (r == NVK5_R_LINK) { IFB_ONCE("k5-link"); return kIOReturnSuccess; }
        if (r == NVK5_R_CAPS) { IFB_ONCE("k5-caps"); return kIOReturnSuccess; }
        if (r != NVK5_R_UNSUPPORTED) {
            if (gIfbAgdcLogged < 20) { gIfbAgdcLogged++; IFBLOG("AGDC K5: command %#x (idx %d) not answered (why %#x)", cmd, (int)idxOut, why); }
            return r == NVK5_R_BADARG ? kIOReturnBadArgument : kIOReturnNotFound;
        }
    }
    if (gIfbAgdcLogged < 20) { gIfbAgdcLogged++; IFBLOG("AGDC: command %#x (in %lu bytes) -> Unsupported", cmd, inSize); }
    return kIOReturnUnsupported;
}

static void ifb_agdc_auto(void *, wait_result_t)
{
    ifb_trail("agdc-wait");
    // Head 0's ifb_ram_register() (including hdmiSet(1) + ifb_publish_hdmi_nub()) has already completed.
    // 0.2.5: keep waiting for head 1's NMIntelFB::startReal() (up to 5 s) so dual-head always gets heads=2,
    // but poll in 10 ms steps instead of 100 ms; on single-head / ifb_nohdmi=1, cut the 200 ms sleep to 10 ms.
    if (gIfbHdmiNubPublished) {
        for (int i = 0; i < 500 && (!gIfbNubFBs[1] || !gIfbHead1Ready); i++) IOSleep(10);
    } else {
        IOSleep(10);
    }
    ifb_agdc_up(nullptr, 0);
}

static void ifb_agdc_up(void *, wait_result_t)
{
    IOService *fb0 = gIfbNubFBs[0] ? gIfbNubFBs[0] : gIfbNubFB;
    IOService *fb1 = gIfbNubFBs[1];
    IOService *pci = fb0 ? fb0->getProvider() : nullptr;
    for (int hops = 0; pci && !OSDynamicCast(IOPCIDevice, pci) && hops < 8; hops++) pci = pci->getProvider();
    NMIntelFBAGDC *d = (fb0 && OSDynamicCast(IOPCIDevice, pci)) ? OSTypeAlloc(NMIntelFBAGDC) : nullptr;
    int st = !d ? -1 : !d->init(nullptr) ? -2 : 0;
    if (!st) {
        d->fPci = pci;
        d->fFBs[0] = fb0;
        d->fFBs[1] = fb1;
        d->fNumFBs = fb1 ? 2u : 1u;
        if (!d->attach(pci)) st = -3;
        else if (!d->start(pci)) { d->detach(pci); st = -4; }
        else st = 1;
    }
    if (st != 1) OSSafeReleaseNULL(d);   // an AGDC that came up stays until the next boot
    gIfbAgdcState = st;
    if (fb0) {
        fb0->setProperty("NMIntelFBAGDCUp", st == 1 ? kOSBooleanTrue : kOSBooleanFalse);
        fb0->setProperty("NMIntelFBAGDCState", st, 32);
    }
    if (fb1) {
        fb1->setProperty("NMIntelFBAGDCUp", st == 1 ? kOSBooleanTrue : kOSBooleanFalse);
        fb1->setProperty("NMIntelFBAGDCState", st, 32);
    }
    ifb_trail(st == 1 ? (fb1 ? "agdc-h2" : "agdc-h1") : "agdc-fail");
    IFBLOG("AGDC: %s (state %d, heads %u) on %s", st == 1 ? "UP" : "not started", st, fb1 ? 2u : 1u, pci ? pci->getName() : "no NVIDIA PCI device");
    thread_terminate(current_thread());
}

static int ifb_agdc_sysctl SYSCTL_HANDLER_ARGS
{
    int v = gIfbAgdcState, err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr) return err;
    if (v != 1) return EINVAL;
    if (gIfbAgdcState == 1 || gIfbAgdcState == 2) return 0;
    if (!gIfbNubFB) return ENXIO;
    gIfbAgdcState = 2;
    thread_t t = nullptr;
    if (kernel_thread_start(ifb_agdc_up, nullptr, &t) != KERN_SUCCESS) { gIfbAgdcState = -5; return ENOMEM; }
    thread_deallocate(t);
    return 0;
}
SYSCTL_PROC(_debug, OID_AUTO, nmintelfb_agdc, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 0,
            ifb_agdc_sysctl, "I", "1 = list the Intel panel in an AppleGraphicsDeviceControl on the NVIDIA GPU (1 up, 2 starting, < 0 failed)");
static void ifb_agdc_register(bool on)
{
    if (on) sysctl_register_oid(&sysctl__debug_nmintelfb_agdc); else sysctl_unregister_oid(&sysctl__debug_nmintelfb_agdc);
}

// intelfb-0017. GGTT entries live behind the register BAR at half its size (8 MiB here, i915 gen6_gttadr_offset), one
// 64-bit PTE per 4 KiB: phys | present (gen8_ggtt_pte_encode). Display 11+ maps them uncached, as our BAR0 map is;
// GFX_FLSH_CNTL_GEN6 (0x101008) = 1 flushes the GGTT TLBs as the GuC path does.
void NMIntelFB::ramPtes(unsigned b, bool ours)
{
    volatile uint64_t *g = (volatile uint64_t *)(fRegs + 0x800000) + (fRamGgtt[b] >> 12);
    for (unsigned i = 0; i < fRamCount; i++) g[i] = ours ? (fRamPages[b][i] | 1ull) : fOldPte[b][i];
    *(volatile uint32_t *)(fRegs + 0x101008) = 1;
    (void)g[fRamCount - 1];   // posts the writes
}

// intelfb-0019: PLANE_SURFLIVE (PLANE_SURF + 0x10) is the address the plane is scanning now; equal to the front
// buffer once the last flip latched at a vblank. Waits up to wantUs.
bool NMIntelFB::flipLatched(unsigned wantUs)
{
    const uint32_t want = fRamGgtt[fFront];
    if ((rd(PLANE_SURF(fPipe) + 0x10) & ~0xFFFu) == want) return true;
    OSIncrementAtomic64(&gIfbFlipWaits);
    const uint64_t t0 = mach_absolute_time();
    uint64_t step250us; nanoseconds_to_absolutetime(250000ull, &step250us);
    for (unsigned us = 0; us < wantUs; us += 250) {
        assert_wait_deadline((event_t)&fFront, THREAD_UNINT, mach_absolute_time() + step250us);
        thread_block(THREAD_CONTINUE_NULL);
        if ((rd(PLANE_SURF(fPipe) + 0x10) & ~0xFFFu) == want) {
            uint64_t ns; absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
            OSAddAtomic64((SInt64)(ns / 1000), &gIfbFlipWaitUs);
            return true;
        }
    }
    OSIncrementAtomic64(&gIfbFlipLate);
    return false;
}

// Allocates buffer b if needed, fills it with the picture on the panel, saves the GGTT entries at fRamGgtt[b] and
// points them at it. 0 or < 0 as ramSet.
int NMIntelFB::ramMap(unsigned b)
{
    const unsigned long long len = (unsigned long long)fRowBytes * fHeight;
    const unsigned n = fRamCount;
    if (fMMIO->getLength() < 0x800000ull + ((fRamGgtt[b] >> 12) + (unsigned long long)n) * 8) return -2;
    if (!fRam[b]) {
        // physically contiguous when it can be, so the copy engine makes one run
        const IOOptionBits o = kIODirectionInOut;
        IOBufferMemoryDescriptor *m = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, o | kIOMemoryPhysicallyContiguous, (vm_size_t)n * 4096, 0x7FFFFFF000ull);
        if (!m) m = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, o, (vm_size_t)n * 4096, 0x7FFFFFF000ull);
        if (!m) return -3;
        if (m->prepare() != kIOReturnSuccess) { m->release(); return -3; }
        unsigned long long *pg = IONew(unsigned long long, n), *old = IONew(unsigned long long, n);
        bool ok = pg && old;
        for (unsigned i = 0; ok && i < n; i++) {
            IOByteCount sl = 0;
            pg[i] = m->getPhysicalSegment((IOByteCount)i * 4096, &sl, kIOMemoryMapperNone);
            ok = pg[i] && !(pg[i] & 0xFFF);
        }
        if (!ok) { if (pg) IODelete(pg, unsigned long long, n); if (old) IODelete(old, unsigned long long, n); m->complete(); m->release(); return -4; }
        unsigned runs = 1; for (unsigned i = 1; i < n; i++) if (pg[i] != pg[i - 1] + 4096) runs++;
        fRam[b] = m; fRamPages[b] = pg; fOldPte[b] = old;
        IFBLOG("ram scanout: buffer %u, %u pages at 0x%llx in %u run(s)", b, n, pg[0], runs);
    }
    volatile uint64_t *g = (volatile uint64_t *)(fRegs + 0x800000) + (fRamGgtt[b] >> 12);
    for (unsigned i = 0; i < n; i++) fOldPte[b][i] = g[i];
    // Head 1 (HDMI) starts with a clean black buffer (GGTT 0x02000000+ is unmapped until ramPtes);
    // Head 0 copies the firmware picture so the switch shows no black frame.
    if (fIsHdmi) bzero(fRam[b]->getBytesNoCopy(), (size_t)len);
    else memcpy(fRam[b]->getBytesNoCopy(), b ? fRam[0]->getBytesNoCopy() : (const void *)fSurfMap->getVirtualAddress(), (size_t)len);
    // the display does not snoop CPU caches: push the copy out to RAM (the copy engine's writes reach RAM themselves)
    ifbFlushRange(fRam[b]->getBytesNoCopy(), len);
    __asm__ volatile("mfence" ::: "memory");
    ramPtes(b, true);
    for (unsigned i = 0; i < n; i++) if (g[i] != (fRamPages[b][i] | 1ull)) {
        ramPtes(b, false);
        IFBLOG("ram scanout: GGTT entry %u of buffer %u read back 0x%llx, not 0x%llx - old entries restored", i, b, (unsigned long long)g[i], fRamPages[b][i] | 1ull);
        return -5;
    }
    IFBLOG("ram scanout: GGTT 0x%x..0x%x now buffer %u (old PTE[0] 0x%llx)", fRamGgtt[b], fRamGgtt[b] + n * 4096, b, fOldPte[b][0]);
    return 0;
}

// 0 firmware pages, 1 one RAM buffer, 2 two flipped; returns the mode now, or < 0 why it would not go up (the mode
// reached so far stays)
int NMIntelFB::ramSet(int mode)
{
    if (mode < 0 || mode > 3) return -1;
    if (mode && (!fRegs || !fSurfMap || fVer < 9)) return -1;
    const unsigned long long len = (unsigned long long)fRowBytes * fHeight;
    if (mode && !fRamCount) {
        fRamCount = (unsigned)((len + 4095) >> 12);
        fRamGgtt[0] = fSurf;
        // linear planes need 256 KiB alignment (i915 intel_linear_alignment); 2 MiB-aligned slots
        fRamGgtt[1] = (uint32_t)((fSurf + (unsigned long long)fRamCount * 4096 + 0x1FFFFF) & ~0x1FFFFFull);
        fRamGgtt[2] = (uint32_t)((fRamGgtt[1] + (unsigned long long)fRamCount * 4096 + 0x1FFFFF) & ~0x1FFFFFull);
        fSurfLow = rd(PLANE_SURF(fPipe)) & 0xFFFu;
    }
    if (mode == 3 && !PE_parse_boot_argn("ifb_ram3_force", nullptr, 0)) {
        const unsigned long long end2 = (unsigned long long)fRamGgtt[2] + (unsigned long long)fRamCount * 4096ull;
        if (end2 > 0x2000000ull) {
            IFBLOG("ram scanout: capping mode 3 -> 2 (slot 2 end 0x%llx exceeds 32 MiB GGTT; pass ifb_ram3_force=1 to override)", end2);
            mode = 2;
        }
    }
    while (fRamMode > mode) {
        if (fRamMode == 3) {
            fRamMode = 2;
            wr(PLANE_SURF(fPipe), fRamGgtt[0] | fSurfLow); fFront = 0;
            if (!fIsHdmi && fHdmiOn && !gIfbHdmiOwnedByHead1) wr(PLANE_SURF(fHdmiPipe), fRamGgtt[0] | fSurfLow);
            flipLatched(50000);
            ramPtes(2, false);
            IFBLOG("ram scanout: triple-buffer off, two buffers"); ifb_trail("tbuf-off");
        } else if (fRamMode == 2) {
            // back to buffer 0 at the firmware's offset before buffer 1's entries go
            fRamMode = 1;
            wr(PLANE_SURF(fPipe), fRamGgtt[0] | fSurfLow); fFront = 0;
            if (!fIsHdmi && fHdmiOn && !gIfbHdmiOwnedByHead1) wr(PLANE_SURF(fHdmiPipe), fRamGgtt[0] | fSurfLow);
            flipLatched(50000);
            ramPtes(1, false);
            IFBLOG("ram scanout: flipping off, one buffer"); ifb_trail("flip-off");
        } else {
            fRamMode = 0;
            ramPtes(0, false);
            IFBLOG("ram scanout off: GGTT back to the firmware's pages"); ifb_trail("ram-off");
        }
    }
    while (fRamMode < mode) {
        const unsigned b = (unsigned)fRamMode;
        if (int r = ramMap(b)) return r;
        if (b == 0) { fFront = 0; fRamMode = 1; ifb_trail("ram-on"); }
        else if (b == 1) { fFront = 0; fRamMode = 2; IFBLOG("ram scanout: flipping between GGTT 0x%x and 0x%x", fRamGgtt[0], fRamGgtt[1]); ifb_trail("flip-on"); }
        else { fRamMode = 3; IFBLOG("ram scanout: triple-buffer mailbox GGTT 0x%x / 0x%x / 0x%x", fRamGgtt[0], fRamGgtt[1], fRamGgtt[2]); ifb_trail("tbuf-on"); }
    }
    return fRamMode;
}

static int gIfbRamState;
static volatile SInt32 gIfbRamBusy;
static int ifb_ram_sysctl SYSCTL_HANDLER_ARGS
{
    int v = gIfbRamState, err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr) return err;
    if (v < 0 || v > 3) return EINVAL;
    NMIntelFB *fb = gIfbRamFB;
    if (!fb) return ENXIO;
    if (!OSCompareAndSwap(0, 1, &gIfbRamBusy)) return EBUSY;
    gIfbRamState = fb->ramSet(v);
    gIfbRamBusy = 0;
    return gIfbRamState < 0 ? EIO : 0;
}
static int ifb_regs_sysctl SYSCTL_HANDLER_ARGS
{
    char b[384] = "no panel";
    if (NMIntelFB *fb = gIfbRamFB) fb->regsInto(b, sizeof b);
    return sysctl_handle_string(oidp, b, sizeof b, req);
}
SYSCTL_PROC(_debug, OID_AUTO, nmintelfb_regs, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
            ifb_regs_sysctl, "A", "intelfb-0018: pipe, plane, panel power, backlight PWM and the first scan-out PTE");
SYSCTL_PROC(_debug, OID_AUTO, nmintelfb_ram, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 0,
            ifb_ram_sysctl, "I", "1 = the panel scans out of RAM that NVAccel's copy engine writes, 2 = two such buffers flipped at vblank (0 off, < 0 failed)");
SYSCTL_QUAD(_debug, OID_AUTO, nmintelfb_flips, CTLFLAG_RD | CTLFLAG_LOCKED, (SInt64 *)&gIfbFlips, "intelfb-0019: flips to the buffer NVAccel just wrote");
SYSCTL_QUAD(_debug, OID_AUTO, nmintelfb_flip_waits, CTLFLAG_RD | CTLFLAG_LOCKED, (SInt64 *)&gIfbFlipWaits, "frames that waited for the previous flip to reach the panel");
SYSCTL_QUAD(_debug, OID_AUTO, nmintelfb_flip_wait_us, CTLFLAG_RD | CTLFLAG_LOCKED, (SInt64 *)&gIfbFlipWaitUs, "microseconds spent in those waits");
SYSCTL_QUAD(_debug, OID_AUTO, nmintelfb_flip_late, CTLFLAG_RD | CTLFLAG_LOCKED, (SInt64 *)&gIfbFlipLate, "waits given up after 20 ms (that frame may tear)");
static int ifb_cur_sysctl SYSCTL_HANDLER_ARGS
{
    char b[320] = "no cursor";
    if (NMIntelFB *fb = gIfbRamFB) fb->curRegsInto(b, sizeof b);
    return sysctl_handle_string(oidp, b, sizeof b, req);
}
SYSCTL_PROC(_debug, OID_AUTO, nmintelfb_cur, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
            ifb_cur_sysctl, "A", "Gen9 hardware cursor: DDB, watermark and CUR_* register state");
static int ifb_curplane_sysctl SYSCTL_HANDLER_ARGS
{
    int v = 0;
    if (NMIntelFB *fb0 = gIfbRamFB) v = fb0->curPlaneEnabled() ? 1 : 0;
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr) return err;
    NMIntelFB *fb = gIfbRamFB;
    if (!fb) return ENXIO;
    fb->setCurPlane(v != 0);
    return 0;
}
SYSCTL_PROC(_debug, OID_AUTO, nmintelfb_curplane, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 0,
            ifb_curplane_sysctl, "I", "1 = program the Gen9 cursor plane (WM/DDB/CUR_CTL/POS/BASE), 0 = protocol only, plane off");
static volatile SInt32 gIfbHdmiBusy;
static int ifb_hdmi_sysctl SYSCTL_HANDLER_ARGS
{
    int v = 0;
    if (NMIntelFB *fb0 = gIfbRamFB) v = fb0->hdmiEnabled() ? 1 : 0;
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr) return err;
    if (v < 0 || v > 4) return EINVAL;
    NMIntelFB *fb = gIfbRamFB;
    if (!fb) return ENXIO;
    if (!OSCompareAndSwap(0, 1, &gIfbHdmiBusy)) return EBUSY;
    int r = 0;
    if (v == 3) {
        r = fb->hdmiSet(0);
    } else if (v == 4) {
        if (NMIntelFB *h1 = OSDynamicCast(NMIntelFB, gIfbNubFBs[1])) h1->hdmiNotifyHead1(false);
        else gIfbHdmiLive = false;
    } else {
        r = fb->hdmiSet(v);
        if (NMIntelFB *h1 = OSDynamicCast(NMIntelFB, gIfbNubFBs[1])) {
            h1->hdmiNotifyHead1(fb->hdmiEnabled());
        } else {
            gIfbHdmiLive = fb->hdmiEnabled();
        }
    }
    gIfbHdmiBusy = 0;
    return r < 0 ? EIO : 0;
}
static int ifb_hdmi_info_sysctl SYSCTL_HANDLER_ARGS
{
    char b[512] = "no panel";
    if (NMIntelFB *fb = gIfbRamFB) fb->hdmiInfoInto(b, sizeof b);
    return sysctl_handle_string(oidp, b, sizeof b, req);
}
SYSCTL_PROC(_debug, OID_AUTO, nmintelfb_hdmi, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 0,
            ifb_hdmi_sysctl, "I", "0 = off, 1 = enable Gen9 Pipe B HDMI mirror, 2 = force reprobe/relight");
SYSCTL_PROC(_debug, OID_AUTO, nmintelfb_hdmi_info, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
            ifb_hdmi_info_sysctl, "A", "Gen9 Pipe B HDMI status, EDID, DPLL1, HPD and register telemetry");
static void ifb_publish_hdmi_nub(IOService *head0)
{
    if (gIfbHdmiNubPublished || !head0) return;
    uint32_t noHdmi = 0;
    PE_parse_boot_argn("ifb_nohdmi", &noHdmi, sizeof noHdmi);
    if (noHdmi) { IFBLOG("hdmi-ext: skipped PascalDisplayHDMI nub (ifb_nohdmi=1)"); return; }
    IOService *pci = head0->getProvider();
    for (int hops = 0; pci && !OSDynamicCast(IOPCIDevice, pci) && hops < 8; hops++) pci = pci->getProvider();
    if (!OSDynamicCast(IOPCIDevice, pci)) { IFBLOG("hdmi-ext: no MX350 PCI parent for head 1 nub"); return; }
    IOService *nub = OSTypeAlloc(IOService);
    bool ok = nub && nub->init();
    if (ok) {
        nub->setName("PascalDisplayHDMI");
        nub->setProperty("PascalDisplayPanel", kOSBooleanTrue);
        nub->setProperty("nm-intel-panel", kOSBooleanTrue);
        nub->setProperty("nm-intel-hdmi", kOSBooleanTrue);
        nub->setProperty("fb-index", 1ull, 32);
        ok = nub->attach(pci);
        if (ok) { gIfbHdmiNubPublished = true; nub->registerService(); }
    }
    IFBLOG("hdmi-ext: PascalDisplayHDMI nub %s under %s", ok ? "published" : "FAILED", pci->getName());
    OSSafeReleaseNULL(nub);
}

static void ifb_ram_register(NMIntelFB *fb)
{
    sysctl_oid *o[] = { &sysctl__debug_nmintelfb_ram, &sysctl__debug_nmintelfb_regs, &sysctl__debug_nmintelfb_flips,
                        &sysctl__debug_nmintelfb_flip_waits, &sysctl__debug_nmintelfb_flip_wait_us, &sysctl__debug_nmintelfb_flip_late,
                        &sysctl__debug_nmintelfb_cur, &sysctl__debug_nmintelfb_curplane,
                        &sysctl__debug_nmintelfb_hdmi, &sysctl__debug_nmintelfb_hdmi_info };
    if (fb && !gIfbRamFB) {
        gIfbRamFB = fb;
        for (sysctl_oid *x : o) sysctl_register_oid(x);
        if (PE_parse_boot_argn("pga_panel", nullptr, 0)) {
            gIfbRamState = fb->ramSet(3);
            uint32_t hdmiDefault = 1;
            PE_parse_boot_argn("ifb_hdmi", &hdmiDefault, sizeof hdmiDefault);
            if (hdmiDefault) {
                int hr = fb->hdmiSet(1);
                gIfbHdmiLive = (hr > 0 && fb->hdmiEnabled());
                uint32_t hdmiExt = 1;
                PE_parse_boot_argn("ifb_hdmi_ext", &hdmiExt, sizeof hdmiExt);
                // Always publish Head 1 nub when extended mode is enabled so AGDC & PG106Accel
                // pre-pair Pipe B for instant post-boot hotplug (kConnectionEnable reports 0 when unplugged).
                if (hdmiExt) ifb_publish_hdmi_nub(fb);
                fb->hdmiStartHotplugPoll();
            }
        }
    }
    else if (!fb && gIfbRamFB) { for (sysctl_oid *x : o) sysctl_unregister_oid(x); gIfbRamFB = nullptr; }
}

#ifdef NMINTELFB_VIRTUAL
// Test loader: attaches a virtual panel under the NVIDIA PCI device on demand, the way the real driver will place the
// Intel panel so WindowServer composites it on the NVIDIA accelerator.
class NMIntelFBLoader : public IOService {
    OSDeclareDefaultStructors(NMIntelFBLoader)
public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
};
OSDefineMetaClassAndStructors(NMIntelFBLoader, IOService)
static int gAttach = 0;
static int nmintelfb_attach_sysctl SYSCTL_HANDLER_ARGS
{
    int v = gAttach, err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr || v != 1 || gAttach == 1) return err;
    // A spare NVRMDisplay nub under NVRM (NVRM's own class), marked as the Intel panel: NMIntelFB claims it ahead of
    // NVRMFB, so the panel sits where NVRMFB does (GPU -> NVRM -> NVRMDisplay -> framebuffer). Starting a framebuffer
    // directly on the NVIDIA PCI device hung the kernel.
    IOService *nub0 = nullptr, *nvrm = nullptr;
    if (OSDictionary *m = IOService::serviceMatching("NVRMDisplay")) {
        if (OSIterator *it = IOService::getMatchingServices(m)) {
            while (OSObject *o = it->getNextObject()) {
                IOService *n = OSDynamicCast(IOService, o);
                OSNumber *fi = n ? OSDynamicCast(OSNumber, n->getProperty("fb-index")) : nullptr;
                if (fi && fi->unsigned32BitValue() == 0) { nub0 = n; nub0->retain(); break; }
            }
            it->release();
        }
        m->release();
    }
    if (nub0) { nvrm = nub0->getProvider(); if (nvrm) nvrm->retain(); }
    if (!nub0 || !nvrm) { OSSafeReleaseNULL(nub0); OSSafeReleaseNULL(nvrm); IFBLOG("attach: no NVRMDisplay 0 / NVRM"); return ENODEV; }
    IOService *nub = OSDynamicCast(IOService, OSMetaClass::allocClassWithName("NVRMDisplay"));
    if (!nub || !nub->init()) { OSSafeReleaseNULL(nub); nub0->release(); nvrm->release(); return ENOMEM; }
    static const char *const kCopy[] = {"nvkms-kapi", "gpu-id", "phys-for-va"};
    for (const char *k : kCopy) if (OSObject *v = nub0->getProperty(k)) nub->setProperty(k, v);
    nub->setProperty("fb-index", 4ull, 32);
    nub->setProperty("nm-intel-panel", kOSBooleanTrue);
    nub0->release();
    if (!nub->attach(nvrm)) { nub->release(); nvrm->release(); return EIO; }
    nvrm->release();
    nub->registerService();
    nub->release();
    gAttach = 1;
    IFBLOG("attach: Intel-panel NVRMDisplay nub published under NVRM");
    return 0;
}
SYSCTL_PROC(_debug, OID_AUTO, nmintelfb_attach, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 0,
            nmintelfb_attach_sysctl, "I", "1 = attach the virtual panel under the NVIDIA display device (test build)");
bool NMIntelFBLoader::start(IOService *provider)
{
    if (!IOService::start(provider)) return false;
    sysctl_register_oid(&sysctl__debug_nmintelfb_attach);
    IFBLOG("loader idle until debug.nmintelfb_attach=1");
    return true;
}
void NMIntelFBLoader::stop(IOService *provider)
{
    sysctl_unregister_oid(&sysctl__debug_nmintelfb_attach);
    IOService::stop(provider);
}
#endif


// Intel Gen9+ 128x128 ARGB8888 hardware cursor plane implementation
void NMIntelFB::curPtes(bool ours)
{
    if (!fRegs || !fCurGgtt) return;
    volatile uint64_t *g = (volatile uint64_t *)(fRegs + 0x800000) + (fCurGgtt >> 12);
    for (unsigned i = 0; i < 16; i++) g[i] = ours ? (fCurPages[i] | 1ull) : fCurOldPte[i];
    *(volatile uint32_t *)(fRegs + 0x101008) = 1;
    (void)g[15];
}

bool NMIntelFB::curInit()
{
    if (!fRegs || fPipe < 0 || fVer < 9 || !fMMIO) return false;
    uint32_t knob = 1;
    PE_parse_boot_argn("ifb_hwcursor", &knob, sizeof(knob));
    if (!knob) { IFBLOG("hwcursor: disabled by ifb_hwcursor=0"); return false; }

    // Place the 16 KiB cursor buffer after BOTH RAM scanout buffers in the GGTT. With debug.nmintelfb_ram=2
// buffer 0 sits at fSurf (firmware offset) and buffer 1 2 MiB past its end; placing the cursor at 0x800000
// (the old single-buffer spot) overwrote buffer 1's PTEs and made flips scan out cursor pages.
    const unsigned long long fbLen = (unsigned long long)fRowBytes * fHeight;
    const unsigned long long fbPages = (fbLen + 4095ull) & ~4095ull;
    const unsigned long long ram1 = ((uint64_t)fSurf + fbPages + 0x1FFFFFull) & ~0x1FFFFFull;
    const unsigned long long ram2 = (ram1 + fbPages + 0x1FFFFFull) & ~0x1FFFFFull;
    const unsigned long long curBase = (ram2 + fbPages + 0x1FFFFFull) & ~0x1FFFFFull;
    if (curBase + 65536ull > fApertureLen || curBase > 0xFFFFFFFFull) {
        IFBLOG("hwcursor: ggtt 0x%llx past aperture 0x%llx", curBase, (unsigned long long)fApertureLen);
        return false;
    }
    const uint32_t ggtt = (uint32_t)curBase;
    if (fMMIO->getLength() < 0x800000ull + ((uint64_t)(ggtt >> 12) + 16ull) * 8ull) {
        IFBLOG("hwcursor: ggtt 0x%x past MMIO len 0x%llx", ggtt, (unsigned long long)fMMIO->getLength());
        return false;
    }

    IOBufferMemoryDescriptor *m = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous, 65536, 0x7FFFFFF000ull);
    if (!m) m = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, kIODirectionInOut, 65536, 0x7FFFFFF000ull);
    if (!m) { IFBLOG("hwcursor: alloc failed"); return false; }
    if (m->prepare() != kIOReturnSuccess) { m->release(); IFBLOG("hwcursor: prepare failed"); return false; }

    bool ok = true;
    for (unsigned i = 0; i < 16; i++) {
        IOByteCount sl = 0;
        fCurPages[i] = m->getPhysicalSegment((IOByteCount)i * 4096, &sl, kIOMemoryMapperNone);
        if (!fCurPages[i] || (fCurPages[i] & 0xFFF)) { ok = false; break; }
    }
    if (!ok) { m->complete(); m->release(); IFBLOG("hwcursor: bad phys pages"); return false; }

    bzero(m->getBytesNoCopy(), 65536);
    ifbFlushRange(m->getBytesNoCopy(), 65536);
    __asm__ volatile("mfence" ::: "memory");

    fCurGgtt = ggtt;
    volatile uint64_t *g = (volatile uint64_t *)(fRegs + 0x800000) + (fCurGgtt >> 12);
    for (unsigned i = 0; i < 16; i++) fCurOldPte[i] = g[i];
    curPtes(true);
    for (unsigned i = 0; i < 16; i++) {
        if (g[i] != (fCurPages[i] | 1ull)) {
            curPtes(false);
            fCurGgtt = 0;
            m->complete(); m->release();
            IFBLOG("hwcursor: GGTT readback mismatch at %u", i);
            return false;
        }
    }

    fCurBuf = m;
    fCurTmp = (uint32_t *)IOMalloc(65536);
    if (!fCurTmp) {
        curPtes(false);
        fCurBuf = nullptr; fCurGgtt = 0;
        m->complete(); m->release();
        IFBLOG("hwcursor: conversion staging alloc failed");
        return false;
    }
    bzero(fCurTmp, 65536);

    // Gen9+ display DDB: give the cursor plane a slice inside the 508 usable blocks of this LP display
    // (dbuf.size = 512 - 4 blocks reserved for the bypass path). PLANE_BUF_CFG_1_A at 0x7027c: start bits 12:0,
    // end-1 bits 28:16. The primary plane owns 0..446 here; the cursor must stay <= 508 (446..510 overran the
    // reserved top blocks and caused display FIFO corruption/underrun). The watermark below asks for 32 blocks /
    // 31 lines, so the allocation must be larger than the watermark (Bspec: blocks >= allocation is invalid).
    const uint32_t kDdbUsable = 508u;
    const uint32_t pcfg = rd(0x7027Cu + (uint32_t)fPipe * 0x1000u);
    const uint32_t ps = pcfg & 0x1FFFu, pr = (pcfg >> 16) & 0x1FFFu;
    const uint32_t pe = pr ? pr + 1u : 0u;
    if (fIsHdmi) {
        fCurDdbStart = 470u; fCurDdbEnd = 508u; fCurDdbOk = true;
    } else if (pe && pe + 40u <= kDdbUsable) {
        uint32_t want = pe + 64u;
        if (want > kDdbUsable) want = kDdbUsable;
        fCurDdbStart = pe; fCurDdbEnd = want; fCurDdbOk = true;
    } else if (ps >= 48u && ps <= kDdbUsable) {
        fCurDdbStart = ps - 48u; fCurDdbEnd = ps; fCurDdbOk = true;
    }

    fCurReady = true;
    fCurVisible = false;
    if (!fIsHdmi || gIfbHdmiLive) {
        wr(CUR_CTL(fPipe), 0u);
        wr(CUR_POS(fPipe), 0u);
        wr(CUR_BASE(fPipe), fCurGgtt);
    }
    IFBLOG("hwcursor: Gen%d pipe %c 128x128 ARGB ready at GGTT 0x%x (phys 0x%llx), aperture 0x%llx mmio 0x%llx pcfg=0x%08x prim %u..%u curDdb %u..%u ok=%d",
           fVer, 'A' + fPipe, fCurGgtt, fCurPages[0], (unsigned long long)fApertureLen, (unsigned long long)fMMIO->getLength(),
           pcfg, ps, pe, fCurDdbStart, fCurDdbEnd, fCurDdbOk ? 1 : 0);

    // Default ON: the hardware cursor protocol is verified working (IOFBCursorInfo populated, WindowServer calling
    // setCursorImage(frame)/setCursorState, CURSURFLIVE following CURBASE). ifb_curplane=0 remains a safe off switch.
    // Only touch Pipe B cursor hardware on Head 1 when HDMI is actually live
    if (fIsHdmi && !gIfbHdmiLive) return true;
    uint32_t planeDefault = 1;
    PE_parse_boot_argn("ifb_curplane", &planeDefault, sizeof planeDefault);
    if (planeDefault) curApplyPlane(true);
    return true;
}

void NMIntelFB::curFree()
{
    if (fCurReady && fRegs && fPipe >= 0) {
        wr(CUR_CTL(fPipe), 0u);
        wr(CUR_BASE(fPipe), 0u);
        curPtes(false);
    }
    fCurReady = false;
    fCurVisible = false;
    fCurPlaneOn = false;
    fCurGgtt = 0;
    if (fCurTmp) { IOFree(fCurTmp, 65536); fCurTmp = nullptr; }
    if (fCurBuf) { fCurBuf->complete(); OSSafeReleaseNULL(fCurBuf); }
}

IOReturn NMIntelFB::setCursorImage(void *cursorImage)
{
    const SInt64 n = OSIncrementAtomic64(&fCurImgCnt) + 1;
    if (!fCurReady || !fCurBuf || !fCurTmp || !fRegs || fPipe < 0) {
        static unsigned sBadState = 0; if (++sBadState <= 8) IFBLOG("hwcursor: image bad-state call %lld ready=%d buf=%p tmp=%p pipe=%d", (long long)n, fCurReady?1:0, fCurBuf, fCurTmp, fPipe);
        return kIOReturnUnsupported;
    }
    // cursorImage is the shared-memory frame index 0/1 (not a pointer). convertCursorImage() reads
    // __private->cursorImages[frame], converts it into our 32-bit descriptor, and ALSO records the descriptor in the
    // IOFBCursorInfo property when IOFramebuffer::postOpen() is probing (testingCursor); returning Unsupported for
    // that probe is the normal path, just as NVRMFB does.
    IOHardwareCursorDescriptor desc;
    bzero(&desc, sizeof(desc));
    desc.majorVersion = kHardwareCursorDescriptorMajorVersion;
    desc.minorVersion = kHardwareCursorDescriptorMinorVersion;
    desc.height = 128;
    desc.width = 128;
    desc.bitDepth = 32;
    desc.maskBitDepth = 0;
    desc.colorEncodings = nullptr;
    desc.numColors = 0;
    desc.flags = 0;
    desc.supportedSpecialEncodings = kTransparentEncodedPixel;

    IOHardwareCursorInfo info;
    bzero(&info, sizeof(info));
    info.majorVersion = kHardwareCursorInfoMajorVersion;
    info.minorVersion = kHardwareCursorInfoMinorVersion;
    info.hardwareCursorData = (UInt8 *)fCurTmp;
    bzero(fCurTmp, 65536);
    if (!convertCursorImage(cursorImage, &desc, &info)) {
        static unsigned sCurFail = 0;
        (void)OSIncrementAtomic64(&fCurFailCnt);
        if (++sCurFail <= 8) IFBLOG("hwcursor: convertCursorImage declined #%u frame %lu", sCurFail, (unsigned long)(uintptr_t)cursorImage);
        if (fCurPlaneOn && fCurVisible && (!fIsHdmi || gIfbHdmiLive)) { wr(CUR_CTL(fPipe), 0u); wr(CUR_BASE(fPipe), 0u); fCurVisible = false; }
        return kIOReturnUnsupported;
    }

    uint32_t cw = info.cursorWidth, ch = info.cursorHeight;
    if (!cw || !ch || cw > 128 || ch > 128) {
        static unsigned sDimFail = 0;
        if (++sDimFail <= 4) IFBLOG("hwcursor: image %ux%u does not fit 128x128 plane", cw, ch);
        if (OSNumber *num = OSNumber::withNumber((uint64_t)(uintptr_t)cw * 1000u + ch, 64)) { setProperty("NMIntelFBCursorImgTooBig", num); num->release(); }
        if (fCurPlaneOn && fCurVisible && (!fIsHdmi || gIfbHdmiLive)) { wr(CUR_CTL(fPipe), 0u); wr(CUR_BASE(fPipe), 0u); fCurVisible = false; }
        return kIOReturnUnsupported;
    }
    uint32_t *dst = (uint32_t *)fCurBuf->getBytesNoCopy();
    if (!dst) return kIOReturnNoMemory;
    const uint32_t dirtyH = (ch > fCurPrevH) ? ch : fCurPrevH;
    const size_t dirtyBytes = (size_t)(dirtyH > 128u ? 128u : dirtyH) * 512u;
    bzero(dst, dirtyBytes);
    // convertCursorImage returns straight-alpha 32-bit ARGB packed with cw stride; the Gen9 plane wants premultiplied
    // ARGB with a fixed 64-pixel stride.
    for (uint32_t y = 0; y < ch; y++) {
        const uint32_t *srow = fCurTmp + (size_t)y * cw;
        uint32_t *drow = dst + (size_t)y * 128;
        for (uint32_t x = 0; x < cw; x++) {
            const uint32_t p = srow[x], a = p >> 24;
            if (!a) continue;
            if (a == 255u) { drow[x] = p; continue; }
            const uint32_t r = (((p >> 16) & 0xFFu) * a + 127u) / 255u;
            const uint32_t g = (((p >> 8) & 0xFFu) * a + 127u) / 255u;
            const uint32_t b = ((p & 0xFFu) * a + 127u) / 255u;
            drow[x] = (a << 24) | (r << 16) | (g << 8) | b;
        }
    }
    ifbFlushRange(dst, dirtyBytes);
    __asm__ volatile("mfence" ::: "memory");
    fCurPrevH = ch;

    fCurImgW = cw; fCurImgH = ch; fCurHotX = info.cursorHotSpotX; fCurHotY = info.cursorHotSpotY;
    static unsigned sCurImgs = 0;
    if (++sCurImgs <= 12)
        IFBLOG("hwcursor: image %u call %lld frame %lu %ux%u hot %u,%u plane=%d", sCurImgs, (long long)n,
               (unsigned long)(uintptr_t)cursorImage, cw, ch, (unsigned)info.cursorHotSpotX, (unsigned)info.cursorHotSpotY, fCurPlaneOn ? 1 : 0);

    if (fCurPlaneOn && fCurVisible && (!fIsHdmi || gIfbHdmiLive)) {
        SInt32 px = fCurX, py = fCurY;
        uint32_t pos = 0;
        if (px < 0) { pos |= (1u << 15); px = -px; }
        pos |= ((uint32_t)px & 0x7FFFu);
        if (py < 0) { pos |= (1u << 31); py = -py; }
        pos |= (((uint32_t)py & 0x7FFFu) << 16);
        wr(CUR_CTL(fPipe), 0x22u);
        wr(CUR_POS(fPipe), pos);
        wr(CUR_BASE(fPipe), fCurGgtt);
        if (!fIsHdmi && fHdmiOn && !gIfbHdmiOwnedByHead1) {
            wr(CUR_CTL(fHdmiPipe), 0x22u);
            wr(CUR_POS(fHdmiPipe), pos);
            wr(CUR_BASE(fHdmiPipe), fCurGgtt);
        }
    }
    return kIOReturnSuccess;
}

IOReturn NMIntelFB::setCursorState(SInt32 x, SInt32 y, bool visible)
{
    const SInt64 n = OSIncrementAtomic64(&fCurStateCnt) + 1;
    if (!fCurReady || !fRegs || fPipe < 0) return kIOReturnUnsupported;
    static unsigned sCurStates = 0;
    if (++sCurStates <= 8) {
        IFBLOG("hwcursor: state %u (call %lld): (%d,%d) vis=%d plane=%d", sCurStates, (long long)n, (int)x, (int)y, visible ? 1 : 0, fCurPlaneOn ? 1 : 0);
        if (sCurStates == 1) curLogState("state-1");
    }
    fCurX = x;
    fCurY = y;
    fCurVisible = visible;
    if (fCurPlaneOn) curApplyStateToHw();
    return kIOReturnSuccess;
}

void NMIntelFB::curApplyStateToHw()
{
    if (!fCurReady || !fRegs || fPipe < 0) return;
    if (fIsHdmi && !gIfbHdmiLive) return;
    if (!fCurPlaneOn || !fCurVisible) {
        wr(CUR_CTL(fPipe), 0u);
        wr(CUR_BASE(fPipe), 0u);
        if (!fIsHdmi && fHdmiOn && !gIfbHdmiOwnedByHead1) { wr(CUR_CTL(fHdmiPipe), 0u); wr(CUR_BASE(fHdmiPipe), 0u); }
        return;
    }
    SInt32 px = fCurX, py = fCurY;
    uint32_t pos = 0;
    // Gen9 CURPOS: X sign bit 15, |X| bits 14:0; Y sign bit 31, |Y| bits 30:16 (Linux intel_cursor_position).
    if (px < 0) { pos |= (1u << 15); px = -px; }
    pos |= ((uint32_t)px & 0x7FFFu);
    if (py < 0) { pos |= (1u << 31); py = -py; }
    pos |= (((uint32_t)py & 0x7FFFu) << 16);
    // Linux i9xx_cursor_update_arm order: WM/DDB were written by curApplyPlane(), then CURCNTR, CURPOS, CURBASE.
    wr(CUR_CTL(fPipe), 0x22u);   // MCURSOR_MODE_128_ARGB_AX (128x128 32bpp premultiplied ARGB)
    wr(CUR_POS(fPipe), pos);
    wr(CUR_BASE(fPipe), fCurGgtt);
    if (!fIsHdmi && fHdmiOn && !gIfbHdmiOwnedByHead1) {
        wr(CUR_CTL(fHdmiPipe), 0x22u);
        wr(CUR_POS(fHdmiPipe), pos);
        wr(CUR_BASE(fHdmiPipe), fCurGgtt);
    }
}

void NMIntelFB::curApplyPlane(bool on)
{
    if (!fCurReady || !fRegs || fPipe < 0) { IFBLOG("hwcursor: plane toggle failed (not ready)"); return; }
    if (!on) {
        wr(CUR_CTL(fPipe), 0u);
        wr(CUR_BASE(fPipe), 0u);
        if (!fIsHdmi && fHdmiOn && !gIfbHdmiOwnedByHead1) { wr(CUR_CTL(fHdmiPipe), 0u); wr(CUR_BASE(fHdmiPipe), 0u); }
        fCurPlaneOn = false;
        IFBLOG("hwcursor: plane OFF");
        return;
    }
    if (!fCurDdbOk) { IFBLOG("hwcursor: plane refused (no cursor DDB slice)"); return; }
    // Curve: cursor 64x64 ARGB needs 16 KiB = 32 DDB blocks of 512 B, 64 lines. The DDB slice is 64 blocks so the
    // watermark (blocks 32 < allocation 64) passes the Bspec check. Program all 8 Gen9 watermark levels (0x70140+4*l)
    // and the transition watermark (0x70168) before enabling CURCNTR; then CUR_BUF_CFG (0x7017c).
    // lines: 31 (hardware clamps/masks a 64-lines value to 0 on this pipe; 31 is a non-zero prefetch), blocks: 32.
    const uint32_t wm = (1u << 31) | (31u << 14) | 32u;   // CUR_WM_EN | CUR_WM_LINES(31) | CUR_WM_BLOCKS(32)
    const uint32_t wbase = 0x70140u + (uint32_t)fPipe * 0x1000u;
    wr(wbase, wm);
    for (unsigned l = 1; l < 8; l++) wr(wbase + l * 4u, 0u);   // disable LP cursor WMs to prevent dual-pipe FIFO underrun
    wr(wbase + 0x28u, wm);   // CUR_WM_TRANS(pipe)
    wr(wbase + 0x3Cu, ((fCurDdbEnd - 1u) << 16) | (fCurDdbStart & 0x1FFFu));   // CUR_BUF_CFG(pipe)
    fCurPlaneOn = true;
    IFBLOG("hwcursor: plane ON ddb %u..%u wm=0x%08x", fCurDdbStart, fCurDdbEnd, wm);
    curApplyStateToHw();
    if (!fIsHdmi && fHdmiOn && !gIfbHdmiOwnedByHead1) hdmiCurSync();
}

void NMIntelFB::curLogState(const char *tag)
{
    if (!priv) { IFBLOG("hwcursor: state[%s] priv=NULL", tag); return; }
    const int f = priv->frame & (kIOFBNumCursorIndex - 1);
    const uint64_t pv = (uint64_t)(uintptr_t)priv, sh = (uint64_t)(uintptr_t)sharedCursor;
    IFBLOG("hwcursor: state[%s] priv=%08x:%08x shared=%08x:%08x cap=%u active=%u shields=%u show=%d obsc=%d loc=%d,%d frame=%d sz=%ux%u hot=%u,%u",
           tag, (unsigned)(pv >> 32), (unsigned)pv, (unsigned)(sh >> 32), (unsigned)sh,
           (unsigned)priv->hardwareCursorCapable, (unsigned)priv->hardwareCursorActive, (unsigned)priv->hardwareCursorShields,
           (int)priv->cursorShow, (int)priv->cursorObscured, (int)priv->cursorLoc.x, (int)priv->cursorLoc.y, (int)priv->frame,
           (unsigned)priv->cursorSize[f].width, (unsigned)priv->cursorSize[f].height,
           (unsigned)priv->hotSpot[f].x, (unsigned)priv->hotSpot[f].y);
    const volatile uint32_t *cp = (const volatile uint32_t *)(const volatile void *)priv->cursor;
    IFBLOG("hwcursor: cursordata[0..15] %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x",
           cp[0], cp[1], cp[2], cp[3], cp[4], cp[5], cp[6], cp[7], cp[8], cp[9], cp[10], cp[11], cp[12], cp[13], cp[14], cp[15]);
    if (sharedCursor) {
        const uint32_t scLen = (uint32_t)sharedCursor->getLength();
        const uint32_t *sp = (const uint32_t *)sharedCursor->getBytesNoCopy();
        if (sp) IFBLOG("hwcursor: sharedCursor len=%u bytes[0..15] %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x",
                       scLen, sp[0], sp[1], sp[2], sp[3], sp[4], sp[5], sp[6], sp[7], sp[8], sp[9], sp[10], sp[11], sp[12], sp[13], sp[14], sp[15]);
        else IFBLOG("hwcursor: sharedCursor len=%u no-bytes", scLen);
    } else IFBLOG("hwcursor: sharedCursor NULL");
    const unsigned w = priv->cursorSize[f].width, h = priv->cursorSize[f].height;
    if (w && h && w <= 256 && h <= 256) {
        unsigned nz = 0, first = 0xffffffffu; uint32_t firstv = 0;
        for (unsigned i = 0; i < w * h && i < 8192; i++) { const uint32_t v = cp[i]; if (v) { nz++; if (first == 0xffffffffu) { first = i; firstv = v; } } }
        const unsigned r5 = w * 5;
        IFBLOG("hwcursor: cursorpix w=%u h=%u nz=%u first=%d:%08x row5=%08x %08x %08x %08x %08x %08x %08x %08x",
               w, h, nz, (int)first, firstv,
               r5 + 8 < 8192 ? cp[r5] : 0, r5 + 9 < 8192 ? cp[r5+1] : 0, r5 + 10 < 8192 ? cp[r5+2] : 0, r5 + 11 < 8192 ? cp[r5+3] : 0,
               r5 + 12 < 8192 ? cp[r5+4] : 0, r5 + 13 < 8192 ? cp[r5+5] : 0, r5 + 14 < 8192 ? cp[r5+6] : 0, r5 + 15 < 8192 ? cp[r5+7] : 0);
    }
}

void NMIntelFB::flushCursor()
{
    static SInt64 sCurFlushCalls = 0;
    const SInt64 n = OSIncrementAtomic64(&sCurFlushCalls) + 1;
    static unsigned sCurFlushes = 0;
    if (++sCurFlushes <= 8) IFBLOG("hwcursor: flushCursor %u (call %lld)", sCurFlushes, (long long)n);
    IOFramebuffer::flushCursor();
}

// ============================================================================
// Intel Gen9 (SKL/KBL/CFL/CML-U) Pipe B HDMI Mirror Implementation
// ============================================================================
namespace {
constexpr uint32_t kPwrWellCtl2     = 0x45404u;
constexpr uint32_t kLcpll2Ctl       = 0x46014u;   // DPLL1 enable (bit 31)
constexpr uint32_t kWrpll1Ctl       = 0x46040u;   // DPLL2 (WRPLL1) enable (bit 31)
constexpr uint32_t kTransClkSelB    = 0x46144u;   // Pipe B transcoder clock select
constexpr uint32_t kDdiBufCtlBase   = 0x64000u;   // + port * 0x100
constexpr uint32_t kDdiBufTransBase = 0x64E00u;   // + port * 0x60 + entry * 8
constexpr uint32_t kDispioTxBmuCr0  = 0x6C00Cu;
constexpr uint32_t kDpll1CfgCr1     = 0x6C040u;
constexpr uint32_t kDpll1CfgCr2     = 0x6C044u;
constexpr uint32_t kDpll2CfgCr1     = 0x6C048u;
constexpr uint32_t kDpll2CfgCr2     = 0x6C04Cu;
constexpr uint32_t kDpllCtrl1       = 0x6C058u;
constexpr uint32_t kDpllCtrl2       = 0x6C05Cu;
constexpr uint32_t kDpllStatus      = 0x6C060u;
constexpr uint32_t kSfuseStrap      = 0xC2014u;
constexpr uint32_t kSdeIsr          = 0xC4000u;
constexpr uint32_t kGmbus0          = 0xC5100u;
constexpr uint32_t kGmbus1          = 0xC5104u;
constexpr uint32_t kGmbus2          = 0xC5108u;
constexpr uint32_t kGmbus3          = 0xC510Cu;
constexpr uint32_t kGmbus4          = 0xC5110u;
constexpr uint32_t kGmbus5          = 0xC5120u;
constexpr uint32_t kPipeSrc(int p)         { return 0x6001Cu + (uint32_t)p * 0x1000u; }
constexpr uint32_t kTransDdiFuncCtl(int p) { return 0x60400u + (uint32_t)p * 0x1000u; }
constexpr uint32_t kTvideoDipCtl(int p)    { return 0x60200u + (uint32_t)p * 0x1000u; }
constexpr uint32_t kTvideoDipAvi(int p)    { return 0x60220u + (uint32_t)p * 0x1000u; }
constexpr uint32_t kPlanePos(int p)        { return 0x7018Cu + (uint32_t)p * 0x1000u; }
constexpr uint32_t kPlaneOffset(int p)     { return 0x701A4u + (uint32_t)p * 0x1000u; }
constexpr uint32_t kPlaneWm(int p, int l)  { return 0x70240u + (uint32_t)p * 0x1000u + (uint32_t)l * 4u; }
constexpr uint32_t kPlaneWmTrans(int p)    { return 0x70268u + (uint32_t)p * 0x1000u; }
constexpr uint32_t kPlaneBufCfg(int p)     { return 0x7027Cu + (uint32_t)p * 0x1000u; }
constexpr uint32_t kCurWm(int p, int l)    { return 0x70140u + (uint32_t)p * 0x1000u + (uint32_t)l * 4u; }
constexpr uint32_t kCurWmTrans(int p)      { return 0x70168u + (uint32_t)p * 0x1000u; }
constexpr uint32_t kCurBufCfg(int p)       { return 0x7017Cu + (uint32_t)p * 0x1000u; }

constexpr uint32_t kGmbusSwClrInt   = 1u << 31;
constexpr uint32_t kGmbusSwRdy      = 1u << 30;
constexpr uint32_t kGmbusCycleStop  = 1u << 27;
constexpr uint32_t kGmbusCycleIndex = 1u << 26;
constexpr uint32_t kGmbusCycleWait  = 1u << 25;
constexpr uint32_t kGmbusInUse      = 1u << 15;
constexpr uint32_t kGmbusHwWait     = 1u << 14;
constexpr uint32_t kGmbusHwRdy      = 1u << 11;
constexpr uint32_t kGmbusSatoer     = 1u << 10;
constexpr uint32_t kGmbusActive     = 1u << 9;

static bool sklFactorDivider(uint32_t d, uint32_t *pOut, uint32_t *qOut, uint32_t *kOut)
{
    static const uint32_t kP[] = {1, 2, 3, 7};
    static const uint32_t kK[] = {1, 2, 3, 5};
    // Prefer Q == 1, then small Q, matching Linux skl_wrpll_get_multipliers
    for (uint32_t q = 1; q <= 255; q++) {
        if (d % q != 0) continue;
        uint32_t rem = d / q;
        for (uint32_t pi = 0; pi < 4; pi++) {
            for (uint32_t ki = 0; ki < 4; ki++) {
                if (kP[pi] * kK[ki] == rem) {
                    // Gen9 hardware rule: Qdiv > 1 only valid with P=2 (or even dividers)
                    if (q > 1 && kP[pi] != 2 && kK[ki] != 2) continue;
                    *pOut = kP[pi]; *qOut = q; *kOut = kK[ki];
                    return true;
                }
            }
        }
    }
    return false;
}
}

bool NMIntelFB::hdmiPowerWell(int port, bool on)
{
    if (!fRegs || port < 1 || port > 3) return false;
    // Gen9 SKL/KBL/CFL/CML HSW_PWR_WELL_CTL2:
    //   PW_2:  idx 15 -> req bit 31, state bit 30
    //   DDI_B: idx  2 -> req bit  5, state bit  4
    //   DDI_C: idx  3 -> req bit  7, state bit  6
    //   DDI_D: idx  4 -> req bit  9, state bit  8
    const uint32_t ddiIdx = (uint32_t)(port + 1);
    const uint32_t ddiReq = 1u << (ddiIdx * 2u + 1u);
    const uint32_t ddiSt  = 1u << (ddiIdx * 2u);
    if (!on) {
        // Release only the external DDI port IO power; keep PW2 untouched so active Pipe A (eDP) never blanks.
        uint32_t v = rd(kPwrWellCtl2) & ~ddiReq;
        wr(kPwrWellCtl2, v);
        (void)rd(kPwrWellCtl2);
        return true;
    }
    const uint32_t pw2Req = 1u << 31;
    const uint32_t pw2St  = 1u << 30;
    uint32_t v = rd(kPwrWellCtl2);
    if (!(v & pw2St)) {
        wr(kPwrWellCtl2, v | pw2Req);
        (void)rd(kPwrWellCtl2);
        bool ok = false;
        for (int i = 0; i < 50; i++) {
            if (rd(kPwrWellCtl2) & pw2St) { ok = true; break; }
            IOSleep(1);
        }
        if (!ok) {
            snprintf(fHdmiLastErr, sizeof fHdmiLastErr, "PW2 timeout (ctl2=0x%08x)", rd(kPwrWellCtl2));
            return false;
        }
    }
    v = rd(kPwrWellCtl2);
    if (!(v & ddiSt)) {
        wr(kPwrWellCtl2, v | ddiReq);
        (void)rd(kPwrWellCtl2);
        bool ok = false;
        for (int i = 0; i < 30; i++) {
            if (rd(kPwrWellCtl2) & ddiSt) { ok = true; break; }
            IOSleep(1);
        }
        if (!ok) {
            snprintf(fHdmiLastErr, sizeof fHdmiLastErr, "DDI-%c IO power timeout (ctl2=0x%08x)", 'A' + port, rd(kPwrWellCtl2));
            return false;
        }
    }
    return true;
}

bool NMIntelFB::hdmiGmbusReadEdid(int pin, uint8_t out[128])
{
    if (!fRegs || pin < 1 || pin > 15) return false;
    auto xferBlock = [&](uint8_t indexOff, bool twoStep) -> bool {
        // Acquire GMBUS_INUSE semaphore if held, and reset controller cleanly
        wr(kGmbus1, kGmbusSwClrInt);
        (void)rd(kGmbus1);
        wr(kGmbus1, 0u);
        wr(kGmbus0, 0u);
        wr(kGmbus4, 0u);
        wr(kGmbus5, 0u);
        (void)rd(kGmbus2);
        IODelay(100);

        // Select pin pair at 100 kHz standard rate (bits [3:0] on CNP/CMP)
        wr(kGmbus0, (uint32_t)(pin & 0xFu));
        (void)rd(kGmbus0);

        // Intel Gen9/CNP/CMP GMBUS1 requires GMBUS_CYCLE_WAIT (bit 25) alongside CYCLE_INDEX!
        // Mode 0: single-shot START + INDEX + REPEATED START + READ 128B + STOP (0x4E000000, Linux i915)
        // Mode 1: two-step START + INDEX + WAIT (0x46000000, AppleIntelCFLGraphicsFramebuffer) -> read -> STOP
        const uint32_t cycleBits = twoStep
            ? (kGmbusSwRdy | kGmbusCycleIndex | kGmbusCycleWait)
            : (kGmbusSwRdy | kGmbusCycleStop | kGmbusCycleIndex | kGmbusCycleWait);
        wr(kGmbus1, cycleBits | (128u << 16) | ((uint32_t)indexOff << 8) | (0x50u << 1) | 1u);
        for (unsigned off = 0; off < 128; off += 4) {
            bool ok = false;
            uint32_t st = 0;
            for (int i = 0; i < 100; i++) {
                st = rd(kGmbus2);
                if (st & kGmbusSatoer) { ok = false; break; }
                if (st & kGmbusHwRdy) { ok = true; break; }
                IODelay(200);
            }
            if (!ok) {
                if (pin == 1) IFBLOG("hdmi: GMBUS pin 1 (mode=%d) fail at off=%u st=0x%08x", twoStep ? 1 : 0, off, st);
                wr(kGmbus1, kGmbusSwClrInt); (void)rd(kGmbus1);
                wr(kGmbus1, 0u); wr(kGmbus0, 0u);
                wr(kGmbus2, kGmbusInUse);
                return false;
            }
            uint32_t w = rd(kGmbus3);
            out[off + 0] = (uint8_t)(w & 0xFFu);
            out[off + 1] = (uint8_t)((w >> 8) & 0xFFu);
            out[off + 2] = (uint8_t)((w >> 16) & 0xFFu);
            out[off + 3] = (uint8_t)((w >> 24) & 0xFFu);
        }
        if (twoStep) {
            for (int i = 0; i < 50; i++) {
                if (rd(kGmbus2) & kGmbusHwWait) break;
                IODelay(100);
            }
            wr(kGmbus1, kGmbusSwRdy | kGmbusCycleStop);
        }
        for (int i = 0; i < 50; i++) {
            if (!(rd(kGmbus2) & kGmbusActive)) break;
            IODelay(100);
        }
        wr(kGmbus0, 0u);
        wr(kGmbus2, kGmbusInUse);
        return true;
    };

    if (!xferBlock(0x00u, false) && !xferBlock(0x00u, true)) return false;

    // Validate EDID 1.x header & checksum
    static const uint8_t kHdr[8] = {0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00};
    if (memcmp(out, kHdr, 8) != 0) return false;
    uint8_t sum = 0;
    for (unsigned i = 0; i < 128; i++) sum += out[i];
    return sum == 0;
}

bool NMIntelFB::hdmiProbePort(int *outPort, int *outPin, HdmiTiming *outTim)
{
    // Comet Lake PCH-LP (0x0284, CNP/CMP) GMBUS pin mapping:
    //   pin 1 = DDI-B, pin 2 = DDI-C, pin 4 = DDI-D; also try SPT/KBP & alt laptop pins
    struct Cand { int port; int pin; };
    static const Cand kCands[] = { {1, 1}, {2, 2}, {3, 4}, {1, 5}, {1, 2}, {1, 3}, {1, 4}, {1, 6} };

    fHdmiEdidValid = false;
    bzero(fHdmiName, sizeof fHdmiName);
    fHdmiEdidW = fHdmiEdidH = fHdmiEdidPclkKhz = 0;

    int foundPort = -1, foundPin = -1;
    uint8_t edid[128] = {};
    gIfbHdmiEdidBlocks = 0;
    for (const Cand &c : kCands) {
        if (hdmiGmbusReadEdid(c.pin, edid)) {
            foundPort = c.port;
            foundPin = c.pin;
            memcpy(fHdmiEdid, edid, 128);
            memcpy(gIfbHdmiEdid, edid, 128);
            gIfbHdmiEdidBlocks = 1;
            fHdmiEdidValid = true;
            // Read optional CEA-861 block 1 (offset 0x80) for full 256B EDID via DDC
            if (edid[126] > 0) {
                uint8_t ext[128] = {};
                wr(kGmbus1, kGmbusSwClrInt); (void)rd(kGmbus1);
                wr(kGmbus1, 0u); wr(kGmbus0, (uint32_t)(c.pin & 0xFu)); (void)rd(kGmbus0);
                wr(kGmbus1, kGmbusSwRdy | kGmbusCycleStop | kGmbusCycleIndex | kGmbusCycleWait |
                            (128u << 16) | (0x80u << 8) | (0x50u << 1) | 1u);
                bool extOk = true;
                for (unsigned off = 0; off < 128; off += 4) {
                    bool ok = false;
                    for (int i = 0; i < 100; i++) {
                        uint32_t st = rd(kGmbus2);
                        if (st & kGmbusSatoer) { ok = false; break; }
                        if (st & kGmbusHwRdy)  { ok = true; break; }
                        IODelay(200);
                    }
                    if (!ok) { extOk = false; break; }
                    uint32_t w = rd(kGmbus3);
                    ext[off + 0] = (uint8_t)(w & 0xFFu);
                    ext[off + 1] = (uint8_t)((w >> 8) & 0xFFu);
                    ext[off + 2] = (uint8_t)((w >> 16) & 0xFFu);
                    ext[off + 3] = (uint8_t)((w >> 24) & 0xFFu);
                }
                wr(kGmbus0, 0u); wr(kGmbus2, kGmbusInUse);
                if (extOk) {
                    uint8_t s = 0;
                    for (unsigned i = 0; i < 128; i++) s += ext[i];
                    if (s == 0) {
                        memcpy(gIfbHdmiEdid + 128, ext, 128);
                        gIfbHdmiEdidBlocks = 2;
                    }
                }
            }
            break;
        }
    }

    // Standard CEA-861 1920x1080 @ 60Hz (148.5 MHz) default mirror timing
    HdmiTiming cea1080p = { 148500u, 1920u, 2008u, 2052u, 2200u, 1080u, 1084u, 1089u, 1125u, true, true };
    *outTim = cea1080p;

    if (foundPort < 0) {
        // Check live HPD in SDEISR (SPT/CNP: bit 21=DDI-B, bit 22=DDI-C, bit 23=DDI-D)
        const uint32_t isr = rd(kSdeIsr);
        int hpdPort = -1;
        if (isr & (1u << 21)) hpdPort = 1;
        else if (isr & (1u << 22)) hpdPort = 2;
        else if (isr & (1u << 23)) hpdPort = 3;
        if (hpdPort > 0) {
            *outPort = hpdPort;
            *outPin = -1;
            snprintf(fHdmiLastErr, sizeof fHdmiLastErr, "HPD DDI-%c (no EDID, CEA-1080p60)", 'A' + hpdPort);
            IFBLOG("hdmi: HPD live on DDI-%c (sdeisr=0x%08x), GMBUS EDID unavailable -> using CEA-1080p60", 'A' + hpdPort, isr);
            return true;
        }
        uint32_t forcePort = 0;
        PE_parse_boot_argn("ifb_hdmi_force", &forcePort, sizeof forcePort);
        if (forcePort >= 1 && forcePort <= 3) {
            *outPort = (int)forcePort;
            *outPin = -1;
            snprintf(fHdmiLastErr, sizeof fHdmiLastErr, "no EDID (forced DDI-%c 1080p60)", 'A' + forcePort);
            return true;
        }
        snprintf(fHdmiLastErr, sizeof fHdmiLastErr, "no EDID/HPD (sdeisr=0x%08x)", isr);
        return false;
    }

    // Parse EDID descriptors (4x 18-byte blocks starting at byte 54)
    bool have1080Dtd = false;
    for (unsigned i = 0; i < 4; i++) {
        const uint8_t *d = edid + 54 + i * 18;
        const uint16_t pclk10k = (uint16_t)d[0] | ((uint16_t)d[1] << 8);
        if (pclk10k == 0) {
            // Monitor name descriptor (tag 0xFC)
            if (d[3] == 0xFC && !fHdmiName[0]) {
                unsigned k = 0;
                for (; k < 13 && d[5 + k] != 0x0A && d[5 + k] != 0; k++) fHdmiName[k] = (char)d[5 + k];
                while (k > 0 && fHdmiName[k - 1] == ' ') k--;
                fHdmiName[k] = 0;
            }
            continue;
        }
        const uint32_t hAct = (uint32_t)d[2] | (((uint32_t)d[4] & 0xF0u) << 4);
        const uint32_t hBlk = (uint32_t)d[3] | (((uint32_t)d[4] & 0x0Fu) << 8);
        const uint32_t vAct = (uint32_t)d[5] | (((uint32_t)d[7] & 0xF0u) << 4);
        const uint32_t vBlk = (uint32_t)d[6] | (((uint32_t)d[7] & 0x0Fu) << 8);
        const uint32_t hOff = (uint32_t)d[8] | (((uint32_t)d[11] & 0xC0u) << 2);
        const uint32_t hSw  = (uint32_t)d[9] | (((uint32_t)d[11] & 0x30u) << 4);
        const uint32_t vOff = ((uint32_t)d[10] >> 4) | (((uint32_t)d[11] & 0x0Cu) << 2);
        const uint32_t vSw  = ((uint32_t)d[10] & 0x0Fu) | (((uint32_t)d[11] & 0x03u) << 4);
        const uint32_t pclkKhz = (uint32_t)pclk10k * 10u;
        const bool hPos = (d[17] & 0x02u) != 0;
        const bool vPos = (d[17] & 0x04u) != 0;
        if (i == 0) {
            fHdmiEdidW = hAct; fHdmiEdidH = vAct; fHdmiEdidPclkKhz = pclkKhz;
        }
        // Prefer monitor's native EDID DTD up to 2560x1600 @ 60Hz (<= 297 MHz HDMI 1.4 TMDS limit)
        // for independent Head 1 (nmintelfb_hdmi_1080p=1 forces 1080p60).
        uint32_t force1080 = 0;
        PE_parse_boot_argn("nmintelfb_hdmi_1080p", &force1080, sizeof force1080);
        const bool wantNative = !force1080 && (i == 0) &&
            hAct >= 1280u && hAct <= 2560u && vAct >= 720u && vAct <= 1600u &&
            pclkKhz >= 60000u && pclkKhz <= 297000u &&
            hBlk > hOff + hSw && vBlk > vOff + vSw;
        const bool match1080 = (hAct == fWidth && vAct == fHeight &&
            pclkKhz >= 100000u && pclkKhz <= 200000u &&
            hBlk > hOff + hSw && vBlk > vOff + vSw);
        if (!have1080Dtd && (wantNative || match1080)) {
            outTim->pclkKhz    = pclkKhz;
            outTim->hActive    = hAct;
            outTim->hSyncStart = hAct + hOff;
            outTim->hSyncEnd   = hAct + hOff + hSw;
            outTim->hTotal     = hAct + hBlk;
            outTim->vActive    = vAct;
            outTim->vSyncStart = vAct + vOff;
            outTim->vSyncEnd   = vAct + vOff + vSw;
            outTim->vTotal     = vAct + vBlk;
            outTim->hSyncPos   = hPos;
            outTim->vSyncPos   = vPos;
            have1080Dtd = true;
        }
    }
    *outPort = foundPort;
    *outPin = foundPin;
    IFBLOG("hdmi: EDID on DDI-%c (GMBUS pin %d) name='%s' native=%ux%u@%ukHz -> driving %ux%u@%ukHz (%s)",
           'A' + foundPort, foundPin, fHdmiName[0] ? fHdmiName : "?",
           fHdmiEdidW, fHdmiEdidH, fHdmiEdidPclkKhz,
           outTim->hActive, outTim->vActive, outTim->pclkKhz,
           have1080Dtd ? "EDID-DTD" : "CEA-1080p60");
    return true;
}

bool NMIntelFB::hdmiCalcWrpll(uint32_t pclkKhz, uint32_t *cfgcr1, uint32_t *cfgcr2) const
{
    static const uint32_t kEvenDivs[] = {
        4, 6, 8, 10, 12, 14, 16, 18, 20, 24, 28, 30, 32, 36, 40,
        42, 44, 48, 52, 54, 56, 60, 64, 66, 68, 70, 72, 76, 78, 80,
        84, 88, 90, 92, 96, 98
    };
    static const uint32_t kOddDivs[] = { 3, 5, 7, 9, 15, 21, 35 };
    static const uint32_t kCentrals[] = { 8400000u, 9000000u, 9600000u };

    const uint64_t afeKhz = (uint64_t)pclkKhz * 5ull;
    uint64_t bestErr = ~0ull;
    uint32_t bestDiv = 0, bestCentral = 0;
    uint64_t bestDco = 0;

    auto tryList = [&](const uint32_t *divs, unsigned count) {
        for (unsigned ci = 0; ci < 3; ci++) {
            const uint64_t c = kCentrals[ci];
            const uint64_t lo = (c * 94ull) / 100ull;   // -6%
            const uint64_t hi = (c * 101ull) / 100ull;  // +1%
            for (unsigned di = 0; di < count; di++) {
                const uint64_t dco = afeKhz * (uint64_t)divs[di];
                if (dco < lo || dco > hi || dco < 7998000ull || dco > 10000000ull) continue;
                const uint64_t diff = dco > c ? (dco - c) : (c - dco);
                const uint64_t rel = (diff * 1000000ull) / c;
                if (rel < bestErr) {
                    bestErr = rel;
                    bestDiv = divs[di];
                    bestCentral = (uint32_t)c;
                    bestDco = dco;
                }
            }
        }
    };
    tryList(kEvenDivs, (unsigned)(sizeof(kEvenDivs) / sizeof(kEvenDivs[0])));
    if (!bestDiv) tryList(kOddDivs, (unsigned)(sizeof(kOddDivs) / sizeof(kOddDivs[0])));
    if (!bestDiv) return false;

    uint32_t p = 0, q = 0, k = 0;
    if (!sklFactorDivider(bestDiv, &p, &q, &k)) return false;

    uint32_t pBits = 0, kBits = 0, cBits = 0;
    if (p == 1) pBits = 0; else if (p == 2) pBits = 1; else if (p == 3) pBits = 2; else if (p == 7) pBits = 4; else return false;
    if (k == 5) kBits = 0; else if (k == 2) kBits = 1; else if (k == 3) kBits = 2; else if (k == 1) kBits = 3; else return false;
    if (bestCentral == 9600000u) cBits = 0; else if (bestCentral == 9000000u) cBits = 1; else cBits = 3;

    // 24 MHz reference clock on SKL/KBL/CFL/CML
    const uint32_t dcoInt = (uint32_t)(bestDco / 24000ull);
    const uint32_t dcoFrac = (uint32_t)((((bestDco % 24000ull) * 32768ull) + 12000ull) / 24000ull);
    *cfgcr1 = (1u << 31) | ((dcoFrac & 0x7FFFu) << 9) | (dcoInt & 0x1FFu);
    *cfgcr2 = ((q & 0xFFu) << 8) | (q > 1 ? (1u << 7) : 0u) | (kBits << 5) | (pBits << 2) | cBits;
    IFBLOG("hdmi: WRPLL pclk=%ukHz dco=%llukHz div=%u (P=%u Q=%u K=%u) cfg1=0x%08x cfg2=0x%08x",
           pclkKhz, (unsigned long long)bestDco, bestDiv, p, q, k, *cfgcr1, *cfgcr2);
    return true;
}

bool NMIntelFB::hdmiProgramDpll1(int port, uint32_t pclkKhz)
{
    uint32_t cr1 = 0, cr2 = 0;
    if (!hdmiCalcWrpll(pclkKhz, &cr1, &cr2)) {
        snprintf(fHdmiLastErr, sizeof fHdmiLastErr, "WRPLL calc failed for %u kHz", pclkKhz);
        return false;
    }
    // Check which DPLL internal eDP (DDI-A) uses; if DPLL1, allocate independent DPLL2 (WRPLL1) for HDMI.
    const uint32_t c2Init = rd(kDpllCtrl2);
    const uint32_t ddiASel = (c2Init & 1u) ? ((c2Init >> 1) & 3u) : 0u;
    const int dpll = (ddiASel == 1u) ? 2 : 1;
    fHdmiDpll = dpll;
    const uint32_t enableReg  = (dpll == 2) ? kWrpll1Ctl   : kLcpll2Ctl;
    const uint32_t cfgCr1Reg  = (dpll == 2) ? kDpll2CfgCr1 : kDpll1CfgCr1;
    const uint32_t cfgCr2Reg  = (dpll == 2) ? kDpll2CfgCr2 : kDpll1CfgCr2;
    const uint32_t ctrl1Shift = (uint32_t)dpll * 6u;         // DPLL1: 6, DPLL2: 12
    const uint32_t lockBit    = 1u << ((uint32_t)dpll * 8u); // DPLL1: bit 8, DPLL2: bit 16

    // Disable target HDMI DPLL before reprogramming (never touches eDP DPLL)
    wr(enableReg, rd(enableReg) & ~(1u << 31));
    (void)rd(enableReg);
    IODelay(500);

    // Program DPLL_CTRL1 for target DPLL: OVERRIDE(1) | HDMI_MODE(1), preserving all other DPLLs
    uint32_t c1 = rd(kDpllCtrl1);
    c1 &= ~(0x3Fu << ctrl1Shift);
    c1 |= (1u << ctrl1Shift) | (1u << (ctrl1Shift + 5u));
    wr(kDpllCtrl1, c1);
    wr(cfgCr1Reg, cr1);
    wr(cfgCr2Reg, cr2);
    (void)rd(cfgCr2Reg);

    // Enable target DPLL and wait for lock
    wr(enableReg, rd(enableReg) | (1u << 31));
    (void)rd(enableReg);
    bool locked = false;
    for (int i = 0; i < 50; i++) {
        if (rd(kDpllStatus) & lockBit) { locked = true; break; }
        IODelay(200);
    }
    if (!locked) {
        snprintf(fHdmiLastErr, sizeof fHdmiLastErr, "DPLL%d lock timeout (status=0x%08x)", dpll, rd(kDpllStatus));
        return false;
    }

    // Route target DPLL to DDI port and ungate clock (DPLL_CTRL2)
    uint32_t c2 = rd(kDpllCtrl2);
    c2 &= ~(0x7u << (3 * port));
    c2 |= ((uint32_t)dpll << (3 * port + 1)) | (1u << (3 * port)); // DDI_CLK_SEL=dpll | OVERRIDE
    c2 &= ~(1u << (15 + port));                                    // clear DDI_CLK_OFF(port)
    wr(kDpllCtrl2, c2);
    (void)rd(kDpllCtrl2);
    IFBLOG("hdmi: DPLL%d locked for DDI-%c (ddiASel=%u, status=0x%08x, c2=0x%08x)",
           dpll, 'A' + port, ddiASel, rd(kDpllStatus), rd(kDpllCtrl2));
    return true;
}

void NMIntelFB::hdmiDisableDpll1(int port)
{
    if (!fRegs) return;
    const uint32_t c2Init = rd(kDpllCtrl2);
    const uint32_t ddiASel = (c2Init & 1u) ? ((c2Init >> 1) & 3u) : 0u;
    if (port >= 1 && port <= 3) {
        uint32_t c2 = c2Init | (1u << (15 + port));   // gate external DDI port clock
        wr(kDpllCtrl2, c2);
        (void)rd(kDpllCtrl2);
    }
    // Only disable the HDMI DPLL if it is NOT shared with internal eDP (DDI-A)
    if ((uint32_t)fHdmiDpll != ddiASel) {
        const uint32_t enableReg = (fHdmiDpll == 2) ? kWrpll1Ctl : kLcpll2Ctl;
        wr(enableReg, rd(enableReg) & ~(1u << 31));
        (void)rd(enableReg);
    }
}

void NMIntelFB::hdmiSplitDdb(bool split)
{
    if (!fRegs || fPipe < 0) return;
    if (split && !fHdmiDdbSplit) {
        // Save Pipe A's original DDB & WMs
        fSavedPipeADdb = rd(kPlaneBufCfg(fPipe));
        fSavedPipeACurDdb = rd(kCurBufCfg(fPipe));
        for (int l = 0; l < 8; l++) fSavedPipeAWm[l] = rd(kPlaneWm(fPipe, l));
        fSavedPipeAWmTrans = rd(kPlaneWmTrans(fPipe));
        fSavedCurDdbStart = fCurDdbStart;
        fSavedCurDdbEnd = fCurDdbEnd;

        // Partition 508 usable blocks (0..507):
        //   Pipe A: primary 0..215 (216 blks), cursor 216..253 (38 blks, WM0=32 < 38)
        //   Pipe B: primary 254..469 (216 blks), cursor 470..507 (38 blks, WM0=32 < 38)
        // Critical for Gen9 LP dual-pipe stability: disable Pipe A LP watermarks WM1..WM7
        // (and FBC/PSR if BIOS left them on) so Pipe A never hits FIFO underrun / flicker
        // when the CPU enters deep C-states with a 216-block DDB slice.
        if (rd(0x43208u) & (1u << 31)) wr(0x43208u, rd(0x43208u) & ~(1u << 31));   // disable FBC
        if (rd(0x6F800u) & (1u << 31)) wr(0x6F800u, rd(0x6F800u) & ~(1u << 31));   // disable eDP PSR
        // Deeper WM0 (96 blocks = ~6 scanlines, safely < 216) for rock-solid dual-pipe DRAM contention margin
        const uint32_t safeWm0 = (1u << 31) | (6u << 14) | 96u;
        wr(kPlaneWm(fPipe, 0), safeWm0);
        for (int l = 1; l < 8; l++) wr(kPlaneWm(fPipe, l), 0u);
        wr(kPlaneWmTrans(fPipe), safeWm0);
        wr(kPlaneBufCfg(fPipe), (215u << 16) | 0u);
        wr(kCurWm(fPipe, 0), (1u << 31) | (31u << 14) | 32u);
        for (int l = 1; l < 8; l++) wr(kCurWm(fPipe, l), 0u);
        wr(kCurWmTrans(fPipe), (1u << 31) | (31u << 14) | 32u);
        wr(kCurBufCfg(fPipe), (253u << 16) | 216u);
        fCurDdbStart = 216u;
        fCurDdbEnd = 254u;
        // Clear any stale Pipe A FIFO underrun status bit (GEN8_DE_PIPE_IIR(0) bit 31)
        wr(0x44408u, 1u << 31);

        // Arm Pipe A and wait 1 vblank so Pipe A's shrunk DDB latches before Pipe B uses 254..507
        const uint32_t fc0 = rd(FRMCOUNT(fPipe));
        wr(PLANE_SURF(fPipe), rd(PLANE_SURF(fPipe)));
        if (fCurPlaneOn) wr(CUR_BASE(fPipe), fCurVisible ? fCurGgtt : 0u);
        for (int i = 0; i < 40; i++) {
            if (rd(FRMCOUNT(fPipe)) != fc0) break;
            IOSleep(1);
        }
        fHdmiDdbSplit = true;
    } else if (!split && fHdmiDdbSplit) {
        // Clear Pipe B DDB first (Pipe B planes are already disabled)
        wr(kPlaneBufCfg(fHdmiPipe), 0u);
        wr(kCurBufCfg(fHdmiPipe), 0u);
        // Restore Pipe A's original DDB & WMs
        for (int l = 0; l < 8; l++) wr(kPlaneWm(fPipe, l), fSavedPipeAWm[l]);
        wr(kPlaneWmTrans(fPipe), fSavedPipeAWmTrans);
        wr(kPlaneBufCfg(fPipe), fSavedPipeADdb);
        wr(kCurBufCfg(fPipe), fSavedPipeACurDdb);
        fCurDdbStart = fSavedCurDdbStart;
        fCurDdbEnd = fSavedCurDdbEnd;
        wr(PLANE_SURF(fPipe), rd(PLANE_SURF(fPipe)));
        if (fCurPlaneOn) wr(CUR_BASE(fPipe), fCurVisible ? fCurGgtt : 0u);
        fHdmiDdbSplit = false;
    }
}

void NMIntelFB::hdmiWriteAviInfoframe(const HdmiTiming &t)
{
    // Standard 17-byte HDMI AVI InfoFrame (Version 2, RGB Full Range, 16:9)
    uint8_t pkt[20] = {};
    pkt[0] = 0x82;   // Type = AVI
    pkt[1] = 0x02;   // Version = 2
    pkt[2] = 0x0D;   // Length = 13
    // pkt[3] = checksum
    pkt[4] = 0x00;   // RGB, no active info, no bar, no scan
    pkt[5] = 0x28;   // 16:9 picture aspect, same as coded
    pkt[6] = 0x08;   // Full range RGB (Q=2)
    pkt[7] = (t.hActive == 1920u && t.vActive == 1080u) ? 16u : 0u;   // VIC 16 = 1080p60
    uint8_t sum = 0;
    for (unsigned i = 0; i < 17; i++) if (i != 3) sum += pkt[i];
    pkt[3] = (uint8_t)(256u - sum);

    const uint32_t ctlReg = kTvideoDipCtl(fHdmiPipe);
    const uint32_t aviBase = kTvideoDipAvi(fHdmiPipe);
    wr(ctlReg, rd(ctlReg) & ~(1u << 12));   // disable AVI while writing
    for (unsigned i = 0; i < 5; i++) {
        uint32_t w = (uint32_t)pkt[i * 4 + 0] | ((uint32_t)pkt[i * 4 + 1] << 8) |
                     ((uint32_t)pkt[i * 4 + 2] << 16) | ((uint32_t)pkt[i * 4 + 3] << 24);
        wr(aviBase + i * 4u, w);
    }
    wr(ctlReg, (1u << 12));   // VIDEO_DIP_ENABLE_AVI_HSW
}

void NMIntelFB::hdmiCurSync()
{
    if (!fHdmiOn || !fCurReady || !fRegs) return;
    // Program Pipe B cursor watermarks & DDB (470..507, 38 blocks, WM0=32 < 38, LP WMs off)
    const uint32_t wm = (1u << 31) | (31u << 14) | 32u;
    wr(kCurWm(fHdmiPipe, 0), wm);
    for (int l = 1; l < 8; l++) wr(kCurWm(fHdmiPipe, l), 0u);
    wr(kCurWmTrans(fHdmiPipe), wm);
    wr(kCurBufCfg(fHdmiPipe), (507u << 16) | 470u);
    curApplyStateToHw();
}

int NMIntelFB::hdmiSet(int mode)
{
    if (!fRegs || fPipe < 0 || fVer < 9 || fVer >= 11) {
        snprintf(fHdmiLastErr, sizeof fHdmiLastErr, "unsupported display ver %u", fVer);
        return -1;
    }
    // Pick Pipe B when internal panel is Pipe A (else Pipe A)
    fHdmiPipe = (fPipe == 0) ? 1 : 0;

    if (mode == 0 || (mode == 2 && fHdmiOn)) {
        if (fHdmiOn) {
            const int port = fHdmiPort;
            fHdmiOn = false;
            // 1. Disable Pipe B cursor and primary plane
            wr(CUR_CTL(fHdmiPipe), 0u);
            wr(CUR_BASE(fHdmiPipe), 0u);
            wr(PLANE_CTL(fHdmiPipe), 0u);
            wr(PLANE_SURF(fHdmiPipe), 0u);
            IOSleep(25);
            // 2. Disable Transcoder B & AVI InfoFrame BEFORE DDI buffer (Intel Gen9 PRM / i915 order)
            wr(kTvideoDipCtl(fHdmiPipe), 0u);
            wr(TRANSCONF(fHdmiPipe), rd(TRANSCONF(fHdmiPipe)) & ~(1u << 31));
            for (int i = 0; i < 50; i++) {
                if (!(rd(TRANSCONF(fHdmiPipe)) & (1u << 30))) break;
                IOSleep(1);
            }
            wr(kTransDdiFuncCtl(fHdmiPipe), 0u);
            wr(kTransClkSelB, 0u);
            // 3. Disable DDI buffer and wait for idle
            if (port >= 1 && port <= 3) {
                const uint32_t ddiReg = kDdiBufCtlBase + (uint32_t)port * 0x100u;
                wr(ddiReg, rd(ddiReg) & ~(1u << 31));
                for (int i = 0; i < 20; i++) {
                    if (rd(ddiReg) & (1u << 7)) break;
                    IODelay(200);
                }
            }
            // 4. Disable HDMI-only DPLL (guarded against DDI-A clock) and external DDI port IO power
            hdmiDisableDpll1(port);
            if (port >= 1 && port <= 3) hdmiPowerWell(port, false);
            // 5. Clear Pipe B DDB only; keep Pipe A's safe 216-block DDB & WM0 untouched
            //    so active Pipe A (eDP) never suffers a DDB overlap or LP-WM FIFO underrun on unplug.
            wr(kPlaneBufCfg(fHdmiPipe), 0u);
            wr(kCurBufCfg(fHdmiPipe), 0u);
            fHdmiPort = -1;
            snprintf(fHdmiLastErr, sizeof fHdmiLastErr, "disabled");
            IFBLOG("hdmi: Pipe %c disabled (eDP=%08x planeA=%08x surfA=%08x blc=%08x iirA=%08x)",
                   'A' + fHdmiPipe, rd(kEdpConf), rd(PLANE_CTL(fPipe)),
                   rd(PLANE_SURF(fPipe)), rd(kBlcDuty), rd(0x44408u));
        }
        if (mode == 0) return 0;
    }

    if (fHdmiOn && mode == 1) return 1;

    // Probe connected HDMI monitor via GMBUS EDID
    int port = -1, pin = -1;
    HdmiTiming tim = {};
    if (!hdmiProbePort(&port, &pin, &tim)) {
        IFBLOG("hdmi: probe: %s", fHdmiLastErr);
        return 0;   // not an error if no monitor is attached
    }

    // 1. Enable Power Well 2 + DDI-port IO power
    if (!hdmiPowerWell(port, true)) {
        IFBLOG("hdmi: power well failed: %s", fHdmiLastErr);
        return -2;
    }

    // 2. Partition DDB cleanly between Pipe A and Pipe B
    hdmiSplitDdb(true);

    // 3. Program DPLL1 for the HDMI pixel clock and route to DDI port
    if (!hdmiProgramDpll1(port, tim.pclkKhz)) {
        IFBLOG("hdmi: DPLL1 failed: %s", fHdmiLastErr);
        hdmiSplitDdb(false);
        hdmiPowerWell(port, false);
        return -3;
    }

    // 4. Select DDI port clock for Transcoder B
    wr(kTransClkSelB, (uint32_t)(port + 1) << 29);

    // 5. Program Transcoder B timings & Pipe B source size
    wr(HTOTAL(fHdmiPipe), ((tim.hTotal - 1u) << 16) | (tim.hActive - 1u));
    wr(HBLANK(fHdmiPipe), ((tim.hTotal - 1u) << 16) | (tim.hActive - 1u));
    wr(HSYNC(fHdmiPipe),  ((tim.hSyncEnd - 1u) << 16) | (tim.hSyncStart - 1u));
    wr(VTOTAL(fHdmiPipe), ((tim.vTotal - 1u) << 16) | (tim.vActive - 1u));
    wr(VBLANK(fHdmiPipe), ((tim.vTotal - 1u) << 16) | (tim.vActive - 1u));
    wr(VSYNC(fHdmiPipe),  ((tim.vSyncEnd - 1u) << 16) | (tim.vSyncStart - 1u));
    wr(kPipeSrc(fHdmiPipe), ((tim.hActive - 1u) << 16) | (tim.vActive - 1u));

    // 6. Program TRANS_DDI_FUNC_CTL_B (Enable | Port | HDMI | 8bpc | Sync Polarity)
    uint32_t ddiFunc = (1u << 31) | ((uint32_t)port << 28) | (0u << 24) | (0u << 20);
    if (tim.hSyncPos) ddiFunc |= (1u << 16);
    if (tim.vSyncPos) ddiFunc |= (1u << 17);
    wr(kTransDdiFuncCtl(fHdmiPipe), ddiFunc);

    // 7. Program Pipe B Primary Plane watermarks (128 blocks = >6 scanlines even at 2560px, safely < 216), DDB (254..469), geometry & current surface
    const uint32_t pWm0 = (1u << 31) | (6u << 14) | 128u;
    wr(kPlaneWm(fHdmiPipe, 0), pWm0);
    for (int l = 1; l < 8; l++) wr(kPlaneWm(fHdmiPipe, l), 0u);
    wr(kPlaneWmTrans(fHdmiPipe), pWm0);
    wr(kPlaneBufCfg(fHdmiPipe), (469u << 16) | 254u);
    uint32_t planeW = fWidth, planeH = fHeight, planeStride = fRowBytes;
    uint32_t curSurf = (fRamMode > 0) ? (fRamGgtt[fFront] | fSurfLow) : (fSurf | fSurfLow);
    if (gIfbHdmiOwnedByHead1) {
        if (NMIntelFB *h1 = OSDynamicCast(NMIntelFB, gIfbNubFBs[1])) {
            planeW = h1->fWidth; planeH = h1->fHeight; planeStride = h1->fRowBytes;
            if (h1->fRamMode > 0) curSurf = h1->fRamGgtt[h1->fFront] | h1->fSurfLow;
        }
    }
    wr(PLANE_STRIDE(fHdmiPipe), (planeStride / 64u) & 0x7FFu);
    wr(kPlanePos(fHdmiPipe), 0u);
    wr(PLANE_SIZE(fHdmiPipe), ((planeH - 1u) << 16) | (planeW - 1u));
    wr(kPlaneOffset(fHdmiPipe), 0u);
    wr(PLANE_CTL(fHdmiPipe), (1u << 31) | (4u << 24));   // Enable, Gen9 XRGB8888, linear
    wr(PLANE_SURF(fHdmiPipe), curSurf);

    // 8. Enable Transcoder B
    wr(TRANSCONF(fHdmiPipe), 1u << 31);
    (void)rd(TRANSCONF(fHdmiPipe));
    bool transUp = false;
    for (int i = 0; i < 50; i++) {
        if (rd(TRANSCONF(fHdmiPipe)) & (1u << 30)) { transUp = true; break; }
        IOSleep(1);
    }

    // 9. Program AVI InfoFrame (RGB Full Range)
    hdmiWriteAviInfoframe(tim);

    // 10. Program Gen9 SKL/KBL/CFL-U HDMI DDI buffer translation (entry 9: 800mV / 0dB) & enable DDI
    const uint32_t btBase = kDdiBufTransBase + (uint32_t)port * 0x60u + 9u * 8u;
    wr(btBase + 0u, 0x80005012u);
    wr(btBase + 4u, 0x0000009Bu);
    uint32_t bmu = rd(kDispioTxBmuCr0);
    bmu &= ~(0x7u << (8 + 3 * port));
    bmu |= (1u << (8 + 3 * port));
    wr(kDispioTxBmuCr0, bmu);
    const uint32_t ddiReg = kDdiBufCtlBase + (uint32_t)port * 0x100u;
    wr(ddiReg, 1u << 31);
    (void)rd(ddiReg);

    fHdmiPort = port;
    fHdmiGmbusPin = pin;
    fHdmiTim = tim;
    fHdmiOn = true;
    gIfbHdmiTim = tim;
    gIfbHdmiPipeShared = fHdmiPipe;

    // 11. Mirror hardware cursor plane on Pipe B (only in mirror mode; in extended mode Head 1 owns Pipe B cursor)
    if (!gIfbHdmiOwnedByHead1) hdmiCurSync();

    // 12. Check Pipe B vblank counter ticks
    const uint32_t fc0 = rd(FRMCOUNT(fHdmiPipe));
    IOSleep(40);
    const uint32_t fc1 = rd(FRMCOUNT(fHdmiPipe));
    snprintf(fHdmiLastErr, sizeof fHdmiLastErr, "OK (transUp=%d fc_delta=%u)", transUp ? 1 : 0, fc1 - fc0);
    IFBLOG("hdmi: Pipe %c -> DDI-%c ON %ux%u@%ukHz trans=%08x ddi=%08x plane=%08x surf=%08x fc_delta=%u",
           'A' + fHdmiPipe, 'A' + port, tim.hActive, tim.vActive, tim.pclkKhz,
           rd(TRANSCONF(fHdmiPipe)), rd(ddiReg), rd(PLANE_CTL(fHdmiPipe)), rd(PLANE_SURF(fHdmiPipe)), fc1 - fc0);
    return 1;
}

void NMIntelFB::hdmiInfoInto(char *b, size_t n)
{
    if (!fRegs) { snprintf(b, n, "no regs"); return; }
    const uint32_t ddiReg = (fHdmiPort >= 1 && fHdmiPort <= 3) ? (kDdiBufCtlBase + (uint32_t)fHdmiPort * 0x100u) : (kDdiBufCtlBase + 0x100u);
    snprintf(b, n,
             "on=%d pipe=%c port=DDI-%c pin=%d edid=%d(%s %ux%u@%ukHz) mode=%ux%u@%ukHz "
             "sdeisr=%08x sfuse=%08x pwr2=%08x dpll=%08x transB=%08x ddi=%08x planeB=%08x surfB=%08x frmB=%u wmA=%08x/%08x iirA=%08x err=[%s]",
             fHdmiOn ? 1 : 0, 'A' + fHdmiPipe, fHdmiPort >= 0 ? ('A' + fHdmiPort) : '?', fHdmiGmbusPin,
             fHdmiEdidValid ? 1 : 0, fHdmiName[0] ? fHdmiName : "-", fHdmiEdidW, fHdmiEdidH, fHdmiEdidPclkKhz,
             fHdmiTim.hActive, fHdmiTim.vActive, fHdmiTim.pclkKhz,
             rd(kSdeIsr), rd(kSfuseStrap), rd(kPwrWellCtl2), rd(kDpllStatus),
             rd(TRANSCONF(fHdmiPipe)), rd(ddiReg), rd(PLANE_CTL(fHdmiPipe)), rd(PLANE_SURF(fHdmiPipe)),
             rd(FRMCOUNT(fHdmiPipe)), rd(kPlaneWm(fPipe, 0)), rd(kPlaneWm(fPipe, 1)), rd(0x44408u), fHdmiLastErr);
}

void NMIntelFB::hdmiNotifyHead1(bool connected)
{
    if (!fIsHdmi) return;
    gIfbHdmiLive = connected;
    if (connected && fRegs && fPipe >= 0) {
        for (unsigned b = 0; b < (unsigned)fRamMode; b++) ramPtes(b, true);
        if (fRamMode > 0) {
            wr(PLANE_STRIDE(fPipe), (fRowBytes / 64u) & 0x7FFu);
            wr(PLANE_SIZE(fPipe), ((fHeight - 1u) << 16) | (fWidth - 1u));
            wr(PLANE_SURF(fPipe), fRamGgtt[fFront] | fSurfLow);
        }
        if (fCurReady) {
            curPtes(true);
            curApplyPlane(true);
        }
    }
    if (fConnect.proc) {
        IFBLOG("hdmi-head1: firing kIOFBConnectInterrupt (connected=%d)", connected ? 1 : 0);
        fConnect.proc(fConnect.target, fConnect.ref);
    }
}

void NMIntelFB::hdmiHotplugThread(void *p0, wait_result_t)
{
    NMIntelFB *me = (NMIntelFB *)p0;
    while (!me->fStopping) {
        for (int i = 0; i < 20 && !me->fStopping; i++) IOSleep(100);
        if (me->fStopping || !me->fRegs) break;
        const uint32_t isr = me->rd(kSdeIsr);
        const bool hpdNow = (isr & ((1u << 21) | (1u << 22) | (1u << 23))) != 0;
        if (hpdNow && !me->fHdmiOn) {
            if (OSCompareAndSwap(0, 1, &gIfbHdmiBusy)) {
                IFBLOG("hdmi-hotplug: HPD asserted (sdeisr=0x%08x), enabling Pipe B", isr);
                int r = me->hdmiSet(1);
                if (r > 0 && me->fHdmiOn) {
                    if (NMIntelFB *h1 = OSDynamicCast(NMIntelFB, gIfbNubFBs[1])) h1->hdmiNotifyHead1(true);
                    else gIfbHdmiLive = true;
                }
                gIfbHdmiBusy = 0;
            }
        } else if (!hpdNow && me->fHdmiOn) {
            if (OSCompareAndSwap(0, 1, &gIfbHdmiBusy)) {
                IFBLOG("hdmi-hotplug: HPD dropped (sdeisr=0x%08x), disabling Pipe B", isr);
                if (NMIntelFB *h1 = OSDynamicCast(NMIntelFB, gIfbNubFBs[1])) h1->hdmiNotifyHead1(false);
                else gIfbHdmiLive = false;
                IOSleep(100);
                me->hdmiSet(0);
                gIfbHdmiBusy = 0;
            }
        }
    }
    me->fHdmiPollRunning = false;
    thread_terminate(current_thread());
}

void NMIntelFB::hdmiStartHotplugPoll()
{
    if (fIsHdmi || fHdmiPollRunning) return;
    fHdmiPollRunning = true;
    thread_t t = nullptr;
    if (kernel_thread_start(hdmiHotplugThread, this, &t) == KERN_SUCCESS) {
        thread_deallocate(t);
        IFBLOG("hdmi-hotplug: 2s HPD poll thread started");
    } else {
        fHdmiPollRunning = false;
    }
}
