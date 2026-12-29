/** @file
  Unattended safety fallback for nuwa UEFI:
    1. Installs AArch64 unhandled synchronous & SError exception handlers via
       EFI_CPU_ARCH_PROTOCOL with graded recursion protection that dump
       ELR/ESR/FAR/SP/LR to serial + AdvancedLogger, flush D-cache, and reboot
       to fastboot via ResetPlatformSpecific(L"bootloader").
    2. Registers an EFI_RESET_NOTIFICATION_PROTOCOL handler to intercept
       UEFI Watchdog expiration (ResetStatus == EFI_TIMEOUT) and route it to
       ResetPlatformSpecific(L"bootloader") instead of ResetCold().
    3. Wraps gUniXNULoaderProtocolGuid->Boot (DarwinBoot) to arm a 90s UEFI
       watchdog (preventing silent black-screen hangs before ExitBootServices)
       and catch any failed Boot() return by flushing logs and rebooting to
       fastboot.

  Copyright (c) 2026, UniXNU-nuwa contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/DebugLib.h>
#include <Library/PrintLib.h>
#include <Library/ResetSystemLib.h>
#include <Library/SerialPortLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Protocol/Cpu.h>
#include <Protocol/DebugSupport.h>
#include <Protocol/ResetNotification.h>
#include <Protocol/UniXNULoader.h>

STATIC CONST CHAR16       mBootloaderReason[]   = L"bootloader";
STATIC volatile UINT32    mExceptionDepth       = 0;
STATIC volatile BOOLEAN   mInWatchdogRedirect   = FALSE;
STATIC UNIXNU_LOADER_BOOT mOrigLoaderBoot       = NULL;
STATIC VOID               *mLoaderNotifyReg     = NULL;
STATIC VOID               *mResetNotifyReg      = NULL;

// 90 seconds covers slow initrd/kernel loading while catching silent hangs.
// Successful DarwinBoot calls ExitBootServices(), which disarms UEFI timers.
#define NUWA_LOADER_WATCHDOG_SECS  90U

STATIC
VOID
NuwaRebootBootloaderDirect (
  VOID
  )
{
  WriteBackDataCache ();
  MemoryFence ();
  ResetPlatformSpecific (sizeof (mBootloaderReason), (VOID *)mBootloaderReason);
  ResetCold ();
  CpuDeadLoop ();
}

STATIC
VOID
NuwaRebootBootloaderViaRt (
  IN EFI_STATUS  ReasonStatus
  )
{
  WriteBackDataCache ();
  MemoryFence ();

  if ((gRT != NULL) && (gRT->ResetSystem != NULL)) {
    gRT->ResetSystem (
           EfiResetPlatformSpecific,
           ReasonStatus,
           sizeof (mBootloaderReason),
           (VOID *)mBootloaderReason
           );
  }

  NuwaRebootBootloaderDirect ();
}

STATIC
VOID
EFIAPI
NuwaUnhandledExceptionHandler (
  IN     EFI_EXCEPTION_TYPE  ExceptionType,
  IN OUT EFI_SYSTEM_CONTEXT  SystemContext
  )
{
  CHAR8                          Buf[256];
  UINTN                          Len;
  EFI_SYSTEM_CONTEXT_AARCH64     *Ctx;
  UINT32                         Depth;

  Depth = __atomic_add_fetch (&mExceptionDepth, 1U, __ATOMIC_ACQ_REL);
  if (Depth >= 2U) {
    // Skip all SerialPortWrite()/DEBUG() calls in recursive exceptions so a
    // faulted UART/clock cannot re-enter, and never hang in CpuDeadLoop().
    WriteBackDataCache ();
    MemoryFence ();
    ResetCold ();
    {
      register UINT64 X0 __asm__ ("x0") = 0x84000009ULL; /* PSCI SYSTEM_RESET */
      __asm__ volatile ("smc #0" : "+r"(X0) : : "memory");
    }
    return;
  }

  Ctx = SystemContext.SystemContextAArch64;

  if (Ctx != NULL) {
    Len = AsciiSPrint (
            Buf,
            sizeof (Buf),
            "\r\n[nuwa-fallback] Unhandled AArch64 exception type=%d ELR=0x%016lx ESR=0x%016lx FAR=0x%016lx SP=0x%016lx LR=0x%016lx -> fastboot\r\n",
            (INT32)ExceptionType,
            Ctx->ELR,
            Ctx->ESR,
            Ctx->FAR,
            Ctx->SP,
            Ctx->LR
            );
  } else {
    Len = AsciiSPrint (
            Buf,
            sizeof (Buf),
            "\r\n[nuwa-fallback] Unhandled AArch64 exception type=%d (null ctx) -> fastboot\r\n",
            (INT32)ExceptionType
            );
  }

  SerialPortWrite ((UINT8 *)Buf, Len);
  DEBUG ((DEBUG_ERROR, "%a", Buf));

  // In exception context, bypass gRT->ResetSystem() notifications and go
  // directly to ResetPlatformSpecific(L"bootloader") to avoid re-entrant faults.
  NuwaRebootBootloaderDirect ();
}

STATIC
VOID
EFIAPI
NuwaResetNotification (
  IN EFI_RESET_TYPE  ResetType,
  IN EFI_STATUS      ResetStatus,
  IN UINTN           DataSize,
  IN VOID            *ResetData OPTIONAL
  )
{
  // WatchdogTimerDxe invokes gRT->ResetSystem(EfiResetCold, EFI_TIMEOUT, ...).
  // Intercept before ResetSystemRuntimeDxe dispatches ResetCold() and redirect
  // to fastboot so unattended hangs recover cleanly.
  if ((ResetStatus == EFI_TIMEOUT) && !mInWatchdogRedirect) {
    STATIC CONST CHAR8  WdgMsg[] = "\r\n[nuwa-fallback] UEFI watchdog timeout -> fastboot\r\n";
    mInWatchdogRedirect = TRUE;
    SerialPortWrite ((UINT8 *)WdgMsg, sizeof (WdgMsg) - 1U);
    DEBUG ((DEBUG_ERROR, "%a", WdgMsg));
    NuwaRebootBootloaderDirect ();
  }
}

STATIC
VOID
NuwaTryRegisterResetNotify (
  VOID
  )
{
  EFI_STATUS                       Status;
  EFI_RESET_NOTIFICATION_PROTOCOL  *ResetNotify;

  ResetNotify = NULL;
  Status = gBS->LocateProtocol (&gEfiResetNotificationProtocolGuid, NULL, (VOID **)&ResetNotify);
  if (EFI_ERROR (Status) || (ResetNotify == NULL) || (ResetNotify->RegisterResetNotify == NULL)) {
    return;
  }

  Status = ResetNotify->RegisterResetNotify (ResetNotify, NuwaResetNotification);
  if (!EFI_ERROR (Status)) {
    DEBUG ((DEBUG_INFO, "[nuwa-fallback] Registered ResetNotification watchdog->fastboot filter\n"));
  }
}

STATIC
VOID
EFIAPI
NuwaResetProtocolNotify (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  NuwaTryRegisterResetNotify ();
}

STATIC
EFI_STATUS
EFIAPI
NuwaLoaderBootWrapper (
  IN UNIXNU_LOADER_PROTOCOL            *This,
  IN CONST UNIXNU_LOADER_BOOT_REQUEST  *Request
  )
{
  EFI_STATUS  Status;
  CHAR8       Buf[160];
  UINTN       Len;

  if (mOrigLoaderBoot == NULL) {
    NuwaRebootBootloaderViaRt (EFI_UNSUPPORTED);
    return EFI_UNSUPPORTED;
  }

  // Arm UEFI watchdog before DarwinBoot executes. If Boot() succeeds,
  // ExitBootServices() stops UEFI timer events cleanly.
  if (gBS != NULL) {
    Status = gBS->SetWatchdogTimer (
                    NUWA_LOADER_WATCHDOG_SECS,
                    0x10000ULL,
                    sizeof (mBootloaderReason),
                    (CHAR16 *)mBootloaderReason
                    );
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR, "[nuwa-fallback] SetWatchdogTimer failed: %r\n", Status));
    }
  }

  Status = mOrigLoaderBoot (This, Request);

  // DarwinBoot::Boot() returns ONLY on failure.
  Len = AsciiSPrint (
          Buf,
          sizeof (Buf),
          "\r\n[nuwa-fallback] DarwinBoot failed (%r) -> rebooting to fastboot\r\n",
          Status
          );
  SerialPortWrite ((UINT8 *)Buf, Len);
  DEBUG ((DEBUG_ERROR, "%a", Buf));

  if (gBS != NULL) {
    gBS->Stall (1500000U);
  }

  NuwaRebootBootloaderViaRt (Status);
  return Status;
}

STATIC
VOID
NuwaTryHookLoaderProtocol (
  VOID
  )
{
  EFI_STATUS              Status;
  UNIXNU_LOADER_PROTOCOL  *Loader;

  if (mOrigLoaderBoot != NULL) {
    return;
  }

  Loader = NULL;
  Status = gBS->LocateProtocol (&gUniXNULoaderProtocolGuid, NULL, (VOID **)&Loader);
  if (EFI_ERROR (Status) || (Loader == NULL) || (Loader->Boot == NULL)) {
    return;
  }

  if (Loader->Boot == NuwaLoaderBootWrapper) {
    return;
  }

  mOrigLoaderBoot = Loader->Boot;
  Loader->Boot    = NuwaLoaderBootWrapper;
  DEBUG ((DEBUG_INFO, "[nuwa-fallback] Hooked UniXNULoaderProtocol->Boot (watchdog=%us)\n", NUWA_LOADER_WATCHDOG_SECS));
}

STATIC
VOID
EFIAPI
NuwaLoaderProtocolNotify (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  NuwaTryHookLoaderProtocol ();
}

EFI_STATUS
EFIAPI
NuwaCrashFallbackDxeEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS             Status;
  EFI_CPU_ARCH_PROTOCOL  *CpuArch;
  EFI_EVENT              Event;
  EFI_EVENT              ResetEvent;

  CpuArch = NULL;
  Status  = gBS->LocateProtocol (&gEfiCpuArchProtocolGuid, NULL, (VOID **)&CpuArch);
  if (!EFI_ERROR (Status) && (CpuArch != NULL)) {
    // Clear any prior default handler before registering our fastboot fallback.
    (VOID)CpuArch->RegisterInterruptHandler (CpuArch, EXCEPT_AARCH64_SYNCHRONOUS_EXCEPTIONS, NULL);
    Status = CpuArch->RegisterInterruptHandler (
                        CpuArch,
                        EXCEPT_AARCH64_SYNCHRONOUS_EXCEPTIONS,
                        NuwaUnhandledExceptionHandler
                        );
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_WARN, "[nuwa-fallback] Register SYNC handler failed: %r\n", Status));
    }

    (VOID)CpuArch->RegisterInterruptHandler (CpuArch, EXCEPT_AARCH64_SERROR, NULL);
    Status = CpuArch->RegisterInterruptHandler (
                        CpuArch,
                        EXCEPT_AARCH64_SERROR,
                        NuwaUnhandledExceptionHandler
                        );
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_WARN, "[nuwa-fallback] Register SERROR handler failed: %r\n", Status));
    }
  }

  // Register watchdog->fastboot redirect via ResetNotificationProtocol.
  NuwaTryRegisterResetNotify ();
  Status = gBS->CreateEvent (
                  EVT_NOTIFY_SIGNAL,
                  TPL_CALLBACK,
                  NuwaResetProtocolNotify,
                  NULL,
                  &ResetEvent
                  );
  if (!EFI_ERROR (Status)) {
    Status = gBS->RegisterProtocolNotify (
                    &gEfiResetNotificationProtocolGuid,
                    ResetEvent,
                    &mResetNotifyReg
                    );
    if (EFI_ERROR (Status)) {
      gBS->CloseEvent (ResetEvent);
    }
  }

  // Hook DarwinBoot if already installed, and register a notify if it loads later.
  NuwaTryHookLoaderProtocol ();
  if (mOrigLoaderBoot == NULL) {
    Status = gBS->CreateEvent (
                    EVT_NOTIFY_SIGNAL,
                    TPL_CALLBACK,
                    NuwaLoaderProtocolNotify,
                    NULL,
                    &Event
                    );
    if (!EFI_ERROR (Status)) {
      Status = gBS->RegisterProtocolNotify (
                      &gUniXNULoaderProtocolGuid,
                      Event,
                      &mLoaderNotifyReg
                      );
      if (EFI_ERROR (Status)) {
        gBS->CloseEvent (Event);
      }
    }
  }

  return EFI_SUCCESS;
}
