# MX350 macOS Driver — v8.0 (Full-Stack Pascal SM 6.1 Engine Overhaul: Mesa 26.3 SM 6.1 + Kernel Kexts + NVMTL)

> **免责与版权声明 / Disclaimer & Trademark Notice**
>
> - 本项目为**非官方、纯开源、非商业性质**的独立技术研究与学习项目，与 **Apple Inc.** 及 **NVIDIA Corporation** 无任何隶属、合作、授权或背书关系。文中提及的 macOS、Metal、NVIDIA、GeForce、Pascal、Intel 等名称均为其各自权利人的注册商标，仅作兼容性说明使用。
> - 本仓库及所有 GitHub Releases **不提供任何 macOS 系统镜像、闭源软件、NVIDIA 官方闭源驱动或专有固件下载**；GPU 启动所需微码需由用户自行从 `linux-firmware` 或官方公开驱动包中提取并放于本地，仓库内仅保留 SHA-256 校验白名单。
> - 本项目自身代码及修改采用 [GNU GPL-3.0 License](LICENSE)（`GPL-3.0-only`）开源：**任何基于本仓库的二次修改、重新打包或分发均须保留原始版权声明与仓库出处，并同步公开修改后的源码**；集成/编译的 Mesa 26.3 NVK、NullMoth、PascalPost、LLVM、Vulkan-Loader、SPIRV-Tools、zlib 等第三方开源组件均完整保留其原始开源协议与版权声明，详见 [THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md)。

Open-source Hackintosh graphics driver for **NVIDIA GeForce MX350 (Pascal GP107, `10de:1c94`, 2048 MiB GDDR5, 256 MiB BAR1)** paired with an **Intel Gen9 Comet Lake-U eDP + HDMI bridge** (`1920x1080 @ 59.95 Hz` + native `2560x1440 @ 60 Hz`) on **macOS 26.7.3 (`25G342`)**.

本项目开源整理了在无独显直连（muxless Optimus）笔记本上驱动 **NVIDIA MX350 (Pascal GP107)** + **Intel Gen9 核显（NMIntelFB）** 的完整源码、补丁、配置与版本说明（最新稳定大版本 **`v8.0`**，一次性合入 **Mesa 26.3 Pascal SM 6.1 引擎重编（`XMAD` 22.6× 整数乘加算力 + 64×64 硬件 Tiled Caching + Copy Engine DMA + `0` 弱导入 `2.94 ms` `dlopen`）+ 三枚内核 Kext 毫秒级重构（`PascalGPU 0.46.41` / `PG106Accel 0.3.4` / `NMIntelFB 0.2.9`）+ `NVMTLDriver` 直连 Pinned-IOSurface 尾挂回读与 `NVMTL_WS_SET_SURF_ASYNC=1`**；1080p 全开 Liquid Glass 透明毛玻璃端到端帧耗时从 `v7.2.1` 的 `16.64 ms` 暴降至 **`10.68 ms/帧`（-36%，`ram_wait 9.74 ms + ram_copy 0.94 ms` / 零丢帧 / 零报错）**；同时兼容 **GTX 1050 3GB Max-Q `10de:1c91`** 与 **GP108 3-TPC 动态 ZCULL**），欢迎社区开发者一起协作优化！

## Hardware & Environment / 测试环境

| Component | Details |
| --- | --- |
| **dGPU** | NVIDIA GeForce MX350 (Pascal GP107, `10de:1c94`, PCIe **Gen3 x4**, 2048 MiB VRAM / 1760 MiB exposed to Metal, 256 MiB BAR1) |
| **iGPU / Panel** | Intel UHD Graphics (Gen9, `8086:9b41`), Pipe A eDP `1920x1080 @ 59.95 Hz` (native `345×194 mm` / **15.6"** EDID + `IODisplayEDID` + RGB GammaScale) + Pipe B HDMI **Native 2K `2560x1440 @ 60 Hz`** (real EDID via Comet Lake GMBUS), native `NMIntelFBBacklight` PWM |
| **OS / Bootloader** | macOS 26.7.3 (`25G342`), OpenCore |

## Supported & Compatible GPUs / 架构适用显卡清单

本架构由 **`PascalGPU.kext`（Pascal SM 6.1 裸机驱动 + 580 PMU/NAFLL/MCLK）+ `PG106Accel.kext`（IOAccelerator 桥接）+ `NVMTLDriver` / `libnvmtl_translate` / `NVK`（Metal-over-Vulkan）+ `NMIntelFB.kext`（Intel Gen9 核显扫描输出）** 组成，**专为无 GSP 固件的 NVIDIA Pascal（10 系 / SM 6.1）架构设计**：

### 1. 独显（dGPU）支持矩阵（NVIDIA Pascal 全系）

| 适配等级 | 核心代号 | 涵盖显卡型号（桌面 / 移动 / 专业卡） | 现状与适配说明 |
| --- | --- | --- | --- |
| **✅ 已实机全功能验证（开箱可用）** | **GP107M** | **GeForce MX350** (`10de:1c94`, 2 GB GDDR5) | 本项目主力机已完整验证：PCIe Gen3 x4、580 PMU L2 电压 + NAFLL 动态调频（`405–1468 MHz`）、`2502 MHz` GDDR5、双屏零丢帧、S3 休眠唤醒与沙盒 App Metal。 |
| **✅ 社区实机验证（Metal Compute / Headless）** | **GP107M** | **GeForce GTX 1050 3GB Max-Q** (`10de:1c91`, 3 GB GDDR5, 6 TPC) | 已由社区实机验证通过 macOS 26.7.4 (`25G429`) Metal Compute（`mtlprobe` 2/2 通过，主线已合入 PR #10，详见 [docs/gtx1050-1c91-macos26-success.md](docs/gtx1050-1c91-macos26-success.md)，感谢 `@tfytdyit`）。 |
| **🟢 同核心高度兼容（微调即用）** | **GP107 / GP107M** | **GTX 1050**（桌面/移动 `10de:1c8d` / Max-Q）、**GTX 1050 Ti**（桌面/移动/Max-Q）、**Quadro P400 / P600 / P620 / P1000 / P1000 Mobile** | 与 MX350 完全同颗 GP107 芯片（源码已内置 `10de:1c8d` 识别）；通常只需在 `Info.plist` 添加 PCI ID 并匹配对应卡的 VBIOS / 580 PMU 固件与显存频率即可。 |
| **🟡 同代 Pascal 架构可移植（需适配参数）** | **GP108** | **GT 1030**（GDDR5/DDR4）、**MX150**（`1D10`/`1D12`）、**MX230**、**MX250**（`1D13`/`1D52`）、**MX330**、**Quadro P500 / P520** | 同样为 Pascal SM 6.1 无直连或小显存卡；需补充 PCI ID、对应 `gp108` 580 PMU 固件、GPC/TPC 拓扑与显存训练参数。 |
| **🟡 同代 Pascal 架构可移植（需适配参数）** | **GP106** | **GTX 1060**（3G / 5G / 6G，桌面/移动/Max-Q）、**Quadro P2000 / P2200 / P3000 / P3200** | 架构同源；需适配 PCI ID、`gp106` 固件、显存容量（3–6 GB BO 池范围）与 GDDR5 训练参数；若为桌面卡或独显直连本，需另行搭配显示输出驱动。 |
| **🟡 同代 Pascal 架构可移植（需适配参数）** | **GP104 / GP102** | **GTX 1070 / 1070 Ti / 1080 / 1080 Ti**（含移动/Max-Q）、**TITAN X (Pascal) / TITAN Xp**、**Quadro P4000 / P4200 / P5000 / P5200 / P6000** | 需适配 PCI ID、`gp104`/`gp102` 固件、更大 VRAM 池与 GDDR5X（1080/1080 Ti/TITAN）显存训练逻辑；桌面直连显示需独立显示管线。 |

### 2. 配套核显显示桥接（`NMIntelFB.kext`）
- 适用于 **无独显直连（Muxless Optimus）** 的 **Intel 第 6–10 代 Gen9 / Gen9.5 核显笔记本**：Skylake（HD 520/530）、Kaby Lake（HD 620/630）、Coffee Lake / Whiskey Lake / Comet Lake（UHD 620/630，`8086:9b41` 已实机验证）。
- **用户态渲染层**（`NVMTLDriver.bundle` + `libnvmtl_translate.dylib` 补丁集）不绑定核显型号，可与所有 NullMoth 系 macOS NVIDIA 驱动共享。

### 3. ❌ 不适用本架构的显卡
- **Turing / Ampere / Ada / Blackwell（GTX 1650 / 1660 / MX450 / MX550 / RTX 20 / 30 / 40 / 50 全系）**：带硬件 GSP 固件，请直接使用原生主线 [`nullmoth/nvidia-macos-driver`](https://github.com/nullmoth/nvidia-macos-driver)。
- **Maxwell（GTX 750 / 750 Ti / 950 / 960 / 970 / 980 / 980 Ti、GTX 950M–980M、MX110 / MX130）**：缺少 Pascal NAFLL / 580 PMU 架构，不兼容 `PascalGPU.kext`。
- **Kepler / Fermi 及更早架构（GT 710 / GTX 600 / 700 等）**：不支持 Vulkan/NVK 与 Metal 3。

## Latest Release (`v8.0`) / 最新正式大版本

- **V8.0 (`libvulkan_nouveau.dylib` Mesa 26.3 Pascal SM 6.1 + `PascalGPU 0.46.41` + `PG106Accel 0.3.4` + `NMIntelFB 0.2.9` + `NVMTLDriver` + `libnvmtl_translate.dylib`) — Full-Stack Pascal SM 6.1 Engine Overhaul**
  - **Mesa 26.3 Pascal SM 6.1 Engine Rebuild (`patches/nvk-mesa263-v8.0-pascal-sm61-engine.patch`, 44 files, 0 warnings, 0 weak imports)**:
    - **12 Pascal SM 6.1 NAK Compiler Optimizations (`TomHeaven`)**: Replaces ~86-cycle `IMUL` with 3× full-rate **`XMAD`** (`xmad`/`xmad-imm16`/`mulu16`/`mulhi`/`imad-fuse`) + SM50–69 `ISCADD`/`LEA`, CRS-aware jump threading, loop unrolling, load hoisting, and safe predicated loads — live MX350 integer multiply-add benchmark jumped **`28.89 ms → 1.28 ms` (22.6× faster, `bad=0`)**.
    - **Pascal Hardware Tiled Caching & Fragment `fp16` Folding (`nerimoe 0019`)**: Enables 64×64 L2 screen-space Tiled Caching (`NVK_TILED=0` disables) for overlapping Liquid Glass translucent layers + folds `f2f32(f2f16)` round-trips in SM < 70 graphics shaders.
    - **Hardware Copy Engine DMA & Non-L2 Sysmem Fixes (`TomHeaven nvk-copy-ce` + `PR #819`)**: Restores `NV90B5 LAUNCH_DMA` for full-image 4-BPP GOB 2D copies (**1080p 8.3 MB readback `7.67 ms → 3.57 ms`, 2.15× faster**, `NVK_CE_COPY=0` disables), fixes linear `array_stride` double-add in `nvk_cmd_copy.c`, routes Pascal read-only compute loads through texture RO cache (`LDG.E.CI`), and fixes 4× byte-split `vk_meta` PCIe copies.
    - **Critical UAF, Low-VRAM, Upstream & Startup Fixes**: Fixes local `nvkmd/xnu` `dev->submitted_seq` pushbuffer slab UAF; merges 8 upstream Mesa 26.3.2+ commits + 3 MRs (`617f463e` `push_dirty=0`, `b6b973d0` `-5.14%` cycles, `fe8e268f` disable fp64 atomics on Pascal, `4ff64e38`, `29e53eee` shader I-cache invalidate, `0f737d4e`, `f924c7c9`, `6d4d60f1` + `MR !44414 (12/12)` ZCULL `z < 0.25`, `MR !47637` CRS depth-16 trap, `MR !42976` `F2F f20`, `nerimoe 0006/0017/0018`); `kodeaqua 20bd101` (reuse released descriptor slots when 2 GB VRAM is full); `nvk-shader-heap-va` (`256 MiB`); `nvk-ssbo-align-4` (`4 B`); `nvk-weak-imports` (`__TEXT,__vkstub` → **`0` weak dynamic imports, `2.94 ms` `dlopen`, 94.7× faster**); dynamic GP107 (5/6-TPC) & GP108 (3-TPC) ZCULL topology.
  - **Kernel Kexts Millisecond-Latency Overhaul (`kexts/`)**:
    - **`PG106Accel 0.3.4`**: Safe 4-slot per-head retained-`IOSurface` `PgaCpuSrcMap` LRU (2 s idle sweep, atomic purge on GPU_OFF/mode-change/recycle, `pga_cpusrc_cache=0` kill switch), 64 B unrolled `pgaCopyRowNt` (`8× movntiq`, `0` SSE/AVX), 4-way ILP `pgaHashRow64`, `l10r` lock-screen 10-bit fix + scalar `movntiq` (`ram_copy` **`3.81 ms → 0.94 ms/frame`, 4.0× faster**), plus `NoStyle27` pre-pair `INFO` / 50× pair retry / Night Shift gamma transaction forwarding.
    - **`PascalGPU 0.46.41`**: `nvWait()` 250 µs precision tier extended `6.3 ms → 25.3 ms`; `nvBind`/`nvClear` 2 MiB `pt` cache (**512× fewer BAR1 MMIO reads**: 2,025 → 4); `nvBoAlloc` moved outside `fCmdLock`; `nvChanWaitIdleUnlocked` lock-drop in `nvUnbind`/`nvBoFree`; fixed MX350 `pmuOrig = !fGtx1050 || (fAcrCfg & 0x200u) != 0` guard in `pmu580Boot()`.
    - **`NMIntelFB 0.2.9`**: Native `345 × 194 mm` (**15.6"**) eDP physical size in EDID & `getInformationForDisplayMode` (fixes "About This Mac" showing `30.5"`, overridable via `ifb_mm_w`/`ifb_mm_h`), plus `NoStyle27` RGB GammaScale, `brightness-probe` mirroring, and eDP DDC sense (`IODisplayEDID`).
  - **`NVMTLDriver` & `libnvmtl_translate.dylib` Upgrades (`patches/nvmtl-v8.0-direct-tail-async-syncout-bar1.patch`, `patches/translator-v8.0-singlepass-inline-fastmath-blur.patch`, `config/nvrm610.conf`)**:
    - Fixes `v7.2` Managed Buffer `-67%` readback regression (`januory 0a0e839` + `PR #675`), adds **Direct-to-Pinned-IOSurface Tail Readback** (`NVMTL_TAIL_DIRECT=1`, zero extra submit & zero 8.3 MB CPU `memcpy`), enables `NVMTL_WS_SET_SURF_ASYNC=1` (`Game-5040` QuartzCore 128-pass sync downgrade), adds `pdlayer 3a6dc60` BAR1 governance/BDA cache + `PR #577/#573/#662/#663/#665` + `kodeaqua`/`mihaicosmini` WebKit/Liquid Glass fixes, and upgrades translator with single-pass indexed inlining (`kodeaqua 8dec7a5/5f5bdc4`), Tahoe `variable_blur` fix (`2ef696c`), `OnceLock` env cache, and `FAST_MATH=contract` (`pyquick f0348e8`).
  - **Global Live Latency Evolution (MX350 1080p, macOS Tahoe 26.7.3)**:

    | Metric | Early v6.20 / v6.21 | v7.1 (Transp. OFF) | v7.2.1 (Transp. ON) | **v8.0 Full Stack (Full Liquid Glass Transp. ON)** | Total Gain vs v7.2.1 |
    | --- | :---: | :---: | :---: | :---: | --- |
    | GPU Render Wait (`ram_wait`) | `37.33 → 19.07 ms` | `12.44–18.31 ms` | `12.82–13.58 ms` | **`9.74 ms/frame`** | **`-3.1 ~ -3.8 ms` (-26%, sub-10 ms!)** |
    | Kernel Scanout Copy (`ram_copy`) | `~6.0–6.5 ms` | `4.8–6.0 ms` | `3.78–3.81 ms` | **`0.94 ms/frame`** | **`-2.85 ms` (4.0× faster / -75%!)** |
    | GGTT Hardware Flip (`ram_flip`) | `~10–15 µs` | `~10 µs` | `8.35–8.40 µs` | **`7.72 µs`** | `-8%` |
    | **End-to-End Pipeline (`wait + copy`)** | `~25–43 ms` | `~18.5–24 ms` | `16.63–17.36 ms` | **`10.68 ms/frame`** | **`-6.0 ~ -6.7 ms` (-36%~-39%, ~6.0 ms below 60 Hz!)** |
    | `libvulkan_nouveau` `dlopen` | `~280 ms` | `~280 ms` | `278.40 ms` | **`2.94 ms`** | **94.7× faster (`0` weak imports)** |
    | SM 6.1 Integer Compute (`XMAD`) | `~29 ms` | `~29 ms` | `28.89 ms` | **`1.28 ms`** | **22.6× faster** |
    | 1080p 8.3 MB GOB→Host Readback | `~7.7 ms` | `~7.7 ms` | `7.67 ms` | **`3.57 ms`** | **2.15× faster (`NV90B5` CE DMA)** |
    | Stability / VRAM / Temp | Occasional artifacts | `46 °C` / `491 MB` | `52 °C` / `392 MB` | **`48–49 °C` / `365 MB` / `0` drops / `0` faults** | **100% stable (`metal_render_test PASS=1`)** |

  - See [docs/v8.0-full-stack-pascal-sm61-engine.md](docs/v8.0-full-stack-pascal-sm61-engine.md) and Release [`v8.0`](https://github.com/meqinxi-hub/mx350-macos-driver/releases/tag/v8.0).

### Previous V7.2.x Milestones

- **V7.2.1 (`libnvmtl_translate.dylib` Core Animation / Liquid Glass 4× Speedup + 4 Fixes + Community PR #10 `10de:1c91`)**
  - **Core Animation / Transparent Menu Bar & Liquid Glass Speedups (`patches/translator-v7.2.1-ca-speedup-and-fixes.patch`, `Refs #513, #370, #699`)**:
    - Integrates `nullmoth` **#826** (eliminates `O(T³)` backtracking & per-operand allocs in `native/parse.rs` / `lex.rs`), **#822 + #827** (removes full-module scans & clones in Core Animation `fc_specialize` / `fc_air_specialize`), and **#825** (indexes SSA mentions in `native/inline.rs`).
    - Integrates 4 correctness fixes: **#821** (unroll constant pointer byte-fill loops), **#823** (buffer memory-type mismatch classification), **#828** (multi-index local pointer selects), **#829** (pointer nullness across raw phis).
    - Verified live on MX350 (`10de:1c94`, macOS Tahoe 26.7.3) with **full transparency / Liquid Glass enabled**: **`59.5 FPS`** (`119` frames / `2.00 s`), `ram_wait = 16.44 ms/frame`, `ram_copy = 4.54 ms/frame`, **`0` dropped flips / `0` timeouts / `0` GPU faults**.
  - **Community Hardware Support**: Merged PR #10 (`@tfytdyit`) adding **GTX 1050 3GB Max-Q (`10de:1c91`)** + `tools/pmu580/pascalgpuctl.c`.
  - **Global Latency Evolution (Live MX350 1080p, macOS 26.7.3, `12,746` frames)**:

    | Metric | Early v6.20 / v6.21 | v7.1 (Transparency OFF) | **v7.2.1 (Full Liquid Glass Transparency ON)** |
    | --- | --- | --- | --- |
    | GPU Render Wait (`ram_wait`, steady 3s) | `37.33 → 19.07 ms` | `12.44–18.31 ms` | **`12.82 ms/frame`** (12,746-frame avg `14.58 ms`) |
    | CPU Scanout Copy (`ram_copy`, steady 3s) | `~6.0–6.5 ms` | `4.8–6.0 ms` | **`3.81 ms/frame`** (12,746-frame avg `3.99 ms`, **-20–33%**) |
    | GGTT Hardware Flip (`ram_flip`) | `~10–15 µs` | `~10 µs` | **`8.35 µs`** (`0.008 ms`) |
    | End-to-End Frame Pipeline (`wait + copy + flip`) | `~25–43 ms` | `~18.5–24 ms` | **`16.64 ms/frame`** (peak **`59.5 FPS`**, inside 60 Hz `16.67 ms` budget) |
    | 100× Empty `MTLCommandBuffer` (`PR #843`) | `~6.0 ms` | `5.78–6.23 ms` | **`2.30–3.60 ms`** (**~2–2.6× faster**) |
    | 4× Managed Buffer + `half4` Readback (`PR #842/#850`) | Zeroed readback bug | **FAIL** (`1024/1024` mismatches) | **PASS** (`0` mismatches, `4.92 ms`) |
    | Stability / VRAM / Temp (`12,746` frames) | Occasional artifacts | `46 °C` / `491 MB` / 0 faults | **`49 °C` / `392 MB` / 0 drops / 0 timeouts / 0 faults** |

  - See [docs/v7.2.1-translator-ca-liquid-glass-speedup.md](docs/v7.2.1-translator-ca-liquid-glass-speedup.md) and Release [`v7.2.1`](https://github.com/meqinxi-hub/mx350-macos-driver/releases/tag/v7.2.1).

- **V7.2 (`NVMTLDriver` + `libnvmtl_translate.dylib` + Vcore/Blackbox Hardening) — O(1) Hash-Indexed Memory, Managed-Buffer Batch Sync, IOSurface Guard & Translator Upgrades**
  - **`NVMTLDriver.bundle` (`patches/nvmtl-v7.2-hashindex-batchsync-guard-barriers.patch`, Release `minos 15.0`)**:
    - **O(1) 4,096-Bucket Live Memory Index (`nullmoth` #848)**: Replaces linear `g_mm_lock` history scans on image commits/frees (`test_slots`: 0 failed), preventing long-uptime slowdowns.
    - **Managed-Buffer GPU→CPU Readback Fix & Batching (`nullmoth` #842 + #850)**: Fixes missing GPU→CPU download on `MTLResourceStorageModeManaged` buffers (`1024/1024` mismatches → **0 mismatches**) and collapses multi-buffer downloads into one command buffer + single fence wait.
    - **Inline Empty Command Buffers (`nullmoth` #843)**: Completes empty CBs inline at commit (`5.78–6.23 ms` → **`2.22–2.40 ms` / 100 CBs**, **~2.5× faster**).
    - **IOSurface Mapped-Page Guard (`nullmoth` #851)**: Validates `mach_vm_region_recurse` protections before `nvmtlSurfaceIn`/`nvmtlSurfaceOutDirtied:` copies (`test_surface_range_guard`: 20/20 PASS), preventing `PROT_NONE` `SIGSEGV` crashes.
    - **Compute Barriers & 4 MB First Pool Block (`pdlayer` `e7bff9f`)**: Adds `COMPUTE_SHADER_BIT` upload barrier, Electron/CEF ANGLE scheduling alignment, and 4 MB first pool block to cut 2 GB VRAM fragmentation.
  - **`libnvmtl_translate.dylib` (`patches/translator-v7.2-structvec-half4-atomics.patch`)**:
    - Integrates `nullmoth` #844 (identity phi folding), #845 (global `half4` load/store), #846 (nested pointer select store guard), #860 (scalar-struct-as-vector load for Discord/Electron), and `pdlayer` `c645770` (non-volatile AIR atomic intrinsics). Rust tests 6/6 PASS, 0 build-host paths.
  - **Mainline Stability Included**: VBIOS-safe `800 mV` Vcore floor + 2 ms settle guard + `fsync`ed GPU fault blackbox logger (`mx350-governor.c`), `PS-nv-fail-trap` snapshot (`PascalGPU.cpp`), Chrome/IM exclusions + `iconservicesagent` allowlist (`config/nvmtl-allow.txt`), and standalone MIT `pg106_kif.h`.
  - See [docs/v7.2-nvmtl-hashindex-managed-sync-and-translator.md](docs/v7.2-nvmtl-hashindex-managed-sync-and-translator.md) and Release [`v7.2`](https://github.com/meqinxi-hub/mx350-macos-driver/releases/tag/v7.2).

- **V7.1.2 / V7.1.3 Mainline Reliability Fixes (`NMIntelFB 0.2.8` + `PascalGPU 0.46.3` + `PG106Accel 0.3.2`) — VT-d BAR2 `withSubRange`, ZCULL `0x41bfd4`, ACR Auto-Fallback & Scoped IOSurface Map**
  - **`NMIntelFB 0.2.8` (`kexts/NMIntelFB/intelfb.cpp`)**: Retains PCI BAR2 `IODeviceMemory` (`fAperture`) and slices it via **`IODeviceMemory::withSubRange()`** (reading 64-bit PCI config BAR2 for `NMIntelFBScanoutPhys`), fixing VT-d (`DisableIoMapper=False`) `pmap_recycle_page` panics; moves `ifb_nohdmi=1` check before publishing `PascalDisplayHDMI` and adds a 32 MiB GGTT guard for `2560×1600`.
  - **`PascalGPU 0.46.3` (`kexts/PascalGPU/PascalGPU.cpp`)**: Fixes ZCULL broadcast register typo `0x4183d4` → **`0x41bfd4`** (`GPC_BCAST(0x3fd4)`, credit `@lhrMac` / Issue #6), adds `kSec2Pmc` auto-reset on ACR failure, automatic sysmem (`0x1f8`) → VRAM (`0x78`) fallback, and `pga_acr_vram=1` boot-arg.
  - **`PG106Accel 0.3.2` (`kexts/PG106Accel/pg106-accel.cpp`)**: Replaces persistent cross-frame `pgaSrcCpu()` `IOMemoryMap` cache with per-frame RAII `PgaScopedCpuSrc` (preventing leaked kernel `pmap` references) and retains `IOSurface` in `pgaSrcVa()`.
  - See [docs/v7.1.3-bar2-subrange-and-zcull-fix.md](docs/v7.1.3-bar2-subrange-and-zcull-fix.md) and Pre-release [`v7.1.3-test-bar2-zcull`](https://github.com/meqinxi-hub/mx350-macos-driver/releases/tag/v7.1.3-test-bar2-zcull).

- **V7.1 (`PascalGPU 0.46.1` + `NMIntelFB 0.2.6` + `PG106Accel 0.3.1` + `mx350-governor`) — Vcore Safety, `-71%` Kernel Wakeups, Anti-Ping-Pong Governor & Deadlock Fixes**
  - **Tier 1 Hardware Vcore Safety (`PascalGPU 0.46.1` + `mx350-governor`)**:
    - Fixed Tier 0 (`750 mV`) → Tier 1 (`1594.7 MHz`) undervolt by raising Vcore to **`800 mV`** via `op=6` **before** upclocking in `mx350-governor` and adding a kernel-level `> 900 MHz → >= 800 mV` floor in `PascalGPU::pmu580Op(op=4)`.
  - **Quiet Anti-Ping-Pong Governor (`tools/pmu580/mx350-governor.c`)**:
    - Replaced single `200 ms` integer flip-bin jitter (`8.6 fps` false spikes on 2 idle frames) with a **`1.0 s` sliding window** + `400 ms` Tier 0→1 debounce while preserving `< 200 ms` instant boost (`>= 28 fps` burst → Tier 2).
  - **`-71%` Kernel Wakeups (`NMIntelFB 0.2.6`, `kexts/NMIntelFB/intelfb.cpp`)**:
    - Parked unplugged HDMI Head 1 `vblThread` at **`10 Hz` (`100 ms`)** instead of spinning `10 × 200 µs/frame` on frozen `FRMCOUNT` (resumes 60 Hz within `≤ 100 ms` on hot-plug) and tightened active Head 0 pre-wake/poll (`250 µs` + max `4 × 250 µs`).
    - Verified live on `macOS 26.7.3`: CPU `sys` **`5.62% → 2.41%` (-57%)**, `kernel_task` CSW/s **`3,801 → 1,455` (-61.7%)**, `kernel_task` IDLEW/s **`426.6 → 123.8` (-71.0%)**, `0` faults, `0` drops.
  - **Deadlock, AGDC & High-Res eDP Fixes (`PG106Accel 0.3.1` + `NMIntelFB 0.2.4/0.2.5`)**:
    - Moved `setDisplayProps()` outside `fPairLock` in `PG106Accel::tryPair()` to prevent synchronous IOKit property re-entrancy deadlock (Issue #5), tightened AGDC bring-up polling (`500 × 10 ms` / `10 ms` single-head), and added adaptive Head 1 GGTT placement for `2560×1600` / 3K / 4K eDP panels (Issue #6).
  - See [docs/v7.1-vcore-safety-vbl-wakeup-and-deadlock-fixes.md](docs/v7.1-vcore-safety-vbl-wakeup-and-deadlock-fixes.md) for full details, UUIDs, and before/after telemetry.

### Previous V7.0 Milestone

- **V7.0 (`PascalGPU 0.46.0-v7.0` + `NMIntelFB 0.2.3` + `mx350-governor` Tier 0 + `NVMTLDriver` 16-bit Pixel Formats) — 16-Channel Per-Client Hardware PFIFO Runlist & Stability Fixes**
  - **16-Channel Hardware PFIFO Runlist (`kexts/PascalGPU/PascalGPU.cpp`, `0.46.0-v7.0`)**:
    - Replaces single-channel software `nvSwitch()` draining with up to **16 hardware GR channels** driven by a double-buffered ping-pong Runlist 0 (`0x0E004000 / 0x0E005000`) and global 16 KiB `USERD` (`0x0E000000..0x0E003FFF`).
    - Allocates `ChID 0` exclusively to `WindowServer` and `ChID 2..16` (skipping `ChID 1` owned by LCE2 copy engine `cxOpen()`) to client apps in isolated 2 MiB BAR1 slices (`pga_hwch=1..16`, default `16`).
    - Verified live with **0 software switches**, **0 faults**, and a 3-worker concurrent Metal `bytesNoCopy` DMA test (`75 × 64 KB` bit-exact across 7 active hardware channels).
  - **`NMIntelFB 0.2.3` Boot-Guard Anti-False-Trip Fix (`kexts/NMIntelFB/intelfb.cpp`)**:
    - Prevents quick reboots (`<120 s`) from stranding the system on the firmware/iGPU screen: lowers disarm timer `120 s → 20 s`, clears `nullmoth-intelfb-attaching` in `stop()`, makes the boot guard **one-shot** (auto-clears on fallback so next boot recovers automatically), and adds `ifb_noguard=1`.
  - **On-Demand Silent Governor (`tools/pmu580/mx350-governor.c`)**:
    - Restores **`Tier 0 (405 MHz @ 0.800 V)`** after `10 s` true idle (`<2 fps && <5% busy`) while retaining `Tier 1 (797 MHz @ 0.800 V)` for light UI and instant `200 ms` boost to `Tier 3/4 (1300–1468 MHz @ 0.975–1.025 V)` with `4 s` downstep dwell.
    - Notes why GDDR5 MCLK stays safely locked at `2502 MHz` (live `enterSelfRefresh` + DRAMPLL retraining stalls VRAM for `10–50 ms`).
  - **Apple Maps 16-bit Packed Pixel Formats (`patches/nvmtl-v7.0-maps-16bit-pixfmt.patch`)**:
    - Maps `MTLPixelFormatB5G6R5Unorm` (`40`) → `VK_FORMAT_R5G6B5_UNORM_PACK16` (`4`) and `MTLPixelFormatBGR5A1Unorm` (`43`) → `VK_FORMAT_A1R5G5B5_UNORM_PACK16` (`8`) for `VectorKit` 3D/Flyover tiles, and prefixes `"FAILED: "` to unmapped pixel-format logs for release visibility.
  - See [docs/v7.0-multichannel-runlist-and-fixes.md](docs/v7.0-multichannel-runlist-and-fixes.md) for full details, UUIDs, AuxKC rebuild notes, and live telemetry.

### Previous V6.23 Official Stable Milestone

- **V6.23 正式版 (`PascalGPU 0.45.0-v6.23` + Mesa `26.3.0-rc3` `VK_EXT_external_memory_host`) — Zero-Copy Host-Page Import & 13.24 ms/Frame Dual-Screen Compositing**
  - **Kernel Host-Page Import (`kexts/PascalGPU/PascalGPU.cpp`, Selector `19`)**:
    - Implements `PascalGPU::nvBoImportHost()` using `IOMemoryDescriptor::withAddressRange(..., kIODirectionInOut, fTask)` + `IODMACommand` outside `fCmdLock` (zero submission stalls) with full 40-bit PTE physical address pre-validation, reusing `nvBind`'s PCIe-coherent `kPteSys` PTE writer and `nvRelease` / `nvDrainQuar` cleanup.
    - Resolves Selector `18` collision with `pmu580Op`, publishes `PS-host-import = "Yes"`, and provides a `pga_hostimport=0` boot-arg kill-switch.
  - **Mesa `26.3.0-rc3` `libvulkan_nouveau.dylib` (`patches/nvk-mesa263-host-import.patch`)**:
    - Aligns `PP_SEL_BO_IMPORT_HOST` to Selector `19`, enables `VK_EXT_external_memory_host` when `PS-host-import` is present (`NVK_XNU_NO_HOST_IMPORT=1` opt-out), and links purely against system libraries (`0` `LC_RPATH`, App Sandbox safe).
  - **Live Verified Stable Metrics (MacBookPro16,2 · macOS 26.7.3 · Dual 1080p eDP + 2K HDMI)**:
    - Average `ram_wait_us`: **`37.33 ms` → `19.07 ms` (v6.21) → `16.38 ms` (v6.22) → `13.24 ms/frame` (-64.5%)**.
    - End-to-end Metal `makeBuffer(bytesNoCopy:)` GPU DMA read verified bit-exact (`0x5a5a5a5a`) with **`PS-nv-fault-count = 0`**, **`230 BOs / 388 MB`**, **`0` drops**, **`0` crashes**, **`52–54 °C`**.
  - See [docs/v6.23-stable-host-import-zero-copy.md](docs/v6.23-stable-host-import-zero-copy.md) for full details.

### Previous V6.22 Milestone

- **V6.22 (`NVMTLDriver` Scanout-First + Single-Submit Tail Readback + `mx350-governor` 200 ms Instant Boost) — 60 Hz Sub-16.67 ms Frame Budget on Dual 1080p + 2K**
  - **200 ms Instant Boost Governor (`tools/pmu580/mx350-governor.c`)**:
    - Raises the cool (`<78 °C`) idle floor from Tier 0 (`405 MHz`) to **Tier 1 (`797 MHz` GPCCLK, same `800 mV` minimum voltage)** for 2× initial drag responsiveness with virtually unchanged idle power (`49–54 °C`).
    - Reads real-time atomic `sysctl debug.nmintelfb_flips` every **`200 ms`** (eliminating the `2000 ms` `PG106AccelStats` IORegistry polling lag), snapping directly to **Tier 3/4 (`1300–1468 MHz` / `2936 MHz` GPC2CLK)** within `200 ms` of window dragging or animation bursts.
  - **Scanout-First Publication & Single-Submit Tail Readback (`patches/nvmtl-v6.22-scanout-first-tail-readback.patch`)**:
    - **Scanout-First (`NVMTLEventSync.m`)**: Publishes presented display `IOSurface`s (`nvmtl_surface_is_presented`) and immediately releases their `PG106Accel::pgaWaitSurface` kernel mark before publishing non-presented offscreen surfaces, removing offscreen readbacks from the display flip critical path.
    - **Single-Submit Tail Readback (`nvmtl_vk.c`, `NVMTLObjects.m`, `NVMTLEventSync.m`)**: Uses a 4-slot cached-sysmem staging ring (`0 MB` VRAM / `0 MB` BAR1) to append `vkCmdCopyImageToBuffer` directly to the tail of `WindowServer`'s render command buffer before `vkQueueSubmit`, collapsing render + readback into **one `vkQueueSubmit + nvWait`** (eliminating the 2nd kernel round-trip and inter-process `PascalGPU` `fNvCur` context-switch stalls; `NVMTL_TAIL_READBACK=0` disables).
  - **Live Verified Metrics (MacBookPro16,2 · macOS 26.7.3 · Dual 1080p eDP + 2K HDMI)**:
    - Active `ram_wait_us`: **`37.33 ms` → `19.07 ms` (v6.21) → `16.38 ms/frame` (-56%, inside the 60 Hz 16.67 ms budget)** while driving 2K external (`105` frames/3s) + 1080p internal.
    - Live VRAM BOs: **`581` (1,306 pre-crash) → `264 BOs / 458 MB` (-55%)**, `0` drops, `0` GPU faults, `0` crashes, `49–54 °C`.
  - See [docs/v6.22-instant-governor-tail-readback.md](docs/v6.22-instant-governor-tail-readback.md) for full details.

### Previous V6.21 Milestone

- **V6.21 (`NVMTLDriver` + `config/nvrm610.conf`) — Black-Box & Menu-Bar Icon Root-Cause Cure, 54% Lower Frame Wait & 96 MB BAR1 Stability Cap**
  - **Root-Cause Black-Box & Menu-Bar Fix (`patches/nvmtl-v6.21-blackbox-smoothness-bar1-fix.patch`)**:
    - Unified `nvmtlNewSurfaceTexture:` & `nvmtl_wsk_get/put` private `IOSurface` cache keys to `(sid, plane, w, h, canonical_srgb_base_fmt)` and checked `wsk` for both read and write wrappers so linear/sRGB and `fbo=1`/`fbo=0` wrappers of the same `IOSurface` plane share **one `VkImage`** (eliminating stale/black private backing splits while keeping `SURFSKIP` gated on `nvmtl_vk_surface_share_on()`).
    - Restored exact root-`NVMTLTexture` `SurfaceOut` coalescing, contiguous `memcpy` readback fast path, and default `NVMTL_BIGBUF_SIGNATURE=1` (skipping redundant `33 MB/frame` 4K wallpaper BAR1 uploads).
  - **BAR1 Exhaustion Crash Prevention (`config/nvrm610.conf` + `NVMTLObjects.m`)**:
    - Restored `NVMTL_WS_PRIVATE_KEEP_MB=64` and capped `WindowServer`'s `NVMTL_SHARED_VRAM_BUDGET_MB` to **`96 MB`** (leaving `160 MB` of MX350's `256 MB` physical BAR1 free for `nvk_CreateDescriptorPool` and apps), preventing `COREANIMATION: pipeline: Vulkan is not up in this process` crashes.
    - Cut cumulative `ram_wait_us` by **54%** (`36.29 ms` → **`16.67 ms/frame`**) and post-boot BOs from `581` → `296`.
  - See [docs/v6.21-blackbox-smoothness-bar1-fix.md](docs/v6.21-blackbox-smoothness-bar1-fix.md) for full details.

### Previous V6.20 Milestone

- **V6.20 (`NMIntelFB 0.2.1/0.2.2` + Mesa `26.3.0-rc3` ZCULL + `NVMTLDriver` Mixed-Linear Fix) — Native External 2K (`2560×1440 @ 60Hz`), GP107 Hardware ZCULL & Zero-Ghosting Window Dragging**
  - **Native External 2K HDMI (`kexts/NMIntelFB/intelfb.cpp`, `0.2.1`)**:
    - Reverse-engineered Apple's `AppleIntelCFLGraphicsFramebuffer` (`hwDoI2CRequestAction`) to fix missing `kGmbusCycleWait` (`bit 25`) in Comet Lake PCH-LP GMBUS EDID reads (`pin=1, edid=1`, real `DELL D2421DS` EDID read cleanly).
    - Unlocked native EDID DTDs up to **`2560×1600 @ 60Hz` (`≤ 297 MHz` HDMI 1.4 limit)**, fixed `PIPESRC_B` / Head 1 `PLANE_STRIDE_B` / `PLANE_SIZE_B` takeover, and bumped Pipe B watermark to `128` DDB blocks (`nmintelfb_hdmi_1080p=1` fallback). Live-verified dual extended **`1920×1080` + `2560×1440 @ 60Hz` (`241.5 MHz`)** with perfect 1:1 pacing (`H0=2,066 / H1=2,067`, `0` drops).
  - **GP107 Hardware ZCULL (`patches/nvk-mesa263-gp107-zcull.patch`)**:
    - Unlocked GP107 2-GPC / 5-TPC Early-Z / Hi-Z culling in Mesa `26.3.0-rc3` (`5.2×` faster `D32_SFLOAT` / `2.7×` faster `D24_UNORM_S8_UINT` on 3D overdraw benchmark, `0` faults), automatically bypassed in `WindowServer` (2D compositor) while active by default for all 3D apps/games/Maps/WebGL (`NVK_PASCAL_ZCULL=0` disables globally).
  - **Window-Dragging Ghosting Root-Cause Fix (`patches/nvmtl-v6.20-mixed-linear-ghosting-fix.patch`)**:
    - Ported `KSLengYu/LY-NullMoth 97d0839` (`nvmtlPreClearLinearMixedPass` for Mesa NVK mixed linear/block-linear shadow-image passes + `NVMTLEventSync.m` `t->_parent` unwrapping for view textures), permanently eliminating window-dragging trails on both 1080p and 2K screens.
  - See [docs/v6.20-hdmi-2k-zcull-ghosting-fix.md](docs/v6.20-hdmi-2k-zcull-ghosting-fix.md) for full details and live telemetry.

### Previous V6.19 Milestone

- **V6.19 (`0.44.0-v6.19`) — 16,384-Entry GPFIFO Ring, 30 In-Flight Submits & Mesa `26.3.0-rc3` (`nvkmd/xnu` PascalGPU Backend Port)**
  - **`PascalGPU.kext` (`0.44.0-v6.19`, `kexts/PascalGPU/PascalGPU.cpp`)**:
    - Expanded the GR/NVK GPFIFO ring buffer **32×** (`512` → **`16,384` entries**, 128 KiB, aligning with Linux `drm/nouveau` 7.5 & NVIDIA's proprietary driver) and raised concurrent in-flight submits (`kNvInflight`) from `16` → **`30`** — cutting average frame wait latency (`ram_wait`) nearly in half (`18–21 ms` → **`9.73 ms/frame`**).
  - **Mesa `25.2.8` → Mesa `26.3.0-rc3` (`patches/nvk-mesa263-pascalgpu-xnu.patch`)**:
    - Ported the `PascalGPU` `nvkmd/xnu` backend onto **Mesa `26.3.0-rc3`** + NullMoth 3.1 patches (NAK pre-pass instruction scheduler, `nvk_mem_arena` + shared slab suballocator, `VK_KHR_pipeline_binary`), populating Pascal SM 6.1 shared-memory/occupancy limits (`48 KiB/wg`, `96 KiB/SM`, `32 blocks/SM`) and linking purely against system libraries for App Sandbox compatibility.
    - Cut post-boot VRAM footprint by **~59%** (`845 MB` → **`345 MB`**) with **`5,586` flips / `0` drops / `0` timeouts / `0` faults**, **`52 °C`**, and Apple Maps + desktop compositing verified clean.
  - See [docs/v6.19-gpfifo-16384-mesa263.md](docs/v6.19-gpfifo-16384-mesa263.md) for full details and live benchmarks.

### Previous V6.18 Milestone

- **V6.18 — Fast CFG Shader Translation (`LY-NullMoth a016e36`), Safari WebGPU Fix (`#701`), JetBrains/Java2D Mask Fix (`HighDelay #88`) & Photoshop Buffer Fix (`#744`)**
  - **User-Space Metal Plugin (`patches/nvmtl-v6.18-plugin-jbr-ps.patch`, `-DNVMTL_RELEASE=1`, 0 warnings)**:
    - `nullmoth #744`: Rebases unaligned Photoshop/compute storage buffer offsets to satisfy Vulkan/NVK alignment rules.
    - `HighDelay #88` (`fix/jbr-mask-tile`): Fixes JetBrains IDE / Java2D Metal mask tile rendering glitches.
  - **AIR→SPIR-V Shader Translator (`patches/nvmtl-v6.18-translator-cfg-webgpu.patch`, Rust 1.98.1 Release)**:
    - `KSLengYu/LY-NullMoth a016e36`: Skips whole-CFG state-machine flattening for loop-bearing and `>16`-block functions (faster complex shader translation, fewer control-flow artifacts).
    - `nullmoth #701`: Preserves argument-buffer textures in Safari WebGPU; sanitized for macOS App Sandbox (`/usr/lib/libc++.1.dylib`, 0 `/Users/` RPATHs).
  - **Config Hardening (`config/nvrm610.conf`)**: Explicitly locks `NVMTL_FETCH_COPY=0` (avoiding `nvmtlAdvancePart` `WindowServer` crash on macOS 26.7.3) alongside `NVMTL_WS_PRIVATE_KEEP_MB=64`.
  - See [docs/v6.18-shader-cfg-webgpu-jbr-ps.md](docs/v6.18-shader-cfg-webgpu-jbr-ps.md) for full details and live verification.

### Previous V6.17 Milestone

- **V6.17 — `NVMTLDriver.bundle` WindowServer QoS & Read-Only Surface Cache (`#739/#781/#782/#796`), 64 MB VRAM Cap & `libnvmtl_translate.dylib` 6-PR Translator Upgrade (`#778–#785`)**
  - **User-Space Metal Plugin (`patches/nvmtl-v6.17-qos-shader-wsk.patch`, `-DNVMTL_RELEASE=1`, 0 warnings)**:
    - `#739`: Elevates `WindowServer`'s `nvmtl.execution` queue to `QOS_CLASS_USER_INTERACTIVE` for smoother compositing under load.
    - `#782` & `#781`: Requests storage usage for eligible `MTLTextureUsageUnknown` textures and validates the full stencil-export PushConstant ABI.
    - `#796` + `config/nvrm610.conf`: Enables `WindowServer` short-lived read-only private surface reuse (`400 ms` idle auto-purge, 64-bit random IOSurface cookie) with a 2 GB-VRAM-safe cap (`NVMTL_WS_PRIVATE_KEEP_MB=64`).
  - **AIR→SPIR-V Shader Translator (`patches/nvmtl-v6.17-translator-fixes.patch`, Rust 1.98.1 Release)**:
    - Applied `#778` (texture atomics spatial offset), `#779` (static-init integer width normalization), `#780` (`air.get_array_size_depth_*`), `#783` (inline splat/phi/return), `#784` (aggregate field pointer coercion), and `#785` (192-entry Uniform address table alignment), sanitized with `/usr/lib/libc++.1.dylib` and zero `/Users/` `LC_RPATH` for App Sandbox compatibility.
  - See [docs/v6.17-nvmtl-qos-shader-translator.md](docs/v6.17-nvmtl-qos-shader-translator.md) for full details and live verification.

### Previous V6.16 Milestone

- **V6.16 (`0.44.0-v6.16`) — Sandboxed App Metal Fix (Apple Maps / WebKit / App Store), 5 Upstream NVMTL Rendering Fixes, VRAM Quarantine & Dual-Head Governor**
  - **Sandboxed App Vulkan ICD Fix (`libSPIRV-Tools.dylib` + `libvulkan_nouveau.dylib`, `config/nvmtl-allow.txt`)**:
    - Fixed `@rpath/libc++.1.dylib` → `/usr/lib/libc++.1.dylib` in `libSPIRV-Tools.dylib` and stripped build-machine `/Users/...` `LC_RPATH` from `libvulkan_nouveau.dylib`, eliminating macOS App Sandbox `open()` denials that caused Apple Maps and other sandboxed apps to silently fall back to black canvases. Added `Maps` to `config/nvmtl-allow.txt`.
  - **Upstream NVMTL Rendering & Shader Fixes (`patches/nvmtl-v6.16-upstream-render-fixes.patch`)**:
    - Cherry-picked `#756` (tiled texture mip copy), `#757` (render-target barrier pass split/resume), `#764` (sandbox-writable `TemporaryItems` shader cache probe), `#775` (shared concurrent function-constant misses), and `#762` (Firefox/Gecko `libmozglue` guard) from `nullmoth/nvidia-macos-driver`.
  - **VRAM Quarantine & Safe Mid-Tier Vcore Step-Down (`kexts/PascalGPU/PascalGPU.cpp`)**:
    - Added `fNvVramQuar[64]` quarantine for unsafe VRAM BO releases in `nvRelease()`, reclaimed in `nvDrainQuar()` on `resetGpu()`; added safe post-downclock Vcore step-down (`<= 1600 -> 800 mV`, `<= 2200 -> 900 mV`, `<= 2600 -> 975 mV`); synced `PS-version = "0.44.0-v6.16"` and `tools/pmu580/pmu580ctl.c` ceiling (`2936250 kHz`).
  - **Dual-Head Normalized Governor (`tools/pmu580/mx350-governor.c`)**:
    - Normalized FPS and busy% by active display heads (`frames_h0`/`frames_h1`) and added bidirectional hysteresis (`>= 4s` minimum downstep dwell, immediate thermal caps).
  - See [docs/v6.16-render-sandbox-vram-governor.md](docs/v6.16-render-sandbox-vram-governor.md) for full details and live verification.

### Previous V6.15 Milestone

- **V6.15 — 580 PMU L2 `UNIT_VOLT` Vcore Unlock (`405–1468 MHz` GPCCLK Boost), 5-Tier Auto Governor, Independent HDMI `DPLL2` & Compositor Fix**
  - **Core Voltage & Clock Unlock (`PascalGPU.kext` `0.44.0`, `0ef5e49`)**:
    - Unlocked 580 PMU L2 `UNIT_VOLT` dynamic voltage scaling (`800–1025 mV`, PWM hardware window `[700, 1050] mV`) via a 2nd `CLASS_VOLT_RAIL SET` (`voltRailsDynamicUpdate(0)`), `vrail[0x0c] = 1` (`GP10X_SINGLE_RAIL`), and `rail_idx = 0` in `SET_VOLTAGE (0x02)` — lifting `GPCCLK` from **`797 MHz` → `1468 MHz`** (`GPC2CLK` **`2936 MHz`**) with **0** faults.
    - Added `RAIL_GET_VOLTAGE (0x04)` pre-check, `<= 25 mV` stepped ramp with BAR0 `0x020344` PWM readback check after every step, and idempotent `pmu580NafllInit()` to prevent boot-time `op=5` races.
  - **5-Tier Dynamic Governor (`tools/pmu580/mx350-governor.c`)**:
    - Automatic scaling across `405 / 797 / 1100 / 1300 / 1468 MHz` (`810 / 1594.7 / 2200 / 2600 / 2936 MHz` GPC2CLK) with thermal hysteresis (`72 / 75 / 78 / 82 °C`), **`0.0%` CPU** usage, and automatic relaxation back to `800 mV` at Tier 0/1.
  - **HDMI `DPLL2` Isolation & Unplug Safety (`NMIntelFB.kext`, `ba9bfad`, `cc8f28d`, `58d468c`, `258c23d`)**:
    - Allocates independent `DPLL2` (`WRPLL1`) for external HDMI when DDI-A owns `DPLL1`, preserving Pipe A DDB/PW2 and eDP backlight on unplug/replug.
  - **Compositor Config Fix (`config/nvrm610.conf`)**:
    - Disabled experimental `NVMTL_FBFETCH_WS=1` alongside `NVMTL_FETCH_COPY=1` and `NVMTL_DONTCARE_CLEARS=1`, resolving right-edge black overlay blocks over desktop icons in `WindowServer`.
  - **Live Verified Metrics (macOS 26.7.3 / `25G342`)**: `GPCCLK` auto-boosts **`405–1468 MHz`** (`800–1025 mV`), `PS-mclk-mhz = 2502`, `PS-pcie-link = 1027` (**Gen3 x4**), dual `1920×1080` online, **`2425` flips / 0 drops / 0 timeouts**, **`45–47 °C`**, **`0` faults**.
  - See [docs/v6.15-l2volt-and-hdmi-dpll2.md](docs/v6.15-l2volt-and-hdmi-dpll2.md) for full protocol and live verification details.

### Previous V6.14 Milestone

- **V6.14 (`0.44.0-v6.14`) — Full S3 Sleep/Wake Recovery, `movntiq` Frame Copy (1.82 ms/frame), Gen9 Hardware Gamma LUT (Night Shift), HDMI 256B EDID/DDC, 2× HiDPI & Governor Overhaul**
  - **S3 Sleep/Wake Full-Stack Recovery (`PascalGPU.kext` `0.44.0-v6.14` + `NMIntelFB.kext` + `mx350-governor`)**:
    - `PascalGPU` now registers in the IOKit power management tree (`PMinit` / `registerPowerDriver` / `setPowerState`): cleanly detaches 580 PMU LS RTOS (`PMU580_INIT_DGPU_RPC_DETACH`) before sleep, and on wake restores PCI Memory/BusMaster, `DEVINIT`, PCIe Gen3 x4, early-boot P3 `2502 MHz` GDDR5 MCLK (with `810 MHz` fallback), and 580 PMU/NAFLL (`PS-s3-wake-count`).
    - `NMIntelFB` saves/restores full `kBlcCtl / kBlcFreq / kBlcDuty` across S3 with a smooth **40 ms 10-step fade-in**, re-latches `PLANE_SURF` + GGTT PTEs, and automatically restores external HDMI on wake.
    - `mx350-governor` detects S3 wake via `CLOCK_MONOTONIC_RAW` vs `CLOCK_UPTIME_RAW` divergence (zero sleep-blocking callbacks) and automatically resets/resumes dynamic NAFLL scaling.
  - **Display Upgrades (`NMIntelFB.kext`)**:
    - **Gen9 Hardware Gamma LUT**: Implemented 256-entry `LGC_PALETTE` (`0x4A000 + pipe*0x800`) in `setGammaTable()`, unlocking **Night Shift (夜览)** and ICC color profiles.
    - **External HDMI 256B EDID + Native DDC**: Reads full 256-byte EDID (base + CEA-861 extension) over GMBUS and implements `hasDDCConnect()`, `getDDCBlock()`, and `kConnectionSupportsHLDDCSense` for real external monitor identification and MonitorControl / BetterDisplay DDC support.
    - **Native 2× HiDPI Mode**: Exposes a safe 2× HiDPI Retina scaled mode (`960x540` on `1920x1080` panels) backed by native hardware scanout with zero mode-switch black-screen risk.
    - Fixed `unregisterInterrupt()`/`vblThread` race, cursor DDB underflow (`ps >= 48`), 180× NVRAM flash wear in `ifb_beat()`, boot-guard trail key clobber, and `PW2` power-well leak on HDMI unplug.
  - **Zero-CLFLUSH `movntiq` Frame Copy & Leak Fixes (`PG106Accel.kext`)**:
    - Replaced `memcpy + ~130k clflushopt/frame` on BGRA flush rows with 64-bit scalar `movntiq` non-temporal stores + a single trailing `sfence`, dropping average frame copy time to **`1.82 ms/frame`** (`ram_flip_us = 11.5 µs/frame`, `0` drops).
    - Cached `pgaKif()` `OSSymbol`s (zero per-frame heap allocs), made row counters atomic, recycled `ramPages[3]` slots on reallocation, and fixed Head 1 `fbTerminated()` & `NMIntelFB` notifier leaks.
  - **Kernel Correctness, Live Thermal Telemetry & Governor Overhaul (`PascalGPU.kext`, `mx350-governor`, `pmu580ctl`, `config/`)**:
    - Fixed GP107 GPC0/GPC1 TPC topology (`2/3 TPCs` + ZCULL `0x503914/0x50b914`), fail-closed `op=4` Vcore safety gate when `curUv == 0`, `resetGpu()` state & quarantined `fNvCtx[]` cleanup, and `pmu580_build_slot()` const-correctness.
    - Expanded 80-entry NAFLL LUT ceiling from `450..943.75 mV` to **`550..1043.75 mV`** and documented verified `580.196.11` `UNIT_VOLT` L2 RPC structs in `pmu_580_protocol.h` (keeping `op=6` safely fail-closed when PLM locks L0 until full `UNIT_PERF` VFE is implemented).
    - Added live idle BAR0 `NV_THERM_TEMP` (`0x020460`) refresh in `pmu580ReadTelemetry()` (`op=0`), polled every 2 s by `mx350-governor` so `PS-temp-c` never goes stale.
    - Removed `pmu580ctl mclk 810` downclock race from `mx350-pmu580-nafll.sh`; rewrote `mx350-governor` (1000 ms poll, true elapsed `dt` across 2000 ms `PG106AccelStats` updates eliminating 4× FPS inflation/ping-pong, smooth 3-tier thermal hysteresis `>=80C/75-79C/<74C`, `KeepAlive: SuccessfulExit=false`); added `com.apple.WebKit.GPU` (Safari WebGL/video) to `config/nvmtl-allow.txt`; added strict input validation to `pmu580ctl`.
  - **Live Verified Metrics (macOS 26.7.3 / `25G342`)**: `PS-version = "0.44.0-v6.14"`, `PS-mclk-mhz = 2502` (`dram=1 ok=1 pll=1 train=1`), `PS-pcie-link = 1027` (**Gen3 x4**), `PS-pmu580-ready = "Yes"`, `PS-nafll-lut-ready = "Yes"`, `IOPowerManagement = {MaxPowerState=1, CurrentPowerState=1}`, `PG106AccelStats`: `2069` flips / **0 drops**, **`1.82 ms/frame`** `movntiq` copy, **`11.5 µs/flip`**, `mx350-governor` **0.0% CPU**, GPU **51 °C**, **0** kernel errors/faults.
  - See [docs/v6.14-architecture-and-changelog.md](docs/v6.14-architecture-and-changelog.md) for the complete architecture notes and Phase 1–4 audit breakdown.

### Previous V6.11f Milestone

- **V6.11f (`0.44.0-v6.11f`) — Early-Boot VBIOS Native P3 2502 MHz GDDR5 DRAMPLL (2.14× VRAM Bandwidth), 580.196 PMU LS RTOS + NAFLL Dynamic Core Scaling (`810–1594.7 MHz`), Dual-Display Stability**
  - **Early-Boot VBIOS Native P3 GDDR5 MCLK (`PascalGPU.kext` `0.44.0-v6.11f`)**:
    - Implemented full GP107 GDDR5 `REFMPLL` & `DRAMPLL` reclocking (`pmu580MclkControl`) with VBIOS shadow-bank / timing / MR0–MR8 programming, `mem_vref` GPIO control, `PATRAM` loading, and 3-stage training (`QUSE -> RD -> WR + TRK`) with automatic rollback.
    - Boots directly into VBIOS native **P3 `2502 MHz` DRAMPLL** (`boot_fbv = p3_fbv = 1`, zero FBVDDQ change required) with automatic fallback to native **P5 `810 MHz` (`823 MHz`)** if training fails (`-ppostnomclk` disables early-boot MCLK).
    - Passes full ACR WPR-580-PMU verification (`PS-acr-acr-mbox0 = 0`, `PS-pmu580-ready = "Yes"`, `PS-nv-fault-count = 0`), lifting real Metal 32 MiB VRAM copy bandwidth from **4.87 GB/s** (`402 MHz` P8) → **6.31 GB/s** (`823 MHz` P5) → **29.34 GB/s** steady-state (**27.33 GiB/s**, **73.3%** of the **40.03 GB/s** P3 theoretical peak; **6.02×** vs P8; earlier post-boot contended run measured 10.41 GB/s).
  - **580.196 PMU LS RTOS + NAFLL Dynamic GPC2CLK Governor (`pmu580ctl`, `mx350-governor`, `PascalGPU.kext`)**:
    - Added 580.196 PMU ACR-v1 LS RTOS boot (`WPR-580-PMU`), `VOLT`/`CLK` board-object initialization (`nafll-init`), and `VF_CHANGE_INJECT` (`op=4`).
    - Fixed `op == 4u` Vcore safety gate (`reqUv = 0u` for `<= 1600 MHz` so boot `787.5 mV` no longer fails with `0xe00002e2` on non-L0-writable PWM silicon, while preserving `900/975/1025 mV` gates above `1600 MHz`).
    - Persistent boot-time NAFLL init (`org.mx350.pmu580-nafll.plist`) + lightweight 500 ms dynamic core governor (`com.nullmoth.mx350-governor.plist`: **810 / 1190 / 1594.7 MHz** GPC2CLK with thermal guard at 74/78 °C).
  - **Dual-Display & Compositing Stability (`NMIntelFB.kext` + `PG106Accel.kext` + `nvrm610.conf`)**:
    - Verified stable MX350 Metal rendering across both built-in 1080p eDP panel and external 1080p HDMI display (`PG106AccelState = "Metal offered, HDMI display attached"`).
    - Confirmed `NVMTL_FETCH_COPY=1` and `NVMTL_DONTCARE_CLEARS=1` must remain disabled in `nvrm610.conf` to prevent `WindowServer` high-CPU full-screen flicker loops.
    - **Safe Event-Wait & Allowlist Tuning (`config/nvrm610.conf`, `config/nvmtl-allow.txt`)**: Kept `NVRM_EVENT_WAIT=1` enabled while disabling experimental STUDIO-475-476 switches (`NVMTL_SURF_IMPORT_CACHE`, `NVMTL_HOST_PAGES_SHARE`, `NVMTL_FC_SPEC`), which caused right-edge black overlay boxes, solid black silhouettes in About This Mac, and `WindowServer` 70–102% CPU spikes on 2 GB MX350 VRAM. With those switches disabled, `WindowServer` CPU dropped to **7–10%** with zero black boxes. Added `System Settings`, `System Information`, `AboutExtension`, `replayd`, and `screencaptureui` to `config/nvmtl-allow.txt` (fixing ScreenCaptureKit `Code=1001` in `replayd`).
  - **Live Verified Metrics (macOS 26.7.3 / `25G342`)**: `PS-version = "0.44.0-v6.11f"`, `PS-mclk-mhz = 2502` (**29.34 GB/s** steady-state Metal VRAM copy, 73.3% of 40.03 GB/s theoretical), `ram_wait` **10.95–11.79 ms/frame** (down from 20.65 ms), active web-video **48.8 FPS** (0 drops), `GPC2CLK` dynamic **810–1594.7 MHz** (locked `1442.812 MHz` at boot), `PS-acr-acr-mbox0 = 0`, `PS-pcie-link = 1027` (**Gen3 x4**), `dropped_flip = 0`, `PS-nv-fault-count = 0`, GPU **45–49 °C**.

### Previous V6.5 Milestone


- **V6.5 (`v6.5`) — Sandbox-Safe `IOAccelPascalBridge`, Path-Aware Allowlist, GPU VRAM Zero-on-Alloc & Compositing Glitch Fixes**
  - **`PascalGPU.kext` + `PG106Accel.kext` (Sandbox-Safe `IOAccelPascalBridge`)**:
    - Added `IOAccelPascalBridge` (subclass of `PascalGPUUserClient`) vended via `PG106Accel` (`IOAccelerator`, platform function `org.helios300.pg106.kif.newuc`, magic `0x50470000`).
    - Satisfies both Apple `system.sb` (`iokit-connection "IOAccelerator"`) for Mac App Store / macOS sandboxed apps (verified with unmodified App Store `iWANLink.app`) and Chromium/Electron/WebKit (`iokit-user-client-class-prefix "IOAccel"`), eliminating `iokit-open-user-client` sandbox denials without ad-hoc re-signing user apps.
  - **`NVMTLDriver` (`patches/nvmtl-v6.5-pathpolicy-and-vram-zero.patch`, Release `-DNVMTL_RELEASE=1`)**:
    - **Path-Aware Allowlist (`NVMTLDevice.m` + `config/nvmtl-allow.txt`)**: Replaced bare `*` wildcard with `_NSGetExecutablePath`-based prefix matching (`/Applications/`, `~/Applications/`, and `-/prefix` exclusions). User-installed apps automatically receive MX350 Metal offload while `/System/` and `/usr/` remain explicit-allowlist only, avoiding boot-time `WindowServer` and system daemon crashes.
    - **GPU-Side VRAM Zero-on-Alloc (`nvmtl_vk.c`)**: Added `nvmtl_vk_zero_new_image()` via hardware `vkCmdClearColorImage(0)` (`UNDEFINED -> TRANSFER_DST_OPTIMAL -> TRANSFER_SRC_OPTIMAL`) on newly allocated uncompressed VRAM color textures. Eliminates cross-app stale frame bleed-through (closed App A pixels appearing inside newly opened App B) at sub-millisecond GPU cost with zero kernel changes (`NVMTL_NO_ZERO_VRAM_IMAGES=1` kill-switch available).
  - **`libvulkan_nouveau.dylib` & `config/nvrm610.conf` Stability Fixes**:
    - Fixed hardcoded build-tree `@rpath` entries in `/Library/GPUBundles/nvmtl/libvulkan_nouveau.dylib` (`libz.1.dylib`, `libSPIRV-Tools.dylib` -> `@loader_path/...`), resolving `errno=13` Permission Denied under `_windowserver` (uid 88) that caused boot-time `WindowServer` `SIGABRT` loops.
    - Commented out `NVMTL_ASYNC_SURFACE_UPLOAD=1` and `NVMTL_GSUB_HOSTPTR_LIFT=1` in `config/nvrm610.conf`, restoring synchronous `WindowServer` surface uploads (preventing compositing glitches/corruption) and host-pointer hold protection for normal apps.
  - **Live Verified Metrics (macOS 26.7.3 / `25G342`)**: `PS-pcie-link = 1027` (**Gen3 x4**), `debug.nmintelfb_ram = 3`, `frames_ramflip = 3441 / 3441` (**0 drops, 0 flip waits, 0 GPU faults**), copy **1.80 ms/frame**, flip **27.6 µs/frame**, GPU **43 °C** idle, cross-process Metal private VRAM readback **0 / 2,097,152 non-zero pixels**, **0** `iokit-open-user-client` sandbox denials.

### Previous V6.4 / V6.3 / V6.2 Milestones

- **V6.4 (`0.44.0-v6.4`) — Low-Spin `nvWait`, O(client) `fNvMap`, Zero-Deny Release Logging & Config Hygiene**
  - **`PascalGPU.kext` (`0.44.0-v6.4`)**:
    - Reduced `nvWait()` CPU busy-spinning by **12x** (from up to **3.6 ms** via `60×10 µs + 100×30 µs` down to **300 µs** via `20×15 µs`), transitioning to `250 µs` `THREAD_INTERRUPTIBLE` micro-sleeps (`assert_wait_deadline` + `thread_block`, matching `NMIntelFB::flipLatched`) before `IOSleep(1)` — cutting active CPU heat/power draw without increasing frame latency.
    - Replaced global `fNvMap[0..fNvMapHi]` linear scans under `fCmdLock` with a **per-client doubly-linked list** (`fNvCtx[cid].mapHead` + `NvMap::{prevCid, nextCid}`) across `nvSubmit()`, `nvBind()`, `nvUnbind()`, `nvBoFree()`, and `nvClientClosed()`, with automatic `fNvMapHi` high-water-mark compaction.
  - **`NVMTLDriver` (`patches/nvmtl-v6.4-cleanlog-and-readhost-guard.patch`, Release `-DNVMTL_RELEASE=1`)**:
    - Eliminated `/private/tmp/nvmtl.log` sandbox denials from non-allowlisted system daemons (`iconservicesagent`, `avconferenced`, `mediaanalysisd`) by returning `NULL` from `nvmtl_log_path()` and skipping `fopen()` in `nvmtl_log_begin()` unless `NVMTL_LOG_PATH` or `NVMTL_PROCESS_ENV=1` is explicitly set.
    - Guarded `nvmtl_vk_image_read_host()` with `nvmtl_vk_host_import_align() > 0` so devices without host-pointer import skip the failing path immediately.
    - Gated remaining diagnostic `NullMoth:` `syslog(LOG_ERR)` logs (`BIGALLOC`, `BIGNOCOPY`, `NOCOPY-COPIED`, `HOSTDEALLOC`, `READHOST-FAIL`) behind `NVMTL_DEBUG_STATS=1`.
  - **Config & Docs Sync**:
    - Added `NVMTL_NO_NVENC_HEVC=1` to `config/nvrm610.conf` to suppress the remaining HEVC encoder probe on 0-NVENC GP107M silicon.
    - Removed sandbox-blocked `com.apple.WebKit.GPU` and `Finder` from `config/nvmtl-allow.txt`; synced `pga_pcie3=1` in `config/boot-args-and-opencore.md`.
  - **Live Verified Metrics (macOS 26.7.3)**: `PS-pcie-link = 1027` (**Gen3 x4**), `debug.nmintelfb_ram = 3`, `frames_ramflip = 1571 / 1571` (**0 drops, 0 flip waits, 0 late flips, 0 GPU faults**), copy **1.24 ms/frame**, flip **11.0 µs/frame**, GPU **48 °C**, `WindowServer` CPU **0.2%**, **0** `nvmtl.log` sandbox denials, `metal_compute_test` & `metal_render_test` (`RENDER PASS=1`) verified.
  - **Evaluated & Intentionally Not Enabled (Experimental V6.5 Findings)**:
    - `VK_EXT_image_drm_format_modifier` (`DRM_FORMAT_MOD_LINEAR` on macOS): caused `WindowServer` `1920`-wide (`bytesPerRow = 7680`) linear buffer textures to hit NVK's `linear_tiled_shadow` path, re-introducing a right-side black border artifact.
    - `VK_EXT_external_memory_host`: per-surface 2025-page wire/PTE-bind/unbind + TLB flush overhead regressed `ram_wait_us` to ~18.7 ms/frame vs V6.4's BO-pool path. Kept disabled in favor of V6.4.

### Previous V6.3.x Milestone

- **V6.3 / V6.3.1 (`0.44.0-v6.3`) — Fault Isolation, Safe Telemetry & Zero-Spam Video Fallback**
  - **`PascalGPU.kext` (`0.44.0-v6.3`)**:
    - Added per-client context state machine (`kNvCtxFree / kNvCtxActive / kNvCtxFaulted / kNvCtxClosing`) with fast-reject for faulted/closing clients in `nvSubmit()` / `nvWait()`, preventing bad clients from repeatedly hammering the shared GR channel.
    - Hardened `nvClientClosed()` with safe page-table slot quarantine: if the GPU cannot drain or flush TLB cleanly on client teardown, the slot and its PD0/PT tables are quarantined (`kNvCtxFaulted`) instead of being recycled while the MMU could still walk them.
    - Added low-overhead read-only GP107M telemetry to IORegistry: live die temperature `PS-temp-c` (sampled from `0x020460` every 256 submits only when changed, ~52 °C idle), `PS-ptop-nvdec = 0`, and `PS-nv-fault-count`.
  - **`NVMTLDriver` (`patches/nvmtl-v6.3-nvdec-guard-and-submitahead.patch`)**:
    - Verified via `10de:1c94` hardware `PS-ptop` table that this MX350 silicon has **0 physical NVDEC and 0 physical NVENC** (only `GR`, 4x `CE/LCE`, `SEC2`). Added `access(path, R_OK)` guards before `dlopen("libnvdec_*")` in `NVMTLDevice.m` and set `NVMTL_NO_NVDEC=1`, `NVMTL_NO_NVDEC_HEVC=1`, `NVMTL_NO_NVENC=1` in `config/nvrm610.conf` to eliminate wasted probes and log spam.
    - Hardened `nvmtlSubmitAhead` in `NVMTLEventSync.m` with a local `NSArray *parts = _parts` snapshot against concurrent retirement.
  - **Safe Allowlist & System Hygiene (`config/nvmtl-allow.txt`)**:
    - Switched from wildcard `*` to an explicit daily-driver allowlist excluding `loginwindow`, `SecurityAgent`, and sandbox-blocked `iconservicesagent` (eliminating boot-time `WindowServer` watchdog panics and `PascalGPUUserClient` sandbox denials).
  - **Live Verified Metrics (macOS 26.7.3)**: `PS-pcie-link = 1027` (**Gen3 x4**), `debug.nmintelfb_ram = 3` (triple-buffer mailbox), `frames_ramflip = 454 / 454` (**0 drops, 0 timeouts, 0 GPU faults**), copy **1.32–1.52 ms/frame**, flip **12–16 µs/frame**, GPU **52 °C**, 1-min load **1.12** (CPU **88.4% idle**).

- **V6.2 (`v6.2-daily-opt`) — 6-Slot `pgaSrcCpu` LRU & 32-Client Expansion**
  - **`PG106Accel.kext`**: Replaced the 1-slot `pgaSrcCpu()` IOSurface mapping cache with a **6-slot LRU cache** (`kPgaCpuSrcSlots = 6`), eliminating per-frame 8 MiB `prepare()`/`map()`/`complete()` + cross-CPU TLB shootdowns across WindowServer's rotating swapchain surfaces; switched `clflushopt` barrier from `mfence` to lighter `sfence` (`ram_copy_us` dropped from **6.00–7.30 ms/frame** to **~1.3–1.8 ms/frame**).
  - **`PascalGPU.kext`**: Raised multi-client limits (`kNvClients` `8 -> 32`, `kNvMaxUserClients` `16 -> 64`, `kNvBoSlots` `2048 -> 4096`, `kNvMapSlots` `8192 -> 16384`).

### Previous V6.x Milestones (`v6.1-surfmark-fix` / `v6-triplebuf`)

- **Fix 100 ms Window-Drag Stalls (`PascalGPU` V6.1 — `pgaSurfMark` Protocol Alignment)**
  - Fixed a reference-count mismatch between `NVMTLEventSync.m` (which counts overlapping WindowServer command-buffer holders in userspace via `NSCountedSet` and sends a single `pending=false` release when the last holder finishes) and `PascalGPU::pgaSurfMark()` (which previously incremented `refs++` on every `pending=true` and only decremented once on `pending=false`).
  - Whenever two WindowServer command buffers overlapped on the same swapchain surface during window dragging, `refs` leaked `>= 1` and stalled `PG106Accel::pgaWaitSurface()` for a full **100 ms timeout** (~59.5 ms/frame avg across 582 frames, dropping drag smoothness to ~15 FPS). Switching `pgaSurfMark` to single-bit idempotent semantics eliminates the 100 ms stall completely.
- **Zero-Wait Triple-Buffer Mailbox & Per-Stage Timing Telemetry (`NMIntelFB` + `PG106Accel` V6)**
  - Upgraded `NMIntelFB` RAM scanout to **3-buffer zero-wait mailbox mode (`debug.nmintelfb_ram = 3`)** with 3 2 MiB-aligned GGTT buffers (`0x00000000` / `0x00800000` / `0x01000000`) and shifted the 128x128 hardware cursor GGTT cleanly to `0x01800000` (24 MiB), eliminating `flipLatched(20000)` waits (`+0` waits verified live across 791 consecutive flips).
  - Updated `/usr/local/sbin/mx350-ram-scanout.sh` to preserve mode `3` on boot instead of downgrading back to mode `2`.
  - Expanded `PG106Accel` to 3 RAM slots (`ramPages[3]` / `ramHash[3]`) and added microsecond-level telemetry (`ram_wait_us`, `ram_copy_us`, `ram_flip_us`, `ram_fmt`) to `PG106AccelStats`.

### Earlier Milestones (`v5.1-blc-sleep` / `v5` / `v4` / `v2`)

- **True Display Sleep Backlight Control (`NMIntelFB` V5.1)**
  - Added polarity-aware `blSetDisplayPower(bool on)` (`BXT_BLC_PWM_CTL1/FREQ1/DUTY1`, `0xC8250/54/58`, respecting bit 29 inverted polarity) hooked into both `setPowerState()` and `setAttribute(kIOPowerAttribute)`.
  - Saves the current PWM duty and drives backlight to 0% on display sleep (`ordinal == 0`), then restores GGTT PTEs, 128x128 hardware cursor state, and saved backlight brightness on wake (`ordinal != 0`).
- **Pipelined `clflushopt` DRAM Flush & Lock-Free `pgaPresent` Caching (`PG106Accel` + `NMIntelFB` V5)**
  - Added runtime CPUID `(7,0).EBX bit 23` detection to use pipelined `clflushopt` (`.byte 0x66; clflush %0`, automatic `clflush` fallback) in `PG106Accel::pgaCpuCopy` and `NMIntelFB` (`ramMap` / `curInit` / `setCursorImage`).
  - Cached `pga_surfwait`, `pga_rampath`, and `PascalBridgePanel` per framebuffer in `PG106Accel` (eliminating ~120 `PE_parse_boot_argn` and ~60 IORegistry lookups per second) and skipped `mfence` when `copiedRows == 0`.
- **PCIe Gen3 x4 Link Training (`PascalGPU` + `pga_pcie3=1`, V2)**
  - Upgrades MX350 link from Gen1 x4 (`2.5 GT/s`) to **Gen3 x4 (`8.0 GT/s`, `PS-pcie-link = 1027` / `0x403`, `PS-pcie-rp-link = 1027`)**.
  - Paired with `PG106Accel` double-buffered RAM flip (`debug.nmintelfb_ram = 2`) and `NVMTLDriver` surface-out optimizations (`patches/nvmtl-mx350-surfaceout-optimization.patch`), 900x620 60 Hz animation jumped from **30.6 fps -> ~58.75 fps** (`470 flips / 8.00 s`, zero drops/timeouts/late flips).
- **Gen9 Native 128x128 Hardware Cursor (`NMIntelFB` V4)**
  - Upgraded the Intel Gen9 Pipe A hardware cursor plane from `64x64` (`0x27`) to **`128x128` 32bpp premultiplied ARGB (`CUR_CTL = 0x22`, `MCURSOR_MODE_128_ARGB_AX`)** backed by 64 KiB (16 pages) GGTT inside the existing 62-block DDB slice (`446..508`, `CUR_WM = 0x8007c020`).
  - Fixes `WindowServer` silently disabling the hardware cursor (`vis = 0`) and falling back to Metal software compositing when Accessibility cursor scaling (`mouseDriverCursorSize` > 1.0x, e.g. 1.79x / `50x71 px`) exceeds 64 px.
  - Zero-lock cursor hot path: removed `OSNumber::withNumber` + `setProperty` allocations from `setCursorState` / `setCursorImage` / `flushCursor` (exposed via atomic counters in `sysctl debug.nmintelfb_cur`), and armed `CUR_BASE = 0` on disable.
- **VBL Phase-Lock & Wake Hardening (`NMIntelFB` V3/V4.1)**
  - Phase-locked `vblThread` to hardware `PIPE_DSL` (`0x70000`) + `FRMCOUNT` (`0x70040`) and switched VBL waits to `THREAD_INTERRUPTIBLE` (eliminates permanent +1.0 phantom load average).
  - Tightened `flipLatched` polling step from `IOSleep(1)` to `250 us` `assert_wait_deadline`.
- **Idle Efficiency & Fast Boot**
  - Idle `WindowServer` CPU verified at **~0.4%** (`2 flips / 3 s`, `waits = 0`), MX350 idle temperature **~47–49 °C** (`PS-job-temp-now`).
  - Fixed 60 s `AppleGPUWrangler` timeout (`class-code = <00800500>` on iGPU), reduced `ifb_agdc_auto` sleep from `15000 ms` -> `500 ms`, and set OpenCore `SetApfsTrimTimeout = 0` (verified APFS boot TRIM scan dropped from **6.591 s -> 0.000 s** on Intel 660p NVMe).
- **VRAM Reporting Note**: `PascalGPU` detects the full **2048 MiB** (`PS-vram-total-mb = 2048`) and reserves **288 MiB** internally (WPR, firmware, page tables, channels), reporting **1760 MiB** (`1.72 GiB` -> `1.7 GB` in About This Mac).

## Known Limitations — Help Wanted / 当前限制与待优化方向

1. **Core Voltage Relaxation at Intermediate Tiers (`Tier 2/3`)**
   - Full Vcore scaling (`800–1025 mV`) and `405–1468 MHz` `GPCCLK` boost are now **live and working** via 580 PMU L2 `UNIT_VOLT` (`v6.15`).
   - Currently `op=4` relaxes Vcore back to `800 mV` when returning to `Tier 0/1` (`GPC2CLK <= 1600 MHz`), so stepping down `Tier 4 -> 3/2` keeps `1025 mV` until load drops further.
2. **Hardware Video Decode / Encode (VideoToolbox)**
   - Hardware `PS-ptop` inspection on this MX350 (`10de:1c94`) confirms **0 physical NVDEC and 0 physical NVENC** (fused off on silicon), and Intel iGPU runs scanout-only `NMIntelFB` without Apple's VDA stack. Browser/player H.264/HEVC playback cleanly falls back to CPU decoding with `NVMTL_NO_NVDEC=1` / `NVMTL_NO_NVENC=1`.
3. **Native Framebuffer Fetch (macOS Liquid Glass / Blur)**
   - Pascal GP107 lacks native hardware Framebuffer Fetch, so keep `NVMTL_FETCH_COPY=0` in `WindowServer`. With `v8.0`'s **Pascal 64×64 Hardware Tiled Caching + `NVMTL_WS_SET_SURF_ASYNC=1` + `PG106Accel 0.3.4` 4-slot LRU**, 1080p with **full Liquid Glass transparency enabled** now runs comfortably at **`10.68 ms/frame`** (~6.0 ms headroom inside the 60 Hz budget); on higher-resolution 2× HiDPI panels (e.g. `2560×1600`), enabling macOS "Reduce Transparency" remains a useful optional boost.

## Recommended Boot Args & Daily Settings / 推荐引导与电源配置

```text
boot-args: darkwake=0 ps2kbdonly=1 -amfipassbeta -ppost pga_panel=1 pga_stage=3 amfi_get_out_of_my_way=0x1 amfi=0x80 ipc_control_port_options=0 pga_pcie3=1
```

- OpenCore: `Kernel -> Quirks -> SetApfsTrimTimeout = 0`
- Display & Power: `v6.14` supports S3 sleep/wake (`PascalGPU` + `NMIntelFB` + `mx350-governor`), Night Shift (Gen9 hardware Gamma LUT), external HDMI 256B EDID/DDC, and 2× HiDPI mode. If you prefer keeping S3 off on older hardware setups, `sudo pmset -a sleep 0 standby 0 autopoweroff 0 displaysleep 15` remains supported.

> Always back up your existing kexts, `/Library/GPUBundles/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver`, `EFI/OC/config.plist`, and Preboot `AuxiliaryKernelExtensions.kc` before testing.

## Credits / 致谢

- `nullmoth/nvidia-macos-driver`
- `Mesa 3D` (`nvk` / `nak` / `drm/nouveau`)
- `TomHeaven/macOS-Driver-NV-MX250` (Pascal SM 6.1 NAK `XMAD`/`LEA`/`CRS`, `nvk-copy-ce`, `nvk-weak-imports`, `nvk-shader-heap-va`, `nvk-ssbo-align-4`)
- `nerimoe/pascal-macos` (Pascal 64×64 Hardware Tiled Caching, SM50 yield/FMUL/fp16 fixes)
- `NoStyle27/honor-magicbook-pro-2020-tahoe-mx350` (`NMIntelFB` GammaScale/DDC/backlight & `PG106Accel` `l10r`/retry/gamma fixes)
- `Game-5040/nvmtl-perfpack-macos`, `pdlayer/nvidia-macos-driver`, `kodeaqua/nvidia-macos-driver-nvk`, `januory`, `pyquick`, `mihaicosmini`, `insideee`, `weslleysans`, `ahmedtarek-ios`, `@tfytdyit`, `@lhrMac`, `@mjkcfqzddxhs`
- `nvsaim/mothbridge-630`
- `kitsuneislife/nmx-intel`
