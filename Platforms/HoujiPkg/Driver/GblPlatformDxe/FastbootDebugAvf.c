/** @file
  GBL_EFI_DEBUG_PROTOCOL, GBL_EFI_AVF_PROTOCOL, and GBL_EFI_FASTBOOT_PROTOCOL
  implementations for Xiaomi 14 (houji / SM8650).

  Copyright (c) 2026 KodateMitsuru
  SPDX-License-Identifier: GPL-3.0-or-later
**/

#include "GblPlatformInternal.h"

/* =========================================================================
 * GBL_EFI_DEBUG_PROTOCOL (rev 1.0)
 * ========================================================================= */
STATIC EFI_STATUS EFIAPI
GblDebugFatalError (GBL_EFI_DEBUG_PROTOCOL *This, CONST VOID *FramePtr, UINT64 Tag)
{
  (VOID)This;
  DEBUG ((DEBUG_ERROR, "GblPlatform: FATAL ERROR tag=%lu fp=0x%p\n", Tag, FramePtr));
  FlushStage2LogToUefiLog0 ();
  return EFI_SUCCESS;
}

GBL_EFI_DEBUG_PROTOCOL gGblDebugProtocol = {
  GBL_EFI_DEBUG_PROTOCOL_REVISION,
  GblDebugFatalError
};

/* =========================================================================
 * GBL_EFI_AVF_PROTOCOL (rev 1.0)
 * ========================================================================= */
STATIC EFI_STATUS EFIAPI
GblAvfReadVendorDiceHandover (GBL_EFI_AVF_PROTOCOL *This, UINTN *HandoverSize, UINT8 *Handover)
{
  (VOID)This; (VOID)HandoverSize; (VOID)Handover;
  return EFI_UNSUPPORTED;
}

STATIC EFI_STATUS EFIAPI
GblAvfReadSecretKeeperPublicKey (GBL_EFI_AVF_PROTOCOL *This, UINTN *PublicKeySize, UINT8 *PublicKey)
{
  (VOID)This; (VOID)PublicKeySize; (VOID)PublicKey;
  return EFI_UNSUPPORTED;
}

GBL_EFI_AVF_PROTOCOL gGblAvfProtocol = {
  GBL_EFI_AVF_PROTOCOL_REVISION,
  GblAvfReadVendorDiceHandover,
  GblAvfReadSecretKeeperPublicKey
};

/* =========================================================================
 * GBL_EFI_FASTBOOT_PROTOCOL (rev 1.0)
 * ========================================================================= */
STATIC EFI_STATUS CopyFastbootStr (CONST CHAR8 *Src, UINTN *BufSize, CHAR8 *Buf) {
  UINTN Need = AsciiStrLen (Src) + 1U;
  if (*BufSize < Need) { *BufSize = Need; return EFI_BUFFER_TOO_SMALL; }
  if (Buf == NULL) return EFI_INVALID_PARAMETER;
  AsciiStrCpyS (Buf, *BufSize, Src);
  *BufSize = Need;
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI
GblFastbootGetVar (GBL_EFI_FASTBOOT_PROTOCOL *This, UINTN NumArgs, CONST CHAR8 *CONST *Args, UINTN *BufferSize, CHAR8 *Buffer)
{
  (VOID)This;
  if (NumArgs == 0 || Args == NULL || Args[0] == NULL || BufferSize == NULL) return EFI_INVALID_PARAMETER;
  EnsureGptScanned ();
  if (AsciiStrCmp (Args[0], "product") == 0)           return CopyFastbootStr ("houji", BufferSize, Buffer);
  if (AsciiStrCmp (Args[0], "variant") == 0)           return CopyFastbootStr ("SM8650", BufferSize, Buffer);
  if (AsciiStrCmp (Args[0], "current-slot") == 0)      return CopyFastbootStr (gActiveSlot ? "b" : "a", BufferSize, Buffer);
  if (AsciiStrCmp (Args[0], "slot-count") == 0)        return CopyFastbootStr ("2", BufferSize, Buffer);
  if (AsciiStrCmp (Args[0], "is-userspace") == 0)      return CopyFastbootStr ("no", BufferSize, Buffer);
  if (AsciiStrCmp (Args[0], "unlocked") == 0)          return CopyFastbootStr ("no", BufferSize, Buffer);
  if (AsciiStrCmp (Args[0], "secure") == 0)            return CopyFastbootStr ("yes", BufferSize, Buffer);
  if (AsciiStrCmp (Args[0], "max-download-size") == 0) return CopyFastbootStr ("0x4000000", BufferSize, Buffer);
  return EFI_NOT_FOUND;
}

STATIC EFI_STATUS EFIAPI
GblFastbootGetVarAll (GBL_EFI_FASTBOOT_PROTOCOL *This, VOID *Context, GBL_EFI_FASTBOOT_GET_VAR_ALL_CALLBACK Cb)
{
  CONST CHAR8 *Key;
  (VOID)This;
  if (Cb == NULL) return EFI_INVALID_PARAMETER;
  EnsureGptScanned ();
  Key = "product";           Cb (Context, 1, &Key, "houji");
  Key = "variant";           Cb (Context, 1, &Key, "SM8650");
  Key = "current-slot";      Cb (Context, 1, &Key, gActiveSlot ? "b" : "a");
  Key = "slot-count";        Cb (Context, 1, &Key, "2");
  Key = "is-userspace";      Cb (Context, 1, &Key, "no");
  Key = "unlocked";          Cb (Context, 1, &Key, "no");
  Key = "secure";            Cb (Context, 1, &Key, "yes");
  Key = "max-download-size"; Cb (Context, 1, &Key, "0x4000000");
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI
GblFastbootGetStaged (GBL_EFI_FASTBOOT_PROTOCOL *This, UINTN *BufSz, UINTN *Rem, UINT8 *Buf)
{
  (VOID)This; (VOID)BufSz; (VOID)Rem; (VOID)Buf;
  return EFI_UNSUPPORTED;
}

STATIC EFI_STATUS EFIAPI
GblFastbootCommandExec (
  IN  GBL_EFI_FASTBOOT_PROTOCOL       *This,
  IN  UINTN                            NumArgs,
  IN  CONST CHAR8 *CONST              *Args,
  IN  UINTN                            DlBufSz,
  IN  UINTN                            DlUsedSz,
  IN  UINT8                           *DlBuf,
  OUT UINT32                          *Implementation,
  IN  GBL_EFI_FASTBOOT_MESSAGE_SENDER  Sender,
  IN  VOID                            *Context
  )
{
  (VOID)This; (VOID)DlBufSz; (VOID)DlUsedSz; (VOID)DlBuf; (VOID)Sender; (VOID)Context;
  if (Implementation == NULL) return EFI_INVALID_PARAMETER;
  if (NumArgs >= 1 && Args != NULL && Args[0] != NULL && AsciiStrCmp (Args[0], "lock") == 0) {
    *Implementation = GblEfiFastbootCommandExecResultProhibited;
    return EFI_SUCCESS;
  }
  *Implementation = GblEfiFastbootCommandExecResultDefaultImpl;
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI
GblFastbootGetPartitionType (GBL_EFI_FASTBOOT_PROTOCOL *This, CONST CHAR8 *PartName, UINTN *PartTypeLen, CHAR8 *PartType)
{
  CONST CHAR8 *FsType = "raw";
  (VOID)This;
  if (PartName == NULL || PartTypeLen == NULL) return EFI_INVALID_PARAMETER;
  if (AsciiStrCmp (PartName, "userdata") == 0)      FsType = "f2fs";
  else if (AsciiStrCmp (PartName, "metadata") == 0) FsType = "ext4";
  else if (AsciiStrCmp (PartName, "logfs") == 0)    FsType = "vfat";
  return CopyFastbootStr (FsType, PartTypeLen, PartType);
}

GBL_EFI_FASTBOOT_PROTOCOL gGblFastbootProtocol = {
  GBL_EFI_FASTBOOT_PROTOCOL_REVISION,
  "houji000",
  GblFastbootGetVar,
  GblFastbootGetVarAll,
  GblFastbootGetStaged,
  GblFastbootCommandExec,
  GblFastbootGetPartitionType
};

VOID
PopulateFastbootSerialFromStockAbl (VOID)
{
  CONST CHAR8 *Bc = NULL;
  UINT32       BcSz = 0, i;

  if (!GetStockAblBootConfigPtr (&Bc, &BcSz) || Bc == NULL || BcSz < 24U) return;
  for (i = 0; i + 21U < BcSz; i++) {
    if (CompareMem (Bc + i, "androidboot.serialno=", 21U) == 0) {
      UINT32 S = i + 21U, Len = 0;
      while (S + Len < BcSz && Len + 1U < GBL_EFI_FASTBOOT_SERIAL_NUMBER_MAX_LEN_UTF8 &&
             Bc[S + Len] != '\n' && Bc[S + Len] != '\r' && Bc[S + Len] != ' ' && Bc[S + Len] != '\0') {
        gGblFastbootProtocol.SerialNumber[Len] = Bc[S + Len];
        Len++;
      }
      gGblFastbootProtocol.SerialNumber[Len] = '\0';
      break;
    }
  }
}
