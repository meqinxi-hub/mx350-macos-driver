# GTX 1050 3GB Max-Q (10de:1c91) on macOS 26.7.4 — success report

Success report / port notes for a **GTX 1050 3GB Max-Q (`10de:1c91`, GP107M)** running on a hackintosh (Lenovo Legion Y7000, macOS 26.7.4 / 25G429, iGPU Intel UHD 630 `8086:3e9b` drives the internal panel).

Based on upstream `main` @ `a13e3c2`; this PR carries the PascalGPU **`0.46.40`** kernel support (sources + docs only, no firmware/binaries — per CONTRIBUTING). The diff is +1301/−89 over `a13e3c2` across `kexts/PascalGPU/{Info.plist,PascalGPU.cpp}`, `kexts/PG106Accel/Info.plist` and `tools/pmu580/pascalgpuctl.c`. Hardware verification below was done during the initial `0.46.39-v7.1.11-gtx1050` bring-up; the same 1c91 path is also active in our current `0.47.0` headless build.

## Result (verified on real hardware)

- `~/mtlprobe/mtlprobe`: `MTLCopyAllDevices: 2 device(s)`
  - `device[1]: "NVIDIA GeForce GTX 1050 3GB (PascalGPU) (NVMTL over NVIDIA GeForce GTX 1050 3GB (PascalGPU) (NVK GP107))"`
  - `maxBufferLength=1721971452`, `recommendedMaxWorkingSetSize=2287070106`
  - `RESULT: 2/2 device(s) passed compute` (Intel UHD 630 + GTX 1050, 0/64 bad)
- `ioreg -l -r -c PascalGPU`: `PS-pci-identity="10de:1c91"`, `PS-version="0.46.39-v7.1.11-gtx1050"`, `PS-vram-total-mb=3072`, `PS-gpc-count=2`, `PS-tpc-count=6`, `PS-acr-result="ACR eseguito, SEC2 avviato"`
- Kernel log: `PG106Accel: PG106 kif 0x00010000: caps 0x1, VRAM 1760 MB, BAR1 256 MB`, `up on GFX0 10de:1c91, headless (pg106accel_display=0); Metal offered`
- WindowServer GPUWrangler sees the DG GPU `10de.1c91` (`accel=/PG106Accel`, `Metal compositor activated`); the internal display stays on the Intel UHD 630 (`headless` for now).

## 1. Why Metal enumerated zero devices before (user-space root cause)

Disassembly of the v7.0 `libvulkan_nouveau.dylib` (`_nvkmd_xnu_try_create_pdev`, 0x13ac70): after reading PascalGPU's `PS-pci-identity`, it only accepts `CFStringHasPrefix("10de:1c94")` (MX350) or `"10de:1c8d"` (GP108). For `10de:1c91` it falls back to the legacy `org_hybridgpu_PascalGPU` match, which does not exist → `VK_ERROR_INCOMPATIBLE_DRIVER (-9)` → the nvkmd.c patch turns it into a successful zero-device enumeration ("vk: zero physical devices through this ICD").

Fix: use the adaptive NVK from your release asset `v7.1.1-test-gp108-adaptive-nvk` (`nvk-mesa263-pascal-adaptive-gp107-gp108.tar.xz` → `libvulkan_nouveau.dylib`, 20231360 B, sha256 `add4a8ca4a415c4c292fcaf9662ac393848b98bab45d633b401080da3af03042`). Its SKU table already contains `{0x1c91, 0x137, "GP107", "GTX 1050 3GB", 2 GPC, 6 TPC, 3072}` and it reads `PS-gpc-count` / `PS-tpc-count` / `PS-vram-total-mb` from IORegistry. No change needed there for 1c91.

## 2. Kernel-side (PascalGPU 0.46.40; initial bring-up 0.46.39-v7.1.11-gtx1050)

All 1c91-specific behaviour is gated on `pga_1c91` (default on for `10de:1c91`, `pga_1c91=0` disables).

- PCI ID `0x1c9110de` added to PascalGPU IOPCIMatch + personality and to `PG106Accel/Info.plist` (`IOPCIPrimaryMatch`).
- 3 GiB VRAM whitelist (`3ULL << 30` alongside 2/4 GiB), `PS-vram-total-mb=3072`.
- 6-TPC topology `{3,3}` (2 GPC): `0x405870/0x406028→0x33`, `0x4041c4→0x3f`, `0x405b00→0x602`, SM-ID config `0x405b60/64/ba0/ba4 = 0x11011000/0x1202/0x40200/0x50301`, ZCULL 6-TPC set, ROP `(tpc_total<<8)|screen_tile_row_offset`, 4 GR MMIO overrides (`0x5030f4→0x4800`, `0x50b0e4→0x1800`, `0x50b0f4→0x73bc`, `0x419b04→0x800027de`).
- Context memory: `kGdEnd` extended to `+0x260000`; ctx mapping/copy uses FECS-reported `fGrCtxSize` (cap `kGrCtxMax=0x70000`) instead of fixed `0x62400`.
- Clock safety: skip early `pmu580MclkControl(2505/810)` by default on 1c91 (Max-Q VBIOS tables unverified); `-ppostmclk` forces it.
- ACR/PMU-580 path: PMU-RTOS WPR bring-up, VPR scrub/ACR-cfg flow and diagnostics (`PS-1c91-mode`, `PS-acr-*`, `PS-pmu580-*`).
- `tools/pmu580/pascalgpuctl.c` completed (selector 0/2/3/4/5) so `reset / fw-tutti / wpr / acr-cfg / test N` can be driven from the CLI.

## 3. Firmware / init sequence that works

- `fw-tutti /usr/local/share/pascalgpu/fw`: 31 files accepted, 0 failed (linux-firmware gp102/gp107 + PMU/SEC2/ACR extracted from NVIDIA 580.196.11).
- WPR: `wpr_580_pmu_rtos_v3.bin` (573952 B, sha256 `ff66319b…`), `acr-cfg 0x3f8`.
- Boot LaunchDaemon (`mx350-prepare-vulkan`) runs: `reset → fw-tutti(31/31) → wpr v3 → acr-cfg 0x3f8 → test 7` — all `kr=0`; `PS-acr-result="ACR eseguito, SEC2 avviato"`.
- Answers the questions from issue #8: our final route is the **ACR + PMU-RTOS WPR** path, not the legacy unit-8 SEC2 FECS/GPCCS bootstrap (which returned 0x61 for us).

## 4. User-space Metal stack that works

- `PG106Accel.kext` 0.3.3 (built from this repo's sources) — Info.plist `IOPCIPrimaryMatch` adds `0x1c9110de`; ad-hoc signed, installed to `/Library/Extensions` and AuxKC rebuilt.
- `NVMTLDriver.bundle` + `nvmtl/*` from v7.0 GPUBundles; `nvmtl-allow.txt` from v7.1 (contains `mtlprobe` etc.).
- `libvulkan_nouveau.dylib` = adaptive NVK from `v7.1.1-test-gp108-adaptive-nvk` (see §1), ad-hoc re-signed.
- boot-args addition needed because the ad-hoc-signed NVMTLDriver.bundle has to load inside Apple-signed processes (WindowServer): `amfi=0x80 ipc_control_port_options=0 amfi_get_out_of_my_way=0x1` (plus the usual `-ppost pga_stage=3 pga_pcie3=1`).

## 5. Known limitations / open items for 1c91

- Headless for now: `pg106accel_display=0`, internal panel stays on the Intel UHD 630; no display pipeline / scanout on the dGPU yet.
- `zcull_info` in the adaptive `nvkmd` is currently exposed only when `chipset==0x137 && gpc==2 && tpc==5`; our part reports 6 TPC, so `zcull_info` is not enabled (compute works). Upstream plans to generalize this for 6-TPC GP107 SKUs (`1c91` / `1c8c` / `1c82`) in v7.2.
- Sandboxed WebKit GPU process does not load the dGPU: Apple's `com.apple.WebKit.GPUProcess.sb` grants only `file-read*` on `/Library/GPUBundles`, not `file-map-executable`, so `dlopen()` of `NVMTLDriver.bundle` is blocked by Seatbelt before `nvmtl-allow.txt` is consulted (confirmed by upstream on MX350 as well). There is no user-space allowlist workaround; `com.apple.WebKit.GPU` falls back to the native UHD 630 while non-WebKit-sandboxed Metal apps use the GTX 1050.
- `nvrm610.conf` still assumes a 2 GB card (96 MB shared / 64 MB WS keep); works on 3 GB for now.

## 6. Verification commands

```sh
ioreg -l -r -c PascalGPU | grep -iE 'PS-1c91|PS-pci-identity|PS-version|PS-vram|PS-tpc|PS-gpc|PS-acr-result'
ioreg -l -r -c PG106Accel | grep -E 'PG106Accel|IOClass|Metal' | head
cat /var/log/mx350-gtx1050-prepare.log
kmutil showloaded | grep -iE 'pg106|pascalgpu'
~/mtlprobe/mtlprobe
log show --last 2m --predicate 'process == "kernel"' | grep -iE 'PG106Accel|PascalGPU' | tail -30
```

---

The kernel diff is included in this PR (sources + docs only; no firmware/binaries). AI coding tools were used during bring-up; all changes were reviewed and verified on the hardware above. Related: issue #8 (withdrawn), issue #9.
