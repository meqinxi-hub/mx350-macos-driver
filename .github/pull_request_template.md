## Summary / 改动说明
<!-- Briefly describe what problem this PR solves and what was changed. -->

## Related Issue / 关联议题
<!-- e.g. Fixes #5 / Related to #6 -->

## Test Environment & Results / 测试环境与结果
- **GPU (PCI ID)**: <!-- e.g. MX350 (10de:1c94) / MX250 (10de:1d52) -->
- **iGPU & Panel**: <!-- e.g. Intel UHD 620 (8086:9b41), 1920x1080 / 2560x1600 -->
- **macOS Version**: <!-- e.g. macOS 26.7.3 (25G342) -->
- **Verification**: <!-- e.g. booted on real hardware, `ioreg` / `PG106AccelStats` / `PS-nv-fault-count=0` -->

## Checklist / 提交前确认
- [ ] Commits are signed off (`git commit -s`) and compatible with `GPL-3.0-only`
- [ ] No proprietary firmware, VBIOS dumps, or compiled binaries (`.bin / .fw / .rom / .dylib / .o`) are included
- [ ] Existing MX350 (`10de:1c94`) default path is preserved without regression
- [ ] Tested on real hardware (or PR is marked as Draft for offline review)
