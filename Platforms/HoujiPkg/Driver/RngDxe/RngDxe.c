/** @file
  EFI_RNG_PROTOCOL driver backed by ARMv8.5 FEAT_RNG (BaseRngLib) and
  SM8650 Qualcomm Hardware PRNG (qrng@10c3000, Linux qcom-rng register map).

  Never falls back to a deterministic timer PRNG: if neither FEAT_RNG nor
  hardware QRNG is available, returns EFI_DEVICE_ERROR so callers preserve
  any existing hardware-seeded entropy (e.g. StockABL /chosen/kaslr-seed).

  Copyright (c) 2026 KodateMitsuru
  SPDX-License-Identifier: GPL-3.0-or-later
**/

#include <Uefi.h>
#include <Protocol/Rng.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryMapHelperLib.h>
#include <Library/RngLib.h>
#include <Library/UefiBootServicesTableLib.h>

/* SM8650 qrng@10c3000 = PRNG_CFG_PRNG (0x010C0000) + 0x3000 */
#define QCOM_PRNG_REGION_OFFSET     0x3000ULL
#define QCOM_PRNG_DATA_OUT_OFF      0x0000ULL
#define QCOM_PRNG_STATUS_OFF        0x0004ULL
#define QCOM_PRNG_STATUS_DATA_AVAIL BIT0
#define QCOM_PRNG_MAX_RETRIES       10000U

STATIC UINT64 mQcomPrngBase = 0;

STATIC
BOOLEAN
ReadQcomHwPrng32 (
  OUT UINT32  *OutWord
  )
{
  UINT32 Retry;

  if (mQcomPrngBase == 0) {
    return FALSE;
  }
  for (Retry = 0; Retry < QCOM_PRNG_MAX_RETRIES; Retry++) {
    if ((MmioRead32 (mQcomPrngBase + QCOM_PRNG_STATUS_OFF) & QCOM_PRNG_STATUS_DATA_AVAIL) != 0U) {
      *OutWord = MmioRead32 (mQcomPrngBase + QCOM_PRNG_DATA_OUT_OFF);
      return TRUE;
    }
  }
  return FALSE;
}

STATIC
BOOLEAN
ReadHardwareRandom64 (
  OUT UINT64  *OutWord
  )
{
  UINT32 Lo = 0, Hi = 0;

  if (GetRandomNumber64 (OutWord)) {
    return TRUE;
  }
  if (ReadQcomHwPrng32 (&Lo) && ReadQcomHwPrng32 (&Hi)) {
    *OutWord = ((UINT64)Hi << 32) | (UINT64)Lo;
    return TRUE;
  }
  return FALSE;
}

STATIC
EFI_STATUS
EFIAPI
RngGetInfo (
  IN     EFI_RNG_PROTOCOL   *This,
  IN OUT UINTN              *RNGAlgorithmListSize,
  OUT    EFI_RNG_ALGORITHM  *RNGAlgorithmList
  )
{
  (VOID)This;
  if (RNGAlgorithmListSize == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  if (*RNGAlgorithmListSize < sizeof (EFI_RNG_ALGORITHM)) {
    *RNGAlgorithmListSize = sizeof (EFI_RNG_ALGORITHM);
    return EFI_BUFFER_TOO_SMALL;
  }
  if (RNGAlgorithmList == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  *RNGAlgorithmListSize = sizeof (EFI_RNG_ALGORITHM);
  CopyGuid (RNGAlgorithmList, &gEfiRngAlgorithmRaw);
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
RngGetRNG (
  IN  EFI_RNG_PROTOCOL   *This,
  IN  EFI_RNG_ALGORITHM  *RNGAlgorithm  OPTIONAL,
  IN  UINTN               RNGValueLength,
  OUT UINT8              *RNGValue
  )
{
  UINTN  Offset = 0;
  UINT64 Word;

  (VOID)This;
  (VOID)RNGAlgorithm;
  if (RNGValue == NULL || RNGValueLength == 0) {
    return EFI_INVALID_PARAMETER;
  }

  while (Offset < RNGValueLength) {
    UINTN Chunk = RNGValueLength - Offset;
    if (!ReadHardwareRandom64 (&Word)) {
      return EFI_DEVICE_ERROR;
    }
    if (Chunk > sizeof (Word)) {
      Chunk = sizeof (Word);
    }
    CopyMem (RNGValue + Offset, &Word, Chunk);
    Offset += Chunk;
  }
  return EFI_SUCCESS;
}

STATIC EFI_RNG_PROTOCOL mRngProtocol = {
  RngGetInfo,
  RngGetRNG
};

EFI_STATUS
EFIAPI
RngDxeInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_HANDLE                      Handle = NULL;
  ARM_MEMORY_REGION_DESCRIPTOR_EX PrngRegion;

  (VOID)ImageHandle;
  (VOID)SystemTable;

  if (!EFI_ERROR (LocateMemoryMapAreaByName ("PRNG_CFG_PRNG", &PrngRegion)) &&
      PrngRegion.Length > QCOM_PRNG_REGION_OFFSET + 0x10ULL) {
    mQcomPrngBase = PrngRegion.Address + QCOM_PRNG_REGION_OFFSET;
  }

  return gBS->InstallMultipleProtocolInterfaces (
                &Handle,
                &gEfiRngProtocolGuid,
                &mRngProtocol,
                NULL
                );
}
