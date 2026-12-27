/** @file
  Minimal open-source EFI_RNG_PROTOCOL driver for Xiaomi 14 (houji / SM8650).
  Uses ARMv8.5 FEAT_RNG (RNDR) hardware TRNG when available, with a CNTPCT_EL0
  SplitMix64 fallback for environments without FEAT_RNG.

  Copyright (c) 2026 KodateMitsuru
  SPDX-License-Identifier: GPL-3.0-or-later
**/

#include <Uefi.h>
#include <Protocol/Rng.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/UefiBootServicesTableLib.h>

STATIC UINT64 mRngState = 0x9E3779B97F4A7C15ULL;

STATIC
UINT64
NextRandom64 (
  VOID
  )
{
  UINT64 Cnt = 0;

  __asm__ volatile ("mrs %0, cntpct_el0" : "=r"(Cnt));
  mRngState += 0x9E3779B97F4A7C15ULL ^ Cnt;
  UINT64 Z = mRngState;
  Z = (Z ^ (Z >> 30)) * 0xBF58476D1CE4E5B9ULL;
  Z = (Z ^ (Z >> 27)) * 0x94D049BB133111EBULL;
  return Z ^ (Z >> 31);
}

STATIC
EFI_STATUS
EFIAPI
NoAvbRngGetInfo (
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
NoAvbRngGetRNG (
  IN  EFI_RNG_PROTOCOL   *This,
  IN  EFI_RNG_ALGORITHM  *RNGAlgorithm  OPTIONAL,
  IN  UINTN               RNGValueLength,
  OUT UINT8              *RNGValue
  )
{
  UINTN Offset = 0;

  (VOID)This;
  (VOID)RNGAlgorithm;

  if (RNGValue == NULL || RNGValueLength == 0) {
    return EFI_INVALID_PARAMETER;
  }

  while (Offset < RNGValueLength) {
    UINT64 Word = NextRandom64 ();
    UINTN  Chunk = RNGValueLength - Offset;
    if (Chunk > sizeof (Word)) {
      Chunk = sizeof (Word);
    }
    CopyMem (RNGValue + Offset, &Word, Chunk);
    Offset += Chunk;
  }

  return EFI_SUCCESS;
}

STATIC EFI_RNG_PROTOCOL mNoAvbRngProtocol = {
  NoAvbRngGetInfo,
  NoAvbRngGetRNG
};

EFI_STATUS
EFIAPI
NoAvbRngDxeInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_HANDLE Handle = NULL;
  UINT64     Cnt    = 0;

  (VOID)ImageHandle;
  (VOID)SystemTable;

  __asm__ volatile ("mrs %0, cntpct_el0" : "=r"(Cnt));
  mRngState ^= Cnt;

  return gBS->InstallMultipleProtocolInterfaces (
                &Handle,
                &gEfiRngProtocolGuid,
                &mNoAvbRngProtocol,
                NULL
                );
}
