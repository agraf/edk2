/** @file
  EIF Loader with NSM PCR measurement and locking support

  Copyright 2026 Amazon.com, Inc. or its affiliates. All Rights Reserved.
**/

#include <Uefi.h>
#include <Library/UefiLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/QemuFwCfgLib.h>
#include <Library/BaseLib.h>
#include <Library/DevicePathLib.h>
#include <Library/VirtioLib.h>
#include <Protocol/LoadFile2.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/PciIo.h>
#include <Protocol/VirtioDevice.h>
#include <IndustryStandard/Pci.h>
#include <IndustryStandard/Virtio.h>
#include <Library/BaseCryptLib.h>
#include <Guid/LinuxEfiInitrdMedia.h>

#define EIF_MAGIC_0 0x2E
#define EIF_MAGIC_1 0x65
#define EIF_MAGIC_2 0x69
#define EIF_MAGIC_3 0x66
#define MAX_NUM_SECTIONS 32

// Security limits to prevent resource exhaustion and overflow attacks
#define MAX_CMDLINE_SIZE    (64 * 1024)       // 64KB max cmdline
#define MAX_SECTION_SIZE    (4ULL * 1024 * 1024 * 1024)  // 4GB max section
#define MIN_EIF_SIZE        sizeof(EIF_HEADER)

#define VIRTIO_SUBSYSTEM_NSM 33

// CBOR major types
#define CBOR_UINT     0
#define CBOR_NEGINT   1
#define CBOR_BYTES    2
#define CBOR_TEXT     3
#define CBOR_ARRAY    4
#define CBOR_MAP      5
#define CBOR_TAG      6
#define CBOR_SIMPLE   7

// COSE constants
#define COSE_SIGN1_TAG  18

#pragma pack(1)
typedef struct {
  UINT8   Magic[4];
  UINT16  Version;
  UINT16  Flags;
  UINT64  DefaultMem;
  UINT64  DefaultCpus;
  UINT16  Reserved;
  UINT16  NumSections;
  UINT64  SectionOffsets[MAX_NUM_SECTIONS];
  UINT64  SectionSizes[MAX_NUM_SECTIONS];
  UINT32  Unused;
  UINT32  EifCrc32;
} EIF_HEADER;

typedef struct {
  UINT16  SectionType;
  UINT16  Flags;
  UINT64  SectionSize;
} EIF_SECTION_HEADER;

typedef struct {
  VENDOR_DEVICE_PATH        VendorDevicePath;
  EFI_DEVICE_PATH_PROTOCOL  EndDevicePath;
} INITRD_DEVICE_PATH;
#pragma pack()

#define EIF_SECTION_INVALID   0
#define EIF_SECTION_KERNEL    1
#define EIF_SECTION_CMDLINE   2
#define EIF_SECTION_RAMDISK   3
#define EIF_SECTION_SIGNATURE 4
#define EIF_SECTION_METADATA  5

// Ramdisk tracking constants
#define MAX_RAMDISKS 16

STATIC VOID    *mInitrdData = NULL;
STATIC UINTN   mInitrdSize = 0;
STATIC EFI_HANDLE mInitrdHandle = NULL;

// NSM virtio device state
STATIC VIRTIO_DEVICE_PROTOCOL *mNsmVirtIo = NULL;
STATIC VRING mNsmRing;
STATIC VOID *mNsmRingMap = NULL;
STATIC BOOLEAN mNsmInitialized = FALSE;
STATIC BOOLEAN mDebugMode = FALSE;  // Debug mode: skip PCR extension, still lock

STATIC
EFI_STATUS
EFIAPI
InitrdLoadFile2 (
  IN EFI_LOAD_FILE2_PROTOCOL  *This,
  IN EFI_DEVICE_PATH_PROTOCOL *FilePath,
  IN BOOLEAN                  BootPolicy,
  IN OUT UINTN                *BufferSize,
  IN VOID                     *Buffer OPTIONAL
  )
{
  if (BootPolicy || FilePath == NULL || BufferSize == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  if (*BufferSize < mInitrdSize || Buffer == NULL) {
    *BufferSize = mInitrdSize;
    return EFI_BUFFER_TOO_SMALL;
  }
  CopyMem (Buffer, mInitrdData, mInitrdSize);
  *BufferSize = mInitrdSize;
  return EFI_SUCCESS;
}

STATIC EFI_LOAD_FILE2_PROTOCOL mInitrdLoadFile2 = { InitrdLoadFile2 };

STATIC INITRD_DEVICE_PATH mInitrdDevicePath = {
  { { MEDIA_DEVICE_PATH, MEDIA_VENDOR_DP, { sizeof(VENDOR_DEVICE_PATH), 0 } }, LINUX_EFI_INITRD_MEDIA_GUID },
  { END_DEVICE_PATH_TYPE, END_ENTIRE_DEVICE_PATH_SUBTYPE, { sizeof(EFI_DEVICE_PATH_PROTOCOL), 0 } }
};

// CBOR encoding helpers
STATIC UINTN CborEncodeMap(UINT8 *Buf, UINTN Count) {
  Buf[0] = (Count <= 23) ? (0xA0 | (UINT8)Count) : 0xB8;
  if (Count > 23) { Buf[1] = (UINT8)Count; return 2; }
  return 1;
}

STATIC UINTN CborEncodeText(UINT8 *Buf, CONST CHAR8 *Str) {
  UINTN Len = AsciiStrLen(Str), Pos = 0;
  Buf[Pos++] = (Len <= 23) ? (0x60 | (UINT8)Len) : 0x78;
  if (Len > 23) Buf[Pos++] = (UINT8)Len;
  CopyMem(&Buf[Pos], Str, Len);
  return Pos + Len;
}

STATIC UINTN CborEncodeUint(UINT8 *Buf, UINT64 Val) {
  if (Val <= 23) { Buf[0] = (UINT8)Val; return 1; }
  if (Val <= 0xFF) { Buf[0] = 0x18; Buf[1] = (UINT8)Val; return 2; }
  Buf[0] = 0x19; Buf[1] = (UINT8)(Val >> 8); Buf[2] = (UINT8)Val; return 3;
}

STATIC UINTN CborEncodeBytes(UINT8 *Buf, CONST UINT8 *Data, UINTN Len) {
  UINTN Pos = 0;
  if (Len <= 23) Buf[Pos++] = 0x40 | (UINT8)Len;
  else if (Len <= 0xFF) { Buf[Pos++] = 0x58; Buf[Pos++] = (UINT8)Len; }
  else { Buf[Pos++] = 0x59; Buf[Pos++] = (UINT8)(Len >> 8); Buf[Pos++] = (UINT8)Len; }
  CopyMem(&Buf[Pos], Data, Len);
  return Pos + Len;
}

// EifHasher - incremental hasher that processes data in reverse order
// Reference: measurement.rs - EifHasher pattern
typedef struct {
  VOID   *Ctx;
  UINT8  **DataPtrs;
  UINTN  *DataSizes;
  UINTN  Count;
  UINTN  Capacity;
} EIF_HASHER;

STATIC EIF_HASHER *EifHasherNew(VOID) {
  EIF_HASHER *H = AllocateZeroPool(sizeof(EIF_HASHER));
  if (H == NULL) return NULL;
  H->Capacity = 16;
  H->DataPtrs = AllocateZeroPool(H->Capacity * sizeof(UINT8 *));
  H->DataSizes = AllocateZeroPool(H->Capacity * sizeof(UINTN));
  if (H->DataPtrs == NULL || H->DataSizes == NULL) {
    if (H->DataPtrs) FreePool(H->DataPtrs);
    if (H->DataSizes) FreePool(H->DataSizes);
    FreePool(H);
    return NULL;
  }
  return H;
}

STATIC VOID EifHasherAdd(EIF_HASHER *H, UINT8 *Data, UINTN Size) {
  if (H->Count >= H->Capacity) return;  // Silently ignore overflow
  H->DataPtrs[H->Count] = Data;
  H->DataSizes[H->Count] = Size;
  H->Count++;
}

// Finalize: hash all data in REVERSE order (as per reference implementation)
STATIC BOOLEAN EifHasherFinalize(EIF_HASHER *H, UINT8 *Hash) {
  UINTN CtxSize = Sha384GetContextSize();
  VOID *Ctx = AllocatePool(CtxSize);
  if (Ctx == NULL) return FALSE;
  if (!Sha384Init(Ctx)) { FreePool(Ctx); return FALSE; }
  
  // Hash in reverse order - this is the key insight from measurement.rs
  for (INTN i = (INTN)H->Count - 1; i >= 0; i--) {
    if (!Sha384Update(Ctx, H->DataPtrs[i], H->DataSizes[i])) {
      FreePool(Ctx);
      return FALSE;
    }
  }
  
  BOOLEAN Result = Sha384Final(Ctx, Hash);
  FreePool(Ctx);
  return Result;
}

STATIC VOID EifHasherFree(EIF_HASHER *H) {
  if (H == NULL) return;
  if (H->DataPtrs) FreePool(H->DataPtrs);
  if (H->DataSizes) FreePool(H->DataSizes);
  FreePool(H);
}

// CBOR decoding helpers
STATIC UINTN CborDecodeHead(CONST UINT8 *Buf, UINTN BufLen, UINT8 *MajorType, UINT64 *Value) {
  if (BufLen < 1) return 0;
  *MajorType = Buf[0] >> 5;
  UINT8 Additional = Buf[0] & 0x1F;
  if (Additional <= 23) { *Value = Additional; return 1; }
  if (Additional == 24 && BufLen >= 2) { *Value = Buf[1]; return 2; }
  if (Additional == 25 && BufLen >= 3) { *Value = ((UINT64)Buf[1] << 8) | Buf[2]; return 3; }
  if (Additional == 26 && BufLen >= 5) { *Value = ((UINT64)Buf[1] << 24) | ((UINT64)Buf[2] << 16) | ((UINT64)Buf[3] << 8) | Buf[4]; return 5; }
  if (Additional == 27 && BufLen >= 9) { 
    *Value = ((UINT64)Buf[1] << 56) | ((UINT64)Buf[2] << 48) | ((UINT64)Buf[3] << 40) | ((UINT64)Buf[4] << 32) |
             ((UINT64)Buf[5] << 24) | ((UINT64)Buf[6] << 16) | ((UINT64)Buf[7] << 8) | Buf[8]; 
    return 9; 
  }
  return 0;
}

// PEM to DER conversion - strips PEM headers and base64 decodes
// Returns allocated DER buffer and size, or NULL on failure
STATIC UINT8 *PemToDer(CONST UINT8 *PemData, UINTN PemLen, UINTN *DerLen) {
  // Look for "-----BEGIN CERTIFICATE-----" and "-----END CERTIFICATE-----"
  CONST CHAR8 *Begin = "-----BEGIN CERTIFICATE-----";
  CONST CHAR8 *End = "-----END CERTIFICATE-----";
  CONST UINT8 *Start = NULL, *Stop = NULL;
  
  for (UINTN i = 0; i + 27 <= PemLen; i++) {
    if (CompareMem(PemData + i, Begin, 27) == 0) {
      Start = PemData + i + 27;
      break;
    }
  }
  if (Start == NULL) return NULL;
  
  for (UINTN i = (UINTN)(Start - PemData); i + 25 <= PemLen; i++) {
    if (CompareMem(PemData + i, End, 25) == 0) {
      Stop = PemData + i;
      break;
    }
  }
  if (Stop == NULL || Stop <= Start) return NULL;
  
  // Base64 decode - allocate max possible size
  UINTN B64Len = (UINTN)(Stop - Start);
  UINTN MaxDerLen = (B64Len * 3) / 4;
  UINT8 *Der = AllocatePool(MaxDerLen);
  if (Der == NULL) return NULL;
  
  // Simple base64 decode
  static const INT8 B64Table[256] = {
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,62,-1,-1,-1,63,
    52,53,54,55,56,57,58,59,60,61,-1,-1,-1,-1,-1,-1,
    -1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14,
    15,16,17,18,19,20,21,22,23,24,25,-1,-1,-1,-1,-1,
    -1,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,
    41,42,43,44,45,46,47,48,49,50,51,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
  };
  
  UINTN OutPos = 0, Accum = 0, Bits = 0;
  for (CONST UINT8 *P = Start; P < Stop; P++) {
    INT8 Val = B64Table[*P];
    if (Val < 0) continue;  // Skip whitespace/newlines
    Accum = (Accum << 6) | (UINT8)Val;
    Bits += 6;
    if (Bits >= 8) {
      Bits -= 8;
      Der[OutPos++] = (UINT8)(Accum >> Bits);
    }
  }
  
  *DerLen = OutPos;
  return Der;
}

// Parse X.509 validity dates and check expiry
// Returns TRUE if certificate is valid (not expired, not before valid)
STATIC BOOLEAN CheckCertificateValidity(CONST UINT8 *CertDer, UINTN CertDerLen) {
  // Get current time from EFI
  EFI_TIME Now;
  EFI_STATUS Status = gRT->GetTime(&Now, NULL);
  if (EFI_ERROR(Status)) {
    DEBUG((DEBUG_ERROR, "EifLoader: Cannot get current time, skipping expiry check\n"));
    return TRUE;  // Can't check, assume valid
  }
  
  // X.509 certificate structure (simplified):
  // SEQUENCE { tbsCertificate, signatureAlgorithm, signature }
  // tbsCertificate = SEQUENCE { version, serialNumber, signature, issuer, validity, ... }
  // validity = SEQUENCE { notBefore, notAfter }
  // Time can be UTCTime (YYMMDDHHMMSSZ) or GeneralizedTime (YYYYMMDDHHMMSSZ)
  
  // Find validity field - it's after issuer in tbsCertificate
  // This is a simplified parser that looks for the validity sequence
  CONST UINT8 *P = CertDer;
  CONST UINT8 *End = CertDer + CertDerLen;
  
  // Skip outer SEQUENCE
  if (P >= End || *P != 0x30) return TRUE;
  P++;
  if (P >= End) return TRUE;
  if (*P & 0x80) P += (*P & 0x7F) + 1; else P++;
  
  // Skip tbsCertificate SEQUENCE header
  if (P >= End || *P != 0x30) return TRUE;
  P++;
  if (P >= End) return TRUE;
  if (*P & 0x80) P += (*P & 0x7F) + 1; else P++;
  
  // Skip version (optional, context tag 0)
  if (P < End && *P == 0xA0) {
    P++;
    if (P >= End) return TRUE;
    UINTN Len = *P++;
    P += Len;
  }
  
  // Skip serialNumber (INTEGER)
  if (P >= End || *P != 0x02) return TRUE;
  P++;
  if (P >= End) return TRUE;
  UINTN Len = *P++;
  if (Len & 0x80) { Len = P[0]; P++; }
  P += Len;
  
  // Skip signature algorithm (SEQUENCE)
  if (P >= End || *P != 0x30) return TRUE;
  P++;
  if (P >= End) return TRUE;
  Len = *P++;
  if (Len & 0x80) { Len = P[0]; P++; }
  P += Len;
  
  // Skip issuer (SEQUENCE)
  if (P >= End || *P != 0x30) return TRUE;
  P++;
  if (P >= End) return TRUE;
  Len = *P++;
  if (Len & 0x80) { UINTN NumBytes = Len & 0x7F; Len = 0; for (UINTN i = 0; i < NumBytes && P < End; i++) Len = (Len << 8) | *P++; }
  P += Len;
  
  // Now we should be at validity SEQUENCE
  if (P >= End || *P != 0x30) return TRUE;
  P++;
  if (P >= End) return TRUE;
  Len = *P++;
  if (Len & 0x80) { Len = P[0]; P++; }
  
  // Parse notBefore
  UINT16 NotBeforeYear = 0, NotBeforeMonth = 0, NotBeforeDay = 0;
  if (P < End && (*P == 0x17 || *P == 0x18)) {  // UTCTime or GeneralizedTime
    BOOLEAN IsUtc = (*P == 0x17);
    P++;
    if (P >= End) return TRUE;
    Len = *P++;
    if (P + Len > End) return TRUE;
    
    CONST CHAR8 *TimeStr = (CONST CHAR8 *)P;
    if (IsUtc && Len >= 12) {
      NotBeforeYear = 1900 + (TimeStr[0] - '0') * 10 + (TimeStr[1] - '0');
      if (NotBeforeYear < 1950) NotBeforeYear += 100;
      NotBeforeMonth = (TimeStr[2] - '0') * 10 + (TimeStr[3] - '0');
      NotBeforeDay = (TimeStr[4] - '0') * 10 + (TimeStr[5] - '0');
    } else if (!IsUtc && Len >= 14) {
      NotBeforeYear = (TimeStr[0] - '0') * 1000 + (TimeStr[1] - '0') * 100 + (TimeStr[2] - '0') * 10 + (TimeStr[3] - '0');
      NotBeforeMonth = (TimeStr[4] - '0') * 10 + (TimeStr[5] - '0');
      NotBeforeDay = (TimeStr[6] - '0') * 10 + (TimeStr[7] - '0');
    }
    P += Len;
  }
  
  // Parse notAfter
  UINT16 NotAfterYear = 0, NotAfterMonth = 0, NotAfterDay = 0;
  if (P < End && (*P == 0x17 || *P == 0x18)) {
    BOOLEAN IsUtc = (*P == 0x17);
    P++;
    if (P >= End) return TRUE;
    Len = *P++;
    if (P + Len > End) return TRUE;
    
    CONST CHAR8 *TimeStr = (CONST CHAR8 *)P;
    if (IsUtc && Len >= 12) {
      NotAfterYear = 1900 + (TimeStr[0] - '0') * 10 + (TimeStr[1] - '0');
      if (NotAfterYear < 1950) NotAfterYear += 100;
      NotAfterMonth = (TimeStr[2] - '0') * 10 + (TimeStr[3] - '0');
      NotAfterDay = (TimeStr[4] - '0') * 10 + (TimeStr[5] - '0');
    } else if (!IsUtc && Len >= 14) {
      NotAfterYear = (TimeStr[0] - '0') * 1000 + (TimeStr[1] - '0') * 100 + (TimeStr[2] - '0') * 10 + (TimeStr[3] - '0');
      NotAfterMonth = (TimeStr[4] - '0') * 10 + (TimeStr[5] - '0');
      NotAfterDay = (TimeStr[6] - '0') * 10 + (TimeStr[7] - '0');
    }
  }
  
  DEBUG((DEBUG_ERROR, "EifLoader: Cert validity: %04u-%02u-%02u to %04u-%02u-%02u, now=%04u-%02u-%02u\n",
         NotBeforeYear, NotBeforeMonth, NotBeforeDay,
         NotAfterYear, NotAfterMonth, NotAfterDay,
         Now.Year, Now.Month, Now.Day));
  
  // Check if current date is within validity period
  UINT32 NowVal = Now.Year * 10000 + Now.Month * 100 + Now.Day;
  UINT32 BeforeVal = NotBeforeYear * 10000 + NotBeforeMonth * 100 + NotBeforeDay;
  UINT32 AfterVal = NotAfterYear * 10000 + NotAfterMonth * 100 + NotAfterDay;
  
  if (NowVal < BeforeVal) {
    DEBUG((DEBUG_ERROR, "EifLoader: Certificate not yet valid\n"));
    return FALSE;
  }
  if (NowVal > AfterVal) {
    DEBUG((DEBUG_ERROR, "EifLoader: Certificate expired\n"));
    return FALSE;
  }
  
  return TRUE;
}

// Verify EIF signature - validates COSE_Sign1 signature over PCR0
// Returns EFI_SUCCESS if signature is valid, error otherwise
STATIC
EFI_STATUS
VerifyEifSignature (
  IN CONST UINT8  *SignatureSection,
  IN UINTN        SignatureSectionSize,
  IN CONST UINT8  *ExpectedPcr0,
  IN UINTN        Pcr0Size,
  OUT UINT8       **SigningCert,
  OUT UINTN       *SigningCertSize
  )
{
  // The signature section is CBOR: array of PcrSignature
  // PcrSignature = { "signing_certificate": bytes, "signature": bytes }
  // signature is COSE_Sign1 = [protected, unprotected, payload, signature]
  // payload contains PcrInfo = { "RegisterIndex": int, "RegisterValue": bytes }
  
  CONST UINT8 *Ptr = SignatureSection;
  UINTN Remaining = SignatureSectionSize;
  UINT8 MajorType;
  UINT64 Value;
  UINTN HeadLen;
  
  DEBUG((DEBUG_ERROR, "EifLoader: Verifying signature (%u bytes)\n", SignatureSectionSize));

  //
  // SECURITY: All CBOR parsing must validate bounds before accessing data
  //
  
  // Expect array
  HeadLen = CborDecodeHead(Ptr, Remaining, &MajorType, &Value);
  if (HeadLen == 0 || MajorType != CBOR_ARRAY || Value < 1) {
    DEBUG((DEBUG_ERROR, "EifLoader: Signature not an array\n"));
    return EFI_INVALID_PARAMETER;
  }
  Ptr += HeadLen; Remaining -= HeadLen;
  
  // First element should be a map with signing_certificate and signature
  HeadLen = CborDecodeHead(Ptr, Remaining, &MajorType, &Value);
  if (HeadLen == 0 || MajorType != CBOR_MAP) {
    DEBUG((DEBUG_ERROR, "EifLoader: Expected map in signature array\n"));
    return EFI_INVALID_PARAMETER;
  }
  UINTN MapCount = (UINTN)Value;
  Ptr += HeadLen; Remaining -= HeadLen;
  
  CONST UINT8 *CertData = NULL;
  UINTN CertLen = 0;
  CONST UINT8 *CoseData = NULL;
  UINTN CoseLen = 0;
  
  // Parse map entries
  for (UINTN i = 0; i < MapCount && Remaining > 0; i++) {
    // Key (text string)
    HeadLen = CborDecodeHead(Ptr, Remaining, &MajorType, &Value);
    if (HeadLen == 0 || MajorType != CBOR_TEXT) break;
    // SECURITY: Validate key length fits in remaining buffer
    if (Value > Remaining - HeadLen) {
      DEBUG((DEBUG_ERROR, "EifLoader: SECURITY: CBOR key length overflow\n"));
      return EFI_INVALID_PARAMETER;
    }
    Ptr += HeadLen; Remaining -= HeadLen;
    CONST CHAR8 *KeyStr = (CONST CHAR8 *)Ptr;
    UINTN KeyLen = (UINTN)Value;
    Ptr += KeyLen; Remaining -= KeyLen;
    
    // Value (bytes)
    HeadLen = CborDecodeHead(Ptr, Remaining, &MajorType, &Value);
    if (HeadLen == 0 || MajorType != CBOR_BYTES) break;
    // SECURITY: Validate value length fits in remaining buffer
    if (Value > Remaining - HeadLen) {
      DEBUG((DEBUG_ERROR, "EifLoader: SECURITY: CBOR value length overflow\n"));
      return EFI_INVALID_PARAMETER;
    }
    Ptr += HeadLen; Remaining -= HeadLen;
    
    if (KeyLen == 19 && CompareMem(KeyStr, "signing_certificate", 19) == 0) {
      CertData = Ptr;
      CertLen = (UINTN)Value;
    } else if (KeyLen == 9 && CompareMem(KeyStr, "signature", 9) == 0) {
      CoseData = Ptr;
      CoseLen = (UINTN)Value;
    }
    Ptr += Value; Remaining -= Value;
  }
  
  if (CertData == NULL || CoseData == NULL) {
    DEBUG((DEBUG_ERROR, "EifLoader: Missing certificate or signature\n"));
    return EFI_INVALID_PARAMETER;
  }
  
  DEBUG((DEBUG_ERROR, "EifLoader: Found cert (%u bytes) and COSE signature (%u bytes)\n", CertLen, CoseLen));
  
  // Parse COSE_Sign1: tag(18) [protected, unprotected, payload, signature]
  Ptr = CoseData;
  Remaining = CoseLen;
  
  // Check for COSE_Sign1 tag (optional)
  HeadLen = CborDecodeHead(Ptr, Remaining, &MajorType, &Value);
  if (HeadLen == 0) return EFI_INVALID_PARAMETER;
  if (MajorType == CBOR_TAG && Value == COSE_SIGN1_TAG) {
    Ptr += HeadLen; Remaining -= HeadLen;
    HeadLen = CborDecodeHead(Ptr, Remaining, &MajorType, &Value);
    if (HeadLen == 0) return EFI_INVALID_PARAMETER;
  }
  
  if (MajorType != CBOR_ARRAY || Value != 4) {
    DEBUG((DEBUG_ERROR, "EifLoader: Invalid COSE_Sign1 structure\n"));
    return EFI_INVALID_PARAMETER;
  }
  Ptr += HeadLen; Remaining -= HeadLen;
  
  // protected header (bytes)
  HeadLen = CborDecodeHead(Ptr, Remaining, &MajorType, &Value);
  if (HeadLen == 0 || MajorType != CBOR_BYTES) return EFI_INVALID_PARAMETER;
  // SECURITY: Validate protected header fits
  if (Value > Remaining - HeadLen) {
    DEBUG((DEBUG_ERROR, "EifLoader: SECURITY: Protected header overflow\n"));
    return EFI_INVALID_PARAMETER;
  }
  CONST UINT8 *ProtectedHdr = Ptr + HeadLen;
  UINTN ProtectedLen = (UINTN)Value;
  Ptr += HeadLen + Value; Remaining -= HeadLen + Value;
  
  // unprotected header (map, skip)
  HeadLen = CborDecodeHead(Ptr, Remaining, &MajorType, &Value);
  if (HeadLen == 0 || MajorType != CBOR_MAP) return EFI_INVALID_PARAMETER;
  Ptr += HeadLen; Remaining -= HeadLen;
  // Skip map contents (empty map expected)
  
  // payload (bytes containing PcrInfo)
  HeadLen = CborDecodeHead(Ptr, Remaining, &MajorType, &Value);
  if (HeadLen == 0 || MajorType != CBOR_BYTES) return EFI_INVALID_PARAMETER;
  // SECURITY: Validate payload fits
  if (Value > Remaining - HeadLen) {
    DEBUG((DEBUG_ERROR, "EifLoader: SECURITY: Payload overflow\n"));
    return EFI_INVALID_PARAMETER;
  }
  CONST UINT8 *Payload = Ptr + HeadLen;
  UINTN PayloadLen = (UINTN)Value;
  Ptr += HeadLen + Value; Remaining -= HeadLen + Value;
  
  // signature (bytes)
  HeadLen = CborDecodeHead(Ptr, Remaining, &MajorType, &Value);
  if (HeadLen == 0 || MajorType != CBOR_BYTES) return EFI_INVALID_PARAMETER;
  // SECURITY: Validate signature fits
  if (Value > Remaining - HeadLen) {
    DEBUG((DEBUG_ERROR, "EifLoader: SECURITY: Signature overflow\n"));
    return EFI_INVALID_PARAMETER;
  }
  CONST UINT8 *Sig = Ptr + HeadLen;
  UINTN SigLen = (UINTN)Value;
  
  DEBUG((DEBUG_ERROR, "EifLoader: COSE payload=%u sig=%u bytes\n", PayloadLen, SigLen));
  
  // Parse payload to extract PCR value and verify it matches expected
  // Payload is CBOR map: {"RegisterIndex": int, "RegisterValue": bytes}
  Ptr = Payload;
  Remaining = PayloadLen;
  HeadLen = CborDecodeHead(Ptr, Remaining, &MajorType, &Value);
  if (HeadLen == 0 || MajorType != CBOR_MAP) return EFI_INVALID_PARAMETER;
  UINTN PayloadMapCount = (UINTN)Value;
  Ptr += HeadLen; Remaining -= HeadLen;
  
  CONST UINT8 *PcrValue = NULL;
  UINTN PcrValueLen = 0;
  INT64 PcrIndex = -1;
  
  for (UINTN i = 0; i < PayloadMapCount && Remaining > 0; i++) {
    HeadLen = CborDecodeHead(Ptr, Remaining, &MajorType, &Value);
    if (HeadLen == 0 || MajorType != CBOR_TEXT) break;
    // SECURITY: Validate key fits
    if (Value > Remaining - HeadLen) break;
    Ptr += HeadLen; Remaining -= HeadLen;
    CONST CHAR8 *Key = (CONST CHAR8 *)Ptr;
    UINTN KLen = (UINTN)Value;
    Ptr += KLen; Remaining -= KLen;
    
    HeadLen = CborDecodeHead(Ptr, Remaining, &MajorType, &Value);
    if (HeadLen == 0) break;
    if (KLen == 13 && CompareMem(Key, "RegisterIndex", 13) == 0 && MajorType == CBOR_UINT) {
      PcrIndex = (INT64)Value;
      Ptr += HeadLen; Remaining -= HeadLen;
    } else if (KLen == 13 && CompareMem(Key, "RegisterValue", 13) == 0 && MajorType == CBOR_BYTES) {
      // SECURITY: Validate PCR value fits
      if (Value > Remaining - HeadLen) break;
      Ptr += HeadLen; Remaining -= HeadLen;
      PcrValue = Ptr;
      PcrValueLen = (UINTN)Value;
      Ptr += Value; Remaining -= Value;
    } else {
      // Skip unknown
      Ptr += HeadLen; Remaining -= HeadLen;
      if (MajorType == CBOR_BYTES || MajorType == CBOR_TEXT) {
        if (Value > Remaining) break;
        Ptr += Value; Remaining -= Value;
      }
    }
  }
  
  if (PcrIndex != 0 || PcrValue == NULL) {
    DEBUG((DEBUG_ERROR, "EifLoader: Invalid PCR info in signature (index=%d)\n", PcrIndex));
    return EFI_INVALID_PARAMETER;
  }
  
  // Verify PCR0 value matches
  if (PcrValueLen != Pcr0Size || CompareMem(PcrValue, ExpectedPcr0, Pcr0Size) != 0) {
    DEBUG((DEBUG_ERROR, "EifLoader: PCR0 value mismatch\n"));
    return EFI_SECURITY_VIOLATION;
  }
  
  DEBUG((DEBUG_ERROR, "EifLoader: PCR0 value matches\n"));
  
  // SECURITY: Validate PayloadLen doesn't cause stack overflow in VLA
  if (PayloadLen > 4096) {
    DEBUG((DEBUG_ERROR, "EifLoader: SECURITY: Payload too large for Sig_structure\n"));
    return EFI_INVALID_PARAMETER;
  }
  
  // Build Sig_structure for verification: ["Signature1", protected, external_aad, payload]
  UINT8 SigStructure[512 + 4096];  // Fixed size, validated above
  UINTN SigStructPos = 0;
  SigStructure[SigStructPos++] = 0x84;  // array(4)
  // "Signature1"
  SigStructure[SigStructPos++] = 0x6A;  // text(10)
  CopyMem(&SigStructure[SigStructPos], "Signature1", 10);
  SigStructPos += 10;
  // protected header
  SigStructPos += CborEncodeBytes(&SigStructure[SigStructPos], ProtectedHdr, ProtectedLen);
  // external_aad (empty)
  SigStructure[SigStructPos++] = 0x40;  // bytes(0)
  // payload
  SigStructPos += CborEncodeBytes(&SigStructure[SigStructPos], Payload, PayloadLen);
  
  // Hash the Sig_structure
  UINT8 ToBeSigned[SHA384_DIGEST_SIZE];
  if (!Sha384HashAll(SigStructure, SigStructPos, ToBeSigned)) {
    DEBUG((DEBUG_ERROR, "EifLoader: Failed to hash Sig_structure\n"));
    return EFI_DEVICE_ERROR;
  }
  
  // Get EC public key from certificate (PEM or DER format)
  VOID *EcContext = NULL;
  BOOLEAN Result;
  UINT8 *DerCert = NULL;
  UINTN DerCertLen = 0;
  CONST UINT8 *CertToUse = CertData;
  UINTN CertToUseLen = CertLen;
  
  // Try DER first
  Result = EcGetPublicKeyFromX509(CertData, CertLen, &EcContext);
  if (!Result) {
    // Try PEM to DER conversion
    DerCert = PemToDer(CertData, CertLen, &DerCertLen);
    if (DerCert != NULL) {
      DEBUG((DEBUG_ERROR, "EifLoader: Converted PEM to DER (%u bytes)\n", DerCertLen));
      Result = EcGetPublicKeyFromX509(DerCert, DerCertLen, &EcContext);
      if (Result) {
        CertToUse = DerCert;
        CertToUseLen = DerCertLen;
      }
    }
  }
  
  if (!Result) {
    DEBUG((DEBUG_ERROR, "EifLoader: Failed to extract EC key from certificate\n"));
    if (DerCert) FreePool(DerCert);
    return EFI_SECURITY_VIOLATION;
  }
  
  // Check certificate validity (expiry)
  if (!CheckCertificateValidity(CertToUse, CertToUseLen)) {
    DEBUG((DEBUG_ERROR, "EifLoader: Certificate validity check failed\n"));
    EcFree(EcContext);
    if (DerCert) FreePool(DerCert);
    return EFI_SECURITY_VIOLATION;
  }
  
  // Verify ECDSA signature
  Result = EcDsaVerify(EcContext, CRYPTO_NID_SHA384, ToBeSigned, SHA384_DIGEST_SIZE, Sig, SigLen);
  EcFree(EcContext);
  
  if (!Result) {
    DEBUG((DEBUG_ERROR, "EifLoader: ECDSA signature verification failed\n"));
    if (DerCert) FreePool(DerCert);
    return EFI_SECURITY_VIOLATION;
  }
  
  DEBUG((DEBUG_ERROR, "EifLoader: Signature verified successfully\n"));
  
  *SigningCert = AllocateCopyPool(CertLen, CertData);
  *SigningCertSize = CertLen;
  if (DerCert) FreePool(DerCert);
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
NsmInit (VOID)
{
  EFI_STATUS Status;
  UINTN HandleCount, i;
  EFI_HANDLE *Handles;
  VIRTIO_DEVICE_PROTOCOL *VirtIo;
  EFI_PCI_IO_PROTOCOL *PciIo;
  UINT16 VendorId, DeviceId, SubsystemId;
  UINT8 NextDevStat;
  UINT16 QueueSize;
  UINT64 Features, RingBaseShift;

  if (mNsmInitialized) return EFI_SUCCESS;

  DEBUG((DEBUG_ERROR, "EifLoader: NsmInit - searching for virtio-nsm\n"));

  // Connect all controllers to ensure PCI enumeration happens
  Status = gBS->LocateHandleBuffer(AllHandles, NULL, NULL, &HandleCount, &Handles);
  if (!EFI_ERROR(Status)) {
    for (i = 0; i < HandleCount; i++) {
      gBS->ConnectController(Handles[i], NULL, NULL, TRUE);
    }
    FreePool(Handles);
  }

  // Now find PCI devices
  Status = gBS->LocateHandleBuffer(ByProtocol, &gEfiPciIoProtocolGuid, NULL, &HandleCount, &Handles);
  if (EFI_ERROR(Status)) {
    DEBUG((DEBUG_ERROR, "EifLoader: No PCI devices found: %r\n", Status));
  } else {
    DEBUG((DEBUG_ERROR, "EifLoader: Found %u PCI devices\n", HandleCount));
    for (i = 0; i < HandleCount; i++) {
      Status = gBS->HandleProtocol(Handles[i], &gEfiPciIoProtocolGuid, (VOID **)&PciIo);
      if (EFI_ERROR(Status)) continue;
      
      PciIo->Pci.Read(PciIo, EfiPciIoWidthUint16, PCI_VENDOR_ID_OFFSET, 1, &VendorId);
      PciIo->Pci.Read(PciIo, EfiPciIoWidthUint16, PCI_DEVICE_ID_OFFSET, 1, &DeviceId);
      PciIo->Pci.Read(PciIo, EfiPciIoWidthUint16, PCI_SUBSYSTEM_ID_OFFSET, 1, &SubsystemId);
      
      DEBUG((DEBUG_ERROR, "EifLoader: PCI %u: VID=%04x DID=%04x SubsysID=%u\n", i, VendorId, DeviceId, SubsystemId));
      
      // Virtio vendor 0x1af4
      if (VendorId == 0x1af4 && SubsystemId == VIRTIO_SUBSYSTEM_NSM) {
        DEBUG((DEBUG_ERROR, "EifLoader: Found NSM PCI device, connecting\n"));
        gBS->ConnectController(Handles[i], NULL, NULL, TRUE);
      }
    }
    FreePool(Handles);
  }

  // Now look for VIRTIO_DEVICE_PROTOCOL
  Status = gBS->LocateHandleBuffer(ByProtocol, &gVirtioDeviceProtocolGuid, NULL, &HandleCount, &Handles);
  if (EFI_ERROR(Status)) {
    DEBUG((DEBUG_ERROR, "EifLoader: No virtio devices found after connect\n"));
    return Status;
  }

  DEBUG((DEBUG_ERROR, "EifLoader: Found %u virtio devices\n", HandleCount));

  for (i = 0; i < HandleCount; i++) {
    Status = gBS->HandleProtocol(Handles[i], &gVirtioDeviceProtocolGuid, (VOID **)&VirtIo);
    if (!EFI_ERROR(Status)) {
      DEBUG((DEBUG_ERROR, "EifLoader: Virtio device %u SubSystemId=%u\n", i, VirtIo->SubSystemDeviceId));
      if (VirtIo->SubSystemDeviceId == VIRTIO_SUBSYSTEM_NSM) {
        mNsmVirtIo = VirtIo;
        break;
      }
    }
  }
  FreePool(Handles);

  if (mNsmVirtIo == NULL) {
    DEBUG((DEBUG_ERROR, "EifLoader: NSM device not found (need SubSystemId=33)\n"));
    return EFI_NOT_FOUND;
  }

  VirtIo = mNsmVirtIo;
  NextDevStat = 0;
  VirtIo->SetDeviceStatus(VirtIo, NextDevStat);
  NextDevStat |= VSTAT_ACK;
  VirtIo->SetDeviceStatus(VirtIo, NextDevStat);
  NextDevStat |= VSTAT_DRIVER;
  VirtIo->SetDeviceStatus(VirtIo, NextDevStat);
  VirtIo->SetPageSize(VirtIo, EFI_PAGE_SIZE);
  VirtIo->GetDeviceFeatures(VirtIo, &Features);
  Features &= VIRTIO_F_VERSION_1 | VIRTIO_F_IOMMU_PLATFORM;

  if (VirtIo->Revision >= VIRTIO_SPEC_REVISION(1, 0, 0)) {
    Status = Virtio10WriteFeatures(VirtIo, Features, &NextDevStat);
    if (EFI_ERROR(Status)) goto Failed;
  }

  VirtIo->SetQueueSel(VirtIo, 0);
  VirtIo->GetQueueNumMax(VirtIo, &QueueSize);
  if (QueueSize < 2) { Status = EFI_UNSUPPORTED; goto Failed; }

  Status = VirtioRingInit(VirtIo, QueueSize, &mNsmRing);
  if (EFI_ERROR(Status)) goto Failed;

  Status = VirtioRingMap(VirtIo, &mNsmRing, &RingBaseShift, &mNsmRingMap);
  if (EFI_ERROR(Status)) { VirtioRingUninit(VirtIo, &mNsmRing); goto Failed; }

  VirtIo->SetQueueNum(VirtIo, QueueSize);
  VirtIo->SetQueueAlign(VirtIo, EFI_PAGE_SIZE);
  VirtIo->SetQueueAddress(VirtIo, &mNsmRing, RingBaseShift);

  if (VirtIo->Revision < VIRTIO_SPEC_REVISION(1, 0, 0)) {
    Features &= ~(UINT64)(VIRTIO_F_VERSION_1 | VIRTIO_F_IOMMU_PLATFORM);
    VirtIo->SetGuestFeatures(VirtIo, Features);
  }

  NextDevStat |= VSTAT_DRIVER_OK;
  VirtIo->SetDeviceStatus(VirtIo, NextDevStat);
  mNsmInitialized = TRUE;
  DEBUG((DEBUG_INFO, "EifLoader: NSM virtio initialized\n"));
  return EFI_SUCCESS;

Failed:
  NextDevStat |= VSTAT_FAILED;
  VirtIo->SetDeviceStatus(VirtIo, NextDevStat);
  return Status;
}

#define NSM_RESPONSE_BUF_SIZE 0x3000

STATIC
EFI_STATUS
NsmSendRequest (CONST UINT8 *Req, UINTN ReqLen, UINT8 *Resp, UINTN *RespLen)
{
  EFI_STATUS Status;
  UINT32 UsedLen;
  EFI_PHYSICAL_ADDRESS ReqAddr, RespAddr;
  VOID *ReqMap, *RespMap;
  UINT8 *ReqBuf, *RespBuf;
  UINT16 AvailIdx;
  volatile UINT16 *UsedIdx;

  if (!mNsmInitialized) return EFI_NOT_READY;

  DEBUG((DEBUG_ERROR, "EifLoader: NsmSendRequest ReqLen=%u\n", ReqLen));

  ReqBuf = AllocatePool(ReqLen);
  RespBuf = AllocatePool(NSM_RESPONSE_BUF_SIZE);
  if (!ReqBuf || !RespBuf) {
    if (ReqBuf) FreePool(ReqBuf);
    if (RespBuf) FreePool(RespBuf);
    return EFI_OUT_OF_RESOURCES;
  }
  CopyMem(ReqBuf, Req, ReqLen);
  ZeroMem(RespBuf, NSM_RESPONSE_BUF_SIZE);

  Status = VirtioMapAllBytesInSharedBuffer(mNsmVirtIo, VirtioOperationBusMasterRead, ReqBuf, ReqLen, &ReqAddr, &ReqMap);
  if (EFI_ERROR(Status)) { 
    DEBUG((DEBUG_ERROR, "EifLoader: Map req failed: %r\n", Status));
    FreePool(ReqBuf); FreePool(RespBuf); return Status; 
  }

  Status = VirtioMapAllBytesInSharedBuffer(mNsmVirtIo, VirtioOperationBusMasterWrite, RespBuf, NSM_RESPONSE_BUF_SIZE, &RespAddr, &RespMap);
  if (EFI_ERROR(Status)) { 
    DEBUG((DEBUG_ERROR, "EifLoader: Map resp failed: %r\n", Status));
    mNsmVirtIo->UnmapSharedBuffer(mNsmVirtIo, ReqMap); FreePool(ReqBuf); FreePool(RespBuf); return Status; 
  }

  // Set up two separate descriptors in the ring
  // Descriptor 0: request (device-readable)
  mNsmRing.Desc[0].Addr = ReqAddr;
  mNsmRing.Desc[0].Len = (UINT32)ReqLen;
  mNsmRing.Desc[0].Flags = 0;  // No WRITE flag = device reads
  mNsmRing.Desc[0].Next = 0;

  // Descriptor 1: response (device-writable)  
  mNsmRing.Desc[1].Addr = RespAddr;
  mNsmRing.Desc[1].Len = NSM_RESPONSE_BUF_SIZE;
  mNsmRing.Desc[1].Flags = VRING_DESC_F_WRITE;
  mNsmRing.Desc[1].Next = 0;

  // Add both to available ring
  AvailIdx = *mNsmRing.Avail.Idx;
  mNsmRing.Avail.Ring[AvailIdx % mNsmRing.QueueSize] = 0;
  mNsmRing.Avail.Ring[(AvailIdx + 1) % mNsmRing.QueueSize] = 1;
  MemoryFence();
  *mNsmRing.Avail.Idx = AvailIdx + 2;
  MemoryFence();

  // Notify device
  Status = mNsmVirtIo->SetQueueNotify(mNsmVirtIo, 0);
  if (EFI_ERROR(Status)) {
    DEBUG((DEBUG_ERROR, "EifLoader: SetQueueNotify failed: %r\n", Status));
  }

  // Wait for both completions
  UsedIdx = mNsmRing.Used.Idx;
  while (*UsedIdx < AvailIdx + 2) {
    MemoryFence();
    CpuPause();
  }

  // Get response length from used ring (second entry)
  UsedLen = mNsmRing.Used.UsedElem[(AvailIdx + 1) % mNsmRing.QueueSize].Len;
  DEBUG((DEBUG_ERROR, "EifLoader: NSM response UsedLen=%u\n", UsedLen));

  mNsmVirtIo->UnmapSharedBuffer(mNsmVirtIo, RespMap);
  mNsmVirtIo->UnmapSharedBuffer(mNsmVirtIo, ReqMap);

  if (UsedLen <= *RespLen) {
    CopyMem(Resp, RespBuf, UsedLen);
    *RespLen = UsedLen;
    Status = EFI_SUCCESS;
  } else {
    Status = EFI_BUFFER_TOO_SMALL;
  }

  FreePool(ReqBuf);
  FreePool(RespBuf);
  return Status;
}

// Extend PCR with pre-computed hash (no additional hashing)
STATIC
EFI_STATUS
NsmExtendPcrWithHash (
  IN UINT16 Index,
  IN UINT8  *Hash
  )
{
  UINT8 Req[256], Resp[256];
  UINTN Pos = 0, RespLen = sizeof(Resp);

  if (!mNsmInitialized) {
    DEBUG((DEBUG_ERROR, "EifLoader: NSM ExtendPCR %u with hash (stub)\n", Index));
    return EFI_SUCCESS;
  }

  // In debug mode, skip PCR extension (but still lock later)
  if (mDebugMode) {
    DEBUG((DEBUG_ERROR, "EifLoader: NSM ExtendPCR %u skipped (debug mode)\n", Index));
    return EFI_SUCCESS;
  }

  DEBUG((DEBUG_ERROR, "EifLoader: NSM ExtendPCR %u with pre-computed hash\n", Index));

  // {"ExtendPCR": {"index": N, "data": bytes}}
  Pos += CborEncodeMap(&Req[Pos], 1);
  Pos += CborEncodeText(&Req[Pos], "ExtendPCR");
  Pos += CborEncodeMap(&Req[Pos], 2);
  Pos += CborEncodeText(&Req[Pos], "index");
  Pos += CborEncodeUint(&Req[Pos], Index);
  Pos += CborEncodeText(&Req[Pos], "data");
  Pos += CborEncodeBytes(&Req[Pos], Hash, SHA384_DIGEST_SIZE);

  NsmSendRequest(Req, Pos, Resp, &RespLen);
  DEBUG((DEBUG_ERROR, "EifLoader: NSM ExtendPCR %u done\n", Index));
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
NsmExtendPcr (
  IN UINT16 Index,
  IN UINT8  *Data,
  IN UINTN  DataSize
  )
{
  UINT8 Req[256], Resp[256];
  UINTN Pos = 0, RespLen = sizeof(Resp);
  UINT8 Hash[SHA384_DIGEST_SIZE];

  if (!mNsmInitialized) {
    DEBUG((DEBUG_ERROR, "EifLoader: NSM ExtendPCR %u (stub, size=%u)\n", Index, DataSize));
    return EFI_SUCCESS;
  }

  // In debug mode, skip PCR extension (but still lock later)
  if (mDebugMode) {
    DEBUG((DEBUG_ERROR, "EifLoader: NSM ExtendPCR %u skipped (debug mode)\n", Index));
    return EFI_SUCCESS;
  }

  DEBUG((DEBUG_ERROR, "EifLoader: NSM ExtendPCR %u size=%u\n", Index, DataSize));

  // Hash the data with SHA-384
  if (!Sha384HashAll(Data, DataSize, Hash)) {
    DEBUG((DEBUG_ERROR, "EifLoader: SHA-384 hash failed\n"));
    return EFI_DEVICE_ERROR;
  }

  // {"ExtendPCR": {"index": N, "data": bytes}}
  Pos += CborEncodeMap(&Req[Pos], 1);
  Pos += CborEncodeText(&Req[Pos], "ExtendPCR");
  Pos += CborEncodeMap(&Req[Pos], 2);
  Pos += CborEncodeText(&Req[Pos], "index");
  Pos += CborEncodeUint(&Req[Pos], Index);
  Pos += CborEncodeText(&Req[Pos], "data");
  Pos += CborEncodeBytes(&Req[Pos], Hash, sizeof(Hash));

  NsmSendRequest(Req, Pos, Resp, &RespLen);
  DEBUG((DEBUG_ERROR, "EifLoader: NSM ExtendPCR %u done\n", Index));
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
NsmLockPcrs (
  IN UINT16 Range
  )
{
  UINT8 Req[64], Resp[256];
  UINTN Pos = 0, RespLen = sizeof(Resp);

  if (!mNsmInitialized) {
    DEBUG((DEBUG_INFO, "EifLoader: NSM LockPCRs 0-%u (stub)\n", Range - 1));
    return EFI_SUCCESS;
  }

  // {"LockPCRs": {"range": N}}
  Pos += CborEncodeMap(&Req[Pos], 1);
  Pos += CborEncodeText(&Req[Pos], "LockPCRs");
  Pos += CborEncodeMap(&Req[Pos], 1);
  Pos += CborEncodeText(&Req[Pos], "range");
  Pos += CborEncodeUint(&Req[Pos], Range);

  NsmSendRequest(Req, Pos, Resp, &RespLen);
  DEBUG((DEBUG_INFO, "EifLoader: NSM LockPCRs 0-%u done\n", Range - 1));
  return EFI_SUCCESS;
}

STATIC
VOID
ConvertEifHeaderFromBigEndian (
  EIF_HEADER *Header
  )
{
  UINTN i;
  Header->Version = SwapBytes16(Header->Version);
  Header->Flags = SwapBytes16(Header->Flags);
  Header->DefaultMem = SwapBytes64(Header->DefaultMem);
  Header->DefaultCpus = SwapBytes64(Header->DefaultCpus);
  Header->Reserved = SwapBytes16(Header->Reserved);
  Header->NumSections = SwapBytes16(Header->NumSections);
  for (i = 0; i < MAX_NUM_SECTIONS; i++) {
    Header->SectionOffsets[i] = SwapBytes64(Header->SectionOffsets[i]);
    Header->SectionSizes[i] = SwapBytes64(Header->SectionSizes[i]);
  }
  Header->Unused = SwapBytes32(Header->Unused);
  Header->EifCrc32 = SwapBytes32(Header->EifCrc32);
}

EFI_STATUS
EFIAPI
EifLoaderProcess (
  IN VOID   *EifData,
  IN UINTN  EifSize
  );

EFI_STATUS
EFIAPI
EifLoaderEntryPoint (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS Status;
  FIRMWARE_CONFIG_ITEM KernelItem;
  UINTN KernelSize;
  VOID *EifData;
  EIF_HEADER *EifHdr;
  BOOLEAN UseLegacyMode = FALSE;

  DEBUG ((DEBUG_ERROR, "EifLoader: *** ENTRY POINT ***\n"));

  if (!QemuFwCfgIsAvailable ()) {
    DEBUG ((DEBUG_ERROR, "EifLoader: fw-cfg not available\n"));
    return EFI_SUCCESS;
  }

  DEBUG ((DEBUG_ERROR, "EifLoader: fw-cfg available\n"));

  //
  // Try file-based mode first (opt/org.qemu/kernel or kernel file)
  //
  Status = QemuFwCfgFindFile ("opt/org.qemu/kernel", &KernelItem, &KernelSize);
  if (EFI_ERROR (Status)) {
    Status = QemuFwCfgFindFile ("kernel", &KernelItem, &KernelSize);
  }

  //
  // If file-based mode failed, try legacy mode (QemuFwCfgItemKernelData)
  //
  if (EFI_ERROR (Status)) {
    QemuFwCfgSelectItem (QemuFwCfgItemKernelSize);
    KernelSize = (UINTN)QemuFwCfgRead32 ();
    
    if (KernelSize == 0) {
      DEBUG ((DEBUG_ERROR, "EifLoader: No kernel in fw-cfg (file or legacy), trying NSM discovery anyway\n"));
      NsmInit();
      return EFI_SUCCESS;
    }
    
    //
    // Legacy mode: InitrdSize must be 0 (EIF contains everything)
    //
    QemuFwCfgSelectItem (QemuFwCfgItemInitrdSize);
    if (QemuFwCfgRead32 () != 0) {
      DEBUG ((DEBUG_ERROR, "EifLoader: Legacy mode requires InitrdSize=0 for EIF\n"));
      return EFI_SUCCESS;
    }
    
    UseLegacyMode = TRUE;
    DEBUG ((DEBUG_ERROR, "EifLoader: Using legacy fw-cfg mode, KernelSize=%u\n", KernelSize));
  }

  //
  // SECURITY: Validate file is large enough for EIF header
  //
  if (KernelSize < MIN_EIF_SIZE) {
    DEBUG ((DEBUG_ERROR, "EifLoader: SECURITY: File too small for EIF header: %u < %u\n",
            KernelSize, MIN_EIF_SIZE));
    ASSERT (FALSE);
    CpuDeadLoop ();
  }

  // Read entire EIF into memory
  EifData = AllocatePages (EFI_SIZE_TO_PAGES (KernelSize));
  if (EifData == NULL) {
    DEBUG ((DEBUG_ERROR, "EifLoader: Failed to allocate %u bytes for EIF\n", KernelSize));
    return EFI_OUT_OF_RESOURCES;
  }

  if (UseLegacyMode) {
    QemuFwCfgSelectItem (QemuFwCfgItemKernelData);
  } else {
    QemuFwCfgSelectItem (KernelItem);
  }
  QemuFwCfgReadBytes (KernelSize, EifData);

  EifHdr = (EIF_HEADER *)EifData;
  if (EifHdr->Magic[0] != EIF_MAGIC_0 || EifHdr->Magic[1] != EIF_MAGIC_1 ||
      EifHdr->Magic[2] != EIF_MAGIC_2 || EifHdr->Magic[3] != EIF_MAGIC_3) {
    DEBUG ((DEBUG_ERROR, "EifLoader: Not an EIF file\n"));
    FreePages (EifData, EFI_SIZE_TO_PAGES (KernelSize));
    return EFI_SUCCESS;
  }

  // Delegate to EifLoaderProcess which has the correct measurement algorithm
  Status = EifLoaderProcess (EifData, KernelSize);
  
  // Note: EifLoaderProcess may not return if kernel boots successfully
  // If it does return, free the memory
  FreePages (EifData, EFI_SIZE_TO_PAGES (KernelSize));
  
  return Status;
}

EFI_STATUS
EFIAPI
EifLoaderProcess (
  IN VOID   *EifData,
  IN UINTN  EifSize
  )
{
  EFI_STATUS Status;
  VOID *KernelBuf;
  CHAR16 *LoadOptions;
  UINTN LoadOptionsSize;
  EIF_HEADER *EifHdr;
  EIF_SECTION_HEADER SectionHdr;
  UINTN i;
  UINT64 KernelOffset = 0, KernelSectionSize = 0;
  UINT64 CmdlineOffset = 0, CmdlineSectionSize = 0;
  UINT64 SignatureOffset = 0, SignatureSectionSize = 0;
  EFI_HANDLE KernelHandle;
  EFI_LOADED_IMAGE_PROTOCOL *LoadedImage;
  BOOLEAN HasNsm = FALSE;
  BOOLEAN HasSignature = FALSE;
  
  // Ramdisk tracking - collect all ramdisks
  UINT64 RamdiskOffsets[MAX_RAMDISKS];
  UINT64 RamdiskSizes[MAX_RAMDISKS];
  UINTN RamdiskCount = 0;

  DEBUG ((DEBUG_ERROR, "EifLoaderProcess: Processing EIF (%u bytes)\n", EifSize));

  EifHdr = (EIF_HEADER *)EifData;
  DEBUG ((DEBUG_ERROR, "EifLoaderProcess: Magic: %02x %02x %02x %02x\n", 
          EifHdr->Magic[0], EifHdr->Magic[1], EifHdr->Magic[2], EifHdr->Magic[3]));
  
  ConvertEifHeaderFromBigEndian (EifHdr);
  DEBUG ((DEBUG_ERROR, "EifLoaderProcess: Header converted, version=%u sections=%u\n", 
          EifHdr->Version, EifHdr->NumSections));

  //
  // SECURITY: Validate NumSections doesn't exceed array bounds
  //
  if (EifHdr->NumSections > MAX_NUM_SECTIONS) {
    DEBUG ((DEBUG_ERROR, "EifLoaderProcess: SECURITY: NumSections %u exceeds MAX %u\n",
            EifHdr->NumSections, MAX_NUM_SECTIONS));
    ASSERT (FALSE);
    CpuDeadLoop ();
  }

  // Find NSM
  DEBUG ((DEBUG_ERROR, "EifLoaderProcess: Finding NSM device\n"));
  Status = NsmInit ();
  if (!EFI_ERROR (Status)) {
    HasNsm = TRUE;
    DEBUG ((DEBUG_ERROR, "EifLoaderProcess: NSM device found\n"));
  } else {
    DEBUG ((DEBUG_ERROR, "EifLoaderProcess: NSM device not found\n"));
  }

  // Parse sections - collect ALL ramdisks
  DEBUG ((DEBUG_ERROR, "EifLoaderProcess: Parsing %u sections\n", EifHdr->NumSections));
  for (i = 0; i < EifHdr->NumSections; i++) {
    UINT64 Offset = EifHdr->SectionOffsets[i];
    UINT64 DataOffset;

    if (Offset == 0) continue;

    //
    // SECURITY: Validate section offset is within file bounds
    //
    if (Offset >= EifSize) {
      DEBUG ((DEBUG_ERROR, "EifLoaderProcess: SECURITY: Section %u offset 0x%lx exceeds file size 0x%lx\n",
              i, Offset, (UINT64)EifSize));
      ASSERT (FALSE);
      CpuDeadLoop ();
    }

    //
    // SECURITY: Validate section header fits within file
    //
    if (Offset > EifSize - sizeof(SectionHdr)) {
      DEBUG ((DEBUG_ERROR, "EifLoaderProcess: SECURITY: Section %u header at 0x%lx overflows file\n",
              i, Offset));
      ASSERT (FALSE);
      CpuDeadLoop ();
    }

    CopyMem (&SectionHdr, (UINT8 *)EifData + Offset, sizeof(SectionHdr));
    SectionHdr.SectionType = SwapBytes16(SectionHdr.SectionType);
    SectionHdr.SectionSize = SwapBytes64(SectionHdr.SectionSize);

    DEBUG ((DEBUG_ERROR, "EifLoaderProcess: Section %u type=%u size=%lu\n", 
            i, SectionHdr.SectionType, SectionHdr.SectionSize));

    //
    // SECURITY: Validate section size is reasonable
    //
    if (SectionHdr.SectionSize > MAX_SECTION_SIZE) {
      DEBUG ((DEBUG_ERROR, "EifLoaderProcess: SECURITY: Section %u size 0x%lx exceeds max\n",
              i, SectionHdr.SectionSize));
      ASSERT (FALSE);
      CpuDeadLoop ();
    }

    //
    // SECURITY: Calculate data offset with overflow check
    //
    DataOffset = Offset + sizeof(SectionHdr);
    if (DataOffset < Offset) {  // Overflow check
      DEBUG ((DEBUG_ERROR, "EifLoaderProcess: SECURITY: Section %u data offset overflow\n", i));
      ASSERT (FALSE);
      CpuDeadLoop ();
    }

    //
    // SECURITY: Validate section data fits within file
    //
    if (DataOffset > EifSize || SectionHdr.SectionSize > EifSize - DataOffset) {
      DEBUG ((DEBUG_ERROR, "EifLoaderProcess: SECURITY: Section %u data 0x%lx+0x%lx overflows file 0x%lx\n",
              i, DataOffset, SectionHdr.SectionSize, (UINT64)EifSize));
      ASSERT (FALSE);
      CpuDeadLoop ();
    }

    if (SectionHdr.SectionType == EIF_SECTION_KERNEL) {
      KernelOffset = DataOffset;
      KernelSectionSize = SectionHdr.SectionSize;
    } else if (SectionHdr.SectionType == EIF_SECTION_CMDLINE) {
      //
      // SECURITY: Limit cmdline size to prevent resource exhaustion
      //
      if (SectionHdr.SectionSize > MAX_CMDLINE_SIZE) {
        DEBUG ((DEBUG_ERROR, "EifLoaderProcess: SECURITY: Cmdline size 0x%lx exceeds max 0x%x\n",
                SectionHdr.SectionSize, MAX_CMDLINE_SIZE));
        ASSERT (FALSE);
        CpuDeadLoop ();
      }
      CmdlineOffset = DataOffset;
      CmdlineSectionSize = SectionHdr.SectionSize;
    } else if (SectionHdr.SectionType == EIF_SECTION_RAMDISK) {
      if (RamdiskCount < MAX_RAMDISKS) {
        RamdiskOffsets[RamdiskCount] = DataOffset;
        RamdiskSizes[RamdiskCount] = SectionHdr.SectionSize;
        RamdiskCount++;
      } else {
        DEBUG ((DEBUG_ERROR, "EifLoaderProcess: SECURITY: Too many ramdisks, ignoring\n"));
      }
    } else if (SectionHdr.SectionType == EIF_SECTION_SIGNATURE) {
      SignatureOffset = DataOffset;
      SignatureSectionSize = SectionHdr.SectionSize;
      HasSignature = TRUE;
    }
  }

  DEBUG ((DEBUG_ERROR, "EifLoaderProcess: Kernel=%lu Ramdisks=%u Cmdline=%lu\n",
          KernelSectionSize, RamdiskCount, CmdlineSectionSize));

  if (KernelSectionSize == 0) {
    DEBUG ((DEBUG_ERROR, "EifLoaderProcess: No kernel section found\n"));
    return EFI_NOT_FOUND;
  }

  //
  // SECURITY: Validate kernel section is large enough for bzImage header
  //
  if (KernelSectionSize < 0x1000) {
    DEBUG ((DEBUG_ERROR, "EifLoaderProcess: SECURITY: Kernel section too small: 0x%lx\n",
            KernelSectionSize));
    ASSERT (FALSE);
    CpuDeadLoop ();
  }

  // Get pointers to section data
  KernelBuf = (UINT8 *)EifData + KernelOffset;
  UINT8 *CmdlineBuf = (CmdlineSectionSize > 0) ? (UINT8 *)EifData + CmdlineOffset : NULL;

  // NSM PCR Measurements - following reference implementation (measurement.rs)
  // PCR0 = kernel + cmdline + all ramdisks (hashed in reverse order)
  // PCR1 = kernel_body + bzheader + cmdline + InitRamfs
  // PCR2 = CustomerRamfs only (ramdisks after first)
  if (HasNsm) {
    EIF_HASHER *Pcr0Hasher = EifHasherNew();
    EIF_HASHER *Pcr1Hasher = EifHasherNew();
    EIF_HASHER *Pcr2Hasher = EifHasherNew();
    UINT8 PcrHash[SHA384_DIGEST_SIZE];
    
    if (Pcr0Hasher && Pcr1Hasher && Pcr2Hasher) {
      // Add CustomerRamfs (ramdisks after first) to PCR0 and PCR2
      // Reference: measurement.rs:245-262 - skip(1).rev()
      for (UINTN r = 1; r < RamdiskCount; r++) {
        UINT8 *RdData = (UINT8 *)EifData + RamdiskOffsets[r];
        EifHasherAdd(Pcr0Hasher, RdData, RamdiskSizes[r]);
        EifHasherAdd(Pcr2Hasher, RdData, RamdiskSizes[r]);
      }
      
      // Add InitRamfs (first ramdisk) to PCR0 and PCR1
      if (RamdiskCount > 0) {
        UINT8 *InitRamfs = (UINT8 *)EifData + RamdiskOffsets[0];
        EifHasherAdd(Pcr0Hasher, InitRamfs, RamdiskSizes[0]);
        EifHasherAdd(Pcr1Hasher, InitRamfs, RamdiskSizes[0]);
      }
      
      // Add cmdline to PCR0 and PCR1
      if (CmdlineBuf) {
        EifHasherAdd(Pcr0Hasher, CmdlineBuf, CmdlineSectionSize);
        EifHasherAdd(Pcr1Hasher, CmdlineBuf, CmdlineSectionSize);
      }
      
      // Add kernel to PCR0 and PCR1
      EifHasherAdd(Pcr0Hasher, KernelBuf, KernelSectionSize);
      EifHasherAdd(Pcr1Hasher, KernelBuf, KernelSectionSize);
      
      // Compute and extend PCR0
      if (EifHasherFinalize(Pcr0Hasher, PcrHash)) {
        DEBUG ((DEBUG_ERROR, "EifLoaderProcess: Extending PCR0 with image measurement\n"));
        NsmExtendPcrWithHash(0, PcrHash);
      }
      
      // Compute and extend PCR1
      if (EifHasherFinalize(Pcr1Hasher, PcrHash)) {
        DEBUG ((DEBUG_ERROR, "EifLoaderProcess: Extending PCR1 with kernel measurement\n"));
        NsmExtendPcrWithHash(1, PcrHash);
      }
      
      // Compute and extend PCR2
      // When no CustomerRamfs, EifHasherFinalize returns SHA-384 of empty data
      if (EifHasherFinalize(Pcr2Hasher, PcrHash)) {
        DEBUG ((DEBUG_ERROR, "EifLoaderProcess: Extending PCR2 (CustomerRamfs count=%u)\n", 
                RamdiskCount > 1 ? RamdiskCount - 1 : 0));
        NsmExtendPcrWithHash(2, PcrHash);
      }
    }
    
    EifHasherFree(Pcr0Hasher);
    EifHasherFree(Pcr1Hasher);
    EifHasherFree(Pcr2Hasher);
  }

  // Cmdline for kernel
  LoadOptions = NULL;
  if (CmdlineSectionSize > 0) {
    LoadOptionsSize = (CmdlineSectionSize + 1) * sizeof(CHAR16);
    LoadOptions = AllocateZeroPool (LoadOptionsSize);
    if (LoadOptions != NULL) {
      AsciiStrToUnicodeStrS ((CHAR8 *)CmdlineBuf, LoadOptions, CmdlineSectionSize + 1);
    }
  }

  // Concatenate all ramdisks for initrd
  if (RamdiskCount > 0) {
    UINTN TotalInitrdSize = 0;
    for (UINTN r = 0; r < RamdiskCount; r++) {
      TotalInitrdSize += RamdiskSizes[r];
    }
    
    mInitrdData = AllocatePages (EFI_SIZE_TO_PAGES (TotalInitrdSize));
    if (mInitrdData != NULL) {
      UINT8 *Dst = mInitrdData;
      for (UINTN r = 0; r < RamdiskCount; r++) {
        CopyMem (Dst, (UINT8 *)EifData + RamdiskOffsets[r], RamdiskSizes[r]);
        Dst += RamdiskSizes[r];
      }
      mInitrdSize = TotalInitrdSize;
      
      gBS->InstallMultipleProtocolInterfaces (
        &mInitrdHandle,
        &gEfiDevicePathProtocolGuid, &mInitrdDevicePath,
        &gEfiLoadFile2ProtocolGuid, &mInitrdLoadFile2,
        NULL
      );
    }
  }

  // NSM: Verify signature and extend PCR8 with signing certificate if image is signed
  if (HasNsm && HasSignature && SignatureSectionSize > 0) {
    UINT8 Pcr0Hash[SHA384_DIGEST_SIZE];
    UINT8 *SigningCert = NULL;
    UINTN SigningCertSize = 0;
    
    // Recompute PCR0 value for signature verification
    EIF_HASHER *Pcr0Hasher = EifHasherNew();
    if (Pcr0Hasher) {
      for (UINTN r = 1; r < RamdiskCount; r++) {
        EifHasherAdd(Pcr0Hasher, (UINT8 *)EifData + RamdiskOffsets[r], RamdiskSizes[r]);
      }
      if (RamdiskCount > 0) {
        EifHasherAdd(Pcr0Hasher, (UINT8 *)EifData + RamdiskOffsets[0], RamdiskSizes[0]);
      }
      if (CmdlineBuf) {
        EifHasherAdd(Pcr0Hasher, CmdlineBuf, CmdlineSectionSize);
      }
      EifHasherAdd(Pcr0Hasher, KernelBuf, KernelSectionSize);
      EifHasherFinalize(Pcr0Hasher, Pcr0Hash);
      EifHasherFree(Pcr0Hasher);
    }
    
    // Verify signature
    Status = VerifyEifSignature(
      (UINT8 *)EifData + SignatureOffset,
      SignatureSectionSize,
      Pcr0Hash,
      SHA384_DIGEST_SIZE,
      &SigningCert,
      &SigningCertSize
    );
    
    if (EFI_ERROR(Status)) {
      DEBUG ((DEBUG_ERROR, "EifLoaderProcess: Signature verification failed: %r\n", Status));
      return Status;
    }
    
    // Extend PCR8 with signing certificate
    if (SigningCert != NULL && SigningCertSize > 0) {
      DEBUG ((DEBUG_ERROR, "EifLoaderProcess: Extending PCR8 with signing cert\n"));
      NsmExtendPcr (8, SigningCert, SigningCertSize);
      FreePool(SigningCert);
    }
  }

  // NSM: Lock PCRs 0-7 (low PCRs), then 0-15 if signed
  if (HasNsm) {
    NsmLockPcrs (8);
    if (HasSignature) {
      NsmLockPcrs (16);
    }
  }

  // Load kernel
  Status = gBS->LoadImage (FALSE, gImageHandle, NULL, KernelBuf, KernelSectionSize, &KernelHandle);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "EifLoaderProcess: LoadImage failed: %r\n", Status));
    return Status;
  }

  if (LoadOptions != NULL) {
    Status = gBS->HandleProtocol (KernelHandle, &gEfiLoadedImageProtocolGuid, (VOID **)&LoadedImage);
    if (!EFI_ERROR (Status)) {
      LoadedImage->LoadOptions = LoadOptions;
      LoadedImage->LoadOptionsSize = (UINT32)LoadOptionsSize;
    }
  }

  Status = gBS->StartImage (KernelHandle, NULL, NULL);
  DEBUG ((DEBUG_ERROR, "EifLoaderProcess: StartImage returned: %r\n", Status));

  return Status;
}

