// Read-only Intel display pipe probe for Comet Lake-U 8086:9b3e.
// It deliberately has no IOFramebuffer personality and writes no registers.
#include <IOKit/IOLib.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <libkern/c++/OSNumber.h>
#include <mach/kmod.h>

extern "C" kern_return_t _start(kmod_info_t *, void *) { return KERN_SUCCESS; }
extern "C" kern_return_t _stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
KMOD_EXPLICIT_DECL(org.mx350.IntelPanelProbe, "0.1", _start, _stop)

class IntelPanelProbe : public IOService {
    OSDeclareDefaultStructors(IntelPanelProbe)
public:
    IOService *probe(IOService *provider, SInt32 *score) override {
        if (!PE_parse_boot_argn("pga_probe", nullptr, 0)) return nullptr;
        IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider);
        if (!pci || pci->configRead32(0) != 0x9b3e8086) return nullptr;
        return IOService::probe(provider, score);
    }
    bool start(IOService *provider) override {
        if (!IOService::start(provider)) return false;
        IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider);
        if (!pci) return false;
        IOMemoryMap *bar0 = pci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0,
                                                              kIOMapInhibitCache);
        IODeviceMemory *bar2 = pci->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress2);
        if (!bar0) { IOLog("IntelPanelProbe: BAR0 unavailable\n"); return false; }
        volatile const uint8_t *r = (volatile const uint8_t *)bar0->getVirtualAddress();
        IOLog("IntelPanelProbe: BAR0 len=%llu BAR2=%llu",
              (unsigned long long)bar0->getLength(),
              bar2 ? (unsigned long long)bar2->getLength() : 0);
        setProperty("PGAProbeBAR0Bytes", (unsigned long long)bar0->getLength(), 64);
        if (bar2) setProperty("PGAProbeBAR2Bytes", (unsigned long long)bar2->getLength(), 64);
        struct Reg { const char *name; uint32_t off; };
        const Reg common[] = {
            {"EDP_CONF", 0x7f008}, {"EDP_DDI_CTL", 0x6f400},
            {"EDP_HTOTAL", 0x6f000}, {"EDP_HSYNC", 0x6f008},
            {"EDP_VTOTAL", 0x6f00c}, {"EDP_VSYNC", 0x6f014},
        };
        for (const auto &x : common) {
            uint32_t v = *(volatile const uint32_t *)(r + x.off);
            IOLog("IntelPanelProbe: %s @0x%x = 0x%08x", x.name, x.off, v);
            setProperty(x.name, v, 32);
        }
        for (unsigned p = 0; p < 4; p++) {
            const uint32_t base = 0x70000 + p * 0x1000;
            const uint32_t plane = 0x70180 + p * 0x1000;
            uint32_t conf = *(volatile const uint32_t *)(r + base + 0x08);
            uint32_t ctl = *(volatile const uint32_t *)(r + plane);
            uint32_t stride = *(volatile const uint32_t *)(r + plane + 0x08);
            uint32_t size = *(volatile const uint32_t *)(r + plane + 0x10);
            uint32_t surf = *(volatile const uint32_t *)(r + plane + 0x1c);
            uint32_t live = *(volatile const uint32_t *)(r + plane + 0x2c);
            uint32_t count = *(volatile const uint32_t *)(r + 0x70040 + p * 0x1000);
            IOLog("IntelPanelProbe: pipe%u conf=0x%08x ctl=0x%08x stride=0x%x size=0x%08x surf=0x%x live=0x%x count=%u",
                  p, conf, ctl, stride, size, surf, live, count);
            char key[64];
            snprintf(key, sizeof key, "pipe%u-conf", p); setProperty(key, conf, 32);
            snprintf(key, sizeof key, "pipe%u-ctl", p); setProperty(key, ctl, 32);
            snprintf(key, sizeof key, "pipe%u-size", p); setProperty(key, size, 32);
            snprintf(key, sizeof key, "pipe%u-stride", p); setProperty(key, stride, 32);
            snprintf(key, sizeof key, "pipe%u-surf", p); setProperty(key, surf, 32);
        }
        setProperty("PGAProbeDone", kOSBooleanTrue);
        registerService();
        bar0->release();
        return true;
    }
};
OSDefineMetaClassAndStructors(IntelPanelProbe, IOService)
