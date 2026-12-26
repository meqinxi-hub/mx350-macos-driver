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
