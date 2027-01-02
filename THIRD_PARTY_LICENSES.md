# Third-Party Licenses & Firmware Policy

This repository (`mx350-macos-driver`, https://github.com/meqinxi-hub/mx350-macos-driver) is an independent, non-commercial open-source project released under the **GNU General Public License v3.0 (`GPL-3.0-only`)** (see `LICENSE`). Any modification, repackaging, or redistribution of this project or its binaries must preserve the original copyright notices and license terms and make corresponding modified source code available under GPL-3.0.

## 1. No Proprietary Firmware or Closed-Source Binaries Included

- This repository and its GitHub Releases **do NOT contain or redistribute** any NVIDIA proprietary driver binaries, closed-source libraries, macOS system images, or GPU microcode/firmware images (`fecs`, `gpccs`, `sec2`, `acr`, `pmu`, `scrubber`, or VBIOS dumps).
- `kexts/PascalGPU/fw_table_01.h` stores **SHA-256 verification metadata only**. Users must supply or extract required GPU microcode locally on their own machine from official upstream sources (such as `linux-firmware` or official NVIDIA Linux driver packages) in accordance with those packages' respective licenses.

---

## 2. Third-Party Open-Source Components & Copyrights

The source patches and prebuilt release archives incorporate or build upon the following open-source projects, whose original licenses and copyright notices are preserved in full:

### Mesa 3D (`nvk`, `nak`, `nvkmd` — `libvulkan_nouveau.dylib`)
- **License**: MIT License
- **Copyright**: Copyright © 1999–2026 Brian Paul, Collabora Ltd., Red Hat Inc., and Mesa contributors.
- **Source**: https://gitlab.freedesktop.org/mesa/mesa

```text
Permission is hereby granted, free of charge, to any person obtaining a
copy of this software and associated documentation files (the "Software"),
to deal in the Software without restriction, including without limitation
the rights to use, copy, modify, merge, publish, distribute, sublicense,
and/or sell copies of the Software, and to permit persons to whom the
Software is furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included
in all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
OTHER DEALINGS IN THE SOFTWARE.
```

### Linux Kernel `drm/nouveau` (Hardware Register & Protocol References)
- **License**: MIT License
- **Source**: https://git.kernel.org/pub/scm/linux/kernel/git/torvalds/linux.git/tree/drivers/gpu/drm/nouveau

### PascalPost (Original Base of `kexts/PascalGPU/PascalGPU.cpp`)
- **Original Author**: Stefano Mastrodonato
- Subsequent MX350 / GP107 modifications (580 PMU LS RTOS, NAFLL/Vcore scaling, GDDR5 MCLK training, 16-channel PFIFO Runlist, `VK_EXT_external_memory_host` Selector 19, S3 sleep/wake) are Copyright © 2026 `meqinxi-hub` and licensed under `GPL-3.0-only`.

### NullMoth (`nvidia-macos-driver` — `NVMTLDriver`, `libnvmtl_translate`, `NMIntelFB`, `PG106Accel`)
- **Copyright**: Copyright © 2026 NullMoth Systems and contributors.
- **License**: Upstream `nullmoth/nvidia-macos-driver` is licensed under `GPL-3.0-only` (note: `kexts/PG106Accel/pg106-accel.cpp` preserves its original `PolyForm-Noncommercial-1.0.0` file header from its upstream snapshot).
- **Source**: https://github.com/nullmoth/nvidia-macos-driver
- Subsequent MX350 / Intel Gen9 modifications (`meqinxi-hub`) and community Pascal/NVMTL/NAK patches integrated in v8.0 (`TomHeaven/macOS-Driver-NV-MX250`, `nerimoe/pascal-macos`, `NoStyle27/honor-magicbook-pro-2020-tahoe-mx350`, `Game-5040/nvmtl-perfpack-macos`, `pdlayer/nvidia-macos-driver`, `kodeaqua/nvidia-macos-driver-nvk`, `januory`, `pyquick`, `mihaicosmini`, `insideee`, `weslleysans`, `ahmedtarek-ios`) preserve all upstream copyright headers and open-source attributions.

### LLVM Project (`air-runtime/libLLVM.dylib`)
- **License**: Apache License v2.0 with LLVM Exceptions (`Apache-2.0 WITH LLVM-exception`)
- **Source**: https://llvm.org/LICENSE.txt

### Khronos Vulkan-Loader (`libvulkan.1.4.362.dylib`) & SPIRV-Tools (`libSPIRV-Tools.dylib`)
- **License**: Apache License 2.0 (`Apache-2.0`)
- **Source**: https://github.com/KhronosGroup/Vulkan-Loader / https://github.com/KhronosGroup/SPIRV-Tools

### zlib (`libz.1.dylib`)
- **License**: zlib License (`Zlib`)
- **Copyright**: Copyright © 1995–2026 Jean-loup Gailly and Mark Adler.
