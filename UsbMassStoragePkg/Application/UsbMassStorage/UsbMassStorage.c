/** @file
  USB Mass Storage (Bulk-Only Transport) UEFI application.

  Exposes one UEFI Block I/O device (largest non-partitioned block device,
  normally the eMMC) to a USB host as a USB Mass Storage BOT device using the
  firmware's EFI_USB_DEVICE_MODE_PROTOCOL (DWC xDCI).

  Every DMA buffer used for bulk endpoints is allocated below 4GB with
  AllocateMaxAddress (the BIOS UsbDeviceDxe driver programs only the low
  32 bits of TRB buffer pointers).  As a best effort, conventional memory
  above 4GB is temporarily reserved while the driver initializes so that the
  driver's own DMA control structures also land below 4GB.
**/

#include <Uefi.h>
#include <Library/UefiLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Protocol/BlockIo.h>

#include "Usb.h"
#include "UsbIo.h"
#include "UsbDeviceLib.h"
#include "UsbDeviceModeProtocol.h"

#define USB_BOT_CBW_SIGNATURE   0x43425355U
#define USB_BOT_CSW_SIGNATURE   0x53425355U
#define USB_BOT_MAX_CMDLEN      16

#define USB_MS_CLASS            0x08
#define USB_MS_SUBCLASS_SCSI    0x06
#define USB_MS_PROTOCOL_BOT     0x50

#define USB_MSC_EP_IN           0x81
#define USB_MSC_EP_OUT          0x02
#define USB_EP0_MAX_PKT         64
#define USB_BULK_MAX_PKT        512

/* 每次 bulk DMA 传输的分块大小上限；4GB 以下缓冲 */
#define USB_BULK_MAX_CHUNK      (1 * 1024 * 1024)
#define USB_DMA_LIMIT           0x100000000ULL

#define USB_BOT_RESET_REQUEST   0xFF
#define USB_BOT_GETLUN_REQUEST  0xFE

#define SCSI_STATUS_GOOD        0x00
#define SCSI_STATUS_CHECK       0x02

#define SCSI_TEST_UNIT_READY       0x00
#define SCSI_REQUEST_SENSE         0x03
#define SCSI_INQUIRY               0x12
#define SCSI_MODE_SENSE_6          0x1A
#define SCSI_START_STOP_UNIT       0x1B
#define SCSI_PREVENT_ALLOW         0x1E
#define SCSI_READ_FORMAT_CAPACITIES 0x23
#define SCSI_READ_CAPACITY_10      0x25
#define SCSI_READ_10               0x28
#define SCSI_WRITE_10              0x2A
#define SCSI_VERIFY_10             0x2F
#define SCSI_SYNCHRONIZE_CACHE_10  0x35
#define SCSI_MODE_SENSE_10         0x5A
#define SCSI_READ_16               0x88
#define SCSI_WRITE_16              0x8A
#define SCSI_READ_CAPACITY_16      0x9E
#define SCSI_REPORT_LUNS           0xA0

#pragma pack(1)
typedef struct {
  UINT32  Signature;
  UINT32  Tag;
  UINT32  DataTransferLength;
  UINT8   Flags;
  UINT8   Lun;
  UINT8   CmdLength;
  UINT8   CmdBlock[USB_BOT_MAX_CMDLEN];
} USB_BOT_CBW;

typedef struct {
  UINT32  Signature;
  UINT32  Tag;
  UINT32  DataResidue;
  UINT8   CmdStatus;
} USB_BOT_CSW;

typedef struct {
  USB_CONFIG_DESCRIPTOR    Config;
  USB_INTERFACE_DESCRIPTOR Interface;
  USB_ENDPOINT_DESCRIPTOR  EpIn;
  USB_ENDPOINT_DESCRIPTOR  EpOut;
} MSC_CONFIG_DESC;
#pragma pack()

typedef EFI_STATUS (EFIAPI *USB_RUN3_FN)(
  EFI_USB_DEVICE_MODE_PROTOCOL *This,
  UINT32                       TimeoutMs,
  UINT32                       *state
  );

typedef struct {
  UINT8  Key;
  UINT8  Asc;
  UINT8  Ascq;
  BOOLEAN Valid;
} BOT_SENSE;

EFI_GUID gEfiUsbDeviceModeProtocolGuid = EFI_USB_DEVICE_MODE_PROTOCOL_GUID;

static EFI_USB_DEVICE_MODE_PROTOCOL *mUsb;
static USB_DEVICE_OBJ               mDevObj;
static USB_DEVICE_CONFIG_OBJ        mConfigObjStorage[1];
static USB_DEVICE_INTERFACE_OBJ     mInterfaceObjStorage[1];
static USB_DEVICE_ENDPOINT_OBJ      mEndpointObjStorage[2];
static USB_DEVICE_DESCRIPTOR        mDeviceDesc;
static MSC_CONFIG_DESC              mConfigDesc;
static USB_STRING_DESCRIPTOR        mStringTable[6];

static EFI_BLOCK_IO_PROTOCOL        *mBlockIo;
static UINT32                       mBlockSize;
static UINT64                       mTotalBlocks;

static UINT8                        *mLowCbw;       /* 512B, <=4GB */
static UINT8                        *mLowCsw;       /* 512B, <=4GB */
static UINT8                        *mLowData;      /* mDataChunk + 512, <=4GB */
static UINT32                       mDataChunk;

static volatile BOOLEAN             mConfigured;
static volatile BOOLEAN             mXferDone;
static volatile UINT32              mXferLen;
static volatile BOOLEAN             mBotReset;
static BOT_SENSE                    mSense;

static VOID
PutBe16 (
  IN OUT UINT8   *P,
  IN     UINT16  V
  )
{
  P[0] = (UINT8)(V >> 8);
  P[1] = (UINT8)(V & 0xFF);
}

static VOID
PutBe32 (
  IN OUT UINT8   *P,
  IN     UINT32  V
  )
{
  P[0] = (UINT8)(V >> 24);
  P[1] = (UINT8)(V >> 16);
  P[2] = (UINT8)(V >> 8);
  P[3] = (UINT8)(V);
}

static VOID
PutBe64 (
  IN OUT UINT8   *P,
  IN     UINT64  V
  )
{
  PutBe32 (P, (UINT32)(V >> 32));
  PutBe32 (P + 4, (UINT32)V);
}

static UINT32
GetBe32 (
  IN CONST UINT8  *P
  )
{
  return ((UINT32)P[0] << 24) | ((UINT32)P[1] << 16) | ((UINT32)P[2] << 8) | P[3];
}

static UINT64
GetBe64 (
  IN CONST UINT8  *P
  )
{
  return ((UINT64)GetBe32 (P) << 32) | GetBe32 (P + 4);
}

/* ---------------- 4GB 以下 DMA 缓冲 ---------------- */

static VOID *
AllocLow (
  IN UINTN  Size
  )
{
  EFI_PHYSICAL_ADDRESS Addr;
  UINTN                Pages;
  EFI_STATUS           St;

  if (Size == 0) {
    return NULL;
  }
  Pages = EFI_SIZE_TO_PAGES (Size);
  if ((UINT64)Pages * EFI_PAGE_SIZE >= USB_DMA_LIMIT) {
    return NULL;
  }
  Addr = (EFI_PHYSICAL_ADDRESS)(USB_DMA_LIMIT - (UINT64)Pages * EFI_PAGE_SIZE);
  St   = gBS->AllocatePages (AllocateMaxAddress, EfiLoaderData, Pages, &Addr);
  if (EFI_ERROR (St)) {
    return NULL;
  }
  SetMem ((VOID *)(UINTN)Addr, Pages * EFI_PAGE_SIZE, 0);
  return (VOID *)(UINTN)Addr;
}

/* ---------------- USB 描述符 ---------------- */

static VOID
SetStringDesc (
  OUT USB_STRING_DESCRIPTOR  *Desc,
  IN  CONST CHAR16           *Str
  )
{
  UINTN Len;

  SetMem (Desc, sizeof (*Desc), 0);
  Desc->Length         = 2;
  Desc->DescriptorType = 3;
  Desc->LangID[0]      = 0; /* overwritten below if not language table */
  Len                  = StrLen (Str);
  if (Len > 62) {
    Len = 62;
  }
  Desc->Length = (UINT8)(2 + Len * 2);
  CopyMem (Desc->LangID, Str, Len * 2);
}

static VOID
BuildDescriptors (
  VOID
  )
{
  UINT16 Lang;

  SetMem (&mDeviceDesc, sizeof (mDeviceDesc), 0);
  mDeviceDesc.Length            = sizeof (USB_DEVICE_DESCRIPTOR);
  mDeviceDesc.DescriptorType    = 1;
  mDeviceDesc.BcdUSB            = 0x0200;
  mDeviceDesc.MaxPacketSize0    = USB_EP0_MAX_PKT;
  mDeviceDesc.IdVendor          = 0x0525;
  mDeviceDesc.IdProduct         = 0xA4A5;
  mDeviceDesc.BcdDevice         = 0x0100;
  mDeviceDesc.StrManufacturer   = 1;
  mDeviceDesc.StrProduct        = 2;
  mDeviceDesc.StrSerialNumber   = 3;
  mDeviceDesc.NumConfigurations = 1;

  SetMem (&mConfigDesc, sizeof (mConfigDesc), 0);
  mConfigDesc.Config.Length              = sizeof (USB_CONFIG_DESCRIPTOR);
  mConfigDesc.Config.DescriptorType      = 2;
  mConfigDesc.Config.TotalLength         = sizeof (MSC_CONFIG_DESC);
  mConfigDesc.Config.NumInterfaces       = 1;
  mConfigDesc.Config.ConfigurationValue  = 1;
  mConfigDesc.Config.Configuration       = 4;
  mConfigDesc.Config.Attributes          = 0x80;
  mConfigDesc.Config.MaxPower            = 0x32;
  mConfigDesc.Interface.Length           = sizeof (USB_INTERFACE_DESCRIPTOR);
  mConfigDesc.Interface.DescriptorType   = 4;
  mConfigDesc.Interface.InterfaceNumber  = 0;
  mConfigDesc.Interface.AlternateSetting = 0;
  mConfigDesc.Interface.NumEndpoints     = 2;
  mConfigDesc.Interface.InterfaceClass    = USB_MS_CLASS;
  mConfigDesc.Interface.InterfaceSubClass = USB_MS_SUBCLASS_SCSI;
  mConfigDesc.Interface.InterfaceProtocol = USB_MS_PROTOCOL_BOT;
  mConfigDesc.Interface.Interface        = 5;
  mConfigDesc.EpIn.Length                = sizeof (USB_ENDPOINT_DESCRIPTOR);
  mConfigDesc.EpIn.DescriptorType        = 5;
  mConfigDesc.EpIn.EndpointAddress       = USB_MSC_EP_IN;
  mConfigDesc.EpIn.Attributes            = 0x02;
  mConfigDesc.EpIn.MaxPacketSize         = USB_BULK_MAX_PKT;
  mConfigDesc.EpIn.Interval              = 0;
  mConfigDesc.EpOut.Length               = sizeof (USB_ENDPOINT_DESCRIPTOR);
  mConfigDesc.EpOut.DescriptorType       = 5;
  mConfigDesc.EpOut.EndpointAddress      = USB_MSC_EP_OUT;
  mConfigDesc.EpOut.Attributes           = 0x02;
  mConfigDesc.EpOut.MaxPacketSize        = USB_BULK_MAX_PKT;
  mConfigDesc.EpOut.Interval             = 0;

  SetMem (mStringTable, sizeof (mStringTable), 0);
  mStringTable[0].Length         = 4;
  mStringTable[0].DescriptorType = 3;
  Lang                           = 0x0409;
  CopyMem (mStringTable[0].LangID, &Lang, 2);
  SetStringDesc (&mStringTable[1], L"MiPad2");
  SetStringDesc (&mStringTable[2], L"USB Mass Storage");
  SetStringDesc (&mStringTable[3], L"000000000001");
  SetStringDesc (&mStringTable[4], L"Mass Storage");
  SetStringDesc (&mStringTable[5], L"BOT Interface");

  mConfigObjStorage[0].ConfigDesc    = &mConfigDesc.Config;
  mConfigObjStorage[0].ConfigAll     = &mConfigDesc;
  mConfigObjStorage[0].InterfaceObjs = &mInterfaceObjStorage[0];
  mInterfaceObjStorage[0].InterfaceDesc = &mConfigDesc.Interface;
  mInterfaceObjStorage[0].EndpointObjs  = mEndpointObjStorage;
  mEndpointObjStorage[0].EndpointDesc     = &mConfigDesc.EpIn;
  mEndpointObjStorage[0].EndpointCompDesc = NULL;
  mEndpointObjStorage[1].EndpointDesc     = &mConfigDesc.EpOut;
  mEndpointObjStorage[1].EndpointCompDesc = NULL;

  SetMem (&mDevObj, sizeof (mDevObj), 0);
  mDevObj.DeviceDesc     = &mDeviceDesc;
  mDevObj.ConfigObjs     = mConfigObjStorage;
  mDevObj.StringTable    = mStringTable;
  mDevObj.StrTblEntries  = 6;
}

/* ---------------- 回调 ---------------- */

static EFI_STATUS
EFIAPI
BotConfigCallback (
  IN UINT8  CfgVal
  )
{
  mConfigured = TRUE;
  return EFI_SUCCESS;
}

static EFI_STATUS
EFIAPI
BotSetupCallback (
  IN EFI_USB_DEVICE_REQUEST  *CtrlRequest,
  IN USB_DEVICE_IO_INFO      *IoInfo
  )
{
  if ((CtrlRequest->RequestType & 0x60) == 0x20) { /* class */
    if (CtrlRequest->Request == USB_BOT_RESET_REQUEST) {
      mBotReset    = TRUE;
      IoInfo->Length = 0;
      return EFI_SUCCESS;
    }
    if (CtrlRequest->Request == USB_BOT_GETLUN_REQUEST &&
        (CtrlRequest->RequestType & USB_RT_TX_DIR_D_TO_H)) {
      if (IoInfo->Buffer != NULL) {
        ((UINT8 *)IoInfo->Buffer)[0] = 0;
        IoInfo->Length = 1;
      }
      return EFI_SUCCESS;
    }
  }
  IoInfo->Length = 0;
  return EFI_SUCCESS;
}

static EFI_STATUS
EFIAPI
BotDataCallback (
  IN EFI_USB_DEVICE_XFER_INFO  *XferInfo
  )
{
  mXferLen  = XferInfo->Length;
  mXferDone = TRUE;
  return EFI_SUCCESS;
}

/* ---------------- bulk 传输辅助 ---------------- */

static UINT32
RunTick (
  VOID
  )
{
  UINT32 State = 0;

  ((USB_RUN3_FN)mUsb->Run) (mUsb, 1, &State);
  return State;
}

static EFI_STATUS
QueueTx (
  IN UINT8   *Buf,
  IN UINT32  Len
  )
{
  USB_DEVICE_IO_REQ Req;
  EFI_STATUS        St;

  SetMem (&Req, sizeof (Req), 0);
  Req.EndpointInfo.EndpointDesc     = &mConfigDesc.EpIn;
  Req.EndpointInfo.EndpointCompDesc = NULL;
  Req.IoInfo.Buffer                 = Buf;
  Req.IoInfo.Length                 = Len;
  mXferDone                         = FALSE;
  St                                = mUsb->EpTxData (mUsb, &Req);
  if (EFI_ERROR (St)) {
    mXferDone = FALSE;
  }
  return St;
}

static EFI_STATUS
QueueRx (
  IN UINT8   *Buf,
  IN UINT32  Len
  )
{
  USB_DEVICE_IO_REQ Req;
  EFI_STATUS        St;

  SetMem (&Req, sizeof (Req), 0);
  Req.EndpointInfo.EndpointDesc     = &mConfigDesc.EpOut;
  Req.EndpointInfo.EndpointCompDesc = NULL;
  Req.IoInfo.Buffer                 = Buf;
  Req.IoInfo.Length                 = Len;
  mXferDone                         = FALSE;
  St                                = mUsb->EpRxData (mUsb, &Req);
  if (EFI_ERROR (St)) {
    mXferDone = FALSE;
  }
  return St;
}

/* 等待当前 outstanding 传输完成；期间调用 Run 维持事件 timer */
static BOOLEAN
WaitXfer (
  OUT UINT32  *ActualLen
  )
{
  UINTN Tries = 0;

  while (!mXferDone) {
    RunTick ();
    gBS->Stall (1000);
    if (++Tries > 5000) {
      mXferDone = FALSE;
      if (ActualLen != NULL) {
        *ActualLen = 0;
      }
      return FALSE;
    }
  }
  mXferDone = FALSE;
  if (ActualLen != NULL) {
    *ActualLen = mXferLen;
  }
  return TRUE;
}

/* ---------------- sense ---------------- */

static VOID
ClearSense (
  VOID
  )
{
  SetMem (&mSense, sizeof (mSense), 0);
}

static VOID
SetCheck (
  IN UINT8  Key,
  IN UINT8  Asc,
  IN UINT8  Ascq
  )
{
  mSense.Key   = Key;
  mSense.Asc   = Asc;
  mSense.Ascq  = Ascq;
  mSense.Valid = TRUE;
}

/* ---------------- 命令数据阶段辅助 ---------------- */

/* 发送 mDataBuf 中已有数据（单块 <= mDataChunk） */
static UINT32
SendSmallIn (
  IN UINT32  Len
  )
{
  UINT32 Actual = 0;

  if (Len == 0) {
    return 0;
  }
  if (QueueTx (mLowData, Len) != EFI_SUCCESS) {
    return 0;
  }
  WaitXfer (&Actual);
  return Actual;
}

/* 丢弃 OUT 方向数据 */
static VOID
DrainOut (
  IN UINT32  Len
  )
{
  UINT32 Remaining = Len;

  while (Remaining > 0) {
    UINT32 Chunk = Remaining;
    UINT32 Actual = 0;

    if (Chunk > mDataChunk) {
      Chunk = mDataChunk;
    }
    /* 保证 chunk 是 512 的倍数除非是最后剩余 */
    if (Chunk > 512 && (Chunk & 511) != 0) {
      Chunk &= ~511U;
    }
    if (QueueRx (mLowData, Chunk) != EFI_SUCCESS) {
      break;
    }
    WaitXfer (&Actual);
    if (Actual == 0) {
      break;
    }
    if (Actual > Remaining) {
      Remaining = 0;
    } else {
      Remaining -= Actual;
    }
  }
}

/* IN 方向：按 block 读并发送（用于 READ）
   *Sent 返回实际发送字节数，成功返回 EFI_SUCCESS */
static EFI_STATUS
SendReadBlocks (
  IN  UINT64  Lba,
  IN  UINT64  Blocks,
  IN  UINT32  MaxBytes,
  OUT UINT32  *Sent
  )
{
  UINT32 ChunkBlocks = mDataChunk / mBlockSize;
  UINT32 TotalSent   = 0;

  if (ChunkBlocks == 0) {
    ChunkBlocks = 1;
  }
  while (Blocks > 0 && TotalSent < MaxBytes) {
    UINT32 Nb    = (Blocks > ChunkBlocks) ? ChunkBlocks : (UINT32)Blocks;
    UINT32 Bytes = Nb * mBlockSize;
    UINT32 Actual = 0;
    EFI_STATUS St;

    if (TotalSent + Bytes > MaxBytes) {
      Nb    = (MaxBytes - TotalSent) / mBlockSize;
      if (Nb == 0) {
        break;
      }
      Bytes = Nb * mBlockSize;
    }
    St = mBlockIo->ReadBlocks (mBlockIo, mBlockIo->Media->MediaId,
                               (EFI_LBA)Lba, Bytes, mLowData);
    if (EFI_ERROR (St)) {
      *Sent = TotalSent;
      return St;
    }
    if (QueueTx (mLowData, Bytes) != EFI_SUCCESS) {
      *Sent = TotalSent;
      return EFI_DEVICE_ERROR;
    }
    WaitXfer (&Actual);
    if (Actual != Bytes) {
      *Sent = TotalSent + Actual;
      return EFI_DEVICE_ERROR;
    }
    TotalSent += Bytes;
    Lba       += Nb;
    Blocks    -= Nb;
  }
  *Sent = TotalSent;
  return EFI_SUCCESS;
}

/* OUT 方向：接收并写入 block（用于 WRITE），返回实际消耗字节数 */
static EFI_STATUS
RecvWriteBlocks (
  IN  UINT64  Lba,
  IN  UINT32  Bytes,
  OUT UINT32  *Consumed
  )
{
  UINT32 Total   = 0;
  UINT32 Remains = Bytes;

  while (Remains > 0) {
    UINT32 Chunk  = Remains;
    UINT32 Actual = 0;
    EFI_STATUS St;

    if (Chunk > mDataChunk) {
      Chunk = mDataChunk;
    }
    /* chunk 对齐到 block size */
    if (Chunk > mBlockSize) {
      Chunk = (Chunk / mBlockSize) * mBlockSize;
    }
    if (QueueRx (mLowData, Chunk) != EFI_SUCCESS) {
      *Consumed = Total;
      return EFI_DEVICE_ERROR;
    }
    WaitXfer (&Actual);
    if (Actual == 0) {
      *Consumed = Total;
      return EFI_DEVICE_ERROR;
    }
    if (Actual > Chunk) {
      Actual = Chunk;
    }
    /* 只写完整块 */
    {
      UINT32 WholeBytes = (Actual / mBlockSize) * mBlockSize;
      if (WholeBytes > 0) {
        St = mBlockIo->WriteBlocks (mBlockIo, mBlockIo->Media->MediaId,
                                    (EFI_LBA)Lba, WholeBytes, mLowData);
        if (EFI_ERROR (St)) {
          *Consumed = Total;
          return St;
        }
      }
      Lba    += WholeBytes / mBlockSize;
      Total  += Actual;
      Remains -= Actual;
    }
  }
  *Consumed = Total;
  return EFI_SUCCESS;
}

/* ---------------- SCSI 命令处理 ---------------- */

/* 返回 CSW status，并设置 Residue */
static UINT8
HandleCdb (
  IN  USB_BOT_CBW  *Cbw,
  OUT UINT32       *Residue
  )
{
  UINT8      *Cdb      = Cbw->CmdBlock;
  UINT8       Opcode   = Cdb[0];
  UINT32      DataLen  = Cbw->DataTransferLength;
  BOOLEAN     DirIn    = (Cbw->Flags & 0x80) != 0;
  UINT32      Sent     = 0;
  UINT8       Status   = SCSI_STATUS_GOOD;

  *Residue = 0;

  if (Cbw->Lun != 0) {
    SetCheck (0x05, 0x25, 0x00); /* invalid LUN */
    return SCSI_STATUS_CHECK;
  }

  ClearSense ();

  switch (Opcode) {
  case SCSI_TEST_UNIT_READY:
    if (!mBlockIo->Media->MediaPresent) {
      SetCheck (0x02, 0x3A, 0x00);
      Status = SCSI_STATUS_CHECK;
    }
    break;

  case SCSI_REQUEST_SENSE: {
    UINT8 Alloc = Cdb[4];
    UINT32 Len;

    SetMem (mLowData, 18, 0);
    mLowData[0]  = 0x70;
    mLowData[2]  = mSense.Valid ? mSense.Key : 0;
    mLowData[7]  = 0x0A;
    mLowData[12] = mSense.Valid ? mSense.Asc : 0;
    mLowData[13] = mSense.Valid ? mSense.Ascq : 0;
    Len = Alloc;
    if (Len > 18) {
      Len = 18;
    }
    if (Len > DataLen) {
      Len = DataLen;
    }
    Sent = SendSmallIn (Len);
    *Residue = DataLen - Sent;
    ClearSense ();
    break;
  }

  case SCSI_INQUIRY: {
    UINT8  Evpd     = Cdb[1] & 0x01;
    UINT8  PageCode = Cdb[2];
    UINT16 Alloc    = ((UINT16)Cdb[3] << 8) | Cdb[4];
    UINT32 Built    = 0;
    UINT32 Len      = 0;

    SetMem (mLowData, 256, 0);
    if (!Evpd) {
      if (PageCode != 0) {
        SetCheck (0x05, 0x24, 0x00);
        Status = SCSI_STATUS_CHECK;
        break;
      }
      mLowData[0] = 0x00; /* direct access block device */
      mLowData[1] = 0x80; /* removable */
      mLowData[2] = 0x05; /* SPC-3 */
      mLowData[3] = 0x02; /* response data format */
      mLowData[4] = 31;   /* additional length */
      SetMem (mLowData + 8, 8, ' ');
      CopyMem (mLowData + 8, "MiPad2", 6);
      SetMem (mLowData + 16, 16, ' ');
      CopyMem (mLowData + 16, "USB Mass Storage", 15);
      SetMem (mLowData + 32, 4, ' ');
      CopyMem (mLowData + 32, "0001", 4);
      Built = 36;
    } else if (PageCode == 0x00) {
      mLowData[0] = 0x00;
      mLowData[1] = 0x00;
      mLowData[2] = 0x00;
      mLowData[3] = 0x03;
      mLowData[4] = 0x00;
      mLowData[5] = 0x80;
      mLowData[6] = 0x83;
      Built = 7;
    } else if (PageCode == 0x80) {
      CONST CHAR8 *Serial = "000000000001";
      UINTN Sl = AsciiStrLen (Serial);

      mLowData[0] = 0x00;
      mLowData[1] = 0x80;
      PutBe16 (mLowData + 2, (UINT16)Sl);
      CopyMem (mLowData + 4, Serial, Sl);
      Built = 4 + (UINT32)Sl;
    } else if (PageCode == 0x83) {
      /* 一个简单的 EUI-64 标识符 */
      mLowData[0] = 0x00;
      mLowData[1] = 0x83;
      PutBe16 (mLowData + 2, 12);
      mLowData[4] = 0x01; /* code set: binary */
      mLowData[5] = 0x02; /* association: LU, type: EUI-64 */
      mLowData[6] = 0x00;
      mLowData[7] = 0x08;
      PutBe64 (mLowData + 8, 0x0000000000000001ULL);
      Built = 16;
    } else {
      SetCheck (0x05, 0x24, 0x00);
      Status = SCSI_STATUS_CHECK;
      break;
    }

    if (Status == SCSI_STATUS_GOOD) {
      Len = Alloc;
      if (Len > Built) {
        Len = Built;
      }
      if (Len > DataLen) {
        Len = DataLen;
      }
      Sent = SendSmallIn (Len);
      *Residue = DataLen - Sent;
    }
    break;
  }

  case SCSI_READ_CAPACITY_10: {
    UINT64 LastLba = mTotalBlocks - 1;
    UINT32 Last32  = (LastLba > 0xFFFFFFFFULL) ? 0xFFFFFFFFU : (UINT32)LastLba;
    UINT32 Len     = 8;

    PutBe32 (mLowData, Last32);
    PutBe32 (mLowData + 4, mBlockSize);
    if (Len > DataLen) {
      Len = DataLen;
    }
    Sent = SendSmallIn (Len);
    *Residue = DataLen - Sent;
    break;
  }

  case SCSI_READ_CAPACITY_16: {
    UINT32 Len = 32;

    SetMem (mLowData, 32, 0);
    PutBe64 (mLowData, mTotalBlocks - 1);
    PutBe32 (mLowData + 8, mBlockSize);
    if (Len > DataLen) {
      Len = DataLen;
    }
    Sent = SendSmallIn (Len);
    *Residue = DataLen - Sent;
    break;
  }

  case SCSI_READ_FORMAT_CAPACITIES: {
    UINT16 Alloc = ((UINT16)Cdb[7] << 8) | Cdb[8];
    UINT32 Len;
    UINT64 Blocks = mTotalBlocks;
    UINT32 B32    = (Blocks > 0xFFFFFFFFULL) ? 0xFFFFFFFFU : (UINT32)Blocks;

    SetMem (mLowData, 16, 0);
    PutBe32 (mLowData, 8); /* capacity list length */
    PutBe32 (mLowData + 4, B32);
    mLowData[8] = 0x02; /* formatted media */
    mLowData[9] = (UINT8)((mBlockSize >> 16) & 0xFF);
    mLowData[10] = (UINT8)((mBlockSize >> 8) & 0xFF);
    mLowData[11] = (UINT8)(mBlockSize & 0xFF);
    Len = Alloc;
    if (Len > 12) {
      Len = 12;
    }
    if (Len > DataLen) {
      Len = DataLen;
    }
    Sent = SendSmallIn (Len);
    *Residue = DataLen - Sent;
    break;
  }

  case SCSI_MODE_SENSE_6:
  case SCSI_MODE_SENSE_10: {
    BOOLEAN Is10 = (Opcode == SCSI_MODE_SENSE_10);
    UINT8   Page = Cdb[2] & 0x3F;
    BOOLEAN Dbd  = (Cdb[1] & 0x08) != 0;
    UINT32  Alloc = Is10 ? (((UINT32)Cdb[7] << 8) | Cdb[8]) : Cdb[4];
    UINT32  Pos = 0;
    UINT32  HdrLen = Is10 ? 8 : 4;
    UINT32  BlkDescLen = Dbd ? 0 : 8;
    UINT32  Built;
    UINT32  Len;

    SetMem (mLowData, 128, 0);
    Pos = HdrLen;
    if (!Dbd) {
      UINT32 B32 = (mTotalBlocks > 0xFFFFFFFFULL) ? 0xFFFFFFFFU : (UINT32)mTotalBlocks;

      mLowData[Pos + 0] = 0x00; /* density code */
      PutBe32 (mLowData + Pos + 1, B32);
      mLowData[Pos + 5] = (UINT8)((mBlockSize >> 16) & 0xFF);
      mLowData[Pos + 6] = (UINT8)((mBlockSize >> 8) & 0xFF);
      mLowData[Pos + 7] = (UINT8)(mBlockSize & 0xFF);
      Pos += 8;
    }

    if (Page == 0x3F || Page == 0x08) {
      /* caching mode page (20 bytes) */
      mLowData[Pos] = 0x08;
      mLowData[Pos + 1] = 0x12;
      Pos += 20;
    }
    if (Page == 0x3F || Page == 0x0A) {
      mLowData[Pos] = 0x0A;
      mLowData[Pos + 1] = 0x0A;
      Pos += 12;
    }
    if (Page != 0x3F && Page != 0x00 && Page != 0x08 && Page != 0x0A) {
      SetCheck (0x05, 0x24, 0x00);
      Status = SCSI_STATUS_CHECK;
      break;
    }

    if (Is10) {
      PutBe16 (mLowData, (UINT16)(Pos - 2));
      PutBe16 (mLowData + 6, (UINT16)BlkDescLen);
    } else {
      if (Pos - 1 > 0xFF) {
        SetCheck (0x05, 0x24, 0x00);
        Status = SCSI_STATUS_CHECK;
        break;
      }
      mLowData[0] = (UINT8)(Pos - 1);
      mLowData[3] = (UINT8)BlkDescLen;
    }

    Built = Pos;
    Len   = Alloc;
    if (Len > Built) {
      Len = Built;
    }
    if (Len > DataLen) {
      Len = DataLen;
    }
    Sent = SendSmallIn (Len);
    *Residue = DataLen - Sent;
    break;
  }

  case SCSI_START_STOP_UNIT:
  case SCSI_PREVENT_ALLOW:
  case SCSI_SYNCHRONIZE_CACHE_10:
    if (Opcode == SCSI_SYNCHRONIZE_CACHE_10) {
      mBlockIo->FlushBlocks (mBlockIo);
    }
    break;

  case SCSI_VERIFY_10:
    break;

  case SCSI_READ_10:
  case SCSI_READ_16:
  case SCSI_WRITE_10:
  case SCSI_WRITE_16: {
    BOOLEAN Is16  = (Opcode == SCSI_READ_16 || Opcode == SCSI_WRITE_16);
    BOOLEAN IsWrite = (Opcode == SCSI_WRITE_10 || Opcode == SCSI_WRITE_16);
    UINT64 Lba    = Is16 ? GetBe64 (Cdb + 2) : GetBe32 (Cdb + 2);
    UINT64 Blocks = Is16 ? GetBe32 (Cdb + 10) : (((UINT32)Cdb[7] << 8) | Cdb[8]);
    UINT64 Total  = mTotalBlocks;

    if (Lba >= Total || Blocks == 0 || Blocks > Total - Lba) {
      SetCheck (0x05, 0x21, 0x00); /* LBA out of range */
      Status = SCSI_STATUS_CHECK;
      break;
    }
    if (IsWrite && mBlockIo->Media->ReadOnly) {
      SetCheck (0x07, 0x27, 0x00); /* write protected */
      Status = SCSI_STATUS_CHECK;
      break;
    }
    if (!DirIn && IsWrite) {
      UINT32 Consumed = 0;
      EFI_STATUS St;

      St = RecvWriteBlocks (Lba, DataLen, &Consumed);
      if (EFI_ERROR (St)) {
        SetCheck (0x03, 0x0C, 0x00);
        Status = SCSI_STATUS_CHECK;
      }
      *Residue = (DataLen >= Consumed) ? (DataLen - Consumed) : 0;
    } else if (DirIn && !IsWrite) {
      UINT32 Want = DataLen;
      UINT64 MaxBytes = Blocks * mBlockSize;

      if ((UINT64)Want > MaxBytes) {
        Want = (UINT32)MaxBytes;
      }
      {
        EFI_STATUS St;
        UINT32 SentBytes = 0;

        St = SendReadBlocks (Lba, Blocks, Want, &SentBytes);
        Sent = SentBytes;
        if (EFI_ERROR (St)) {
          SetCheck (0x03, 0x0C, 0x00);
          Status = SCSI_STATUS_CHECK;
          *Residue = DataLen;
        } else {
          *Residue = (DataLen >= Sent) ? (DataLen - Sent) : 0;
        }
      }
    }
    break;
  }

  case SCSI_REPORT_LUNS: {
    UINT32 Alloc = ((UINT32)Cdb[6] << 24) | ((UINT32)Cdb[7] << 16) |
                   ((UINT32)Cdb[8] << 8) | Cdb[9];
    UINT32 Len = 16;

    SetMem (mLowData, 16, 0);
    PutBe32 (mLowData, 8); /* LUN list length */
    SetMem (mLowData + 8, 8, 0); /* LUN 0 */
    if (Len > Alloc) {
      Len = Alloc;
    }
    if (Len > DataLen) {
      Len = DataLen;
    }
    Sent = SendSmallIn (Len);
    *Residue = DataLen - Sent;
    break;
  }

  default:
    SetCheck (0x05, 0x20, 0x00); /* invalid opcode */
    Status = SCSI_STATUS_CHECK;
    break;
  }

  /* 对于返回错误的命令处理数据阶段的方向 */
  if (Status == SCSI_STATUS_CHECK) {
    if (DirIn && DataLen > 0) {
      /* 发送 1 字节（短包）终止数据阶段，然后 CSW */
      mLowData[0] = 0;
      Sent = SendSmallIn (1);
      *Residue = (DataLen > 0) ? (DataLen - Sent) : 0;
    } else if (!DirIn && DataLen > 0) {
      DrainOut (DataLen);
      *Residue = 0;
    }
  }

  return Status;
}

/* ---------------- BOT 主循环 ---------------- */

static EFI_STATUS
BotLoop (
  VOID
  )
{
  USB_BOT_CBW  Cbw;
  USB_BOT_CSW  Csw;
  UINT32       CbwLen;
  UINT32       Residue;
  UINT8        Status;

  for (;;) {
    if (!mConfigured) {
      RunTick ();
      gBS->Stall (2000);
      continue;
    }
    if (mBotReset) {
      mBotReset = FALSE;
      DrainOut (0);
      ClearSense ();
    }

    /* 接收 CBW */
    if (QueueRx (mLowCbw, 512) != EFI_SUCCESS) {
      gBS->Stall (2000);
      continue;
    }
    if (!WaitXfer (&CbwLen)) {
      continue;
    }
    if (CbwLen < sizeof (USB_BOT_CBW)) {
      /* 短包/无效，忽略 */
      continue;
    }

    CopyMem (&Cbw, mLowCbw, sizeof (Cbw));
    if (Cbw.Signature != USB_BOT_CBW_SIGNATURE) {
      continue;
    }

    Residue = 0;
    Status  = HandleCdb (&Cbw, &Residue);

    /* 发送 CSW */
    Csw.Signature = USB_BOT_CSW_SIGNATURE;
    Csw.Tag       = Cbw.Tag;
    Csw.DataResidue = Residue;
    Csw.CmdStatus = (Status == SCSI_STATUS_GOOD) ? 0 : 1;
    CopyMem (mLowCsw, &Csw, sizeof (Csw));
    if (QueueTx (mLowCsw, sizeof (Csw)) == EFI_SUCCESS) {
      WaitXfer (&CbwLen);
    }
  }

  return EFI_SUCCESS;
}

/* ---------------- 选择块设备 ---------------- */

static EFI_STATUS
SelectBlockDevice (
  VOID
  )
{
  EFI_HANDLE  *Handles = NULL;
  UINTN       Count    = 0;
  UINTN       i;
  UINT64      BestSize = 0;
  EFI_STATUS  St;

  St = gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL,
                                &Count, &Handles);
  if (EFI_ERROR (St) || Count == 0) {
    return EFI_NOT_FOUND;
  }

  for (i = 0; i < Count; i++) {
    EFI_BLOCK_IO_PROTOCOL *Bio = NULL;
    EFI_STATUS S;

    S = gBS->OpenProtocol (Handles[i], &gEfiBlockIoProtocolGuid,
                           (VOID **)&Bio, gImageHandle, NULL,
                           EFI_OPEN_PROTOCOL_GET_PROTOCOL);
    if (EFI_ERROR (S) || Bio == NULL || Bio->Media == NULL) {
      continue;
    }
    if (!Bio->Media->MediaPresent || Bio->Media->LogicalPartition ||
        Bio->Media->RemovableMedia || Bio->Media->BlockSize == 0) {
      continue;
    }
    {
      UINT64 Size = (Bio->Media->LastBlock + 1) * (UINT64)Bio->Media->BlockSize;
      if (Size > BestSize) {
        BestSize      = Size;
        mBlockIo      = Bio;
        mBlockSize    = Bio->Media->BlockSize;
        mTotalBlocks  = Bio->Media->LastBlock + 1;
      }
    }
  }

  gBS->FreePool (Handles);

  if (mBlockIo == NULL || mBlockSize == 0 || mTotalBlocks == 0) {
    return EFI_NOT_FOUND;
  }
  return EFI_SUCCESS;
}

/* ---------------- 入口 ---------------- */

EFI_STATUS
EFIAPI
UefiMain (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS St;

  gImageHandle = ImageHandle;
  gST          = SystemTable;

  mUsb = NULL;
  St = gBS->LocateProtocol (&gEfiUsbDeviceModeProtocolGuid, NULL, (VOID **)&mUsb);
  if (EFI_ERROR (St) || mUsb == NULL) {
    Print (L"USB Mass Storage: EFI_USB_DEVICE_MODE_PROTOCOL not found\n");
    return EFI_NOT_FOUND;
  }

  St = SelectBlockDevice ();
  if (EFI_ERROR (St)) {
    Print (L"USB Mass Storage: no suitable block device\n");
    return EFI_NOT_FOUND;
  }

  /* 4GB 以下 DMA 缓冲：CBW / CSW / 数据传输缓冲 */
  mLowCbw  = AllocLow (512);
  mLowCsw  = AllocLow (512);
  if (mLowCbw == NULL || mLowCsw == NULL) {
    Print (L"USB Mass Storage: low buffer allocation failed\n");
    return EFI_OUT_OF_RESOURCES;
  }

  mDataChunk = USB_BULK_MAX_CHUNK;
  mLowData   = NULL;
  while (mDataChunk >= mBlockSize * 4) {
    UINTN Need = (UINTN)mDataChunk + 512;
    mLowData = AllocLow (Need);
    if (mLowData != NULL) {
      break;
    }
    mDataChunk /= 2;
    if (mDataChunk < 64 * 1024) {
      break;
    }
  }
  if (mLowData == NULL) {
    mLowData   = AllocLow (64 * 1024 + 512);
    mDataChunk = 64 * 1024;
  }
  if (mLowData == NULL) {
    Print (L"USB Mass Storage: data buffer allocation failed\n");
    return EFI_OUT_OF_RESOURCES;
  }

  BuildDescriptors ();
  mDevObj.ConfigCallback = BotConfigCallback;
  mDevObj.SetupCallback  = BotSetupCallback;
  mDevObj.DataCallback   = BotDataCallback;

  St = mUsb->InitXdci (mUsb);
  if (EFI_ERROR (St)) {
    Print (L"USB Mass Storage: InitXdci failed: %r\n", St);
    return St;
  }
  St = mUsb->Bind (mUsb, &mDevObj);
  if (EFI_ERROR (St)) {
    Print (L"USB Mass Storage: Bind failed: %r\n", St);
    return St;
  }
  St = mUsb->Connect (mUsb);
  if (EFI_ERROR (St)) {
    Print (L"USB Mass Storage: Connect failed: %r\n", St);
    return St;
  }

  mConfigured = FALSE;
  mBotReset   = FALSE;
  mXferDone   = FALSE;
  ClearSense ();

  return BotLoop ();
}
