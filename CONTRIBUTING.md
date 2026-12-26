# Contributing / 参与贡献指南

欢迎社区开发者通过 **Pull Request** 共同完善本项目（包括但不限于：GP107/GP108/GP106 等 Pascal 显卡适配、高分 eDP / 外接显示器修复、`NMIntelFB` / `PG106Accel` / `NVMTLDriver` 稳定性与性能优化、以及安装与诊断工具）。

Pull Requests are welcome! Whether you are porting another Pascal GPU (GP108/GP106/GP104), fixing high-DPI eDP/HDMI issues, improving `NMIntelFB` / `PG106Accel` / `NVMTLDriver`, or adding tooling, please follow these simple rules so your PR can be reviewed and merged quickly.

---

## Ground Rules / 基本规范

1. **License & DCO Sign-Off / 开源协议与署名**
   - This repository is licensed under **`GPL-3.0-only`** (see [LICENSE](LICENSE)) and preserves upstream third-party copyrights (see [THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md)).
   - Sign off every commit with `git commit -s` (Developer Certificate of Origin).
   - Commit titles: `component: short summary` (e.g. `NMIntelFB: compute Head 1 GGTT base dynamically past Head 0`).

2. **Zero Proprietary Firmware or Binaries / 严禁提交专有固件与二进制**
   - **Never commit** `.bin`, `.fw`, `.rom`, `.dylib`, `.kext` binaries, `.o`, or VBIOS dumps.
   - Firmware references in `fw_table_01.h` must contain **SHA-256 metadata only**.

3. **Do Not Regress MX350 (`10de:1c94`) / 不得破坏现有 MX350 主线**
   - Support for additional GPUs (e.g. GP108 `10de:1d52`, GP106) or panels (e.g. `2560x1600`, `3000x2000`, `8086:3ea5`) must branch dynamically by chipset/PCI ID or runtime geometry rather than hardcoding over the tested MX350 (`10de:1c94`) + 1080p/2K path.

4. **One Focused Change per PR / 单一主题小 PR**
   - Keep each PR focused on one fix or feature so it is easy to audit and test.

5. **Real-Hardware Verification / 真机测试说明**
   - Kernel (`kexts/`) and display changes must state what hardware was tested (GPU PCI ID, iGPU PCI ID, panel resolution, macOS version) and include relevant `ioreg` / kernel log snippets (or clearly mark the PR as `Draft` if offline-only).
   - If AI coding tools were used, please mention it briefly and make sure you have reviewed and tested the diff yourself.
