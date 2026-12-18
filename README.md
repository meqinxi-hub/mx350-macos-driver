# MX350 macOS Driver (Pascal GP107 + Intel Gen9 eDP Bridge)

Experimental open-source Hackintosh graphics driver workspace for **NVIDIA GeForce MX350 (Pascal GP107, `10de:1c94`, 2048 MiB GDDR5, 256 MiB BAR1)** paired with an **Intel Gen9 Comet Lake-U eDP panel** (`1920x1080 @ 59.87 Hz`) on **macOS 26.7.3 (`25G342`)**.

本项目开源整理了在无独显直连（muxless Optimus）笔记本上驱动 **NVIDIA MX350 (Pascal GP107)** + **Intel Gen9 内屏（NMIntelFB）** 的源码、补丁、配置与编译产物，欢迎社区开发者一起协作优化！

## Hardware & Environment / 测试环境

| Component | Details |
| --- | --- |
| **dGPU** | NVIDIA GeForce MX350 (Pascal GP107, `10de:1c94`, 2048 MiB VRAM / 1760 MiB exposed to Metal, 256 MiB BAR1) |
| **iGPU / Panel** | Intel UHD Graphics (Gen9, `8086:3e9b`/`9b3e`), Pipe A eDP `1920x1080 @ 59.87 Hz` |
| **OS** | macOS 26.7.3 (`25G342`), OpenCore |

## What Works / 当前已验证功能

- **Fast Boot (124.4 s -> 35.3 s, -72%)**
  - Fixed 60 s `AppleGPUWrangler` timeout (`GPUWranglerWaitForPublish: 0xe00002d6`) via `class-code = <00800500>` on `PciRoot(0x0)/Pci(0x2,0x0)` + removing `IOPCIClassMatch` from `NMIntelFB`.
  - Reduced `ifb_agdc_auto` sleep from `15000 ms` to `500 ms` (`NMIntelFBAGDC` up in 0.5 s).
  - Removed `NVMTL_EAGER_LINK_PROBE=1` from `nvrm610.conf` (stopped boot CPU storm).
- **PascalGPU (`kexts/PascalGPU`)**: Native GP107 `PG106KifABI` v1.0 (`CAP_VRAM`), throttled IORegistry writes, tighter `nvIdle()`/`nvWait()` spin-before-sleep.
- **PG106Accel (`kexts/PG106Accel`)**: 64-bit dirty-row hash skipping (`gPgaRowHash[2160]`) in `pgaCpuCopy()`, throttled `gPgaGpuOff` atomic loads.
- **NMIntelFB (`kexts/NMIntelFB`)**: Gen9 64x64 ARGB hardware cursor setup (`kTransparentEncodedPixel` + alpha premultiply) and unlocked Gen9 RAM scanout (`fVer < 9`, inspired by `mothbridge-630` patch `9024`).
- **NVMTLDriver Patch (`patches/nvmtl-456-362-small-surface.patch`)**: Built against `nvidia-macos-driver` commit `fddef5f` (matches `libnvmtl_translate.dylib` without `nvmtl_tile_rewrite`):
  - `#456`: `nvmtl_mm_compact()` compacts freed entries in `g_mm` when `n >= 4096`.
  - `#362` Part 2: `NVMTLSurfShadow` caches `<= 64 KB` small IOSurface uploads and bypasses `nvmtl_vk_image_write_host`.
- **VRAM Reporting Note**: `PascalGPU` detects the full **2048 MiB** (`PS-vram-total-mb = 2048`) and reserves **288 MiB** internally (WPR, firmware, page tables, channels), reporting **1760 MiB** (`1.72 GiB` -> displayed as `1.7 GB` in About This Mac).

## Known Issues — Help Wanted / 待协作优化的问题

1. **Software Cursor Lag (`NMIntelFB::setCursorImage` not called)**
   - `NMIntelFB` initializes the Gen9 Pipe A 64x64 ARGB cursor plane and returns `1` for `kIOHardwareCursorAttribute` (`trail: ga:crsr`).
   - However, `IOFBCursorInfo` remains empty and `WindowServer` calls `setCursorImage` / `setCursorState` **0 times** after login.
2. **CPU-Copy Frame Path (~30 FPS cap)**
   - `PG106AccelFramePath` is currently `"CPU copy into the framebuffer's scanout"` (`frames_cpu_fb > 0`, `copies_ce = 0`, `flips = 0`).
   - Next step: wire `PG106Accel` to `NMIntelFB`'s unlocked Gen9 double-buffered RAM flip (`NMINTELFB_FN_RAM` / `NMINTELFB_FN_RAM_FLIP`) + NVIDIA Copy Engine (target: 60 Hz tear-free).
3. **Translator Alignment (`libnvmtl_translate.dylib`)**
   - The bundled `libnvmtl_translate.dylib` does not export `nvmtl_tile_rewrite`, so newer `NVMTLDriver` branches (`680aeb0`) hang `WindowServer` for 40 s on watchdog timeout. Keep `NVMTLDriver` aligned with `fddef5f` until the translator is upgraded together.

## Downloads / 编译产物下载

Prebuilt binaries (`PascalGPU-fullopt.kext`, `PG106Accel.kext`, `NMIntelFB.kext`, patched `NVMTLDriver`, and `nvrm610.conf`) are attached in **Releases (`v0.1.0-alpha`)**.

> Always back up your existing kexts, `/Library/GPUBundles/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver`, `EFI/OC/config.plist`, and Preboot `AuxiliaryKernelExtensions.kc` before testing.

## Credits / 致谢

- `nullmoth/nvidia-macos-driver`
- `nvsaim/mothbridge-630`
- `kitsuneislife/nmx-intel`
