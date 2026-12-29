/** @file
  Entry point for GblPlatformDxe (houji / SM8650).

  Copyright (c) 2026 KodateMitsuru
  SPDX-License-Identifier: GPL-3.0-or-later
**/

#include "GblPlatformInternal.h"
#include <Guid/EventGroup.h>
#include <Library/ArmLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryMapHelperLib.h>
#include <Library/PcdLib.h>

#define GICD_ICPENDR1_OFFSET        0x0284ULL
#define GICD_ICACTIVER1_OFFSET      0x0384ULL
#define RPMH_RSC_SPI5_BIT           (1U << 5)
#define APSS_HM_RPMH_DRV2_OFFSET    0x01A20000ULL
#define RPMH_DRV_IRQ_ENABLE_OFF     0x0D00ULL
#define RPMH_DRV_IRQ_CLEAR_OFF      0x0D08ULL
#define RPMH_DRV_AMC_IRQ_EN_OFF     0x0D24ULL

CONST EFI_GUID gEfiDtFixupProtocolGuid = {
  0x60ed6ba9, 0xdfef, 0x4799, { 0xac, 0x7b, 0x75, 0xe0, 0xf8, 0x33, 0x45, 0x6c }
};

STATIC EFI_EVENT mEbsEvent    = NULL;
STATIC UINT64    mRpmhDrv2Base = 0;

/* SM8650 Stage 2 runs after Stage 1 already invoked SCM EBS, leaving RPMH DRV2
 * AMC-finished IRQ enable cleared and SPI 5 potentially stale in GICD. Restore
 * RPMH DRV2 IRQ enable at ExitBootServices so Linux qcom_rpmh receives TCS
 * completion IRQs cleanly on real silicon. */
STATIC VOID EFIAPI
GblPlatformExitBootServices (
  IN EFI_EVENT  Event,
  IN VOID      *Context
  )
{
  UINT64 GicdBase = FixedPcdGet64 (PcdGicDistributorBase);

  (VOID)Event;
  (VOID)Context;

  MmioWrite32 (GicdBase + GICD_ICPENDR1_OFFSET, RPMH_RSC_SPI5_BIT);
  MmioWrite32 (GicdBase + GICD_ICACTIVER1_OFFSET, RPMH_RSC_SPI5_BIT);
  if (mRpmhDrv2Base != 0) {
    MmioWrite32 (mRpmhDrv2Base + RPMH_DRV_IRQ_CLEAR_OFF, 0x01U);
    MmioWrite32 (mRpmhDrv2Base + RPMH_DRV_IRQ_ENABLE_OFF, 0x01U);
    MmioWrite32 (mRpmhDrv2Base + RPMH_DRV_AMC_IRQ_EN_OFF, 0x00010000U);
  }
  ArmDataSynchronizationBarrier ();
}

EFI_STATUS
EFIAPI
GblPlatformDxeInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE *SystemTable
  )
{
  EFI_HANDLE Handle = NULL;
  EFI_STATUS Status;

  (VOID)ImageHandle;
  (VOID)SystemTable;

  CacheStockAblArtifacts ();
  PopulateFastbootSerialFromStockAbl ();

  {
    ARM_MEMORY_REGION_DESCRIPTOR_EX ApssHm;
    if (!EFI_ERROR (LocateMemoryMapAreaByName ("APSS HM", &ApssHm)) &&
        ApssHm.Length > APSS_HM_RPMH_DRV2_OFFSET + 0x1000ULL) {
      mRpmhDrv2Base = ApssHm.Address + APSS_HM_RPMH_DRV2_OFFSET;
    }
  }

  (VOID)gBS->CreateEventEx (
               EVT_NOTIFY_SIGNAL,
               TPL_CALLBACK,
               GblPlatformExitBootServices,
               NULL,
               &gEfiEventExitBootServicesGuid,
               &mEbsEvent
               );

  Status = gBS->InstallMultipleProtocolInterfaces (
                  &Handle,
                  &gGblEfiBootMemoryProtocolGuid,       &gGblBootMemoryProtocol,
                  &gGblEfiBootControlProtocolGuid,      &gGblBootControlProtocol,
                  &gGblEfiOsConfigurationProtocolGuid,  &gGblOsConfigProtocol,
                  &gGblEfiAvbProtocolGuid,              &gGblAvbProtocol,
                  &gGblEfiDebugProtocolGuid,            &gGblDebugProtocol,
                  &gGblEfiAvfProtocolGuid,              &gGblAvfProtocol,
                  &gGblEfiFastbootProtocolGuid,         &gGblFastbootProtocol,
                  (EFI_GUID *)&gEfiDtFixupProtocolGuid, &gEfiDtFixupProtocol,
                  NULL
                  );
  DEBUG ((DEBUG_WARN, "GblPlatformDxe: installed 8 GBL/DT protocols (sn=%a) -> %r\n",
          gGblFastbootProtocol.SerialNumber, Status));
  return Status;
}
