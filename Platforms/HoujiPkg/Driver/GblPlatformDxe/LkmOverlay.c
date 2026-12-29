/** @file
  Kernel vermagic patcher and early-exit LZ4 CPIO overlay builder for
  noavb_partition_redirect.ko.

  Copyright (c) 2026 KodateMitsuru
  SPDX-License-Identifier: GPL-3.0-or-later
**/

#include "GblPlatformInternal.h"
#include "NoAvbLkmBlob.h"

#define LZ4_LEGACY_MAGIC           0x184C2102U
#define LZ4_MAX_BLOCK_UNCOMP_SIZE  (8U * 1024U * 1024U)
#define CPIO_NEWC_HEADER_SIZE      110U

STATIC CONST UINT8 *
FindBytesInBuf (CONST UINT8 *Buf, UINTN Len, CONST CHAR8 *Needle)
{
  UINTN NLen = AsciiStrLen (Needle), i;
  UINT8 First;

  if (Buf == NULL || NLen == 0 || Len < NLen) return NULL;
  First = (UINT8)Needle[0];
  for (i = 0; i + NLen <= Len; i++) {
    if (Buf[i] == First && CompareMem (Buf + i, Needle, NLen) == 0) return Buf + i;
  }
  return NULL;
}

STATIC BOOLEAN
FindKernelVermagic (CONST UINT8 *Buf, UINTN Len, CHAR8 *Out, UINTN OutCap)
{
  UINTN i = 0;
  while (i + 5U <= Len) {
    UINT8 Last = Buf[i + 4U];
    if (Last != ' ') {
      if (Last == 'P') i += 1U;
      else if (Last == 'M') i += 2U;
      else if (Last == 'S') i += 3U;
      else i += 5U;
      continue;
    }
    if (Buf[i] != ' ' || Buf[i + 1] != 'S' || Buf[i + 2] != 'M' || Buf[i + 3] != 'P') {
      i += 4U;
      continue;
    }
    {
      UINTN Start = i, End = i;
      while (Start > 0 && Buf[Start - 1] >= 0x20 && Buf[Start - 1] < 0x7f && Buf[Start - 1] != ' ') Start--;
      while (End < Len && Buf[End] >= 0x20 && Buf[End] < 0x7f) End++;
      if (End < Len && Buf[End] == 0 &&
          FindBytesInBuf (Buf + Start, End - Start, "mod_unload") != NULL &&
          FindBytesInBuf (Buf + Start, End - Start, "aarch64") != NULL &&
          (End - Start) + 1U <= OutCap) {
        CopyMem (Out, Buf + Start, End - Start);
        Out[End - Start] = '\0';
        return TRUE;
      }
    }
    i += 5U;
  }
  return FALSE;
}

STATIC BOOLEAN
Lz4DecompressBlock (CONST UINT8 *Src, UINTN SrcLen, UINT8 *Dst, UINTN DstCap, UINTN *OutLen)
{
  UINTN In = 0, Out = 0;
  while (In < SrcLen) {
    UINT8 Token = Src[In++];
    UINTN LitLen = (UINTN)(Token >> 4), Offset, MatchLen, K;

    if (LitLen == 15U) {
      UINT8 B;
      do { if (In >= SrcLen) return FALSE; B = Src[In++]; LitLen += B; } while (B == 255U);
    }
    if (LitLen > SrcLen - In || LitLen > DstCap - Out) return FALSE;
    if (LitLen > 0) {
      if (LitLen <= 16U) {
        UINT8 *D = Dst + Out; CONST UINT8 *S = Src + In; UINTN N = LitLen;
        while (N >= 8U) { *(UINT64 *)D = *(CONST UINT64 *)S; D += 8U; S += 8U; N -= 8U; }
        while (N-- > 0U) *D++ = *S++;
      } else {
        CopyMem (Dst + Out, Src + In, LitLen);
      }
      In += LitLen; Out += LitLen;
    }
    if (In == SrcLen) break;
    if (SrcLen - In < 2U) return FALSE;
    Offset = (UINTN)Src[In] | ((UINTN)Src[In + 1U] << 8);
    In += 2U;
    if (Offset == 0 || Offset > Out) return FALSE;
    MatchLen = (UINTN)(Token & 0x0FU) + 4U;
    if ((Token & 0x0FU) == 15U) {
      UINT8 B;
      do { if (In >= SrcLen) return FALSE; B = Src[In++]; MatchLen += B; } while (B == 255U);
    }
    if (MatchLen > DstCap - Out) return FALSE;
    if (Offset >= MatchLen) {
      if (MatchLen <= 16U) {
        UINT8 *D = Dst + Out; CONST UINT8 *S = D - Offset; UINTN N = MatchLen;
        while (N >= 8U) { *(UINT64 *)D = *(CONST UINT64 *)S; D += 8U; S += 8U; N -= 8U; }
        while (N-- > 0U) *D++ = *S++;
      } else {
        CopyMem (Dst + Out, Dst + Out - Offset, MatchLen);
      }
    } else if (Offset >= 8U) {
      UINT8 *D = Dst + Out; CONST UINT8 *S = D - Offset; UINTN Rem = MatchLen;
      while (Rem >= 8U) { *(UINT64 *)D = *(CONST UINT64 *)S; D += 8U; S += 8U; Rem -= 8U; }
      while (Rem-- > 0U) *D++ = *S++;
    } else {
      for (K = 0; K < MatchLen; K++) Dst[Out + K] = Dst[Out - Offset + K];
    }
    Out += MatchLen;
  }
  *OutLen = Out;
  return TRUE;
}

typedef struct {
  CONST UINT8 *Raw;
  UINTN        RawLen, RawPos;
  CONST UINT8 *Lz4;
  UINTN        Lz4Len, Lz4Pos;
  UINT8       *BlockBuf;
  UINTN        BlockLen, BlockPos;
  BOOLEAN      IsLz4;
} VSTREAM;

STATIC BOOLEAN VStreamNextBlock (VSTREAM *S) {
  while (S->Lz4Pos + 4U <= S->Lz4Len) {
    UINT32 CompSz = ReadLe32 (S->Lz4 + S->Lz4Pos);
    if (CompSz == LZ4_LEGACY_MAGIC) { S->Lz4Pos += 4U; continue; }
    if (CompSz == 0) {
      UINTN Scan = S->Lz4Pos + 4U;
      BOOLEAN Found = FALSE;
      while (Scan + 4U <= S->Lz4Len) {
        if (ReadLe32 (S->Lz4 + Scan) == LZ4_LEGACY_MAGIC) { S->Lz4Pos = Scan + 4U; Found = TRUE; break; }
        if (S->Lz4[Scan] != 0) return FALSE;
        Scan++;
      }
      if (!Found) return FALSE;
      continue;
    }
    if ((UINTN)CompSz > S->Lz4Len - S->Lz4Pos - 4U) return FALSE;
    if (!Lz4DecompressBlock (S->Lz4 + S->Lz4Pos + 4U, CompSz, S->BlockBuf, LZ4_MAX_BLOCK_UNCOMP_SIZE, &S->BlockLen)) return FALSE;
    S->Lz4Pos += 4U + CompSz; S->BlockPos = 0;
    if (S->BlockLen > 0) return TRUE;
  }
  return FALSE;
}

STATIC BOOLEAN VStreamRead (VSTREAM *S, UINT8 *Out, UINTN Len) {
  if (!S->IsLz4) {
    if (Len > S->RawLen - S->RawPos) return FALSE;
    if (Out != NULL) CopyMem (Out, S->Raw + S->RawPos, Len);
    S->RawPos += Len;
    return TRUE;
  }
  while (Len > 0) {
    UINTN Avail, Take;
    if (S->BlockPos >= S->BlockLen && !VStreamNextBlock (S)) return FALSE;
    Avail = S->BlockLen - S->BlockPos;
    Take  = (Len < Avail) ? Len : Avail;
    if (Out != NULL) { CopyMem (Out, S->BlockBuf + S->BlockPos, Take); Out += Take; }
    S->BlockPos += Take; Len -= Take;
  }
  return TRUE;
}

STATIC BOOLEAN VStreamFindCpio (VSTREAM *S, UINT8 Magic[6]) {
  UINT8 Win[6], B;
  UINTN Have = 0;
  for (;;) {
    if (!S->IsLz4) {
      while (S->RawPos < S->RawLen && S->Raw[S->RawPos] == 0) S->RawPos++;
      if (S->RawPos >= S->RawLen) return FALSE;
      break;
    } else {
      while (S->BlockPos < S->BlockLen && S->BlockBuf[S->BlockPos] == 0) S->BlockPos++;
      if (S->BlockPos < S->BlockLen) break;
      if (!VStreamNextBlock (S)) return FALSE;
    }
  }
  while (VStreamRead (S, &B, 1U)) {
    if (Have < 6U) Win[Have++] = B;
    else { CopyMem (Win, Win + 1, 5U); Win[5] = B; }
    if (Have == 6U && CompareMem (Win, "070701", 6U) == 0) {
      CopyMem (Magic, Win, 6U);
      return TRUE;
    }
  }
  return FALSE;
}

STATIC BOOLEAN ParseHex8 (CONST CHAR8 *S, UINT32 *Out) {
  UINT32 V = 0; UINTN i;
  for (i = 0; i < 8U; i++) {
    CHAR8 C = S[i]; UINT32 D;
    if (C >= '0' && C <= '9') D = (UINT32)(C - '0');
    else if (C >= 'a' && C <= 'f') D = (UINT32)(C - 'a' + 10);
    else if (C >= 'A' && C <= 'F') D = (UINT32)(C - 'A' + 10);
    else return FALSE;
    V = (V << 4) | D;
  }
  *Out = V;
  return TRUE;
}

STATIC UINTN
AppendNewcEntry (UINT8 *Dst, UINT32 Ino, UINT32 Mode, CONST CHAR8 *Name, CONST UINT8 *Data, UINT32 FileSize)
{
  CHAR8  Hdr[128];
  UINT32 NameSize = (UINT32)(AsciiStrLen (Name) + 1U);
  UINTN  Off = 0;

  AsciiSPrint (Hdr, sizeof (Hdr),
               "070701%08x%08x%08x%08x%08x%08x%08x%08x%08x%08x%08x%08x%08x",
               Ino, Mode, 0U, 0U, 1U, 0U, FileSize, 0U, 0U, 0U, 0U, NameSize, 0U);
  CopyMem (Dst, Hdr, CPIO_NEWC_HEADER_SIZE);
  Off = CPIO_NEWC_HEADER_SIZE;
  CopyMem (Dst + Off, Name, NameSize);
  Off = (Off + NameSize + 3U) & ~(UINTN)3U;
  if (FileSize > 0 && Data != NULL) CopyMem (Dst + Off, Data, FileSize);
  return (Off + FileSize + 3U) & ~(UINTN)3U;
}

BOOLEAN
AppendLkmCpioOverlay (
  IN     CONST UINT8 *KernelBuf,
  IN     UINTN        KernelSize,
  IN     CONST UINT8 *ModulesSrcRamdisk,
  IN     UINTN        ModulesSrcSize,
  IN OUT UINT8       *DstRamdiskBuf,
  IN OUT UINTN       *DstRamdiskSize,
  IN     UINTN        DstRamdiskCap
  )
{
  STATIC CONST CHAR8 * CONST Targets[3] = {
    "lib/modules/modules.load",
    "lib/modules/modules.dep",
    "lib/modules/modules.load.recovery"
  };
  UINT8  *Mod = NULL, *Pos;
  CHAR8   Vermagic[256];
  UINT8  *Files[3] = { NULL, NULL, NULL }, *NewFiles[3] = { NULL, NULL, NULL };
  UINTN   Lens[3]  = { 0, 0, 0 },           NewLens[3]  = { 0, 0, 0 };
  VSTREAM S;
  UINT8   Magic[6];
  UINTN   Off, Pad, Need;
  UINT64  T0 = NowMs (), TVer, TExt;
  BOOLEAN Ok = FALSE;

  Mod = AllocatePool (sizeof (mNoAvbLkmElf));
  if (Mod == NULL) return FALSE;
  CopyMem (Mod, mNoAvbLkmElf, sizeof (mNoAvbLkmElf));

  if (!FindKernelVermagic (KernelBuf, KernelSize, Vermagic, sizeof (Vermagic))) goto Out;
  Pos = (UINT8 *)FindBytesInBuf (Mod, sizeof (mNoAvbLkmElf), "vermagic=");
  if (Pos == NULL) goto Out;
  {
    UINT8 *Val = Pos + 9U, *End = Val; UINTN Cap;
    while (End < Mod + sizeof (mNoAvbLkmElf) && *End != 0) End++;
    Cap = (UINTN)(End - Val);
    if (AsciiStrLen (Vermagic) + 1U > Cap) goto Out;
    ZeroMem (Val, Cap + 1U);
    AsciiStrCpyS ((CHAR8 *)Val, Cap + 1U, Vermagic);
  }
  TVer = NowMs ();

  ZeroMem (&S, sizeof (S));
  if (ModulesSrcSize >= 6U && CompareMem (ModulesSrcRamdisk, "070701", 6U) == 0) {
    S.Raw = ModulesSrcRamdisk; S.RawLen = ModulesSrcSize;
  } else if (ModulesSrcSize >= 8U && ReadLe32 (ModulesSrcRamdisk) == LZ4_LEGACY_MAGIC) {
    S.BlockBuf = AllocatePool (LZ4_MAX_BLOCK_UNCOMP_SIZE);
    if (S.BlockBuf == NULL) goto Out;
    S.IsLz4 = TRUE; S.Lz4 = ModulesSrcRamdisk; S.Lz4Len = ModulesSrcSize; S.Lz4Pos = 4U;
  } else {
    goto Out;
  }

  while (VStreamFindCpio (&S, Magic)) {
    UINT8  Hdr[110]; UINT32 FileSz = 0, NameSz = 0; CHAR8 NameBuf[256]; UINTN Idx, Target = 3U;
    CopyMem (Hdr, Magic, 6U);
    if (!VStreamRead (&S, Hdr + 6U, 104U) ||
        !ParseHex8 ((CONST CHAR8 *)(Hdr + 54U), &FileSz) ||
        !ParseHex8 ((CONST CHAR8 *)(Hdr + 94U), &NameSz) ||
        NameSz == 0 || NameSz > 0x10000U) break;
    if (NameSz < sizeof (NameBuf)) {
      if (!VStreamRead (&S, (UINT8 *)NameBuf, NameSz)) break;
      NameBuf[NameSz] = '\0';
      CONST CHAR8 *Norm = NameBuf;
      while (*Norm == '/' || (Norm[0] == '.' && Norm[1] == '/')) Norm += (*Norm == '/') ? 1U : 2U;
      if (AsciiStrCmp (Norm, "TRAILER!!!") == 0 && Files[0] != NULL && Files[1] != NULL) break;
      for (Idx = 0; Idx < 3U; Idx++) {
        if (AsciiStrCmp (Norm, Targets[Idx]) == 0) { Target = Idx; break; }
      }
    } else {
      if (!VStreamRead (&S, NULL, NameSz)) break;
    }
    if (!VStreamRead (&S, NULL, (4U - ((CPIO_NEWC_HEADER_SIZE + NameSz) & 3U)) & 3U)) break;
    if (Target < 3U && FileSz < 4U * 1024U * 1024U) {
      UINT8 *Data = AllocatePool (FileSz + 1U);
      if (Data == NULL || !VStreamRead (&S, Data, FileSz)) { if (Data) FreePool (Data); break; }
      Data[FileSz] = '\0';
      if (Files[Target] != NULL) FreePool (Files[Target]);
      Files[Target] = Data; Lens[Target] = FileSz;
      if (Files[0] != NULL && Files[1] != NULL && Files[2] != NULL) break;
    } else {
      if (!VStreamRead (&S, NULL, FileSz)) break;
    }
    if (!VStreamRead (&S, NULL, (4U - (FileSz & 3U)) & 3U)) break;
  }
  if (S.BlockBuf != NULL) FreePool (S.BlockBuf);
  TExt = NowMs ();

  if (Files[0] == NULL || Files[1] == NULL) goto Out;

  {
    CONST CHAR8 *LineLoad = "noavb_partition_redirect.ko\n";
    CONST CHAR8 *LineDep  = "/lib/modules/noavb_partition_redirect.ko:\n";
    UINTN LLoad = AsciiStrLen (LineLoad), LDep = AsciiStrLen (LineDep);
    UINTN NeedNl = (Lens[1] > 0 && Files[1][Lens[1] - 1] != '\n') ? 1U : 0U;

    NewLens[0] = LLoad + Lens[0]; NewFiles[0] = AllocatePool (NewLens[0]);
    if (NewFiles[0] == NULL) goto Out;
    CopyMem (NewFiles[0], LineLoad, LLoad); CopyMem (NewFiles[0] + LLoad, Files[0], Lens[0]);

    NewLens[1] = Lens[1] + NeedNl + LDep; NewFiles[1] = AllocatePool (NewLens[1]);
    if (NewFiles[1] == NULL) goto Out;
    CopyMem (NewFiles[1], Files[1], Lens[1]);
    if (NeedNl) NewFiles[1][Lens[1]] = '\n';
    CopyMem (NewFiles[1] + Lens[1] + NeedNl, LineDep, LDep);

    if (Files[2] != NULL) {
      NewLens[2] = LLoad + Lens[2]; NewFiles[2] = AllocatePool (NewLens[2]);
      if (NewFiles[2] == NULL) goto Out;
      CopyMem (NewFiles[2], LineLoad, LLoad); CopyMem (NewFiles[2] + LLoad, Files[2], Lens[2]);
    }
  }

  Pad  = (4U - (*DstRamdiskSize & 3U)) & 3U;
  Need = Pad + sizeof (mNoAvbLkmElf) + NewLens[0] + NewLens[1] + NewLens[2] + 2048U;
  if (*DstRamdiskSize + Need > DstRamdiskCap) goto Out;

  if (Pad > 0) { ZeroMem (DstRamdiskBuf + *DstRamdiskSize, Pad); *DstRamdiskSize += Pad; }
  Off = *DstRamdiskSize;
  Off += AppendNewcEntry (DstRamdiskBuf + Off, 0x000F4240U, 0x81A4U, "lib/modules/noavb_partition_redirect.ko", Mod, (UINT32)sizeof (mNoAvbLkmElf));
  Off += AppendNewcEntry (DstRamdiskBuf + Off, 0x000F4241U, 0x81A4U, "lib/modules/modules.load", NewFiles[0], (UINT32)NewLens[0]);
  Off += AppendNewcEntry (DstRamdiskBuf + Off, 0x000F4242U, 0x81A4U, "lib/modules/modules.dep", NewFiles[1], (UINT32)NewLens[1]);
  if (NewFiles[2] != NULL) {
    Off += AppendNewcEntry (DstRamdiskBuf + Off, 0x000F4243U, 0x81A4U, "lib/modules/modules.load.recovery", NewFiles[2], (UINT32)NewLens[2]);
  }
  Off += AppendNewcEntry (DstRamdiskBuf + Off, 0U, 0U, "TRAILER!!!", NULL, 0U);

  DEBUG ((DEBUG_WARN, "GblPlatform: LKM overlay appended (%luB, vermagic=%lums extract=%lums total=%lums)\n",
          (UINT64)(Off - *DstRamdiskSize), (UINT64)(TVer - T0), (UINT64)(TExt - TVer), (UINT64)(NowMs () - T0)));
  *DstRamdiskSize = Off;
  Ok = TRUE;

Out:
  if (Mod) FreePool (Mod);
  for (UINTN k = 0; k < 3U; k++) {
    if (Files[k]) FreePool (Files[k]);
    if (NewFiles[k]) FreePool (NewFiles[k]);
  }
  return Ok;
}
