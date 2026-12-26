/** @file

  Copyright (c) 2011-2017, ARM Limited. All rights reserved.

  SPDX-License-Identifier: BSD-2-Clause-Patent

**/

#include <PiPei.h>

#include <Library/CacheMaintenanceLib.h>
#include <Library/DebugAgentLib.h>
#include <Library/PrePiLib.h>
#include <Library/PrintLib.h>
#include <Library/PrePiHobListPointerLib.h>
#include <Library/TimerLib.h>
#include <Library/PerformanceLib.h>

#include <Ppi/GuidedSectionExtraction.h>
#include <Ppi/ArmMpCoreInfo.h>
#include <Ppi/SecPerformance.h>

#include "PrePi.h"

#include <Library/MemoryMapHelperLib.h>
#if defined(USE_SCREEN_FOR_SERIAL_OUTPUT) && (USE_SCREEN_FOR_SERIAL_OUTPUT == 1)
#include <Library/FrameBufferSerialPortLib.h>
#endif

#include <Library/ConfigurationMapHelperLib.h>
#include <Library/SecProtocolFinderLib.h>
#include <Guid/DxeMemoryProtectionSettings.h>
#include <Guid/MmMemoryProtectionSettings.h>

#define IS_XIP()  (((UINT64)FixedPcdGet64 (PcdFdBaseAddress) > mSystemMemoryEnd) ||\
                  ((FixedPcdGet64 (PcdFdBaseAddress) + FixedPcdGet32 (PcdFdSize)) <= FixedPcdGet64 (PcdSystemMemoryBase)))

UINT64  mSystemMemoryEnd = FixedPcdGet64 (PcdSystemMemoryBase) +
                           FixedPcdGet64 (PcdSystemMemorySize) - 1;

extern VOID _ModuleEntryPoint(VOID);
VOID PeiContinueBoot(VOID* ARGS);
VOID* PeiServiceTablePtr = NULL;

STATIC VOID
PatchXblCoreSecDtb (
  IN UINT64 FdtAddr
  )
{
  ARM_MEMORY_REGION_DESCRIPTOR_EX UefiFd;
  UINT64 Addr;
  UINT64 End;

  if (FdtAddr == 0 ||
      *(volatile UINT32 *)(UINTN)FdtAddr != 0xEDFE0DD0U) {
    return;
  }
  if (EFI_ERROR (LocateMemoryMapAreaByName ("FD Reserved I", &UefiFd)) &&
      EFI_ERROR (LocateMemoryMapAreaByName ("UEFI FD", &UefiFd))) {
    return;
  }
  Addr = UefiFd.Address + 0x1000;
  End = UefiFd.Address + UefiFd.Length;
  while (Addr + 0x100 < End) {
    if ((*(volatile UINT16 *)(UINTN)Addr == 0x5A56U) &&
        (*(volatile UINT16 *)(UINTN)(Addr + 2) == 0xAA64U) &&
        (*(volatile UINT16 *)(UINTN)(Addr + 4) > 0U) &&
        (*(volatile UINT16 *)(UINTN)(Addr + 4) < 4096U)) {
      /* Verify the 6-word init helper signature before patching known SecDtb slot. */
      if (Addr + 0x58f0ULL <= End) {
        CONST volatile UINT32 *W = (CONST volatile UINT32 *)(UINTN)(Addr + 0x58d8ULL);
        if ((W[0] == 0xA9BF7BFDU) &&
            (W[1] == 0x910003FDU) &&
            ((W[2] & 0xFC000000U) == 0x94000000U) &&
            ((W[3] & 0xFC000000U) == 0x94000000U) &&
            (W[4] == 0xA8C17BFDU) &&
            ((W[5] & 0xFC000000U) == 0x14000000U)) {
          UINT64 Target = Addr + 0x47320ULL;
          if (Target + sizeof (UINT64) <= End) {
            *(volatile UINT64 *)(UINTN)Target = FdtAddr;
            return;
          }
        }
      }
      /* Fallback: locate unique SecDtb global pointer via ADRP+LDR 64-bit references. */
      return;
    }
    Addr += 4;
  }
}
EFI_STATUS
GetPlatformPpi (
  IN  EFI_GUID  *PpiGuid,
  OUT VOID      **Ppi
  )
{
  UINTN                   PpiListSize;
  UINTN                   PpiListCount;
  EFI_PEI_PPI_DESCRIPTOR  *PpiList;
  UINTN                   Index;

  PpiListSize = 0;
  ArmPlatformGetPlatformPpiList (&PpiListSize, &PpiList);
  PpiListCount = PpiListSize / sizeof (EFI_PEI_PPI_DESCRIPTOR);
  for (Index = 0; Index < PpiListCount; Index++, PpiList++) {
    if (CompareGuid (PpiList->Guid, PpiGuid) == TRUE) {
      *Ppi = PpiList->Ppi;
      return EFI_SUCCESS;
    }
  }

  return EFI_NOT_FOUND;
}

VOID
PrePiMain (
  IN  UINT64  StartTimeStamp,
  IN  UINT64  AblFdtAddr
  )
{
  EFI_HOB_HANDOFF_INFO_TABLE  *HobList;
  ARM_MP_CORE_INFO_PPI        *ArmMpCoreInfoPpi;
  UINTN                       ArmCoreCount;
  ARM_CORE_INFO               *ArmCoreInfoTable;
  EFI_STATUS                  Status;
  CHAR8                       Buffer[100];
  UINTN                       CharCount;
  UINTN                       StacksSize;
  FIRMWARE_SEC_PERFORMANCE    Performance;

  DXE_MEMORY_PROTECTION_SETTINGS DxeSettings;
  MM_MEMORY_PROTECTION_SETTINGS  MmSettings;

  UINTN MemoryBase     = 0;
  UINTN UefiMemoryBase = 0;
  UINTN UefiMemorySize = 0;
  UINTN StacksBase     = 0;

  STATIC BOOLEAN              SchedulerBooted      = FALSE;
  UINT32                      EnableMultiThreading = 0;
  ARM_MEMORY_REGION_DESCRIPTOR_EX DxeHeap;
  ARM_MEMORY_REGION_DESCRIPTOR_EX UefiStack;
  ARM_MEMORY_REGION_DESCRIPTOR_EX UefiFd;

  Status = LocateMemoryMapAreaByName("DXE Heap", &DxeHeap);
  ASSERT_EFI_ERROR (Status);

  Status = LocateMemoryMapAreaByName("UEFI Stack", &UefiStack);
  ASSERT_EFI_ERROR (Status);

  Status = LocateMemoryMapAreaByName("UEFI FD", &UefiFd);
  ASSERT_EFI_ERROR (Status);

  // Declare UEFI region
  MemoryBase     = FixedPcdGet64(PcdSystemMemoryBase);
  UefiMemoryBase = DxeHeap.Address;
  UefiMemorySize = DxeHeap.Length;
  StacksBase     = UefiStack.Address;
  StacksSize     = UefiStack.Length;
  StacksBase     = UefiMemoryBase + UefiMemorySize - StacksSize;

  // If ensure the FD is either part of the System Memory or totally outside of the System Memory (XIP)
  ASSERT (
    IS_XIP () ||
    ((UefiFd.Address >= MemoryBase) &&
     ((UINT64)(UefiFd.Address + UefiFd.Length) <= (UINT64)mSystemMemoryEnd))
    );

  // Initialize the architecture specific bits
  ArchInitialize ();

  // Initialize the Serial Port
  SerialPortInitialize ();
#if defined(USE_SCREEN_FOR_SERIAL_OUTPUT) && (USE_SCREEN_FOR_SERIAL_OUTPUT == 1)
  FbConInitSilentBoot ();
#endif
  CharCount = AsciiSPrint (
                Buffer,
                sizeof (Buffer),
                "UEFI firmware (version %s built at %a on %a)\n\r",
                (CHAR16 *)PcdGetPtr (PcdFirmwareVersionString),
                __TIME__,
                __DATE__
                );

  SerialPortWrite ((UINT8 *)Buffer, CharCount);

  CharCount = AsciiSPrint (
                Buffer,
                sizeof (Buffer),
                "PrePi: ABL FDT handoff x0=0x%016lx\n\r",
                AblFdtAddr
                );
  SerialPortWrite ((UINT8 *)Buffer, CharCount);


  // Initialize the Debug Agent for Source Level Debugging
  InitializeDebugAgent (DEBUG_AGENT_INIT_POSTMEM_SEC, NULL, NULL);
  SaveAndSetDebugTimerInterrupt (TRUE);

  // Ensure no stale L1/L2/L3 cache lines survive in the HobList/DXE Heap
  // window before MemoryPeim()/InitMmu() enables cacheable MMU mappings.
  InvalidateDataCacheRange ((VOID *)UefiMemoryBase, 0x00100000U);
  ZeroMem ((VOID *)UefiMemoryBase, 0x00010000U);
  InvalidateDataCacheRange ((VOID *)UefiMemoryBase, 0x00100000U);

  // Declare the PI/UEFI memory region
  HobList = HobConstructor (
              (VOID *)UefiMemoryBase,
              UefiMemorySize,
              (VOID *)UefiMemoryBase,
              (VOID *)StacksBase // The top of the UEFI Memory is reserved for the stacks
              );
  PrePeiSetHobList (HobList);

  // Initialize MMU and Memory HOBs (Resource Descriptor HOBs)
  Status = MemoryPeim (UefiMemoryBase, UefiMemorySize);
  ASSERT_EFI_ERROR (Status);

  // Keep firmware SecDtb pointer populated; this is not a secondary-core
  // scheduler, it is required by stock Qualcomm firmware drivers.
  {
    UINT64 FirmwareFdt = 0;
    UINT64 CookieFdt = *(volatile UINT64 *)0x14680058;
    if ((CookieFdt >= 0x80000000ULL) &&
        (CookieFdt < 0x100000000ULL) &&
        ((CookieFdt & 3ULL) == 0) &&
        (*(volatile UINT32 *)(UINTN)CookieFdt == 0xEDFE0DD0)) {
      FirmwareFdt = CookieFdt;
    } else if (*(volatile UINT32 *)(UINTN)0x81A02800 == 0xEDFE0DD0) {
      FirmwareFdt = 0x81A02800;
    }
    PatchXblCoreSecDtb ((FirmwareFdt != 0) ? FirmwareFdt : AblFdtAddr);
  }

  BuildGuidDataHob (&gPakalaAblFdtHobGuid, &AblFdtAddr, sizeof (AblFdtAddr));

  BuildStackHob (StacksBase, StacksSize);

  // TODO: Call CpuPei as a library
  BuildCpuHob (ArmGetPhysicalAddressBits (), PcdGet8 (PcdPrePiCpuIoSize));

  if (ArmIsMpCore ()) {
    // Only MP Core platform need to produce gArmMpCoreInfoPpiGuid
    Status = GetPlatformPpi (&gArmMpCoreInfoPpiGuid, (VOID **)&ArmMpCoreInfoPpi);

    // On MP Core Platform we must implement the ARM MP Core Info PPI (gArmMpCoreInfoPpiGuid)
    ASSERT_EFI_ERROR (Status);

    // Build the MP Core Info Table
    ArmCoreCount = 0;
    Status       = ArmMpCoreInfoPpi->GetMpCoreInfo (&ArmCoreCount, &ArmCoreInfoTable);
    if (!EFI_ERROR (Status) && (ArmCoreCount > 0)) {
      // Build MPCore Info HOB
      BuildGuidDataHob (&gArmMpCoreInfoGuid, ArmCoreInfoTable, sizeof (ARM_CORE_INFO) * ArmCoreCount);
    }
  }

  // Store timer value logged at the beginning of firmware image execution
  Performance.ResetEnd = GetTimeInNanoSecond (StartTimeStamp);

  // Build SEC Performance Data Hob
  BuildGuidDataHob (&gEfiFirmwarePerformanceGuid, &Performance, sizeof (Performance));

  // Set the Boot Mode
  SetBootMode (ArmPlatformGetBootMode ());

  // Initialize Platform HOBs (CpuHob and FvHob)
  Status = PlatformPeim ();
  ASSERT_EFI_ERROR (Status);


  DxeSettings =
      (DXE_MEMORY_PROTECTION_SETTINGS)DXE_MEMORY_PROTECTION_SETTINGS_OFF;
  MmSettings =
      (MM_MEMORY_PROTECTION_SETTINGS)MM_MEMORY_PROTECTION_SETTINGS_OFF;

  BuildGuidDataHob(
      &gDxeMemoryProtectionSettingsGuid, &DxeSettings, sizeof(DxeSettings));

  BuildGuidDataHob(
      &gMmMemoryProtectionSettingsGuid, &MmSettings, sizeof(MmSettings));

  // Now, the HOB List has been initialized, we can register performance information
  PERF_START (NULL, "PEI", NULL, StartTimeStamp);

  // SEC phase needs to run library constructors by hand.
  ProcessLibraryConstructorList ();
  // Try start scheduler
  Status = LocateConfigurationMapUINT32ByName("EnableMultiThreading", &EnableMultiThreading);
  if (!EFI_ERROR(Status) && EnableMultiThreading && !SchedulerBooted){
    SchedulerBooted = TRUE;
    PeiServiceTablePtr = (VOID *)ArmReadTpidrurw();
    StartUpScheduler(PeiContinueBoot, &_ModuleEntryPoint);
  }

  PeiContinueBoot(NULL);
}

VOID
PeiContinueBoot(VOID* ARGS)
{
  EFI_STATUS Status;

  // UEFI/DXE runs with IRQs masked; TE scheduler may have unmasked them.
  ArmDisableInterrupts ();

  // Restore Service Table if needed
  if (PeiServiceTablePtr != NULL)
    ArmWriteTpidrurw((UINTN)PeiServiceTablePtr);
  // Assume the FV that contains the SEC (our code) also contains a compressed FV.
  Status = DecompressFirstFv ();
  ASSERT_EFI_ERROR (Status);

  // Load the DXE Core and transfer control to it

  Status = LoadDxeCoreFromFv (NULL, 0);
  ASSERT_EFI_ERROR (Status);
}

VOID
CEntryPoint (
  IN UINTN   MpId,
  IN UINT64  AblFdtAddr
  )
{
  UINT64  StartTimeStamp;
  EFI_STATUS Status;
  ARM_MEMORY_REGION_DESCRIPTOR_EX UefiFd;

  // Initialize the platform specific controllers
  ArmPlatformInitialize (0);

  if (PerformanceMeasurementEnabled ()) {
    // Initialize the Timer Library to setup the Timer HW controller
    TimerConstructor ();
    // We cannot call yet the PerformanceLib because the HOB List has not been initialized
    StartTimeStamp = GetPerformanceCounter ();
  } else {
    StartTimeStamp = 0;
  }

  // Data Cache enabled on Primary core when MMU is enabled.
  ArmDisableDataCache ();
  // Invalidate instruction cache
  ArmInvalidateInstructionCache ();
  // Enable Instruction Caches on all cores.
  ArmEnableInstructionCache ();

  // Define the Global Variable region when we are not running in XIP
  if (!IS_XIP ()) {
    if (ArmIsMpCore ()) {
      // Signal the Global Variable Region is defined (event: ARM_CPU_EVENT_DEFAULT)
      ArmCallSEV ();
    }
  }

  Status = LocateMemoryMapAreaByName("UEFI FD", &UefiFd);
  ASSERT_EFI_ERROR (Status);

  InvalidateDataCacheRange (
    (VOID *)UefiFd.Address,
    UefiFd.Length
    );

  // Goto primary Main.
  PrePiMain (StartTimeStamp, AblFdtAddr);

  // DXE Core should always load and never return
  ASSERT (FALSE);
}
////////////////////////////////////////////
// Patch: call lk scheduler related function.
VOID
SecondaryCoreCEntry (
  IN UINTN CpuIdx
  )
{
  // Jump to the secondary entry we found in XBL Sec
  BootSecondaryCpu (CpuIdx);
}
////////////////////////////////////////////
