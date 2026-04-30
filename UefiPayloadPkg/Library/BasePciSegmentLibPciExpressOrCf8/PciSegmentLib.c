/** @file
 *  PCI Segment Library that dispatches between PCIe ECAM MMIO and the
 *  legacy CF8/CFC I/O ports depending on whether the platform provided an
 *  ECAM base (via UefiPayloadPkg's PciSegmentInfoLibAcpiBoardInfo).
 *
 *  The stock BasePciSegmentLibSegmentInfo always accesses ECAM.  On systems
 *  without an MCFG (e.g. QEMU i440fx BIOS, or any legacy PC) ECAM base is
 *  zero and direct MMIO reads return garbage.  We fix that at runtime by
 *  dispatching every accessor to the CF8/CFC PciLib when ECAM is not
 *  available.
 *
 *  This implementation only supports PCI segment 0 for the CF8 fallback
 *  (that's all CF8 can reach anyway).  Multi-segment ECAM still works as
 *  before when ECAM is set up.
 *
 *  Copyright (c) 2026, Amazon.com, Inc. or its affiliates. All Rights Reserved.
 *  SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#include <Base.h>

#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/PcdLib.h>
#include <Library/PciCf8Lib.h>
#include <Library/PciSegmentInfoLib.h>
#include <Library/PciSegmentLib.h>

STATIC
BOOLEAN
EFIAPI
UseEcam (
  VOID
  )
{
  UINTN              Count;
  PCI_SEGMENT_INFO   *Info;

  Info = GetPciSegmentInfo (&Count);
  return (Info != NULL) && (Count > 0) && (Info[0].BaseAddress != 0);
}

/* Address layout of PciSegmentLib (64 bit):
 *   | Seg(16) | 0 | Bus(8) | Dev(5) | Fn(3) | Reg(12) |
 * Mask the register down to 8 bits when falling back to CF8 since extended
 * config space is PCIe-only. */
STATIC
UINTN
ToCf8 (
  IN UINT64  Address
  )
{
  UINTN  Bus, Dev, Fun, Reg;

  Bus = (UINTN)((Address >> 20) & 0xFF);
  Dev = (UINTN)((Address >> 15) & 0x1F);
  Fun = (UINTN)((Address >> 12) & 0x07);
  Reg = (UINTN)(Address & 0xFF);
  return PCI_CF8_LIB_ADDRESS (Bus, Dev, Fun, Reg);
}

STATIC
UINTN
EcamAddress (
  IN UINT64  Address
  )
{
  UINTN             Count;
  PCI_SEGMENT_INFO  *Info;
  UINT16            Seg;
  UINTN             Bus, Dev, Fun, Reg;

  Info = GetPciSegmentInfo (&Count);
  Seg = (UINT16)(Address >> 32);

  while (Count-- != 0) {
    if (Info->SegmentNumber == Seg) {
      Bus = (UINTN)((Address >> 20) & 0xFF);
      Dev = (UINTN)((Address >> 15) & 0x1F);
      Fun = (UINTN)((Address >> 12) & 0x07);
      Reg = (UINTN)(Address & 0xFFF);
      return (UINTN)Info->BaseAddress +
             ((Bus << 20) | (Dev << 15) | (Fun << 12) | Reg);
    }

    Info++;
  }

  ASSERT (FALSE);
  return 0;
}

RETURN_STATUS
EFIAPI
PciSegmentRegisterForRuntimeAccess (
  IN UINTN  Address
  )
{
  return RETURN_UNSUPPORTED;
}

/* ------------------------------------------------------------------ */
/*  Basic read / write dispatch                                       */
/* ------------------------------------------------------------------ */

#define SEG_DISPATCH_READ(Size, Type, MmioRead, Cf8Read)    \
  Type                                                      \
  EFIAPI                                                    \
  PciSegmentRead##Size (                                    \
    IN UINT64  Address                                      \
    )                                                       \
  {                                                         \
    if (UseEcam ()) return MmioRead (EcamAddress (Address));\
    if ((Address & 0xFFF) > 0xFF) return (Type)-1;          \
    return Cf8Read (ToCf8 (Address));                       \
  }

#define SEG_DISPATCH_WRITE(Size, Type, MmioWrite, Cf8Write)         \
  Type                                                              \
  EFIAPI                                                            \
  PciSegmentWrite##Size (                                           \
    IN UINT64  Address,                                             \
    IN Type    Value                                                \
    )                                                               \
  {                                                                 \
    if (UseEcam ()) return MmioWrite (EcamAddress (Address), Value);\
    if ((Address & 0xFFF) > 0xFF) return Value;                     \
    return Cf8Write (ToCf8 (Address), Value);                       \
  }

SEG_DISPATCH_READ  ( 8, UINT8,  MmioRead8,  PciCf8Read8)
SEG_DISPATCH_WRITE ( 8, UINT8,  MmioWrite8, PciCf8Write8)
SEG_DISPATCH_READ  (16, UINT16, MmioRead16, PciCf8Read16)
SEG_DISPATCH_WRITE (16, UINT16, MmioWrite16, PciCf8Write16)
SEG_DISPATCH_READ  (32, UINT32, MmioRead32, PciCf8Read32)
SEG_DISPATCH_WRITE (32, UINT32, MmioWrite32, PciCf8Write32)

/* ------------------------------------------------------------------ */
/*  Compound helpers - composed on top of Read/Write.                */
/* ------------------------------------------------------------------ */

#define SEG_OR(Size, Type) \
  Type EFIAPI PciSegmentOr##Size (IN UINT64 A, IN Type V) { \
    return PciSegmentWrite##Size (A, (Type)(PciSegmentRead##Size (A) | V)); \
  }

#define SEG_AND(Size, Type) \
  Type EFIAPI PciSegmentAnd##Size (IN UINT64 A, IN Type V) { \
    return PciSegmentWrite##Size (A, (Type)(PciSegmentRead##Size (A) & V)); \
  }

#define SEG_ANDTHENOR(Size, Type) \
  Type EFIAPI PciSegmentAndThenOr##Size (IN UINT64 A, IN Type AV, IN Type OV) { \
    return PciSegmentWrite##Size (A, (Type)((PciSegmentRead##Size (A) & AV) | OV)); \
  }

SEG_OR         ( 8, UINT8)
SEG_AND        ( 8, UINT8)
SEG_ANDTHENOR  ( 8, UINT8)
SEG_OR         (16, UINT16)
SEG_AND        (16, UINT16)
SEG_ANDTHENOR  (16, UINT16)
SEG_OR         (32, UINT32)
SEG_AND        (32, UINT32)
SEG_ANDTHENOR  (32, UINT32)

/* Bit field ops - composed on top of Read/Write + BaseLib. */

#define SEG_BF_READ(Size, Type, BfR) \
  Type EFIAPI PciSegmentBitFieldRead##Size ( \
    IN UINT64 A, IN UINTN S, IN UINTN E) { \
    return BfR (PciSegmentRead##Size (A), S, E); \
  }

#define SEG_BF_WRITE(Size, Type, BfW) \
  Type EFIAPI PciSegmentBitFieldWrite##Size ( \
    IN UINT64 A, IN UINTN S, IN UINTN E, IN Type V) { \
    return PciSegmentWrite##Size (A, BfW (PciSegmentRead##Size (A), S, E, V)); \
  }

#define SEG_BF_OR(Size, Type, Bf) \
  Type EFIAPI PciSegmentBitFieldOr##Size ( \
    IN UINT64 A, IN UINTN S, IN UINTN E, IN Type V) { \
    return PciSegmentWrite##Size (A, Bf (PciSegmentRead##Size (A), S, E, V)); \
  }

#define SEG_BF_AND(Size, Type, Bf) \
  Type EFIAPI PciSegmentBitFieldAnd##Size ( \
    IN UINT64 A, IN UINTN S, IN UINTN E, IN Type V) { \
    return PciSegmentWrite##Size (A, Bf (PciSegmentRead##Size (A), S, E, V)); \
  }

#define SEG_BF_ANDTHENOR(Size, Type, Bf) \
  Type EFIAPI PciSegmentBitFieldAndThenOr##Size ( \
    IN UINT64 A, IN UINTN S, IN UINTN E, IN Type AV, IN Type OV) { \
    return PciSegmentWrite##Size (A, Bf (PciSegmentRead##Size (A), S, E, AV, OV)); \
  }

SEG_BF_READ       ( 8, UINT8,  BitFieldRead8)
SEG_BF_WRITE      ( 8, UINT8,  BitFieldWrite8)
SEG_BF_OR         ( 8, UINT8,  BitFieldOr8)
SEG_BF_AND        ( 8, UINT8,  BitFieldAnd8)
SEG_BF_ANDTHENOR  ( 8, UINT8,  BitFieldAndThenOr8)

SEG_BF_READ       (16, UINT16, BitFieldRead16)
SEG_BF_WRITE      (16, UINT16, BitFieldWrite16)
SEG_BF_OR         (16, UINT16, BitFieldOr16)
SEG_BF_AND        (16, UINT16, BitFieldAnd16)
SEG_BF_ANDTHENOR  (16, UINT16, BitFieldAndThenOr16)

SEG_BF_READ       (32, UINT32, BitFieldRead32)
SEG_BF_WRITE      (32, UINT32, BitFieldWrite32)
SEG_BF_OR         (32, UINT32, BitFieldOr32)
SEG_BF_AND        (32, UINT32, BitFieldAnd32)
SEG_BF_ANDTHENOR  (32, UINT32, BitFieldAndThenOr32)

/* Buffer reads / writes. */

UINTN
EFIAPI
PciSegmentReadBuffer (
  IN  UINT64  StartAddress,
  IN  UINTN   Size,
  OUT VOID    *Buffer
  )
{
  UINTN  Total;
  UINT8  *P;

  Total = 0;
  P = Buffer;
  while (Size != 0) {
    UINTN  Chunk;

    if ((StartAddress & 1) != 0 || Size == 1) {
      *P = PciSegmentRead8 (StartAddress);
      Chunk = 1;
    } else if ((StartAddress & 3) != 0 || Size < 4) {
      *(UINT16 *)P = PciSegmentRead16 (StartAddress);
      Chunk = 2;
    } else {
      *(UINT32 *)P = PciSegmentRead32 (StartAddress);
      Chunk = 4;
    }

    StartAddress += Chunk;
    P += Chunk;
    Size -= Chunk;
    Total += Chunk;
  }

  return Total;
}

UINTN
EFIAPI
PciSegmentWriteBuffer (
  IN UINT64  StartAddress,
  IN UINTN   Size,
  IN VOID    *Buffer
  )
{
  UINTN  Total;
  UINT8  *P;

  Total = 0;
  P = Buffer;
  while (Size != 0) {
    UINTN  Chunk;

    if ((StartAddress & 1) != 0 || Size == 1) {
      PciSegmentWrite8 (StartAddress, *P);
      Chunk = 1;
    } else if ((StartAddress & 3) != 0 || Size < 4) {
      PciSegmentWrite16 (StartAddress, *(UINT16 *)P);
      Chunk = 2;
    } else {
      PciSegmentWrite32 (StartAddress, *(UINT32 *)P);
      Chunk = 4;
    }

    StartAddress += Chunk;
    P += Chunk;
    Size -= Chunk;
    Total += Chunk;
  }

  return Total;
}
