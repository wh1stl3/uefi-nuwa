/** @file
  Unattended safety fallback for nuwa UEFI:
    1. Installs AArch64 unhandled synchronous & SError exception handlers via
       EFI_CPU_ARCH_PROTOCOL that dump ELR/ESR/FAR/SP/LR to serial +
       AdvancedLogger, flush D-cache, and reboot to fastboot via
       ResetSystem(EfiResetPlatformSpecific, ..., L"bootloader").
    2. Wraps gUniXNULoaderProtocolGuid->Boot (DarwinBoot) to arm a 90s UEFI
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
#include <Protocol/UniXNULoader.h>

STATIC CONST CHAR16       mBootloaderReason[] = L"bootloader";
STATIC volatile BOOLEAN   mInException        = FALSE;
STATIC UNIXNU_LOADER_BOOT mOrigLoaderBoot     = NULL;
STATIC VOID               *mLoaderNotifyReg   = NULL;

// 90 seconds covers slow initrd/kernel loading while catching silent hangs.
// Successful DarwinBoot calls ExitBootServices(), which disarms UEFI timers.
#define NUWA_LOADER_WATCHDOG_SECS  90U

STATIC
VOID
NuwaRebootBootloaderNow (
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

  ResetPlatformSpecific (sizeof (mBootloaderReason), (VOID *)mBootloaderReason);
  CpuDeadLoop ();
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

  if (mInException) {
    STATIC CONST CHAR8  RecMsg[] = "\r\n[nuwa-fallback] recursive exception -> fastboot\r\n";
    SerialPortWrite ((UINT8 *)RecMsg, sizeof (RecMsg) - 1U);
    NuwaRebootBootloaderNow (EFI_ABORTED);
    return;
  }

  mInException = TRUE;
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

  NuwaRebootBootloaderNow (EFI_ABORTED);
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
    NuwaRebootBootloaderNow (EFI_UNSUPPORTED);
    return EFI_UNSUPPORTED;
  }

  // Arm UEFI watchdog before DarwinBoot executes. If Boot() succeeds,
  // ExitBootServices() stops UEFI timer events cleanly.
  if (gBS != NULL) {
    (VOID)gBS->SetWatchdogTimer (
                 NUWA_LOADER_WATCHDOG_SECS,
                 0x10000ULL,
                 sizeof (mBootloaderReason),
                 (CHAR16 *)mBootloaderReason
                 );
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

  NuwaRebootBootloaderNow (Status);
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
