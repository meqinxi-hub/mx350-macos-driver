# Boot Arguments & OpenCore Configuration

## Working `boot-args`
```
darkwake=0 ps2kbdonly=1 -amfipassbeta -ppost pga_panel=1 pga_stage=3 amfi_get_out_of_my_way=0x1 amfi=0x80 ipc_control_port_options=0 pga_pcie3=1
```

## Critical OpenCore Fix (Eliminates 60s `AppleGPUWrangler` Boot Timeout)
Under `DeviceProperties -> Add -> PciRoot(0x0)/Pci(0x2,0x0)` (Intel iGPU):
- `class-code`: `<00800500>` (prevents `AppleGPUWrangler` from waiting 60s for `IGPU@2` to publish when `NMIntelFB` mounts under `GFX0@0`).

Combined with replacing `IOSleep(15000)` with 10 ms Head-1 readiness polling (`10 ms` on single-head) in `ifb_agdc_auto` and removing `NVMTL_EAGER_LINK_PROBE=1`, boot time (`kern.boottime` -> `LoginwindowUIShown`) dropped from **124.4 s -> 35.3 s (-72%)**.

## AMFI & Security Note
- `NVMTLDriver.bundle` is currently ad-hoc signed (`Signature=adhoc`) and loaded into Apple-signed `WindowServer` / `WebKit.GPU`. On macOS Tahoe 26.7.3 (`25G342`), `amfi=0x80` and `ipc_control_port_options=0` remain required to permit Library Validation bypass for the ad-hoc Metal bundle.
- `amfi_get_out_of_my_way=0x1` overlaps with `amfi=0x80` + `AMFIPass.kext` (`-amfipassbeta`). Keep a backup OpenCore entry before testing removal of `amfi_get_out_of_my_way=0x1`.

## v8.0 Optional Kernel Boot-Args
- `pga_cpusrc_cache=0`: Disables `PG106Accel 0.3.4`'s 4-slot retained-`IOSurface` CPU scanout LRU cache (falls back to per-frame `PgaScopedCpuSrc` mapping).
- `ifb_mm_w=<mm>` / `ifb_mm_h=<mm>`: Overrides `NMIntelFB 0.2.9`'s default `345 × 194 mm` (15.6" 16:9) internal eDP physical dimensions reported in EDID and `getInformationForDisplayMode` (e.g., `ifb_mm_w=309 ifb_mm_h=174` for a 14.0" 16:9 panel).
- `pga_acr_vram=1`: Forces VRAM-backed ACR (`0x78`) instead of sysmem (`0x1f8`) on laptops where VT-d/IOMMU interferes with sysmem ACR.

## Headless dGPU Note (Using iGPU Native Display + Pascal dGPU Compute/Metal Only)
If you run `PascalGPU` + `PG106Accel` in headless mode (`pg106accel_display=0`) alongside Apple's native Intel framebuffer (`WhateverGreen` / `AppleIntelCFLGraphicsFramebuffer`), Apple's `IONDRVSupport.kext` (`IOPCIClassMatch = 0x03000000&0xff000000`) will still attach a phantom `IONDRVFramebuffer` to the NVIDIA PCI device, which can disable clamshell sleep (`AppleClamshellCausesSleep=No`) and stall display-sleep wake (`WindowServer timed out(30000 ms)`). Setting `class-code = <00800500>` on the dGPU PCI device (and removing `IOPCIClassMatch` from `PG106Accel.kext/Contents/Info.plist`) prevents `IONDRVFramebuffer` from attaching while keeping `PascalGPU` and `PG106Accel` matched via `IOPCIPrimaryMatch`.
