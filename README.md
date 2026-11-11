# uefi-nuwa

小米 13 Pro（nuwa / SM8550）的 Mu-Silicium UEFI 固件仓。

- 基线：UniXNU/uefi-sheng@66421cb7bb5694843aec8de1ca3d1de4c20cca38（2026-11-06 派生，已去除 sheng 历史）。

## 当前进度（2026-11-10）
- 项目阶段：**官方 steps 第 7 步（iOS 16 / XNU 8796）进行中**；本仓本轮仅作源码级日志配置修复，不代表设备阶段验收。
- 已有源码集成：
  - `Platforms/Xiaomi/nuwaPkg/nuwa.{dsc,fdf}` 加入 required-integration 模块：`UniXNU` app、`UniXNUDxe`、`UniXNURamDiskDxe`、`DarwinBoot`、`AdvancedLogDxe`；DSC 补 `UniXNULib`/`FdtLib`/`HobLib` 与 `AdvancedLoggerAccessLib`/`QrEncoderLib` 库映射；`PcdUniXNUDeviceModel=nuwa`。
  - `DiskIoDxe`/`PartitionDxe`/`FAT`/`UnicodeCollation` 已在 `Include/DXE.inc` 且经 `SiliciumPkg.dsc.inc` 进入 DSC `[Components]`（已核对，无改动）。
  - 5 个源码 submodule gitlink 已从上游 uefi-sheng@66421cb 精确恢复（见下方）。`Binaries`（OEM）不入库。
  - 现有 DSC 已配置 DXE_CORE AdvancedLoggerLib 生产者及 DEBUG AdvancedLogger DebugLib 绑定；不再沿用早期“生产者未接线”的源码描述，不据此推定运行态日志可用。
- 本轮日志修复：仅 UniXNU application 组件及其链接库在 DEBUG 下使用 `PcdDebugPrintErrorLevel=0x8007EE4F`（原 `0x8007EE0F` 加 INFO `0x40`）；全局、其他组件及 RELEASE 不改。见 [源码级证据与验收条件](docs/debug-info-mask-20261110.md)。
- 检查边界：reviewer 静态 **PASS WITH CONDITIONS**，verifier 独立复跑原 selfcheck / diff 均 rc=0；随后仅修正范围注释并更新本文档，必要 diff 检查仅 **self-checked**。完整 EDK II 解析、新 AutoGen、编译和运行态均未验证。
- 当前阻塞：旧构建脚本指定的 `/home/wh1stl3/nuwa-fw/mu_basecore` 局部缺少 `edksetup.sh` 等，无完整可用环境证据；虽留有历史 Build 缓存，本轮不全量重建、不修未知子模块、不组装设备候选。
- 内存地址/size/verified 不变，历史内存交接风险不由日志配置修复解除；本轮无设备操作，后续上机仍需当轮明确授权。
- 原有三个脏子模块 `Common/Mu`、`Common/Mu_OEM_Sample`、`Silicon/Silicium/OpensslPkg/Library/OpensslLib/openssl` 未处理，其状态不纳入本次提交。

## Submodule pins（源码，精确恢复自上游 uefi-sheng@66421cb7bb5694843aec8de1ca3d1de4c20cca38）
| 路径 | gitlink SHA |
| --- | --- |
| Common/Mu（mu_plus） | b8d46c71610318e36a661819e1e3c0b8bdda413a |
| Common/Mu_OEM_Sample | b70b4b7bb02c43bf9db2172dfb3ed0457e2361d6 |
| Mu_Basecore | cfb93724a06ff86ff5ba971413368a7809ee42a5 |
| Silicium-ACPI | 2d465ad77c25de908f0ec7bdfcb57f865b61233c |
| Silicon/Silicium/OpensslPkg/Library/OpensslLib/openssl | 67b5686b4419b4cb8caa502711c41815f5279751 |

`Binaries`（Device-Binaries，OEM）不提交，vendor 输入放 `.cache/firmware/`。

## 约定
规则见 `../../docs/context-brief.md`（本机共享）。OEM 二进制与 vendor 输入放 `.cache/firmware/` 不入库；含 Apple 组件产物不上传（见 context-brief 硬约束）。
