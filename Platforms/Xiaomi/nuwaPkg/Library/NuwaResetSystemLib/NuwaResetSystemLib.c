/** @file
  SM8550 (nuwa) ResetSystemLib with bootloader (fastboot) fallback support.

  Implements standard PSCI ResetCold / ResetWarm / ResetShutdown plus
  EfiResetPlatformSpecific with L"bootloader" (and EFI_TIMEOUT watchdog
  recovery) by flushing UEFI log buffers, writing the Qualcomm PMIC SDAM
  0x7148 bootloader reason byte through the SPMI v7 PMIC arbiter (EE 0),
  and issuing PSCI_1_1_FN64_SYSTEM_RESET2 (SYSTEM_WARM_RESET).

  SPMI v7 arbiter layout matches UniXNU-nuwa/package/nuwa-touch/BootResetCore.h
  (MIT, hardware-verified on Xiaomi 13 Pro / SM8550).

  Copyright (c) 2026, UniXNU-nuwa contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <PiDxe.h>
#include <IndustryStandard/ArmStdSmc.h>
#include <Library/ArmMonitorLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/ResetSystemLib.h>

// SM8550 SPMI v7 PMIC arbiter physical addresses (identity-mapped via AOSS MMIO)
#define NUWA_SPMI_CORE_BASE       0x0C400000ULL
#define NUWA_SPMI_CNFG_BASE       0x0C42D000ULL
#define NUWA_SPMI_OBS_BASE        0x0C440000ULL
#define NUWA_SPMI_CHNLS_BASE      0x0C500000ULL
#define NUWA_SPMI_EE              0U

#define NUWA_SPMI_VERSION_V7_MIN  0x70000000U
#define NUWA_SPMI_VERSION_V8_MIN  0x80000000U
#define NUWA_SPMI_FEATURES        0x04U
#define NUWA_SPMI_APIDS_MASK      0x7FFU
#define NUWA_SPMI_APID_MAP        0x2000U
#define NUWA_SPMI_OBS_EE_STRIDE   0x8000U
#define NUWA_SPMI_OBS_APID_STRIDE 0x20U
#define NUWA_SPMI_CHNL_STRIDE     0x1000U

#define NUWA_SPMI_CMD             0x00U
#define NUWA_SPMI_STATUS          0x08U
#define NUWA_SPMI_WDATA0          0x10U
#define NUWA_SPMI_RDATA0          0x18U
#define NUWA_SPMI_OP_EXT_WRITEL   0U
#define NUWA_SPMI_OP_EXT_READL    1U
#define NUWA_SPMI_STATUS_DONE     (1U << 0)
#define NUWA_SPMI_STATUS_ERRORS   0x0EU

#define NUWA_SDAM_PPID            0x071U
#define NUWA_REBOOT_CELL          0x48U
#define NUWA_REBOOT_MASK          0xFEU
#define NUWA_REBOOT_SHIFT         1U
#define NUWA_REBOOT_BOOTLOADER    2U
#define NUWA_SPMI_POLLS           100000U

// Fixed UEFI log regions from nuwaPkg MemoryMapLib.c
#define NUWA_UEFI_LOG_BASE        0x81CE4000ULL
#define NUWA_UEFI_LOG_SIZE        0x00010000U
#define NUWA_LOG_BUF_BASE         0xA7605000ULL
#define NUWA_LOG_BUF_SIZE         0x00008000U

STATIC
UINT32
NuwaSpmiCmd (
  IN UINT8  Op,
  IN UINT8  ByteAddr,
  IN UINT8  ByteCount
  )
{
  return ((UINT32)Op << 27) | ((UINT32)ByteAddr << 4) | (ByteCount & 7U);
}

STATIC
INTN
NuwaSpmiWait (
  IN UINTN  ChanBase
  )
{
  UINT32  Poll;
  UINT32  Status;

  for (Poll = 0; Poll < NUWA_SPMI_POLLS; ++Poll) {
    Status = MmioRead32 (ChanBase + NUWA_SPMI_STATUS);
    if ((Status & NUWA_SPMI_STATUS_DONE) != 0U) {
      return ((Status & NUWA_SPMI_STATUS_ERRORS) != 0U) ? 2 : 0;
    }
  }

  return 1;
}

STATIC
INTN
NuwaSpmiRead8 (
  IN  UINT32  Apid,
  IN  UINT8   ByteAddr,
  OUT UINT8   *Value
  )
{
  UINTN  ChanBase;
  INTN   Rc;

  ChanBase = (UINTN)(NUWA_SPMI_OBS_BASE +
                     (UINT64)NUWA_SPMI_OBS_EE_STRIDE * NUWA_SPMI_EE +
                     (UINT64)NUWA_SPMI_OBS_APID_STRIDE * Apid);
  MmioWrite32 (ChanBase + NUWA_SPMI_CMD, NuwaSpmiCmd (NUWA_SPMI_OP_EXT_READL, ByteAddr, 0));
  Rc = NuwaSpmiWait (ChanBase);
  if (Rc != 0) {
    return Rc;
  }

  *Value = (UINT8)MmioRead32 (ChanBase + NUWA_SPMI_RDATA0);
  return 0;
}

STATIC
INTN
NuwaSpmiWrite8 (
  IN UINT32  Apid,
  IN UINT8   ByteAddr,
  IN UINT8   Value
  )
{
  UINTN  ChanBase;

  ChanBase = (UINTN)(NUWA_SPMI_CHNLS_BASE + (UINT64)NUWA_SPMI_CHNL_STRIDE * Apid);
  MmioWrite32 (ChanBase + NUWA_SPMI_WDATA0, Value);
  MmioWrite32 (ChanBase + NUWA_SPMI_CMD, NuwaSpmiCmd (NUWA_SPMI_OP_EXT_WRITEL, ByteAddr, 0));
  return NuwaSpmiWait (ChanBase);
}

STATIC
INTN
NuwaSpmiSetBootloader (
  VOID
  )
{
  UINT32  Version;
  UINT32  Apids;
  UINT32  Index;
  INT32   FoundApid;
  UINT8   Before;
  UINT8   Next;
  UINT8   After;
  INTN    Rc;

  Version = MmioRead32 ((UINTN)NUWA_SPMI_CORE_BASE);
  if ((Version < NUWA_SPMI_VERSION_V7_MIN) || (Version >= NUWA_SPMI_VERSION_V8_MIN)) {
    return -1;
  }

  Apids = MmioRead32 ((UINTN)(NUWA_SPMI_CORE_BASE + NUWA_SPMI_FEATURES)) & NUWA_SPMI_APIDS_MASK;
  if ((Apids == 0U) || (Apids > 1024U)) {
    return -2;
  }

  FoundApid = -1;
  for (Index = 0; Index < Apids; ++Index) {
    UINT32  Map;
    UINT32  Owner;

    Map = MmioRead32 ((UINTN)(NUWA_SPMI_CORE_BASE + NUWA_SPMI_APID_MAP + 4U * Index));
    if ((Map == 0U) || (((Map >> 8) & 0xFFFU) != NUWA_SDAM_PPID)) {
      continue;
    }

    Owner = MmioRead32 ((UINTN)(NUWA_SPMI_CNFG_BASE + 4U * Index)) & 7U;
    if ((FoundApid < 0) || (Owner == NUWA_SPMI_EE)) {
      FoundApid = (INT32)Index;
    }
  }

  if (FoundApid < 0) {
    return -3;
  }

  Before = 0;
  Rc = NuwaSpmiRead8 ((UINT32)FoundApid, NUWA_REBOOT_CELL, &Before);
  if (Rc != 0) {
    return -10 - Rc;
  }

  Next = (UINT8)((Before & ~NUWA_REBOOT_MASK) | (NUWA_REBOOT_BOOTLOADER << NUWA_REBOOT_SHIFT));
  Rc = NuwaSpmiWrite8 ((UINT32)FoundApid, NUWA_REBOOT_CELL, Next);
  if (Rc != 0) {
    return -20 - Rc;
  }

  After = 0;
  Rc = NuwaSpmiRead8 ((UINT32)FoundApid, NUWA_REBOOT_CELL, &After);
  if (Rc != 0) {
    return -30 - Rc;
  }

  return (After == Next) ? 0 : -40;
}

STATIC
VOID
NuwaFlushPersistentLogs (
  VOID
  )
{
  WriteBackDataCacheRange ((VOID *)(UINTN)NUWA_UEFI_LOG_BASE, NUWA_UEFI_LOG_SIZE);
  WriteBackDataCacheRange ((VOID *)(UINTN)NUWA_LOG_BUF_BASE, NUWA_LOG_BUF_SIZE);
  MemoryFence ();
}

STATIC
BOOLEAN
NuwaIsBootloaderReason (
  IN UINTN       DataSize,
  IN CONST VOID  *ResetData OPTIONAL
  )
{
  STATIC CONST CHAR16  Target[] = L"bootloader";
  CONST CHAR16         *Str;
  UINTN                TargetChars;
  UINTN                Idx;

  if (ResetData == NULL) {
    return FALSE;
  }

  TargetChars = (sizeof (Target) / sizeof (CHAR16)) - 1U;
  if (DataSize < TargetChars * sizeof (CHAR16)) {
    return FALSE;
  }

  Str = (CONST CHAR16 *)ResetData;
  for (Idx = 0; Idx < TargetChars; ++Idx) {
    CHAR16  Ch = Str[Idx];
    if ((Ch >= L'A') && (Ch <= L'Z')) {
      Ch = (CHAR16)(Ch - L'A' + L'a');
    }

    if (Ch != Target[Idx]) {
      return FALSE;
    }
  }

  if ((DataSize >= (TargetChars + 1U) * sizeof (CHAR16)) && (Str[TargetChars] != L'\0')) {
    return FALSE;
  }

  return TRUE;
}

STATIC
VOID
NuwaRebootToBootloader (
  VOID
  )
{
  ARM_MONITOR_ARGS  Args;

  NuwaFlushPersistentLogs ();
  (VOID)NuwaSpmiSetBootloader ();

  // PSCI_1_1_FN64_SYSTEM_RESET2 (SYSTEM_WARM_RESET) preserves PMIC SDAM 0x7148
  // so ABL enters fastboot instead of offline charger mode.
  ZeroMem (&Args, sizeof (Args));
  Args.Arg0 = ARM_SMC_ID_PSCI_SYSTEM_RESET2_AARCH64;
  Args.Arg1 = 0;
  Args.Arg2 = 0;
  ArmMonitorCall (&Args);

  ResetWarm ();
  ResetCold ();
}

RETURN_STATUS
EFIAPI
NuwaResetSystemLibConstructor (
  VOID
  )
{
  return EFI_SUCCESS;
}

VOID
EFIAPI
ResetCold (
  VOID
  )
{
  ARM_MONITOR_ARGS  Args;

  NuwaFlushPersistentLogs ();
  ZeroMem (&Args, sizeof (Args));
  Args.Arg0 = ARM_SMC_ID_PSCI_SYSTEM_RESET;
  ArmMonitorCall (&Args);
}

VOID
EFIAPI
ResetWarm (
  VOID
  )
{
  ARM_MONITOR_ARGS  Args;

  NuwaFlushPersistentLogs ();
  ZeroMem (&Args, sizeof (Args));
  Args.Arg0 = ARM_SMC_ID_PSCI_FEATURES;
  Args.Arg1 = ARM_SMC_ID_PSCI_SYSTEM_RESET2_AARCH64;
  ArmMonitorCall (&Args);

  if (Args.Arg0 == ARM_SMC_PSCI_RET_SUCCESS) {
    ZeroMem (&Args, sizeof (Args));
    Args.Arg0 = ARM_SMC_ID_PSCI_SYSTEM_RESET2_AARCH64;
    Args.Arg1 = 0;
    ArmMonitorCall (&Args);
  } else {
    ResetCold ();
  }
}

VOID
EFIAPI
ResetShutdown (
  VOID
  )
{
  ARM_MONITOR_ARGS  Args;

  NuwaFlushPersistentLogs ();
  ZeroMem (&Args, sizeof (Args));
  Args.Arg0 = ARM_SMC_ID_PSCI_SYSTEM_OFF;
  ArmMonitorCall (&Args);
}

VOID
EFIAPI
ResetPlatformSpecific (
  IN UINTN  DataSize,
  IN VOID   *ResetData
  )
{
  if (NuwaIsBootloaderReason (DataSize, ResetData)) {
    NuwaRebootToBootloader ();
    return;
  }

  ResetCold ();
}

VOID
EFIAPI
ResetSystem (
  IN EFI_RESET_TYPE  ResetType,
  IN EFI_STATUS      ResetStatus,
  IN UINTN           DataSize,
  IN VOID            *ResetData OPTIONAL
  )
{
  // WatchdogTimerDxe invokes ResetSystem(EfiResetCold, EFI_TIMEOUT, ...).
  // Route UEFI watchdog expiration to fastboot so unmanned runs recover cleanly.
  if (ResetStatus == EFI_TIMEOUT) {
    NuwaRebootToBootloader ();
    return;
  }

  switch (ResetType) {
    case EfiResetWarm:
      ResetWarm ();
      break;

    case EfiResetCold:
      ResetCold ();
      break;

    case EfiResetShutdown:
      ResetShutdown ();
      return;

    case EfiResetPlatformSpecific:
      ResetPlatformSpecific (DataSize, ResetData);
      return;

    default:
      return;
  }
}
