# UniXNU DEBUG INFO mask：源码级修复（2026-11-10）

## Change

- 仅 `Platforms/Xiaomi/nuwaPkg/nuwa.dsc:89–96` 的现有 UniXNU application 组件添加 DEBUG-only `PcdsFixedAtBuild` 覆盖：`0x8007EE0F | 0x40 = 0x8007EE4F`。
- 范围是整个 UniXNU application 及其链接库，并非只影响 UniXNULib。无重复组件；全局 mask、其他组件、RELEASE、日志消息等级及共享源码不改。
- 本轮无 kernel/prelink 重编、固件全量重建、设备候选组装、设备操作或外部发布。

## Evidence

源码依据（`UniXNU/` 为只读相邻基座仓）：

- `UniXNU/package/UniXNUPkg/Application/UniXNU/UniXNU.inf:26` 消费 UniXNULib；registrar `UniXNUDxe.inf` 不消费该库。
- `UniXNU/package/UniXNUPkg/UniXNUPkg.dec:42` 默认 `PcdUniXNUDebugLevel=0x40`；`Library/UniXNULib/Main.c:42–45` 有 DEBUG 输出及另一路 SerialIo 输出。
- 本仓 `Silicon/Silicium/SiliciumPkg/SiliciumPkg.dsc.inc:68–75` 的全局 DEBUG mask 为 `0x8007EE0F`，RELEASE 为零。
- 本仓 `Common/Mu/AdvLoggerPkg/Library/BaseDebugLibAdvancedLogger/DebugLib.c:158–159` 按 `GetDebugPrintErrorLevel()` 过滤；`nuwa.dsc:122–124` 仍保留 DEBUG AdvancedLogger DebugLib 绑定。
- 历史 `Build/nuwaPkg/DEBUG_CLANGPDB/AARCH64/UniXNUPkg/Application/UniXNU/UniXNU/GNUmakefile:257,272` 列出 AdvancedLogger DebugLib 与 UniXNULib；这是旧缓存绑定证据，不是本轮重新解析或生效证明。

检查结果由父会话回报：reviewer 仅静态 **PASS WITH CONDITIONS**；verifier 独立复跑原 selfcheck 及 diff 检查均 rc=0。原自检命令（cwd 为本仓）：

```powershell
& 'C:/Users/Administrator/AppData/Local/Temp/opencode/nuwa-debug-mask-selfcheck.ps1'
git diff --check
```

原日志位于同一临时目录的 `nuwa-debug-mask-selfcheck.log`。该临时脚本包含旧注释的精确文本断言；本次注释修正后不再将其作为最终版本可原样重跑的测试。依要求不重复整个 verifier，仅对注释/文档增量作必要 diff 检查（self-checked）。上述机械检查不等于完整 EDK II 解析。

## Risk / 剩余验收

- 旧脚本 `../UniXNU-nuwa/.cache/build-fw-r4.sh:3` 指定 `/home/wh1stl3/nuwa-fw/mu_basecore`；该目录缺 `edksetup.sh`（只读 `test -f` 返回 1），后续只读调查也未提供完整可用环境证据。不能仅因有历史 Build 缓存就启动增量编译；不尝试未知环境、不修复大量子模块删除、不全量重建。
- 原有脏子模块 `Common/Mu`、`Common/Mu_OEM_Sample`、`Silicon/Silicium/OpensslPkg/Library/OpensslLib/openssl` 全部未处理，gitlink 不纳入本次提交。
- **尚未验证**：完整 EDK II 平台解析、新 AutoGen 的实际 PCD/库绑定、模块编译、日志运行态与硬件输出。
- 有完整有效环境后，最小模块解析/增量编译须证明：DEBUG UniXNU application 及其链接库的有效 mask 为 `0x8007EE4F`，仍绑定预期 AdvancedLogger DebugLib；其他组件保留原有效值（通常全局 DEBUG `0x8007EE0F`，既有组件覆盖除外）；RELEASE 的有效值与绑定保持原样（全局 mask 为零）。保存新 AutoGen/报告及构建退出码后再作独立验证，不用旧产物代替。
- 本提交不解除设备运行门禁；日志可见性仍须另行授权与运行证据。最终集成/验收由主控负责。
