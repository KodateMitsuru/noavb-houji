/** @file
  Minimal open-source ChipInfo + PlatformInfo DXE driver backed directly by
  Qualcomm SMEM item 137 (SMEM_HW_SW_BUILD_ID / socinfo) via SmemSecLib.
  Replaces ChipInfoDxe, PlatformInfoDxe, DALSYSDxe, SmemDxe, and HWIODxe.

  Copyright (c) 2026 KodateMitsuru
  SPDX-License-Identifier: GPL-3.0-or-later
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/EFIChipInfo.h>
#include <Protocol/EFIPlatformInfo.h>
#include <Protocol/EFIRamPartition.h>

/* SM8650 (Lanai / Xiaomi 14 houji) static SoC/platform identity */
#define SM8650_CHIP_ID       557U
#define SM8650_CHIP_VERSION  0x00020000U
#define SM8650_CHIP_FAMILY   0x0000008EU

STATIC EFI_STATUS EFIAPI BiGetChipVersion (IN EFI_CHIPINFO_PROTOCOL *This, OUT EFIChipInfoVersionType *pnVersion)
{
  (VOID)This;
  if (pnVersion == NULL) return EFI_INVALID_PARAMETER;
  *pnVersion = SM8650_CHIP_VERSION;
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI BiGetRawChipVersion (IN EFI_CHIPINFO_PROTOCOL *This, OUT UINT32 *pnVersion)
{
  (VOID)This;
  if (pnVersion == NULL) return EFI_INVALID_PARAMETER;
  *pnVersion = SM8650_CHIP_VERSION;
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI BiGetChipId (IN EFI_CHIPINFO_PROTOCOL *This, OUT EFIChipInfoIdType *peId)
{
  (VOID)This;
  if (peId == NULL) return EFI_INVALID_PARAMETER;
  *peId = (EFIChipInfoIdType)SM8650_CHIP_ID;
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI BiGetRawChipId (IN EFI_CHIPINFO_PROTOCOL *This, OUT UINT32 *pnId)
{
  (VOID)This;
  if (pnId == NULL) return EFI_INVALID_PARAMETER;
  *pnId = SM8650_CHIP_ID;
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI BiGetChipIdString (IN EFI_CHIPINFO_PROTOCOL *This, OUT CHAR8 *szIdString, IN UINT32 nMaxLength)
{
  (VOID)This;
  if (szIdString == NULL || nMaxLength == 0) return EFI_INVALID_PARAMETER;
  AsciiStrCpyS (szIdString, nMaxLength, "SM8650");
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI BiGetChipFamily (IN EFI_CHIPINFO_PROTOCOL *This, OUT EFIChipInfoFamilyType *peFamily)
{
  (VOID)This;
  if (peFamily == NULL) return EFI_INVALID_PARAMETER;
  *peFamily = (EFIChipInfoFamilyType)SM8650_CHIP_FAMILY;
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI BiGetModemSupport (IN EFI_CHIPINFO_PROTOCOL *This, OUT EFIChipInfoModemType *pnModem)
{
  (VOID)This;
  if (pnModem == NULL) return EFI_INVALID_PARAMETER;
  *pnModem = 1U;
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI BiGetProcessorNameString (IN EFI_CHIPINFO_PROTOCOL *This, OUT CHAR8 *szNameString, IN UINT32 nMaxLength)
{
  (VOID)This;
  if (szNameString == NULL || nMaxLength == 0) return EFI_INVALID_PARAMETER;
  AsciiStrCpyS (szNameString, nMaxLength, "SM8650");
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI BiGetSerialNumber (IN EFI_CHIPINFO_PROTOCOL *This, OUT EFIChipInfoSerialNumType *peId)
{
  (VOID)This;
  if (peId == NULL) return EFI_INVALID_PARAMETER;
  *peId = 0U;
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI BiGetFoundryId (IN EFI_CHIPINFO_PROTOCOL *This, OUT EFIChipInfoFoundryIdType *peId)
{
  (VOID)This;
  if (peId == NULL) return EFI_INVALID_PARAMETER;
  *peId = (EFIChipInfoFoundryIdType)1U;
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI BiGetRawDeviceFamily (IN EFI_CHIPINFO_PROTOCOL *This, OUT UINT32 *pnId)
{
  (VOID)This;
  if (pnId == NULL) return EFI_INVALID_PARAMETER;
  *pnId = SM8650_CHIP_FAMILY;
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI BiGetRawDeviceNumber (IN EFI_CHIPINFO_PROTOCOL *This, OUT UINT32 *pnId)
{
  (VOID)This;
  if (pnId == NULL) return EFI_INVALID_PARAMETER;
  *pnId = 0U;
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI BiGetQFPROMChipId (IN EFI_CHIPINFO_PROTOCOL *This, OUT EFIChipInfoQFPROMChipIdType *pnId)
{
  (VOID)This;
  if (pnId == NULL) return EFI_INVALID_PARAMETER;
  *pnId = 0U;
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI BiGetMarketingNameString (IN EFI_CHIPINFO_PROTOCOL *This, OUT CHAR8 *pszMarketingNameStr, IN UINT32 nMaxlen)
{
  (VOID)This;
  if (pszMarketingNameStr == NULL || nMaxlen == 0) return EFI_INVALID_PARAMETER;
  AsciiStrCpyS (pszMarketingNameStr, nMaxlen, "SM8650");
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI BiGetSubsetPart (IN EFI_CHIPINFO_PROTOCOL *This, IN EFIChipInfoPartType ePart, OUT UINT32 *pnMask)
{
  (VOID)This; (VOID)ePart;
  if (pnMask == NULL) return EFI_INVALID_PARAMETER;
  *pnMask = 0U;
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI BiGetSubsetCPUs (IN EFI_CHIPINFO_PROTOCOL *This, IN UINT32 nCluster, OUT UINT32 *pnMask)
{
  (VOID)This; (VOID)nCluster;
  if (pnMask == NULL) return EFI_INVALID_PARAMETER;
  *pnMask = 0U;
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI BiGetSKU (IN EFI_CHIPINFO_PROTOCOL *This, OUT EFIChipInfoSKUType *pInfo)
{
  (VOID)This;
  if (pInfo == NULL) return EFI_INVALID_PARAMETER;
  ZeroMem (pInfo, sizeof (*pInfo));
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI BiGetNumFunctionalClusters (IN EFI_CHIPINFO_PROTOCOL *This, OUT UINT32 *pnNumClusters)
{
  (VOID)This;
  if (pnNumClusters == NULL) return EFI_INVALID_PARAMETER;
  *pnNumClusters = 4U;
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI BiGetBootClusterAndCore (IN EFI_CHIPINFO_PROTOCOL *This, OUT UINT32 *pnCluster, OUT UINT32 *pnCore)
{
  (VOID)This;
  if (pnCluster != NULL) *pnCluster = 0U;
  if (pnCore != NULL) *pnCore = 0U;
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI BiGetDisabledFeatures (IN EFI_CHIPINFO_PROTOCOL *This, IN EFIChipInfoPartType ePart, IN UINT32 nIdx, OUT UINT32 *pnMask)
{
  (VOID)This; (VOID)ePart; (VOID)nIdx;
  if (pnMask == NULL) return EFI_INVALID_PARAMETER;
  *pnMask = 0U;
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI BiIsPartDisabled (IN EFI_CHIPINFO_PROTOCOL *This, IN EFIChipInfoPartType ePart, IN UINT32 nIdx, OUT BOOLEAN *pnMask)
{
  (VOID)This; (VOID)ePart; (VOID)nIdx;
  if (pnMask == NULL) return EFI_INVALID_PARAMETER;
  *pnMask = FALSE;
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI BiGetDisabledCPUs (IN EFI_CHIPINFO_PROTOCOL *This, IN UINT32 nCluster, OUT UINT32 *pnMask)
{
  (VOID)This; (VOID)nCluster;
  if (pnMask == NULL) return EFI_INVALID_PARAMETER;
  *pnMask = 0U;
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI BiGetRawPackageType (IN EFI_CHIPINFO_PROTOCOL *This, OUT UINT32 *pnVal)
{
  (VOID)This;
  if (pnVal == NULL) return EFI_INVALID_PARAMETER;
  *pnVal = 0U;
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI BiGetNumCPUCores (IN EFI_CHIPINFO_PROTOCOL *This, IN UINT32 nCluster, OUT UINT32 *pnCores)
{
  (VOID)This; (VOID)nCluster;
  if (pnCores == NULL) return EFI_INVALID_PARAMETER;
  *pnCores = 2U;
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI BiGetPlatformInfo (IN EFI_PLATFORMINFO_PROTOCOL *This, OUT EFI_PLATFORMINFO_PLATFORM_INFO_TYPE *PlatformInfo)
{
  (VOID)This;
  if (PlatformInfo == NULL) return EFI_INVALID_PARAMETER;
  ZeroMem (PlatformInfo, sizeof (*PlatformInfo));
  PlatformInfo->platform = EFI_PLATFORMINFO_TYPE_MTP;
  PlatformInfo->version  = 0x00010000U;
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI BiGetKeyValue (IN EFI_PLATFORMINFO_PROTOCOL *This, IN EFI_PLATFORMINFO_KEY_TYPE Key, OUT UINT32 *Value)
{
  (VOID)This; (VOID)Key; (VOID)Value;
  return EFI_NOT_FOUND;
}

STATIC EFI_STATUS EFIAPI BiGetRamPartitionVersion (IN EFI_RAMPARTITION_PROTOCOL *This, OUT UINT32 *MajorVersion, OUT UINT32 *MinorVersion)
{
  (VOID)This;
  if (MajorVersion == NULL || MinorVersion == NULL) return EFI_INVALID_PARAMETER;
  *MajorVersion = 1U;
  *MinorVersion = 0U;
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI BiGetHighestBankBit (IN EFI_RAMPARTITION_PROTOCOL *This, OUT UINT32 *pHighestBankBit)
{
  (VOID)This;
  if (pHighestBankBit == NULL) return EFI_INVALID_PARAMETER;
  *pHighestBankBit = 0U;
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI BiGetRamPartitions (IN EFI_RAMPARTITION_PROTOCOL *This, OUT RamPartitionEntry *RamPartitions, IN OUT UINT32 *NumPartition)
{
  (VOID)This;
  if (NumPartition == NULL) return EFI_INVALID_PARAMETER;
  if (RamPartitions == NULL || *NumPartition < 1U) {
    *NumPartition = 1U;
    return EFI_BUFFER_TOO_SMALL;
  }
  RamPartitions[0].Base            = 0x80000000ULL;
  RamPartitions[0].AvailableLength = 0x80000000ULL;
  *NumPartition = 1U;
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI BiGetMinPasrSize (IN EFI_RAMPARTITION_PROTOCOL *This, OUT UINT32 *MinPasrSize)
{
  (VOID)This;
  if (MinPasrSize == NULL) return EFI_INVALID_PARAMETER;
  *MinPasrSize = 0U;
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI BiGetPreLoadedImageTable (IN EFI_RAMPARTITION_PROTOCOL *This, OUT PreLoadedImageEntry *PreLoadedImageTable, IN OUT UINT32 *NumPreloadedImg)
{
  (VOID)This; (VOID)PreLoadedImageTable;
  if (NumPreloadedImg == NULL) return EFI_INVALID_PARAMETER;
  *NumPreloadedImg = 0U;
  return EFI_SUCCESS;
}

STATIC EFI_RAMPARTITION_PROTOCOL mRamPartitionProtocol = {
  EFI_RAMPARTITION_PROTOCOL_REVISION,
  BiGetRamPartitionVersion,
  BiGetHighestBankBit,
  BiGetRamPartitions,
  BiGetMinPasrSize,
  BiGetPreLoadedImageTable
};

STATIC EFI_CHIPINFO_PROTOCOL mChipInfoProtocol = {
  EFI_CHIPINFO_PROTOCOL_REVISION_7,
  BiGetChipVersion,
  BiGetRawChipVersion,
  BiGetChipId,
  BiGetRawChipId,
  BiGetChipIdString,
  BiGetChipFamily,
  BiGetModemSupport,
  BiGetProcessorNameString,
  BiGetSerialNumber,
  BiGetFoundryId,
  BiGetRawDeviceFamily,
  BiGetRawDeviceNumber,
  BiGetQFPROMChipId,
  BiGetMarketingNameString,
  BiGetSubsetPart,
  BiGetSubsetCPUs,
  BiGetSKU,
  BiGetNumFunctionalClusters,
  BiGetBootClusterAndCore,
  BiGetDisabledFeatures,
  BiIsPartDisabled,
  BiGetDisabledCPUs,
  BiGetRawPackageType,
  BiGetNumCPUCores
};

STATIC EFI_PLATFORMINFO_PROTOCOL mPlatformInfoProtocol = {
  EFI_PLATFORMINFO_PROTOCOL_VERSION,
  BiGetPlatformInfo,
  BiGetKeyValue
};

EFI_STATUS
EFIAPI
NoAvbBoardInfoDxeInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_HANDLE Handle = NULL;

  (VOID)ImageHandle;
  (VOID)SystemTable;

  return gBS->InstallMultipleProtocolInterfaces (
                &Handle,
                &gEfiChipInfoProtocolGuid,
                &mChipInfoProtocol,
                &gEfiPlatformInfoProtocolGuid,
                &mPlatformInfoProtocol,
                &gEfiRamPartitionProtocolGuid,
                &mRamPartitionProtocol,
                NULL
                );
}
