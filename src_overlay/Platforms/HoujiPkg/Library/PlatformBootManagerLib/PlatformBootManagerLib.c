/** @file
  Minimal platform boot manager for the NoAVB Stage 2 payload.
  Boots the LinuxLoader application embedded in the Stage 2 FV.

  Copyright (c) 2026 noavb-houji14 contributors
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

STATIC CONST EFI_GUID  mLinuxLoaderFileGuid = {
  0xf536d559, 0x459f, 0x48fa, { 0x8b, 0xbc, 0x43, 0xb5, 0x54, 0xec, 0xae, 0x8d }
};

VOID
EFIAPI
PlatformBootManagerBeforeConsole (
  VOID
  )
{
}

VOID
EFIAPI
PlatformBootManagerAfterConsole (
  VOID
  )
{
  EFI_STATUS                        Status;
  EFI_LOADED_IMAGE_PROTOCOL        *LoadedImage;
  MEDIA_FW_VOL_FILEPATH_DEVICE_PATH FileNode;
  EFI_DEVICE_PATH_PROTOCOL         *DevicePath;
  EFI_BOOT_MANAGER_LOAD_OPTION      BootOption;

  Status = gBS->HandleProtocol (
                  gImageHandle,
                  &gEfiLoadedImageProtocolGuid,
                  (VOID **)&LoadedImage
                  );
  if (EFI_ERROR (Status) || LoadedImage->DeviceHandle == NULL) {
    return;
  }

  EfiInitializeFwVolDevicepathNode (&FileNode, &mLinuxLoaderFileGuid);
  DevicePath = AppendDevicePathNode (
                 DevicePathFromHandle (LoadedImage->DeviceHandle),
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
             L"LinuxLoader",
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

  // LinuxLoader should not return; reset if it fails to avoid an idle BDS loop.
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
