/** @file
  GBL_EFI_AVB_PROTOCOL implementation with KeyMint GREEN provisioning
  via SmciDxe (QSEECOM-compat over ARM64 SMCInvoke).

  Copyright (c) 2026 KodateMitsuru
  SPDX-License-Identifier: GPL-3.0-or-later
**/

#include "GblPlatformInternal.h"

#define KEYMASTER_SET_ROT        0x201U
#define KEYMASTER_MILESTONE_CALL 0x204U
#define KEYMASTER_SET_BOOT_STATE 0x208U
#define KEYMASTER_SET_VBH        0x211U

STATIC CONST EFI_GUID mQcomQseecomProtocolGuid = {
  0xa30843c3, 0x7a42, 0x45e8, { 0x89, 0x10, 0x0b, 0x2f, 0xa2, 0x0c, 0x5c, 0x82 }
};

typedef struct _HOUJI_QSEECOM_PROTOCOL HOUJI_QSEECOM_PROTOCOL;
struct _HOUJI_QSEECOM_PROTOCOL {
  UINT64 Revision;
  EFI_STATUS (EFIAPI *StartApp)(HOUJI_QSEECOM_PROTOCOL *This, CHAR8 *AppName, UINT32 *AppId);
  EFI_STATUS (EFIAPI *ShutdownApp)(HOUJI_QSEECOM_PROTOCOL *This, UINT32 AppId);
  EFI_STATUS (EFIAPI *SendCmd)(HOUJI_QSEECOM_PROTOCOL *This, UINT32 AppId, UINT8 *Req, UINT32 ReqLen, UINT8 *Rsp, UINT32 RspLen);
};

#pragma pack(1)
typedef struct {
  UINT32 CmdId;
  UINT32 RotOffset;
  UINT32 RotSize;
  UINT8  RotDigest[32];
} KM_SET_ROT_REQ;

typedef struct {
  UINT32 IsUnlocked;
  UINT8  PublicKey[32];
  UINT32 Color;
  UINT32 SystemVersion;
  UINT32 SystemSecurityLevel;
} KM_BOOT_STATE;

typedef struct {
  UINT32        CmdId;
  UINT32        Version;
  UINT32        Offset;
  UINT32        Size;
  KM_BOOT_STATE BootState;
} KM_SET_BOOT_STATE_REQ;

typedef struct {
  UINT32 CmdId;
  UINT8  Vbh[32];
} KM_SET_VBH_REQ;

typedef struct {
  UINT32 CmdId;
} KM_MILESTONE_REQ;

typedef struct {
  INT32 Status;
} KM_SIMPLE_RSP;
#pragma pack()

typedef struct {
  UINT32 State[8];
  UINT64 TotalBytes;
  UINT8  Buf[64];
  UINT32 BufLen;
} SHA256_CTX;

STATIC CONST UINT32 mSha256K[64] = {
  0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U,
  0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U,
  0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU, 0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
  0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U, 0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U,
  0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
  0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U, 0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
  0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
  0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U, 0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U
};

STATIC BOOLEAN mKeyMintDone  = FALSE;
UINT8          gVbhDigest[32];
UINT32         gVbmTotalSize = 0;
BOOLEAN        gVbhValid     = FALSE;

STATIC UINT32 Ror32 (UINT32 X, UINT32 N) { return (X >> N) | (X << (32U - N)); }

STATIC VOID Sha256Transform (SHA256_CTX *Ctx, CONST UINT8 Block[64]) {
  UINT32 W[64], A, B, C, D, E, F, G, H, i;
  for (i = 0; i < 16U; i++) W[i] = ReadBe32 (Block + i * 4U);
  for (i = 16U; i < 64U; i++) {
    UINT32 S0 = Ror32 (W[i - 15], 7) ^ Ror32 (W[i - 15], 18) ^ (W[i - 15] >> 3);
    UINT32 S1 = Ror32 (W[i - 2], 17) ^ Ror32 (W[i - 2], 19) ^ (W[i - 2] >> 10);
    W[i] = W[i - 16] + S0 + W[i - 7] + S1;
  }
  A = Ctx->State[0]; B = Ctx->State[1]; C = Ctx->State[2]; D = Ctx->State[3];
  E = Ctx->State[4]; F = Ctx->State[5]; G = Ctx->State[6]; H = Ctx->State[7];
  for (i = 0; i < 64U; i++) {
    UINT32 S1 = Ror32 (E, 6) ^ Ror32 (E, 11) ^ Ror32 (E, 25);
    UINT32 Ch = (E & F) ^ ((~E) & G);
    UINT32 T1 = H + S1 + Ch + mSha256K[i] + W[i];
    UINT32 S0 = Ror32 (A, 2) ^ Ror32 (A, 13) ^ Ror32 (A, 22);
    UINT32 Maj = (A & B) ^ (A & C) ^ (B & C);
    UINT32 T2 = S0 + Maj;
    H = G; G = F; F = E; E = D + T1;
    D = C; C = B; B = A; A = T1 + T2;
  }
  Ctx->State[0] += A; Ctx->State[1] += B; Ctx->State[2] += C; Ctx->State[3] += D;
  Ctx->State[4] += E; Ctx->State[5] += F; Ctx->State[6] += G; Ctx->State[7] += H;
}

STATIC VOID Sha256Init (SHA256_CTX *Ctx) {
  Ctx->State[0] = 0x6a09e667U; Ctx->State[1] = 0xbb67ae85U;
  Ctx->State[2] = 0x3c6ef372U; Ctx->State[3] = 0xa54ff53aU;
  Ctx->State[4] = 0x510e527fU; Ctx->State[5] = 0x9b05688cU;
  Ctx->State[6] = 0x1f83d9abU; Ctx->State[7] = 0x5be0cd19U;
  Ctx->TotalBytes = 0; Ctx->BufLen = 0;
}

STATIC VOID Sha256Update (SHA256_CTX *Ctx, CONST UINT8 *Data, UINTN Len) {
  Ctx->TotalBytes += Len;
  while (Len > 0) {
    if (Ctx->BufLen == 0 && Len >= 64U) {
      Sha256Transform (Ctx, Data); Data += 64U; Len -= 64U;
    } else {
      UINTN Take = 64U - Ctx->BufLen;
      if (Take > Len) Take = Len;
      CopyMem (Ctx->Buf + Ctx->BufLen, Data, Take);
      Ctx->BufLen += (UINT32)Take; Data += Take; Len -= Take;
      if (Ctx->BufLen == 64U) { Sha256Transform (Ctx, Ctx->Buf); Ctx->BufLen = 0; }
    }
  }
}

STATIC VOID Sha256Final (SHA256_CTX *Ctx, UINT8 Out[32]) {
  UINT64 Bits = Ctx->TotalBytes * 8ULL;
  UINT8  Pad = 0x80U, LenBe[8];
  UINT32 i;
  Sha256Update (Ctx, &Pad, 1U);
  Pad = 0;
  while (Ctx->BufLen != 56U) Sha256Update (Ctx, &Pad, 1U);
  for (i = 0; i < 8U; i++) LenBe[i] = (UINT8)((Bits >> (56U - i * 8U)) & 0xFFU);
  Sha256Update (Ctx, LenBe, 8U);
  for (i = 0; i < 8U; i++) {
    Out[i * 4U + 0] = (UINT8)((Ctx->State[i] >> 24) & 0xFFU);
    Out[i * 4U + 1] = (UINT8)((Ctx->State[i] >> 16) & 0xFFU);
    Out[i * 4U + 2] = (UINT8)((Ctx->State[i] >> 8)  & 0xFFU);
    Out[i * 4U + 3] = (UINT8)((Ctx->State[i] >> 0)  & 0xFFU);
  }
}

STATIC UINT32
ParseDecU32 (CONST CHAR8 *S, UINTN Len)
{
  UINT32 V = 0; UINTN i;
  for (i = 0; i < Len && S[i] >= '0' && S[i] <= '9'; i++) V = V * 10U + (UINT32)(S[i] - '0');
  return V;
}

STATIC VOID
ParseBootAvbProperties (
  IN  CONST UINT8 *Vbm,
  IN  UINTN        VbmLen,
  OUT UINT32      *OutOsVer,
  OUT UINT32      *OutSpl
  )
{
  UINT64 AuthSz, DescOff, DescSz;
  UINTN  DescStart, Off = 0;

  if (Vbm == NULL || VbmLen < 256U || CompareMem (Vbm, "AVB0", 4) != 0) return;
  AuthSz  = ReadBe64 (Vbm + 12);
  DescOff = ReadBe64 (Vbm + 96);
  DescSz  = ReadBe64 (Vbm + 104);
  if (256ULL + AuthSz + DescOff + DescSz > VbmLen) return;
  DescStart = (UINTN)(256ULL + AuthSz + DescOff);

  while (Off + 16U <= (UINTN)DescSz) {
    CONST UINT8 *Desc = Vbm + DescStart + Off;
    UINT64 Tag = ReadBe64 (Desc);
    UINT64 Num = ReadBe64 (Desc + 8);
    if (Num < 8ULL || (Num & 7ULL) != 0 || Off + 16U + (UINTN)Num > (UINTN)DescSz) break;
    if (Tag == 0ULL && Num >= 16ULL) {
      UINT64 KLen = ReadBe64 (Desc + 16);
      UINT64 VLen = ReadBe64 (Desc + 24);
      if (16ULL + KLen + 1ULL + VLen <= Num) {
        CONST CHAR8 *Key = (CONST CHAR8 *)(Desc + 32);
        CONST CHAR8 *Val = Key + KLen + 1U;
        if (KLen == 33U && CompareMem (Key, "com.android.build.boot.os_version", 33U) == 0 && *OutOsVer == 0) {
          UINT32 Maj = ParseDecU32 (Val, (UINTN)VLen);
          if (Maj > 0) *OutOsVer = (Maj << 14);
        } else if (KLen == 37U && CompareMem (Key, "com.android.build.boot.security_patch", 37U) == 0 &&
                   VLen >= 7U && Val[4] == '-' && *OutSpl == 0) {
          UINT32 Yr = ParseDecU32 (Val, 4U);
          UINT32 Mo = ParseDecU32 (Val + 5U, 2U);
          if (Yr >= 2000U && Mo >= 1U && Mo <= 12U) {
            UINT32 Dy = (VLen >= 10U && Val[7] == '-') ? ParseDecU32 (Val + 8U, 2U) : 1U;
            if (Dy < 1U || Dy > 31U) Dy = 1U;
            *OutSpl = (Dy << 11) | ((Yr - 2000U) << 4) | Mo;
          }
        }
      }
    }
    Off += 16U + (UINTN)Num;
  }
}

STATIC BOOLEAN
HashVbmetaTree (
  IN OUT SHA256_CTX  *Ctx,
  IN     CONST UINT8 *Vbm,
  IN     UINTN        VbmLen,
  IN OUT UINT32      *TotalSize,
  IN     UINTN        Depth,
  IN OUT UINT32      *BootOsVer,
  IN OUT UINT32      *BootSpl
  )
{
  UINT64 AuthSz, DescOff, DescSz;
  UINTN  DescStart, Off = 0;

  if (Vbm == NULL || VbmLen < 256U || Depth > 4U || CompareMem (Vbm, "AVB0", 4) != 0) return FALSE;
  AuthSz  = ReadBe64 (Vbm + 12);
  DescOff = ReadBe64 (Vbm + 96);
  DescSz  = ReadBe64 (Vbm + 104);
  if (256ULL + AuthSz + DescOff + DescSz > VbmLen || DescSz > 0x10000ULL) return FALSE;
  DescStart = (UINTN)(256ULL + AuthSz + DescOff);

  Sha256Update (Ctx, Vbm, VbmLen);
  *TotalSize += (UINT32)VbmLen;

  while (Off + 16U <= (UINTN)DescSz) {
    CONST UINT8 *Desc = Vbm + DescStart + Off;
    UINT64 Tag = ReadBe64 (Desc);
    UINT64 Num = ReadBe64 (Desc + 8);
    CONST UINT8 *Body = Desc + 16;
    if (Num < 8ULL || (Num & 7ULL) != 0 || Off + 16U + (UINTN)Num > (UINTN)DescSz) return FALSE;
    if (Tag == 4ULL && Num >= 76ULL) {
      UINT32 NameLen = ReadBe32 (Body + 4);
      CHAR8  BaseName[65], FullName[72];
      UINT8 *Child = NULL;
      UINTN  ChildLen = 0;
      EFI_STATUS Status = EFI_NOT_FOUND;

      if (NameLen == 0 || NameLen > 64U || Num < 76ULL + NameLen) return FALSE;
      CopyMem (BaseName, Body + 76, NameLen);
      BaseName[NameLen] = '\0';

      if (AsciiStrCmp (BaseName, "boot") == 0) {
        Status = ReadTrailingBootAvb0 (gBootSlot, &Child, &ChildLen);
        if (!EFI_ERROR (Status) && Child != NULL) {
          ParseBootAvbProperties (Child, ChildLen, BootOsVer, BootSpl);
        }
      } else {
        GPT_PART_INFO Part;
        AsciiSPrint (FullName, sizeof (FullName), "%a_%c", BaseName, gBootSlot ? 'b' : 'a');
        if (FindGptPartitionByName (FullName, &Part)) {
          Status = ReadAvb0BlockOrFooter (&Part, &Child, &ChildLen);
        }
      }
      if (EFI_ERROR (Status) || Child == NULL || ChildLen == 0) {
        DEBUG ((DEBUG_ERROR, "GblPlatform: failed to read chained vbmeta '%a' (%r)\n", BaseName, Status));
        return FALSE;
      }
      if (!HashVbmetaTree (Ctx, Child, ChildLen, TotalSize, Depth + 1U, BootOsVer, BootSpl)) {
        FreePool (Child);
        return FALSE;
      }
      FreePool (Child);
    }
    Off += 16U + (UINTN)Num;
  }
  return TRUE;
}

STATIC EFI_STATUS
ProvisionKeyMintGreen (VOID)
{
  EFI_STATUS              Status;
  HOUJI_QSEECOM_PROTOCOL *Qsee = NULL;
  UINT32                  AppId = 0;
  UINT8                  *VbmBuf = NULL;
  UINTN                   VbmLen = 0;
  UINT64                  AuthSz, PkOff, PkSz;
  CONST UINT8            *PkPtr;
  SHA256_CTX              Ctx;
  UINT8                   PkSha256[32], RotSha256[32], VbhDigest[32];
  UINT8                   IsUnlocked = 0;
  UINT32                  PropOsVer = 0, PropSpl = 0, TotalVbm = 0;
  KM_SET_ROT_REQ          RotReq;
  KM_SET_BOOT_STATE_REQ   BsReq;
  KM_SET_VBH_REQ          VbhReq;
  KM_MILESTONE_REQ        MsReq;
  KM_SIMPLE_RSP           Rsp;

  if (mKeyMintDone) return EFI_SUCCESS;
  EnsureGptScanned ();
  Status = ReadAvb0Block (&gVbmetaParts[gBootSlot], &VbmBuf, &VbmLen);
  if (EFI_ERROR (Status) || VbmBuf == NULL) return Status;

  AuthSz = ReadBe64 (VbmBuf + 12);
  PkOff  = ReadBe64 (VbmBuf + 64);
  PkSz   = ReadBe64 (VbmBuf + 72);
  if (256ULL + AuthSz + PkOff + PkSz > VbmLen || PkSz == 0) { FreePool (VbmBuf); return EFI_VOLUME_CORRUPTED; }
  PkPtr = VbmBuf + 256ULL + AuthSz + PkOff;

  Sha256Init (&Ctx); Sha256Update (&Ctx, PkPtr, (UINTN)PkSz); Sha256Final (&Ctx, PkSha256);
  Sha256Init (&Ctx); Sha256Update (&Ctx, PkPtr, (UINTN)PkSz); Sha256Update (&Ctx, &IsUnlocked, 1U); Sha256Final (&Ctx, RotSha256);
  Sha256Init (&Ctx);
  if (!HashVbmetaTree (&Ctx, VbmBuf, VbmLen, &TotalVbm, 0U, &PropOsVer, &PropSpl)) {
    DEBUG ((DEBUG_ERROR, "GblPlatform: HashVbmetaTree failed, falling back to top-level vbmeta\n"));
    Sha256Init (&Ctx);
    Sha256Update (&Ctx, VbmBuf, VbmLen);
    TotalVbm = (UINT32)VbmLen;
  }
  Sha256Final (&Ctx, VbhDigest);
  CopyMem (gVbhDigest, VbhDigest, 32U);
  gVbmTotalSize = TotalVbm;
  gVbhValid     = TRUE;
  FreePool (VbmBuf);

  DEBUG ((DEBUG_WARN, "GblPlatform: vbmeta tree size=%u digest=%02x%02x%02x%02x...\n",
          gVbmTotalSize, VbhDigest[0], VbhDigest[1], VbhDigest[2], VbhDigest[3]));

  Status = gBS->LocateProtocol ((EFI_GUID *)&mQcomQseecomProtocolGuid, NULL, (VOID **)&Qsee);
  if (EFI_ERROR (Status) || Qsee == NULL) return Status;
  Status = Qsee->StartApp (Qsee, "keymaster64", &AppId);
  if (EFI_ERROR (Status)) return Status;

  ZeroMem (&RotReq, sizeof (RotReq)); ZeroMem (&Rsp, sizeof (Rsp));
  RotReq.CmdId = KEYMASTER_SET_ROT;
  RotReq.RotOffset = (UINT32)((UINT8 *)&RotReq.RotDigest - (UINT8 *)&RotReq);
  RotReq.RotSize = 32U;
  CopyMem (RotReq.RotDigest, RotSha256, 32U);
  Status = Qsee->SendCmd (Qsee, AppId, (UINT8 *)&RotReq, sizeof (RotReq), (UINT8 *)&Rsp, sizeof (Rsp));
  if (EFI_ERROR (Status) || Rsp.Status != 0) return EFI_DEVICE_ERROR;

  ZeroMem (&BsReq, sizeof (BsReq)); ZeroMem (&Rsp, sizeof (Rsp));
  BsReq.CmdId = KEYMASTER_SET_BOOT_STATE;
  BsReq.Offset = (UINT32)((UINT8 *)&BsReq.BootState - (UINT8 *)&BsReq);
  BsReq.Size = sizeof (BsReq.BootState);
  BsReq.BootState.IsUnlocked = 0U;
  BsReq.BootState.Color = 0U; /* GREEN */
  BsReq.BootState.SystemVersion = (gBootOsVer[gBootSlot] != 0) ? gBootOsVer[gBootSlot]
                                  : ((PropOsVer != 0) ? PropOsVer : (14U << 14));
  BsReq.BootState.SystemSecurityLevel = (gBootOsSpl[gBootSlot] != 0) ? gBootOsSpl[gBootSlot]
                                        : ((PropSpl != 0) ? PropSpl : ((1U << 11) | ((2025U - 2000U) << 4) | 11U));
  CopyMem (BsReq.BootState.PublicKey, PkSha256, 32U);
  Status = Qsee->SendCmd (Qsee, AppId, (UINT8 *)&BsReq, sizeof (BsReq), (UINT8 *)&Rsp, sizeof (Rsp));
  if (EFI_ERROR (Status) || Rsp.Status != 0) return EFI_DEVICE_ERROR;

  ZeroMem (&VbhReq, sizeof (VbhReq)); ZeroMem (&Rsp, sizeof (Rsp));
  VbhReq.CmdId = KEYMASTER_SET_VBH;
  CopyMem (VbhReq.Vbh, VbhDigest, 32U);
  Status = Qsee->SendCmd (Qsee, AppId, (UINT8 *)&VbhReq, sizeof (VbhReq), (UINT8 *)&Rsp, sizeof (Rsp));
  if (EFI_ERROR (Status) || Rsp.Status != 0) return EFI_DEVICE_ERROR;

  ZeroMem (&MsReq, sizeof (MsReq)); ZeroMem (&Rsp, sizeof (Rsp));
  MsReq.CmdId = KEYMASTER_MILESTONE_CALL;
  Status = Qsee->SendCmd (Qsee, AppId, (UINT8 *)&MsReq, sizeof (MsReq), (UINT8 *)&Rsp, sizeof (Rsp));
  if (EFI_ERROR (Status) || Rsp.Status != 0) return EFI_DEVICE_ERROR;

  mKeyMintDone = TRUE;
  DEBUG ((DEBUG_WARN, "GblPlatform: KeyMint GREEN -> Success (OsVer=0x%x SPL=0x%x)\n",
          BsReq.BootState.SystemVersion, BsReq.BootState.SystemSecurityLevel));
  return EFI_SUCCESS;
}

STATIC CONST CHAR8 * CONST mAvbPartNames[] = {
  "boot", "vbmeta", "vbmeta_system", "vendor_boot", "init_boot", "dtbo"
};

STATIC EFI_STATUS EFIAPI
GblAvbReadPartitionAttributes (GBL_EFI_AVB_PROTOCOL *This, UINTN *NumPartitions, GBL_EFI_AVB_PARTITION_ATTRIBUTES *Partitions)
{
  UINTN Count = ARRAY_SIZE (mAvbPartNames), i;
  (VOID)This;
  if (NumPartitions == NULL) return EFI_INVALID_PARAMETER;
  if (*NumPartitions < Count) { *NumPartitions = Count; return EFI_BUFFER_TOO_SMALL; }
  if (Partitions == NULL) return EFI_INVALID_PARAMETER;
  for (i = 0; i < Count; i++) {
    UINTN Need = AsciiStrLen (mAvbPartNames[i]) + 1U;
    if (Partitions[i].BaseName != NULL && Partitions[i].BaseNameLen >= Need) {
      AsciiStrCpyS (Partitions[i].BaseName, Partitions[i].BaseNameLen, mAvbPartNames[i]);
    }
    Partitions[i].BaseNameLen = Need;
    Partitions[i].Flags       = GBL_EFI_AVB_PARTITION_FLAG_VERIFY_IF_EXISTS;
  }
  *NumPartitions = Count;
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI GblAvbReadDeviceStatus (GBL_EFI_AVB_PROTOCOL *This, GBL_EFI_AVB_DEVICE_STATUS *StatusFlags) {
  (VOID)This; if (StatusFlags == NULL) return EFI_INVALID_PARAMETER; *StatusFlags = 0ULL; return EFI_SUCCESS;
}
STATIC EFI_STATUS EFIAPI GblAvbValidateVbmetaPublicKey (GBL_EFI_AVB_PROTOCOL *This, UINTN PkLen, CONST UINT8 *PkData, UINTN MetaLen, CONST UINT8 *MetaData, UINT32 *ValidationStatus) {
  (VOID)This; (VOID)PkLen; (VOID)PkData; (VOID)MetaLen; (VOID)MetaData;
  if (ValidationStatus == NULL) return EFI_INVALID_PARAMETER;
  *ValidationStatus = GblEfiAvbKeyValidationStatusValid; return EFI_SUCCESS;
}
STATIC EFI_STATUS EFIAPI GblAvbReadRollbackIndex (GBL_EFI_AVB_PROTOCOL *This, UINTN IndexLoc, UINT64 *RollbackIndex) {
  (VOID)This; (VOID)IndexLoc; if (RollbackIndex == NULL) return EFI_INVALID_PARAMETER; *RollbackIndex = 0ULL; return EFI_SUCCESS;
}
STATIC EFI_STATUS EFIAPI GblAvbWriteRollbackIndex (GBL_EFI_AVB_PROTOCOL *This, UINTN IndexLoc, UINT64 RollbackIndex) {
  (VOID)This; (VOID)IndexLoc; (VOID)RollbackIndex; return EFI_SUCCESS;
}
STATIC EFI_STATUS EFIAPI GblAvbReadPersistentValue (GBL_EFI_AVB_PROTOCOL *This, CONST CHAR8 *Name, UINTN *ValueSize, UINT8 *Value) {
  (VOID)This; (VOID)Name; (VOID)ValueSize; (VOID)Value; return EFI_NOT_FOUND;
}
STATIC EFI_STATUS EFIAPI GblAvbWritePersistentValue (GBL_EFI_AVB_PROTOCOL *This, CONST CHAR8 *Name, UINTN ValueSize, CONST UINT8 *Value) {
  (VOID)This; (VOID)Name; (VOID)ValueSize; (VOID)Value; return EFI_UNSUPPORTED;
}
STATIC EFI_STATUS EFIAPI GblAvbHandleVerificationResult (GBL_EFI_AVB_PROTOCOL *This, CONST GBL_EFI_AVB_VERIFICATION_RESULT *Result) {
  (VOID)This; (VOID)Result; return ProvisionKeyMintGreen ();
}
STATIC EFI_STATUS EFIAPI GblAvbWriteLockState (GBL_EFI_AVB_PROTOCOL *This, UINT8 Type, UINT8 State) {
  (VOID)This; (VOID)Type; (VOID)State; return EFI_UNSUPPORTED;
}
STATIC EFI_STATUS EFIAPI GblAvbFactoryDataReset (GBL_EFI_AVB_PROTOCOL *This) {
  (VOID)This; return EFI_UNSUPPORTED;
}

GBL_EFI_AVB_PROTOCOL gGblAvbProtocol = {
  GBL_EFI_AVB_PROTOCOL_REVISION,
  GblAvbReadPartitionAttributes,
  GblAvbReadDeviceStatus,
  GblAvbValidateVbmetaPublicKey,
  GblAvbReadRollbackIndex,
  GblAvbWriteRollbackIndex,
  GblAvbReadPersistentValue,
  GblAvbWritePersistentValue,
  GblAvbHandleVerificationResult,
  GblAvbWriteLockState,
  GblAvbFactoryDataReset
};
