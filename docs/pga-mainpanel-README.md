# PGA 真实 Intel 主屏接管实验（未安装、未真机验证）

目标效果与 MothBridge 相同：

- WindowServer 将内屏桌面交给 MX350 / PG106Accel 合成；
- NMIntelFB 接管固件已经点亮的 Intel eDP surface；
- 合成后的帧写入 Intel 扫描内存，由 Intel 继续驱动内屏；
- 后续可启用 RAM scanout / copy-engine，降低 CPU 复制开销。

这不是虚拟显示器方案。之前的 PascalBridgeFB 虚拟屏测试包已移入 REJECTED-virtual-display-approach，未安装。

## 已完成

- 以 NullMoth v2.5.4 为基线应用 nmx-intel 全部 21 个 intelfb 补丁。
- 加入 Comet Lake-U `8086:9b3e` display version 9，沿用 3e9b 的 eDP/transcoder 路径。
- NMIntelFBClaim 在 MX350 PCI 下发布 PascalDisplay nub；实际寄存器/BAR 仍来自 Intel IGPU。
- 加入 PG106FB KIF `INFO` / `FLIP`，供 PG106Accel 获取扫描地址、模式并完成事务。
- `pga_panel=1` 时才允许 Claim、Intel 匹配、AGDC 自动启动和 PG106Accel 显示配对。
- 编译通过；NMIntelFB 466 imports / 4 vtables，PG106Accel 828 imports / 14 classes / 14 vtables 均通过 macOS 26.7.3 kc-audit。

## 尚未验证 / 风险

- `9b3e` 的 eDP 寄存器布局是按 3e9b 推定的，必须先验证 `TRANSCODER_EDP=0x6f000`、`EDP_CONF=0x7f008`、`TRANS_DDI_FUNC_CTL_EDP=0x6f400`、plane format 和 BAR2 aperture。
- 真正接管会让 Apple Intel framebuffer 退出，可能导致内屏黑屏、WindowServer 反复重启、外接屏失效、睡眠/亮度异常。
- AGDC/IOPresentment 映射仍需真机日志确认。
- 第一版是 CPU copy；copy-engine/RAM flip 尚未对 PascalGPU 接通。

## 建议测试顺序

1. 只读 probe：映射 Intel BAR，打印 pipe/surface/timing 后退出，不注册 framebuffer。
2. 若 9b3e 数据合理，再进行真实主屏接管，仅加 `pga_panel=1`，手动重启。
3. 先验证 WindowServer、内屏、光标、亮度和外接屏；通过后再开发 CE/RAM flip。

## 恢复

- 移除 OpenCore boot-args 中的 `pga_panel=1` 即可让实验组件不匹配；但已安装的 kext 仍在 AuxKC 中。
- 彻底卸载：删除 `/Library/Extensions/NMIntelFB.kext`，恢复已知可用的 headless `PG106Accel.kext`，重建 AuxKC 并同步 Preboot，然后手动重启。
- 若无法操作：Windows 屏蔽 MX350，或 OpenCore 安全模式 `-x` 启动后移除 `pga_panel=1` 并回滚。
