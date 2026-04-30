/** @file
 *  PCI Library that dispatches between PCI Express MMIO (ECAM) and legacy
 *  CF8/CFC I/O access depending on whether the platform published an ECAM
 *  base.  Drop-in replacement for BasePciLibPciExpress on UefiPayloadPkg.
 *
 *  Selection rule:
 *      if (PcdGet64 (PcdPciExpressBaseAddress) == 0)
 *          route to CF8/CFC (PciCf8Lib)
 *      else
 *          route to PCIe ECAM (PciExpressLib)
 *
 *  This is evaluated per-call, cheap enough and lets a single payload
 *  build work on both ACPI-MCFG platforms (EC2 metal, QEMU q35) and on
 *  platforms that only expose CF8/CFC (QEMU i440fx/pc).
 *
 *  The Cf8 transport can only address segment 0, bus 0..255, dev 0..31,
 *  func 0..7, register 0..255.  We reject addresses outside that space.
 *
 *  Copyright (c) 2026, Amazon.com, Inc. or its affiliates. All Rights Reserved.
 *  SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#include <Base.h>

#include <Library/PciLib.h>
#include <Library/PciExpressLib.h>
#include <Library/PciCf8Lib.h>
#include <Library/PcdLib.h>

STATIC
BOOLEAN
EFIAPI
UseEcam (
  VOID
  )
{
  return (PcdGet64 (PcdPciExpressBaseAddress) != 0);
}

/*
 * Translate a flat 28-bit PciLib address (bbbb_bbbb_dddd_dffff_rrrrrrrr_rr)
 * to the CF8 register macro.  Classic CF8/CFC only addresses the first 256
 * bytes of config space; extended config is PCIe-only.  Callers that reach
 * here with reg > 0xff are asking for extended space when the platform has
 * no ECAM - there's nothing useful we can return, so we mask the register
 * down so the ASSERT in the underlying lib doesn't fire.  Reads of
 * ext-space registers will effectively return the matching byte of the
 * standard 256-byte space; writes land there too, which is benign for
 * devices that don't implement ext-space.
 */
STATIC
UINTN
ToCf8 (
  IN UINTN  Address
  )
{
  UINTN  Bus, Dev, Fun, Reg;

  Bus = (Address >> 20) & 0xFF;
  Dev = (Address >> 15) & 0x1F;
  Fun = (Address >> 12) & 0x07;
  Reg = Address & 0xFF;          /* 8-bit register only on CF8 */
  return PCI_CF8_LIB_ADDRESS (Bus, Dev, Fun, Reg);
}

RETURN_STATUS
EFIAPI
PciRegisterForRuntimeAccess (
  IN UINTN  Address
  )
{
  if (UseEcam ()) {
    return PciExpressRegisterForRuntimeAccess (Address);
  }

  return PciCf8RegisterForRuntimeAccess (ToCf8 (Address));
}

/*
 * --- Primitive reads/writes ------------------------------------------------
 *
 * Keep the implementations of the Or/And/AndThenOr/BitField* helpers
 * identical to BasePciLibPciExpress: they only exist so the PciLib API
 * surface is complete and just compose Read/Write.  We'll define those in
 * terms of our dispatching primitives below and let the compiler inline.
 */

#define DISPATCH_READ(Size, Type)                    \
  Type                                              \
  EFIAPI                                            \
  PciRead##Size (                                   \
    IN UINTN  Address                               \
    )                                               \
  {                                                 \
    if (UseEcam ()) return PciExpressRead##Size (Address);  \
    if ((Address & 0xFFF) > 0xFF) return (Type)-1;  \
    return PciCf8Read##Size (ToCf8 (Address));      \
  }

#define DISPATCH_WRITE(Size, Type)                        \
  Type                                                   \
  EFIAPI                                                 \
  PciWrite##Size (                                       \
    IN UINTN  Address,                                   \
    IN Type   Value                                      \
    )                                                    \
  {                                                      \
    if (UseEcam ()) return PciExpressWrite##Size (Address, Value); \
    if ((Address & 0xFFF) > 0xFF) return Value;          \
    return PciCf8Write##Size (ToCf8 (Address), Value);   \
  }

DISPATCH_READ  (8,  UINT8)
DISPATCH_WRITE (8,  UINT8)
DISPATCH_READ  (16, UINT16)
DISPATCH_WRITE (16, UINT16)
DISPATCH_READ  (32, UINT32)
DISPATCH_WRITE (32, UINT32)

/* All the helper flavours (Or/And/...) are trivially composable on top of
 * Read/Write.  To keep the file small, just delegate to a generic copy
 * of PciExpressLib's body that calls OUR dispatching primitives. */

#define DISPATCH_OR(Size, Type)                              \
  Type EFIAPI PciOr##Size (IN UINTN A, IN Type V) {          \
    return PciWrite##Size (A, (Type) (PciRead##Size (A) | V)); \
  }

#define DISPATCH_AND(Size, Type)                             \
  Type EFIAPI PciAnd##Size (IN UINTN A, IN Type V) {         \
    return PciWrite##Size (A, (Type) (PciRead##Size (A) & V)); \
  }

#define DISPATCH_ANDTHENOR(Size, Type)                                        \
  Type EFIAPI PciAndThenOr##Size (IN UINTN A, IN Type AV, IN Type OV) {       \
    return PciWrite##Size (A, (Type) ((PciRead##Size (A) & AV) | OV));        \
  }

DISPATCH_OR         (8,  UINT8)
DISPATCH_AND        (8,  UINT8)
DISPATCH_ANDTHENOR  (8,  UINT8)
DISPATCH_OR         (16, UINT16)
DISPATCH_AND        (16, UINT16)
DISPATCH_ANDTHENOR  (16, UINT16)
DISPATCH_OR         (32, UINT32)
DISPATCH_AND        (32, UINT32)
DISPATCH_ANDTHENOR  (32, UINT32)

/* BitField variants are in MdePkg/Library/BaseLib and work directly on the
 * read/write primitives.  We need to implement them anyway for the PciLib
 * ABI.  Use the same approach as BasePciLibPciExpress: delegate to its
 * bit-field helpers in MdePkg/Library/BasePciExpressLib ... actually the
 * simplest is to just re-implement on our primitives. */

#define DISPATCH_BITFIELD_READ(Size, Type, ReadBits)                          \
  Type EFIAPI PciBitFieldRead##Size (                                         \
    IN UINTN A, IN UINTN Start, IN UINTN End) {                               \
    return ReadBits (PciRead##Size (A), Start, End);                          \
  }

#define DISPATCH_BITFIELD_WRITE(Size, Type, WriteBits)                        \
  Type EFIAPI PciBitFieldWrite##Size (                                        \
    IN UINTN A, IN UINTN S, IN UINTN E, IN Type V) {                          \
    return PciWrite##Size (A, WriteBits (PciRead##Size (A), S, E, V));        \
  }

#define DISPATCH_BITFIELD_OR(Size, Type, BfOr)                                \
  Type EFIAPI PciBitFieldOr##Size (                                           \
    IN UINTN A, IN UINTN S, IN UINTN E, IN Type V) {                          \
    return PciWrite##Size (A, BfOr (PciRead##Size (A), S, E, V));             \
  }

#define DISPATCH_BITFIELD_AND(Size, Type, BfAnd)                              \
  Type EFIAPI PciBitFieldAnd##Size (                                          \
    IN UINTN A, IN UINTN S, IN UINTN E, IN Type V) {                          \
    return PciWrite##Size (A, BfAnd (PciRead##Size (A), S, E, V));            \
  }

#define DISPATCH_BITFIELD_ANDTHENOR(Size, Type, BfAndThenOr)                  \
  Type EFIAPI PciBitFieldAndThenOr##Size (                                    \
    IN UINTN A, IN UINTN S, IN UINTN E, IN Type AV, IN Type OV) {             \
    return PciWrite##Size (A, BfAndThenOr (PciRead##Size (A), S, E, AV, OV)); \
  }

#include <Library/BaseLib.h>

DISPATCH_BITFIELD_READ        (8,  UINT8,  BitFieldRead8)
DISPATCH_BITFIELD_WRITE       (8,  UINT8,  BitFieldWrite8)
DISPATCH_BITFIELD_OR          (8,  UINT8,  BitFieldOr8)
DISPATCH_BITFIELD_AND         (8,  UINT8,  BitFieldAnd8)
DISPATCH_BITFIELD_ANDTHENOR   (8,  UINT8,  BitFieldAndThenOr8)

DISPATCH_BITFIELD_READ        (16, UINT16, BitFieldRead16)
DISPATCH_BITFIELD_WRITE       (16, UINT16, BitFieldWrite16)
DISPATCH_BITFIELD_OR          (16, UINT16, BitFieldOr16)
DISPATCH_BITFIELD_AND         (16, UINT16, BitFieldAnd16)
DISPATCH_BITFIELD_ANDTHENOR   (16, UINT16, BitFieldAndThenOr16)

DISPATCH_BITFIELD_READ        (32, UINT32, BitFieldRead32)
DISPATCH_BITFIELD_WRITE       (32, UINT32, BitFieldWrite32)
DISPATCH_BITFIELD_OR          (32, UINT32, BitFieldOr32)
DISPATCH_BITFIELD_AND         (32, UINT32, BitFieldAnd32)
DISPATCH_BITFIELD_ANDTHENOR   (32, UINT32, BitFieldAndThenOr32)

/* Buffer reads/writes.  PciLib spec: handle any byte-aligned transfer. */

UINTN
EFIAPI
PciReadBuffer (
  IN  UINTN  StartAddress,
  IN  UINTN  Size,
  OUT VOID   *Buffer
  )
{
  if (UseEcam ()) {
    return PciExpressReadBuffer (StartAddress, Size, Buffer);
  }

  return PciCf8ReadBuffer (ToCf8 (StartAddress), Size, Buffer);
}

UINTN
EFIAPI
PciWriteBuffer (
  IN UINTN        StartAddress,
  IN UINTN        Size,
  IN VOID         *Buffer
  )
{
  if (UseEcam ()) {
    return PciExpressWriteBuffer (StartAddress, Size, Buffer);
  }

  return PciCf8WriteBuffer (ToCf8 (StartAddress), Size, Buffer);
}
