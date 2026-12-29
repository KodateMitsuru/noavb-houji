/** @file
  Minimal platform boot manager for Stage 2.
  Boots GblBootApp embedded in the Stage 2 FV.

  Copyright (c) 2026 KodateMitsuru
  SPDX-License-Identifier: GPL-3.0-or-later
**/

#include <Uefi.h>

#include <Protocol/LoadedImage.h>

#include <Library/BaseMemoryLib.h>
#include <Library/DevicePathLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PlatformBootManagerLib.h>
#include <Library/UefiBootManagerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>

STATIC CONST EFI_GUID  mGblBootAppFileGuid = {
  0x4e6f4176, 0x6242, 0x6f6f, { 0x74, 0x41, 0x70, 0x70, 0x47, 0x62, 0x6c, 0x01 }
};

STATIC VOID
BootFvAppByGuid (
  IN EFI_HANDLE      DeviceHandle,
  IN CONST EFI_GUID *FileGuid,
  IN CONST CHAR16   *Description
  )
{
  EFI_STATUS                        Status;
  MEDIA_FW_VOL_FILEPATH_DEVICE_PATH FileNode;
  EFI_DEVICE_PATH_PROTOCOL         *DevicePath;
  EFI_BOOT_MANAGER_LOAD_OPTION      BootOption;

  EfiInitializeFwVolDevicepathNode (&FileNode, (EFI_GUID *)FileGuid);
  DevicePath = AppendDevicePathNode (
                 DevicePathFromHandle (DeviceHandle),
                 (EFI_DEVICE_PATH_PROTOCOL *)&FileNode
                 );
  if (DevicePath == NULL) {
    return;
  }

  Status = EfiBootManagerInitializeLoadOption (
             &BootOption,
             LoadOptionNumberUnassigned,
             LoadOptionTypeBoot,
             LOAD_OPTION_CATEGORY_APP | LOAD_OPTION_ACTIVE,
             (CHAR16 *)Description,
             DevicePath,
             NULL,
             0
             );
  FreePool (DevicePath);
  if (EFI_ERROR (Status)) {
    return;
  }

  EfiBootManagerBoot (&BootOption);
  EfiBootManagerFreeLoadOption (&BootOption);
}

VOID
EFIAPI
PlatformBootManagerBeforeConsole (
  VOID
  )
{
  EFI_HANDLE               *Handles = NULL;
  UINTN                     Count = 0, i;
  EFI_DEVICE_PATH_PROTOCOL *Dp = NULL;

  /* Register only non-GOP SimpleTextOut devices (SimpleTextInOutSerial) into ConOut
   * so ConSplitterDxe routes GBL Print()/ConOut to SerialPortLib without drawing
   * text over the boot splash framebuffer. */
  if (!EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiSimpleTextOutProtocolGuid, NULL, &Count, &Handles)) &&
      Handles != NULL) {
    for (i = 0; i < Count; i++) {
      VOID *Gop = NULL;
      if (!EFI_ERROR (gBS->HandleProtocol (Handles[i], &gEfiGraphicsOutputProtocolGuid, &Gop))) {
        continue;
      }
      if (!EFI_ERROR (gBS->HandleProtocol (Handles[i], &gEfiDevicePathProtocolGuid, (VOID **)&Dp)) &&
          Dp != NULL) {
        EfiBootManagerUpdateConsoleVariable (ConOut, Dp, NULL);
      }
    }
    FreePool (Handles);
  }
}

VOID
EFIAPI
PlatformBootManagerAfterConsole (
  VOID
  )
{
  EFI_STATUS                 Status;
  EFI_LOADED_IMAGE_PROTOCOL *LoadedImage;

  Status = gBS->HandleProtocol (
                  gImageHandle,
                  &gEfiLoadedImageProtocolGuid,
                  (VOID **)&LoadedImage
                  );
  if (EFI_ERROR (Status) || LoadedImage->DeviceHandle == NULL) {
    return;
  }

  BootFvAppByGuid (LoadedImage->DeviceHandle, &mGblBootAppFileGuid, L"GblBootApp");

#if !defined (MDEPKG_NDEBUG)
  Print (L"\r\n[BDS] GblBootApp returned; holding 10s before cold reset...\r\n");
  gBS->Stall (10000000U);
#endif
  // GblBootApp should not return; reset on fatal error to avoid an idle BDS loop.
  gRT->ResetSystem (EfiResetCold, EFI_SUCCESS, 0, NULL);
}

VOID
EFIAPI
PlatformBootManagerWaitCallback (
  UINT16  TimeoutRemain
  )
{
  (VOID)TimeoutRemain;
}

VOID
EFIAPI
PlatformBootManagerUnableToBoot (
  VOID
  )
{
  gRT->ResetSystem (EfiResetCold, EFI_SUCCESS, 0, NULL);
}
