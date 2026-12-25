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
#include <Library/PrintLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Protocol/BlockIo.h>
#include <Protocol/SimpleTextIn.h>
#include <Protocol/SimpleTextOut.h>
#include <Protocol/GraphicsOutput.h>
#include <Protocol/DevicePath.h>
#include <Library/DevicePathLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Library/IoLib.h>
#include <Guid/Acpi.h>
#include <IndustryStandard/Acpi50.h>

#include "Usb.h"
#include "UsbIo.h"
#include "UsbDeviceLib.h"
#include "UsbDeviceModeProtocol.h"
#include "ChargingAppletProtocol.h"

static EFI_GUID gChargingAppletProtocolGuid = CHARGING_APPLET_PROTOCOL_GUID;

#define USB_BOT_CBW_SIGNATURE   0x43425355U
#define USB_BOT_CSW_SIGNATURE   0x53425355U
#define USB_BOT_MAX_CMDLEN      16

#define USB_MS_CLASS            0x08
#define USB_MS_SUBCLASS_SCSI    0x06
#define USB_MS_PROTOCOL_BOT     0x50
#define USB_MS_PROTOCOL_UAS     0x62

/* 菜单里可选的共享协议；默认 UAS，传统就是 BOT */
#define USB_SHARE_MODE_UAS      0
#define USB_SHARE_MODE_BOT      1

/* UAS 四条 bulk 管道（pipe usage 描述符里的 bPipeID） */
#define USB_UAS_PIPE_CMD        1
#define USB_UAS_PIPE_STATUS     2
#define USB_UAS_PIPE_DATA_IN    3
#define USB_UAS_PIPE_DATA_OUT   4

#define USB_UAS_EP_CMD          0x01   /* bulk OUT：Command IU */
#define USB_UAS_EP_STATUS       0x82   /* bulk IN ：Status/Response/Ready IU */
#define USB_UAS_EP_DATA_IN      0x83   /* bulk IN ：读数据 */
#define USB_UAS_EP_DATA_OUT     0x04   /* bulk OUT：写数据 */
/* 备用 alt 0 的 BOT 端点（Windows 要求 UAS 设备同时提供 BOT 回退） */
#define USB_BOT_EP_IN           0x81   /* bulk IN */
#define USB_BOT_EP_OUT          0x02   /* bulk OUT */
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

/* UAS pipe usage 描述符（类特定端点描述符，类型 0x24） */
typedef struct {
  UINT8  Length;
  UINT8  DescriptorType;
  UINT8  PipeId;
  UINT8  Reserved;
} USB_UAS_PIPE_USAGE_DESC;

typedef struct {
  USB_CONFIG_DESCRIPTOR    Config;
  USB_INTERFACE_DESCRIPTOR InterfaceBot;    /* alt 0：BOT（0x50），主机回退用 */
  USB_ENDPOINT_DESCRIPTOR  EpBotIn;
  USB_ENDPOINT_DESCRIPTOR  EpBotOut;
  USB_INTERFACE_DESCRIPTOR InterfaceUas;    /* alt 1：UAS（0x62） */
  USB_ENDPOINT_DESCRIPTOR  EpCmd;
  USB_UAS_PIPE_USAGE_DESC  EpCmdPipe;
  USB_ENDPOINT_DESCRIPTOR  EpStatus;
  USB_UAS_PIPE_USAGE_DESC  EpStatusPipe;
  USB_ENDPOINT_DESCRIPTOR  EpDataIn;
  USB_UAS_PIPE_USAGE_DESC  EpDataInPipe;
  USB_ENDPOINT_DESCRIPTOR  EpDataOut;
  USB_UAS_PIPE_USAGE_DESC  EpDataOutPipe;
} UAS_CONFIG_DESC;
typedef CHAR8 UAS_CONFIG_DESC_SIZE_CHECK[sizeof (UAS_CONFIG_DESC) == 85 ? 1 : -1];

/* 传统 BOT 模式只暴露 alt 0 的 BOT 接口（9+9+7+7 = 32 字节） */
typedef struct {
  USB_CONFIG_DESCRIPTOR    Config;
  USB_INTERFACE_DESCRIPTOR InterfaceBot;
  USB_ENDPOINT_DESCRIPTOR  EpBotIn;
  USB_ENDPOINT_DESCRIPTOR  EpBotOut;
} BOT_CONFIG_DESC;
typedef CHAR8 BOT_CONFIG_DESC_SIZE_CHECK[sizeof (BOT_CONFIG_DESC) == 32 ? 1 : -1];

/* UAS Information Unit 定义（大端），取自 Linux include/linux/usb/uas.h */
#define UAS_IU_COMMAND          0x01
#define UAS_IU_STATUS           0x03
#define UAS_IU_RESPONSE         0x04
#define UAS_IU_TASK_MGMT        0x05
#define UAS_IU_READ_READY       0x06
#define UAS_IU_WRITE_READY      0x07

#define UAS_RC_INVALID_INFO_UNIT 0x02
#define UAS_RC_TMF_FAILED        0x05

typedef struct {
  UINT8   IuId;
  UINT8   Rsvd1;
  UINT8   Tag[2];
} UAS_IU_HEADER;              /* 4 字节：READ_READY / WRITE_READY 也用这个 */

typedef struct {
  UINT8   IuId;
  UINT8   Rsvd1;
  UINT8   Tag[2];
  UINT8   PrioAttr;
  UINT8   Rsvd5;
  UINT8   Len;
  UINT8   Rsvd7;
  UINT8   Lun[8];
  UINT8   Cdb[16];
} UAS_COMMAND_IU;              /* 32 字节 */

typedef struct {
  UINT8   IuId;
  UINT8   Rsvd1;
  UINT8   Tag[2];
  UINT8   StatusQual[2];
  UINT8   Status;
  UINT8   Rsvd7[7];
  UINT8   Len[2];
  UINT8   Sense[18];
} UAS_STATUS_IU;               /* 16 字节头 + 18 字节 sense */

typedef struct {
  UINT8   IuId;
  UINT8   Rsvd1;
  UINT8   Tag[2];
  UINT8   AddInfo[3];
  UINT8   ResponseCode;
} UAS_RESPONSE_IU;             /* 8 字节 */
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
static USB_DEVICE_ENDPOINT_OBJ      mEndpointObjStorage[6];
static USB_DEVICE_DESCRIPTOR        mDeviceDesc;
static UAS_CONFIG_DESC              mConfigDesc;
/* 交给固件 UsbdSetConfig 的接口描述符：按菜单模式使其只使能当前协议的端点
   （固件无 SET_INTERFACE，且只按 InterfaceDesc->NumEndpoints 遍历） */
static USB_INTERFACE_DESCRIPTOR     mEnableInterfaceDesc;
static USB_STRING_DESCRIPTOR        mStringTable[6];

static EFI_BLOCK_IO_PROTOCOL        *mBlockIo;
static UINT32                       mBlockSize;
static UINT64                       mTotalBlocks;

static UINT8                        *mLowCbw;       /* 512B, <=4GB */
static UINT8                        *mLowCsw;       /* 512B, <=4GB */
static UINT8                        *mLowData;      /* mDataChunk + 512, <=4GB */
static UINT32                       mDataChunk;
static volatile UINT64              mShareBytes;    /* 本次共享累计传输字节（只做加法） */

/* 诊断用：枚举阶段的 class 请求与最后一条 SCSI 命令，显示在共享界面上 */
static volatile UINT32              mSetupCount;
static volatile UINT32              mLastSetupType;
static volatile UINT32              mLastSetupReq;
static volatile UINT32              mLastSetupVal;
static volatile UINT32              mLastSetupIdx;
static volatile UINT32              mLastCmdOp;
static volatile UINT32              mLastCmdTag;

#define USB_XFER_MODE_BOT       1
#define USB_XFER_MODE_UAS       2
static volatile UINT32              mXferMode;       /* 当前共享走 BOT 还是 UAS */
static UINT32                       mShareMode;      /* 菜单选定的协议：UAS / 传统 BOT */
/* UAS 模式下 Windows 的 usbstor 会按 alt 0 发 GET_MAX_LUN / BULK_ONLY_RESET，
   这两个 class 请求是 BOT 的明确标志，收到就说明主机放弃了 alt 1 的 UAS。 */
static volatile BOOLEAN             mBotClassSeen;
/* 每次 SET_CONFIGURATION 加一；主机换到另一台机器重新枚举时能立刻发现。
   注意：固件只在配置完成后才回调 ConfigCallback，总线复位本身没有回调，
   所以用 SET_CONFIGURATION 的次数变化来发现重新枚举。 */
static volatile UINT32              mConfigSeq;

static volatile BOOLEAN             mConfigured;
static volatile BOOLEAN             mXferDone;
static volatile UINT32              mXferLen;
static volatile BOOLEAN             mBotReset;
static BOT_SENSE                    mSense;

/* ---- gBS->AllocatePool/AllocatePages 低地址重定向（feature/lowmem-hooks） ---- */
static EFI_ALLOCATE_PAGES  mOrigAllocatePages;
static EFI_ALLOCATE_POOL   mOrigAllocatePool;
static EFI_FREE_POOL       mOrigFreePool;
static BOOLEAN             mHooksInstalled;

#define LOWPOOL_ARENA_BYTES   (32 * 1024 * 1024)
static UINT8  *mLowArenaBase;
static UINTN   mLowArenaSize;
static UINTN   mLowArenaUsed;
static UINTN   mLowArenaPeak;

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

/* ---------------- gBS->AllocatePool/AllocatePages 低地址重定向 ----------------
   需求：固件在 XDCI_CORE_HANDLE 里内嵌 EventBuffers[]/TRB 环，而 XdciDWC.c
   用 (UINT32)(UINTN) 把它们的地址截成 32 位、且把 GEVNTADR 高 32 位写 0。
   因此这些结构只要落在 4GB 以上，控制器就把事件写到错误的低地址，固件收不到
   CONNECT/RESET/SETUP，主机报“未知设备”。最硬的办法是把固件的池/页分配整体
   钉到 4GB 以下：
     - AllocatePages：把 AllocateAnyPages 改写成 AllocateMaxAddress <= 4GB-1；
     - AllocatePool ：从小到大分配都从一块预先准备好的低地址竞技场(bump)切出，
                      并用 FreePool 钩子忽略对竞技场块的释放（不回真池，避免下
                      一次分配到高位）。
   只重定向“小”池分配(<=64KB)，大块仍走系统池——DMA 结构都是小对象，而大块
   分配（如整盘缓存）不是 DMA 描述符，放高位也无妨。 */

static
EFI_STATUS
EFIAPI
HookAllocatePages (
  IN     EFI_ALLOCATE_TYPE     Type,
  IN     EFI_MEMORY_TYPE       MemoryType,
  IN     UINTN                 Pages,
  IN OUT EFI_PHYSICAL_ADDRESS  *Memory
  )
{
  EFI_STATUS  Status;

  if (Type == AllocateAnyPages && Memory != NULL) {
    *Memory = (EFI_PHYSICAL_ADDRESS)(USB_DMA_LIMIT - 1);
    Status  = mOrigAllocatePages (AllocateMaxAddress, MemoryType, Pages, Memory);
    if (!EFI_ERROR (Status)) {
      return Status;
    }
    /* 低位放不下就退回原始语义，避免把整机内存分配搞挂 */
  }
  return mOrigAllocatePages (Type, MemoryType, Pages, Memory);
}

static
EFI_STATUS
EFIAPI
HookFreePool (
  IN VOID  *Buffer
  )
{
  if (mLowArenaBase != NULL &&
      (UINT8 *)Buffer >= mLowArenaBase &&
      (UINT8 *)Buffer <  mLowArenaBase + mLowArenaSize) {
    return EFI_SUCCESS;      /* 竞技场内的块不回真池 */
  }
  return mOrigFreePool (Buffer);
}

static
EFI_STATUS
EFIAPI
HookAllocatePool (
  IN  EFI_MEMORY_TYPE  PoolType,
  IN  UINTN            Size,
  OUT VOID             **Buffer
  )
{
  UINTN  Aligned;

  if (Buffer == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  *Buffer = NULL;
  if (Size != 0 && Size <= 65536 && mLowArenaBase != NULL) {
    Aligned = (mLowArenaUsed + 7) & ~(UINTN)7;
    if (Aligned + Size <= mLowArenaSize) {
      *Buffer       = mLowArenaBase + Aligned;
      mLowArenaUsed = Aligned + Size;
      if (mLowArenaUsed > mLowArenaPeak) {
        mLowArenaPeak = mLowArenaUsed;
      }
      return EFI_SUCCESS;
    }
  }
  return mOrigAllocatePool (PoolType, Size, Buffer);
}

/* 返回 TRUE 表示钩子已装好；FALSE 表示没拿到竞技场 */
static
BOOLEAN
InstallLowMemRedirect (
  VOID
  )
{
  EFI_PHYSICAL_ADDRESS  Addr;
  UINTN                 Pages;

  if (mHooksInstalled) {
    return TRUE;
  }
  Pages = EFI_SIZE_TO_PAGES (LOWPOOL_ARENA_BYTES);
  Addr  = (EFI_PHYSICAL_ADDRESS)(USB_DMA_LIMIT - 1);
  if (EFI_ERROR (gBS->AllocatePages (AllocateMaxAddress, EfiBootServicesData, Pages, &Addr))) {
    return FALSE;
  }
  SetMem ((VOID *)(UINTN)Addr, Pages * EFI_PAGE_SIZE, 0);
  mLowArenaBase = (UINT8 *)(UINTN)Addr;
  mLowArenaSize = Pages * EFI_PAGE_SIZE;
  mLowArenaUsed = 0;
  mLowArenaPeak = 0;

  mOrigAllocatePages = gBS->AllocatePages;
  mOrigAllocatePool  = gBS->AllocatePool;
  mOrigFreePool      = gBS->FreePool;
  gBS->AllocatePages = HookAllocatePages;
  gBS->AllocatePool  = HookAllocatePool;
  gBS->FreePool      = HookFreePool;
  mHooksInstalled    = TRUE;
  return TRUE;
}

/* 注意：不主动卸载。竞技场一经装好即存活到本应用结束，代价是常驻 32MB
   低位 BootServices 内存；驱动在多次共享会话间复用的缓冲都落在其中。 */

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
  /* 固件 UsbdSetupHdlr 不支持 BOS 描述符（BOS 分支包在 SUPPORT_SUPER_SPEED 里），
     不能声明 USB 2.1（0x0210）：Windows 8.1+ 会要求 GetDescriptor(BOS)，
     校验失败后连设备描述符都读不过。保持 USB 2.0（0x0200）即可。 */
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
  mConfigDesc.Config.TotalLength         = sizeof (UAS_CONFIG_DESC);
  mConfigDesc.Config.NumInterfaces       = 1;
  mConfigDesc.Config.ConfigurationValue  = 1;
  mConfigDesc.Config.Configuration       = 0;
  mConfigDesc.Config.Attributes          = 0x80;
  mConfigDesc.Config.MaxPower            = 0xFA;
  /* alt 0：BOT 回退接口（Windows 要求 UAS 设备同时提供 0x50 的 BOT alt） */
  mConfigDesc.InterfaceBot.Length            = sizeof (USB_INTERFACE_DESCRIPTOR);
  mConfigDesc.InterfaceBot.DescriptorType    = 4;
  mConfigDesc.InterfaceBot.InterfaceNumber   = 0;
  mConfigDesc.InterfaceBot.AlternateSetting  = 0;
  /* alt 0 始终是 2 条端点的 BOT 接口：UAS 模式沿用商用 UAS 盘的布局
     （alt 0 BOT + alt 1 UAS），传统模式则只暴露 alt 0 这一段（32 字节）。 */
  mConfigDesc.InterfaceBot.NumEndpoints      = 2;
  mConfigDesc.InterfaceBot.InterfaceClass    = USB_MS_CLASS;
  mConfigDesc.InterfaceBot.InterfaceSubClass = USB_MS_SUBCLASS_SCSI;
  mConfigDesc.InterfaceBot.InterfaceProtocol = USB_MS_PROTOCOL_BOT;
  mConfigDesc.InterfaceBot.Interface         = 0;
  mConfigDesc.EpBotIn.Length            = sizeof (USB_ENDPOINT_DESCRIPTOR);
  mConfigDesc.EpBotIn.DescriptorType    = 5;
  mConfigDesc.EpBotIn.EndpointAddress   = USB_BOT_EP_IN;
  mConfigDesc.EpBotIn.Attributes        = 0x02;
  mConfigDesc.EpBotIn.MaxPacketSize     = USB_BULK_MAX_PKT;
  mConfigDesc.EpBotIn.Interval          = 0;
  mConfigDesc.EpBotOut.Length           = sizeof (USB_ENDPOINT_DESCRIPTOR);
  mConfigDesc.EpBotOut.DescriptorType   = 5;
  mConfigDesc.EpBotOut.EndpointAddress  = USB_BOT_EP_OUT;
  mConfigDesc.EpBotOut.Attributes       = 0x02;
  mConfigDesc.EpBotOut.MaxPacketSize    = USB_BULK_MAX_PKT;
  mConfigDesc.EpBotOut.Interval         = 0;
  /* alt 1：UAS 接口（0x62） */
  mConfigDesc.InterfaceUas.Length            = sizeof (USB_INTERFACE_DESCRIPTOR);
  mConfigDesc.InterfaceUas.DescriptorType    = 4;
  mConfigDesc.InterfaceUas.InterfaceNumber   = 0;
  mConfigDesc.InterfaceUas.AlternateSetting  = 1;
  mConfigDesc.InterfaceUas.NumEndpoints      = 4;
  mConfigDesc.InterfaceUas.InterfaceClass    = USB_MS_CLASS;
  mConfigDesc.InterfaceUas.InterfaceSubClass = USB_MS_SUBCLASS_SCSI;
  mConfigDesc.InterfaceUas.InterfaceProtocol = USB_MS_PROTOCOL_UAS;
  mConfigDesc.InterfaceUas.Interface         = 0;
  /* 每条 bulk 端点后紧跟 pipe usage 描述符，主机按 bPipeID 识别用途 */
  mConfigDesc.EpCmd.Length               = sizeof (USB_ENDPOINT_DESCRIPTOR);
  mConfigDesc.EpCmd.DescriptorType       = 5;
  mConfigDesc.EpCmd.EndpointAddress      = USB_UAS_EP_CMD;
  mConfigDesc.EpCmd.Attributes           = 0x02;
  mConfigDesc.EpCmd.MaxPacketSize        = USB_BULK_MAX_PKT;
  mConfigDesc.EpCmd.Interval             = 0;
  mConfigDesc.EpCmdPipe.Length           = sizeof (USB_UAS_PIPE_USAGE_DESC);
  mConfigDesc.EpCmdPipe.DescriptorType   = 0x24;
  mConfigDesc.EpCmdPipe.PipeId           = USB_UAS_PIPE_CMD;
  mConfigDesc.EpCmdPipe.Reserved         = 0;

  mConfigDesc.EpStatus.Length            = sizeof (USB_ENDPOINT_DESCRIPTOR);
  mConfigDesc.EpStatus.DescriptorType    = 5;
  mConfigDesc.EpStatus.EndpointAddress   = USB_UAS_EP_STATUS;
  mConfigDesc.EpStatus.Attributes        = 0x02;
  mConfigDesc.EpStatus.MaxPacketSize     = USB_BULK_MAX_PKT;
  mConfigDesc.EpStatus.Interval          = 0;
  mConfigDesc.EpStatusPipe.Length        = sizeof (USB_UAS_PIPE_USAGE_DESC);
  mConfigDesc.EpStatusPipe.DescriptorType = 0x24;
  mConfigDesc.EpStatusPipe.PipeId        = USB_UAS_PIPE_STATUS;
  mConfigDesc.EpStatusPipe.Reserved      = 0;

  mConfigDesc.EpDataIn.Length            = sizeof (USB_ENDPOINT_DESCRIPTOR);
  mConfigDesc.EpDataIn.DescriptorType    = 5;
  mConfigDesc.EpDataIn.EndpointAddress   = USB_UAS_EP_DATA_IN;
  mConfigDesc.EpDataIn.Attributes        = 0x02;
  mConfigDesc.EpDataIn.MaxPacketSize     = USB_BULK_MAX_PKT;
  mConfigDesc.EpDataIn.Interval          = 0;
  mConfigDesc.EpDataInPipe.Length        = sizeof (USB_UAS_PIPE_USAGE_DESC);
  mConfigDesc.EpDataInPipe.DescriptorType = 0x24;
  mConfigDesc.EpDataInPipe.PipeId        = USB_UAS_PIPE_DATA_IN;
  mConfigDesc.EpDataInPipe.Reserved      = 0;

  mConfigDesc.EpDataOut.Length           = sizeof (USB_ENDPOINT_DESCRIPTOR);
  mConfigDesc.EpDataOut.DescriptorType   = 5;
  mConfigDesc.EpDataOut.EndpointAddress  = USB_UAS_EP_DATA_OUT;
  mConfigDesc.EpDataOut.Attributes       = 0x02;
  mConfigDesc.EpDataOut.MaxPacketSize    = USB_BULK_MAX_PKT;
  mConfigDesc.EpDataOut.Interval         = 0;
  mConfigDesc.EpDataOutPipe.Length       = sizeof (USB_UAS_PIPE_USAGE_DESC);
  mConfigDesc.EpDataOutPipe.DescriptorType = 0x24;
  mConfigDesc.EpDataOutPipe.PipeId       = USB_UAS_PIPE_DATA_OUT;
  mConfigDesc.EpDataOutPipe.Reserved     = 0;

  /* 详细描述符按菜单选定的模式拼装：
     - 传统 BOT：只给 alt 0，2 条端点，wTotalLength=32
     - UAS：alt 0 BOT（2 条端点）+ alt 1 UAS（4 条端点），wTotalLength=85 */
  if (mShareMode == USB_SHARE_MODE_BOT) {
    mConfigDesc.InterfaceBot.NumEndpoints = 2;
    mConfigDesc.Config.TotalLength        = sizeof (BOT_CONFIG_DESC);
  } else {
    mConfigDesc.Config.TotalLength        = sizeof (UAS_CONFIG_DESC);
  }

  SetMem (mStringTable, sizeof (mStringTable), 0);
  mStringTable[0].Length         = 4;
  mStringTable[0].DescriptorType = 3;
  Lang                           = 0x0409;
  CopyMem (mStringTable[0].LangID, &Lang, 2);
  SetStringDesc (&mStringTable[1], L"MiPad2");
  SetStringDesc (&mStringTable[2], L"USB Mass Storage");
  /* 两种模式用不同序列号：Windows 按序列号缓存设备实例和驱动绑定，
     共用同一个序列号时切模式后可能沿用旧的 usbstor 绑定。 */
  SetStringDesc (&mStringTable[3],
                 (mShareMode == USB_SHARE_MODE_BOT) ? L"000000000003"
                                                    : L"000000000002");
  SetStringDesc (&mStringTable[4], L"Mass Storage");
  SetStringDesc (&mStringTable[5], L"UAS Interface");

  /* 固件不支持 SET_INTERFACE：给它的接口对象决定 SET_CONFIGURATION 时使能
     哪些端点。
     - 传统 BOT：2 条 BOT 端点
     - UAS：6 条全部使能。Windows 在 bcdUSB=0x0200 下会忽略 alt 1、按 alt 0
       的 BOT 发命令；Linux 才选 alt 1 的 UAS。应用层靠配置后的 class 请求
       判断，但端点必须先把 6 条都使能，否则 Windows 的 BOT 会失败。 */
  SetMem (&mEnableInterfaceDesc, sizeof (mEnableInterfaceDesc), 0);
  mEnableInterfaceDesc.Length            = sizeof (USB_INTERFACE_DESCRIPTOR);
  mEnableInterfaceDesc.DescriptorType    = 4;
  mEnableInterfaceDesc.InterfaceNumber   = 0;
  mEnableInterfaceDesc.AlternateSetting  = (mShareMode == USB_SHARE_MODE_BOT) ? 0 : 1;
  mEnableInterfaceDesc.NumEndpoints      = (mShareMode == USB_SHARE_MODE_BOT) ? 2 : 6;
  mEnableInterfaceDesc.InterfaceClass    = USB_MS_CLASS;
  mEnableInterfaceDesc.InterfaceSubClass = USB_MS_SUBCLASS_SCSI;
  mEnableInterfaceDesc.InterfaceProtocol = (mShareMode == USB_SHARE_MODE_BOT) ?
                                           USB_MS_PROTOCOL_BOT : USB_MS_PROTOCOL_UAS;
  mConfigObjStorage[0].ConfigDesc    = &mConfigDesc.Config;
  mConfigObjStorage[0].ConfigAll     = (VOID *)&mConfigDesc;
  mConfigObjStorage[0].InterfaceObjs = &mInterfaceObjStorage[0];
  mInterfaceObjStorage[0].InterfaceDesc = &mEnableInterfaceDesc;
  mInterfaceObjStorage[0].EndpointObjs  = mEndpointObjStorage;
  if (mShareMode == USB_SHARE_MODE_BOT) {
    mEndpointObjStorage[0].EndpointDesc     = &mConfigDesc.EpBotIn;
    mEndpointObjStorage[0].EndpointCompDesc = NULL;
    mEndpointObjStorage[1].EndpointDesc     = &mConfigDesc.EpBotOut;
    mEndpointObjStorage[1].EndpointCompDesc = NULL;
  } else {
    mEndpointObjStorage[0].EndpointDesc     = &mConfigDesc.EpBotIn;
    mEndpointObjStorage[0].EndpointCompDesc = NULL;
    mEndpointObjStorage[1].EndpointDesc     = &mConfigDesc.EpBotOut;
    mEndpointObjStorage[1].EndpointCompDesc = NULL;
    mEndpointObjStorage[2].EndpointDesc     = &mConfigDesc.EpCmd;
    mEndpointObjStorage[2].EndpointCompDesc = NULL;
    mEndpointObjStorage[3].EndpointDesc     = &mConfigDesc.EpStatus;
    mEndpointObjStorage[3].EndpointCompDesc = NULL;
    mEndpointObjStorage[4].EndpointDesc     = &mConfigDesc.EpDataIn;
    mEndpointObjStorage[4].EndpointCompDesc = NULL;
    mEndpointObjStorage[5].EndpointDesc     = &mConfigDesc.EpDataOut;
    mEndpointObjStorage[5].EndpointCompDesc = NULL;
  }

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
  /* 新的 SET_CONFIGURATION：清除上一轮主机的协议标记，之后主机若走 BOT
     会在 SetupCallback 里重新把 mBotClassSeen 置起来。 */
  mBotClassSeen = FALSE;
  mBotReset     = FALSE;
  mConfigured = TRUE;
  mConfigSeq++;
  return EFI_SUCCESS;
}

static EFI_STATUS
EFIAPI
BotSetupCallback (
  IN EFI_USB_DEVICE_REQUEST  *CtrlRequest,
  IN USB_DEVICE_IO_INFO      *IoInfo
  )
{
  mSetupCount++;
  mLastSetupType = CtrlRequest->RequestType;
  mLastSetupReq  = CtrlRequest->Request;
  mLastSetupVal  = CtrlRequest->Value;
  mLastSetupIdx  = CtrlRequest->Index;
  if ((CtrlRequest->RequestType & 0x60) == 0x20) { /* class */
    if (CtrlRequest->Request == USB_BOT_RESET_REQUEST) {
      mBotReset    = TRUE;
      mBotClassSeen = TRUE;
      IoInfo->Length = 0;
      return EFI_SUCCESS;
    }
    if (CtrlRequest->Request == USB_BOT_GETLUN_REQUEST &&
        (CtrlRequest->RequestType & USB_RT_TX_DIR_D_TO_H)) {
      mBotClassSeen = TRUE;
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
  UINT32 Ep  = XferInfo->EndpointNum;
  UINT32 Dir = XferInfo->EndpointDir ? 1 : 0;

  /* 只接受当前模式下会用到的端点，其它端点上残留的请求即使完成也忽略 */
  if (mXferMode == USB_XFER_MODE_BOT) {
    if (!((Ep == 1 && Dir == 1) || (Ep == 2 && Dir == 0))) {
      return EFI_SUCCESS;
    }
  } else if (mXferMode == USB_XFER_MODE_UAS) {
    if (!((Ep == 1 && Dir == 0) || (Ep == 2 && Dir == 1) ||
          (Ep == 3 && Dir == 1) || (Ep == 4 && Dir == 0))) {
      return EFI_SUCCESS;
    }
  }
  mXferLen  = XferInfo->Length;
  mXferDone = TRUE;
  return EFI_SUCCESS;
}

/* ---------------- bulk 传输辅助 ---------------- */

/* BOT 的 CBW/CSW 走 alt 0 的 0x02 OUT / 0x81 IN，UAS 的数据阶段走
   0x04 OUT / 0x83 IN，状态管道有独立的 0x82 IN。主数据方向由协议模式决定。 */
static USB_ENDPOINT_DESCRIPTOR *
ActiveDataInEp (
  VOID
  )
{
  return (mXferMode == USB_XFER_MODE_BOT) ? &mConfigDesc.EpBotIn : &mConfigDesc.EpDataIn;
}

static USB_ENDPOINT_DESCRIPTOR *
ActiveDataOutEp (
  VOID
  )
{
  return (mXferMode == USB_XFER_MODE_BOT) ? &mConfigDesc.EpBotOut : &mConfigDesc.EpDataOut;
}

/* 固件 UsbDeviceDxe 的 UsbDeviceRun() 在设备 Configured 后不再直接调 ISR，
   而是创建一个 20ms 的 TPL_NOTIFY 定时器跑 UsbdMonitorEvents()，Run 自身只
   睡 50us。这使每条 SCSI 命令都要等若干个 20ms 周期（实测约 0.3MB/s）。
   这里主动触发同一个通知函数：SignalEvent 入队后把 TPL 临时抬到 TPL_NOTIFY
   再恢复，edk2 的 RestoreTPL 会立刻派发队列里的通知，于是每个等待循环都能
   以 50us 粒度处理 XDCI 事件。布局取自本机固件反汇编：
   Signature +0x00, XdciMmioBarAddr +0x08, XdciHandle +0x10,
   XdciPollTimer +0x18, UsbDevModeProtocol +0x20（mUsb 即 context+0x20）。 */
#define XDCI_CTX_SIGNATURE  0x55534244U

static VOID
PumpXdciEvents (
  VOID
  )
{
  EFI_EVENT  PollEvent;
  EFI_TPL    OldTpl;

  if (mUsb == NULL) {
    return;
  }
  if (*(UINTN *)((UINT8 *)mUsb - 0x20) != XDCI_CTX_SIGNATURE) {
    return;
  }
  PollEvent = *(EFI_EVENT *)((UINT8 *)mUsb - sizeof (EFI_EVENT));
  if (PollEvent == NULL) {
    return;
  }
  if (EFI_ERROR (gBS->SignalEvent (PollEvent))) {
    return;
  }
  OldTpl = gBS->RaiseTPL (TPL_NOTIFY);
  gBS->RestoreTPL (OldTpl);
}

static UINT32
RunTick (
  VOID
  )
{
  UINT32 State = 0;

  ((USB_RUN3_FN)mUsb->Run) (mUsb, 1, &State);
  PumpXdciEvents ();
  return State;
}

static EFI_STATUS
QueueTxEp (
  IN USB_ENDPOINT_DESCRIPTOR  *Ep,
  IN UINT8   *Buf,
  IN UINT32  Len
  )
{
  USB_DEVICE_IO_REQ Req;
  EFI_STATUS        St;

  SetMem (&Req, sizeof (Req), 0);
  Req.EndpointInfo.EndpointDesc     = Ep;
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
QueueTx (
  IN UINT8   *Buf,
  IN UINT32  Len
  )
{
  return QueueTxEp (ActiveDataInEp (), Buf, Len);
}

static EFI_STATUS
QueueRxEp (
  IN USB_ENDPOINT_DESCRIPTOR  *Ep,
  IN UINT8   *Buf,
  IN UINT32  Len
  )
{
  USB_DEVICE_IO_REQ Req;
  EFI_STATUS        St;

  SetMem (&Req, sizeof (Req), 0);
  Req.EndpointInfo.EndpointDesc     = Ep;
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

static EFI_STATUS
QueueRx (
  IN UINT8   *Buf,
  IN UINT32  Len
  )
{
  return QueueRxEp (ActiveDataOutEp (), Buf, Len);
}

/* 等待当前 outstanding 传输完成；期间调用 Run 维持事件 timer。
   PollUs 是两次 Run 之间额外睡多少微秒。固件 UsbDeviceRun 每次只轮询 50us
   就返回，所以传 0 就是纯 50us 粒度的忙轮询，用于数据阶段和 CSW 这种紧耦合
   的等待；空闲等 CBW 时传 1000，省一点 CPU。 */
static BOOLEAN
WaitXferPoll (
  OUT UINT32  *ActualLen,
  IN  UINT32  PollUs
  )
{
  UINTN Tries    = 0;
  UINTN MaxTries = (PollUs == 0) ? 60000 : 5000;

  while (!mXferDone) {
    RunTick ();
    if (PollUs != 0) {
      gBS->Stall (PollUs);
    }
    if (++Tries > MaxTries) {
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
  WaitXferPoll (&Actual, 0);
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
    WaitXferPoll (&Actual, 0);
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
    WaitXferPoll (&Actual, 0);
    if (Actual != Bytes) {
      *Sent = TotalSent + Actual;
      return EFI_DEVICE_ERROR;
    }
    TotalSent += Bytes;
    mShareBytes += Bytes;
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
    WaitXferPoll (&Actual, 0);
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
      mShareBytes += WholeBytes;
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

/* 菜单层使用的退出请求与空闲计数（BOT 循环空闲时允许用电源键退出） */
static volatile BOOLEAN mExitRequest;
static volatile BOOLEAN mPendingExit;
static volatile UINT32  mIdleFrames;
static volatile UINT32  mShareOps;      /* 本次共享已处理的命令数 */
static volatile BOOLEAN mShareRefresh;  /* 定时器置位，主循环看到才绘制 */
static volatile UINT32  mSharePhase;    /* 转圈标记相位 */
static UINT64           mShareLastBytes;/* 上次刷新时的字节数，用来算带宽 */
static UINT32           mKeyPollTick;   /* 键盘轮询节流计数 */
static EFI_EVENT        mShareTimer;    /* 500ms 节拍，回调只置标志，不绘制 */
static VOID EFIAPI ShareTimerNotify (IN EFI_EVENT Event, IN VOID *Context);
static BOOLEAN CheckExitKey (VOID);
static VOID    SharingScreenTick (VOID);
static EFI_STATUS UasLoop (IN BOOLEAN HaveFirstCmd);

/* 共享主循环：按菜单选定的协议进入对应循环；主机重新枚举（比如 Linux 上
   拔下插到 Windows）后，固件会再次回调 ConfigCallback，mConfigured 被清掉
   再由新主机的 SET_CONFIGURATION 置起来——这里用它重新判断这次主机选哪套
   协议，让 UAS->BOT 的切换也能正常工作。 */
static EFI_STATUS
ShareLoop (
  VOID
  )
{
  USB_BOT_CBW  Cbw;
  USB_BOT_CSW  Csw;
  UINT32       CbwLen;
  UINT32       Residue;
  UINT8        Status;
  UINT32       SeenSeq;

  mIdleFrames = 0;
  mXferDone   = FALSE;
  /* 本轮会话（本次 SET_CONFIGURATION）的序号。
     每次主机重新枚举，ConfigCallback 会把 mConfigSeq 加一，循环里检测
     到序号变化就回到顶部重新判断协议。 */
  while (TRUE) {
    if (mShareMode == USB_SHARE_MODE_BOT) {
      mXferMode = USB_XFER_MODE_BOT;
    } else {
      /* UAS 菜单模式：先等新主机的配置完成（无超时，主机晚接也行）。 */
      mXferMode = USB_XFER_MODE_UAS;
      while (!mConfigured) {
        if (mExitRequest) {
          mExitRequest = FALSE;
          return EFI_SUCCESS;
        }
        if ((mKeyPollTick++ & 0x3F) == 0) {
          if (CheckExitKey ()) {
            mExitRequest = FALSE;
            return EFI_SUCCESS;
          }
        }
        RunTick ();
        SharingScreenTick ();
        gBS->Stall (1000);
        mIdleFrames++;
      }

      /* 配置完成后事件驱动：在 UAS Command 端点挂 RX 等第一条 Command IU，
         同时监听 EP0 的 BOT class 请求（Windows 的 usbstor 会发
         GET_MAX_LUN / BULK_ONLY_RESET）。谁先到就按谁走，无固定超时。 */
      if (mBotClassSeen) {
        mXferMode = USB_XFER_MODE_BOT;
        mIdleFrames = 0;
        mXferDone   = FALSE;
      } else {
        SetMem (mLowCbw, USB_BULK_MAX_PKT, 0);
        mXferDone = FALSE;
        while (QueueRxEp (&mConfigDesc.EpCmd, mLowCbw, USB_BULK_MAX_PKT) != EFI_SUCCESS) {
          if (mBotClassSeen) {
            mXferMode = USB_XFER_MODE_BOT;
            mIdleFrames = 0;
            break;
          }
          if (mExitRequest) {
            mExitRequest = FALSE;
            return EFI_SUCCESS;
          }
          if ((mKeyPollTick++ & 0x3F) == 0 && CheckExitKey ()) {
            mExitRequest = FALSE;
            return EFI_SUCCESS;
          }
          RunTick ();
          SharingScreenTick ();
          gBS->Stall (1000);
          mIdleFrames++;
        }
        if (mXferMode == USB_XFER_MODE_UAS) {
          for (;;) {
            if (mExitRequest) {
              mExitRequest = FALSE;
              return EFI_SUCCESS;
            }
            if ((mKeyPollTick++ & 0x3F) == 0 && CheckExitKey ()) {
              mExitRequest = FALSE;
              return EFI_SUCCESS;
            }
            if (mBotClassSeen) {
              mXferMode = USB_XFER_MODE_BOT;
              mIdleFrames = 0;
              mXferDone   = FALSE;
              break;
            }
            if (mXferDone) {
              /* 收到第一条 UAS Command IU，mLowCbw/mXferLen 保留给它处理 */
              mIdleFrames = 0;
              break;
            }
            RunTick ();
            SharingScreenTick ();
            gBS->Stall (1000);
            mIdleFrames++;
          }
          if (mXferMode == USB_XFER_MODE_UAS && mXferDone) {
            SeenSeq = mConfigSeq;
            if (UasLoop (TRUE) != EFI_ABORTED) {
              return EFI_SUCCESS;
            }
            /* UAS 循环发现主机重新枚举并改走 BOT：回到 ShareLoop 顶部重试 */
            continue;
          }
        }
      }
    }

    /* ---- BOT 模式主循环 ---- */
    SeenSeq = mConfigSeq;
  for (;;) {
    if (mConfigSeq != SeenSeq) {
      /* 主机重新枚举：回到顶部重新判断协议（Windows 走 BOT，Linux 走 UAS） */
      break;
    }
    if (mExitRequest) {
      mExitRequest = FALSE;
      return EFI_SUCCESS;
    }

    /* 空闲时允许用电源键（或 ESC/q）结束共享、返回菜单；
       键盘轮询有 MMIO 读，每 64 圈查一次，避免拖慢传输 */
    if ((mKeyPollTick++ & 0x3F) == 0) {
      if (CheckExitKey ()) {
        mExitRequest = TRUE;
        continue;
      }
    }

    SharingScreenTick ();

    if (!mConfigured) {
      RunTick ();
      gBS->Stall (2000);
      mIdleFrames++;
      continue;
    }
    if (mBotReset) {
      mBotReset = FALSE;
      DrainOut (0);
      ClearSense ();
    }

    /* 接收 CBW */
    if (QueueRxEp (&mConfigDesc.EpBotOut, mLowCbw, 512) != EFI_SUCCESS) {
      gBS->Stall (2000);
      mIdleFrames++;
      continue;
    }
    if (!WaitXferPoll (&CbwLen, 1000)) {
      /* WaitXfer 超时约 5 秒，说明主机没有发命令 */
      mIdleFrames += 500;
      continue;
    }
    mIdleFrames = 0;
    if (CbwLen < sizeof (USB_BOT_CBW)) {
      /* 短包/无效，忽略 */
      continue;
    }

    CopyMem (&Cbw, mLowCbw, sizeof (Cbw));
    if (Cbw.Signature != USB_BOT_CBW_SIGNATURE) {
      continue;
    }

    mShareOps++;
    mLastCmdOp  = Cbw.CmdBlock[0];
    mLastCmdTag = (UINT32)Cbw.Tag;
    Residue = 0;
    Status  = HandleCdb (&Cbw, &Residue);

    /* 发送 CSW */
    Csw.Signature = USB_BOT_CSW_SIGNATURE;
    Csw.Tag       = Cbw.Tag;
    Csw.DataResidue = Residue;
    Csw.CmdStatus = (Status == SCSI_STATUS_GOOD) ? 0 : 1;
    CopyMem (mLowCsw, &Csw, sizeof (Csw));
    if (QueueTxEp (&mConfigDesc.EpBotIn, mLowCsw, sizeof (Csw)) == EFI_SUCCESS) {
      WaitXferPoll (&CbwLen, 0);
    }
  }

  }  /* while (TRUE) */
}

/* ---------------- UAS 主循环 ---------------- */

/* 在 status 管道上发一个 IU 并等主机取走（bulk IN 短包完成） */
static BOOLEAN
UasSendIu (
  IN UINT8   *Buf,
  IN UINT32  Len
  )
{
  UINT32 Actual;

  if (QueueTxEp (&mConfigDesc.EpStatus, Buf, Len) != EFI_SUCCESS) {
    return FALSE;
  }
  return WaitXferPoll (&Actual, 0);
}

static VOID
UasSetTag (
  IN OUT UINT8  *Tag,
  IN     UINT16  Value
  )
{
  Tag[0] = (UINT8)(Value >> 8);
  Tag[1] = (UINT8)(Value & 0xFF);
}

/* USB2（非 streams）模式：先用 READ_READY / WRITE_READY 通知主机收发数据 */
static BOOLEAN
UasSendReady (
  IN UINT8   IuId,
  IN UINT16  Tag
  )
{
  UAS_IU_HEADER Iu;

  SetMem (&Iu, sizeof (Iu), 0);
  Iu.IuId = IuId;
  UasSetTag (Iu.Tag, Tag);
  return UasSendIu ((UINT8 *)&Iu, sizeof (Iu));
}

static BOOLEAN
UasSendResponse (
  IN UINT16  Tag,
  IN UINT8   Code
  )
{
  UAS_RESPONSE_IU Iu;

  SetMem (&Iu, sizeof (Iu), 0);
  Iu.IuId = UAS_IU_RESPONSE;
  UasSetTag (Iu.Tag, Tag);
  Iu.ResponseCode = Code;
  return UasSendIu ((UINT8 *)&Iu, sizeof (Iu));
}

/* Status IU：16 字节头；CHECK 时附带 18 字节标准 sense */
static BOOLEAN
UasSendStatus (
  IN UINT16  Tag,
  IN UINT8   Status
  )
{
  UAS_STATUS_IU Iu;
  UINT32        Len;

  SetMem (&Iu, sizeof (Iu), 0);
  Iu.IuId = UAS_IU_STATUS;
  UasSetTag (Iu.Tag, Tag);
  Iu.Status = Status;
  Len = 16;
  if (Status != SCSI_STATUS_GOOD && mSense.Valid) {
    Iu.Sense[0] = 0x70;
    Iu.Sense[2] = mSense.Key;
    Iu.Sense[7] = 0x0A;
    Iu.Sense[12] = mSense.Asc;
    Iu.Sense[13] = mSense.Ascq;
    PutBe16 (Iu.Len, 18);
    Len = 16 + 18;
  }
  return UasSendIu ((UINT8 *)&Iu, Len);
}

static UINT32
UasClampBytes (
  IN UINT64  Bytes
  )
{
  return (Bytes > 0xFFFFFFFFULL) ? 0xFFFFFFFFU : (UINT32)Bytes;
}

/* Command IU 没有数据长度和方向字段，按 CDB 推导后复用 HandleCdb */
static VOID
UasBuildCbw (
  IN  UAS_COMMAND_IU  *Iu,
  OUT USB_BOT_CBW     *Cbw,
  OUT BOOLEAN         *DirIn
  )
{
  UINT8   *Cdb   = Iu->Cdb;
  UINT8    Opc   = Cdb[0];
  BOOLEAN  In    = TRUE;
  UINT32   Bytes = 0;
  UINT64   Blocks;

  SetMem (Cbw, sizeof (*Cbw), 0);
  CopyMem (Cbw->CmdBlock, Cdb, sizeof (Cbw->CmdBlock));
  if ((Iu->Lun[0] | Iu->Lun[1] | Iu->Lun[2] | Iu->Lun[3] |
       Iu->Lun[4] | Iu->Lun[5] | Iu->Lun[6] | Iu->Lun[7]) != 0) {
    Cbw->Lun = 1; /* 只支持 LUN 0 */
  }

  switch (Opc) {
  case SCSI_INQUIRY:
    Bytes = ((UINT32)Cdb[3] << 8) | Cdb[4];
    break;
  case SCSI_REQUEST_SENSE:
    Bytes = Cdb[4];
    break;
  case SCSI_READ_CAPACITY_10:
    Bytes = 8;
    break;
  case SCSI_READ_CAPACITY_16:
    Bytes = 32;
    break;
  case SCSI_READ_FORMAT_CAPACITIES:
    Bytes = ((UINT32)Cdb[7] << 8) | Cdb[8];
    break;
  case SCSI_MODE_SENSE_6:
    Bytes = Cdb[4];
    break;
  case SCSI_MODE_SENSE_10:
    Bytes = ((UINT32)Cdb[7] << 8) | Cdb[8];
    break;
  case SCSI_REPORT_LUNS:
    Bytes = ((UINT32)Cdb[6] << 24) | ((UINT32)Cdb[7] << 16) |
            ((UINT32)Cdb[8] << 8) | Cdb[9];
    break;
  case SCSI_READ_10:
  case SCSI_WRITE_10:
    In     = (Opc == SCSI_READ_10);
    Blocks = ((UINT32)Cdb[7] << 8) | Cdb[8];
    Bytes  = UasClampBytes (Blocks * mBlockSize);
    break;
  case SCSI_READ_16:
  case SCSI_WRITE_16:
    In     = (Opc == SCSI_READ_16);
    Blocks = GetBe32 (Cdb + 10);
    Bytes  = UasClampBytes (Blocks * mBlockSize);
    break;
  default:
    break;
  }

  Cbw->DataTransferLength = Bytes;
  Cbw->Flags              = In ? 0x80 : 0x00;
  *DirIn                  = In;
}

static EFI_STATUS
UasLoop (
  IN BOOLEAN  HaveFirstCmd
  )
{
  UAS_COMMAND_IU *Iu  = (UAS_COMMAND_IU *)mLowCbw;
  UAS_IU_HEADER  *Hdr = (UAS_IU_HEADER *)mLowCbw;
  USB_BOT_CBW     Cbw;
  UINT32          CmdLen;
  UINT32          Residue;
  UINT8           Status;
  UINT16          Tag;
  BOOLEAN         DirIn;
  UINTN           Tries;
  BOOLEAN         Pending;
  UINT32          StartSeq;

  /* 探测阶段已经把第一条 Command IU 收进 mLowCbw 并置了 mXferDone */
  Pending = HaveFirstCmd;
  StartSeq = mConfigSeq;

  for (;;) {
    if (mExitRequest) {
      mExitRequest = FALSE;
      return EFI_SUCCESS;
    }

    if ((mKeyPollTick++ & 0x3F) == 0) {
      if (CheckExitKey ()) {
        mExitRequest = TRUE;
        continue;
      }
    }

    SharingScreenTick ();

    if (!mConfigured) {
      RunTick ();
      gBS->Stall (2000);
      mIdleFrames++;
      continue;
    }
    /* 主机换到另一台机器后重新枚举：重新 SET_CONFIGURATION 会让序号变化，
       此时按新主机的协议重新判断（Linux->Windows 时必须切回 BOT）。 */
    if (mConfigSeq != StartSeq) {
      /* ConfigCallback 已经清掉 mBotClassSeen 并加了序号；
         交回 ShareLoop 顶部按新主机的行为重新判断协议。 */
      mXferDone = FALSE;
      return EFI_ABORTED;
    }

    if (Pending) {
      Pending = FALSE;
    } else {
      /* 接收一条 Command IU（bulk OUT，短包结束） */
      SetMem (mLowCbw, USB_BULK_MAX_PKT, 0);
      if (QueueRxEp (&mConfigDesc.EpCmd, mLowCbw, USB_BULK_MAX_PKT) != EFI_SUCCESS) {
        gBS->Stall (2000);
        mIdleFrames++;
        continue;
      }
      /* 不能一次阻塞 5 秒等命令：ButtonArrayControl 的长按检测和退出键
         都依赖主循环持续调用 ReadKeyStroke，这里每 ~16ms 查一次键。 */
      Tries = 0;
      for (;;) {
        if (mXferDone) {
          break;
        }
        if (mConfigSeq != StartSeq) {
          break;
        }
        RunTick ();
        gBS->Stall (1000);
        if (((++Tries) & 0x0F) == 0) {
          if (CheckExitKey ()) {
            mExitRequest = TRUE;
          }
        }
        if (mExitRequest || Tries > 5000) {
          break;
        }
      }
      if (mExitRequest) {
        mXferDone = FALSE;
        continue;
      }
      if (mConfigSeq != StartSeq) {
        mXferDone = FALSE;
        return EFI_ABORTED;
      }
      if (!mXferDone) {
        mXferDone = FALSE;
        mIdleFrames += 500;
        continue;
      }
    }
    CmdLen = mXferLen;
    mXferDone = FALSE;
    mIdleFrames = 0;
    if (CmdLen < sizeof (UAS_IU_HEADER)) {
      continue;
    }

    Tag = (UINT16)((Hdr->Tag[0] << 8) | Hdr->Tag[1]);

    if (Hdr->IuId == UAS_IU_COMMAND && CmdLen >= sizeof (UAS_COMMAND_IU)) {
      mShareOps++;
      mLastCmdOp  = Iu->Cdb[0];
      mLastCmdTag = Tag;
      UasBuildCbw (Iu, &Cbw, &DirIn);
      if (Cbw.DataTransferLength > 0) {
        if (!UasSendReady (DirIn ? UAS_IU_READ_READY : UAS_IU_WRITE_READY, Tag)) {
          continue;
        }
      }
      Residue = 0;
      Status  = HandleCdb (&Cbw, &Residue);
      UasSendStatus (Tag, Status);
      continue;
    }

    if (Hdr->IuId == UAS_IU_TASK_MGMT) {
      UasSendResponse (Tag, UAS_RC_TMF_FAILED);
      continue;
    }

    UasSendResponse (Tag, UAS_RC_INVALID_INFO_UNIT);
  }

  return EFI_SUCCESS;
}

/* ==================== 字符 UI 菜单 ==================== */

#define UI_FRAME_MS            50
#define UI_REFRESH_FRAMES      10
#define UI_AUTO_START_SECONDS  5
#define UI_AUTO_START_FRAMES   (UI_AUTO_START_SECONDS * 1000 / UI_FRAME_MS)
#define UI_MAX_DISKS           16
#define UI_LINE_CHARS          128
#define UI_IDLE_EXIT_FRAMES    500

#define UI_TEXT_COLOR          EFI_TEXT_ATTR (EFI_LIGHTGRAY, EFI_BLACK)
#define UI_HILITE_COLOR        EFI_TEXT_ATTR (EFI_BLACK, EFI_LIGHTGRAY)
#define UI_TITLE_COLOR         EFI_TEXT_ATTR (EFI_WHITE, EFI_BLACK)
#define UI_WARN_COLOR          EFI_TEXT_ATTR (EFI_YELLOW, EFI_BLACK)

/* 真机是 7.9 寸 2048x1536 屏：8x16 点阵按 2 倍放大 = 16x32 字符格（200%），
   菜单内容固定 60 列宽并在屏幕上居中，在 80x25 文本模式下布局保持不变。 */
#define UI_FONT_W              8
#define UI_FONT_H              16
#define UI_SCALE               2
#define UI_CONTENT_COLS        60
#define UI_MAIN_ROWS           15

#include "Font8x16.h"

static EFI_GRAPHICS_OUTPUT_PROTOCOL    *mGop;
static EFI_GRAPHICS_OUTPUT_BLT_PIXEL   *mBack;
static UINTN                           mGopWidth;
static UINTN                           mGopHeight;
static UINTN                           mCellW;
static UINTN                           mCellH;
static UINTN                           mUiLeft;
static UINTN                           mUiTop;
static UINTN                           mUiWidth;

/* VGA 16 色调色板，下标即 EFI_TEXT_ATTR 里的颜色编号 */
static const UINT32 mUiPalette[16] = {
  0x000000, 0x0000AA, 0x00AA00, 0x00AAAA,
  0xAA0000, 0xAA00AA, 0xAA5500, 0xAAAAAA,
  0x555555, 0x5555FF, 0x55FF55, 0x55FFFF,
  0xFF5555, 0xFF55FF, 0xFFFF55, 0xFFFFFF
};

typedef enum {
  MENU_ACT_START = 0,
  MENU_ACT_DISK,
  MENU_ACT_MODE,
  MENU_ACT_REBOOT,
  MENU_ACT_POWEROFF,
  MENU_ACT_COUNT
} MENU_ACTION;

typedef struct {
  EFI_HANDLE             Handle;
  EFI_BLOCK_IO_PROTOCOL  *Bio;
  UINT64                 SizeBytes;
  UINT32                 BlockSize;
  BOOLEAN                ReadOnly;
  BOOLEAN                Removable;
} DISK_ENTRY;

typedef struct {
  BOOLEAN TempValid;
  INT32   TempC;
  BOOLEAN BatValid;
  UINT8   BatPercent;
  BOOLEAN BatCapacityReadable;
  UINT16  BatVoltageMv;
  BOOLEAN ChargerPresent;
} SYSTEM_STATUS;

static DISK_ENTRY                mDisks[UI_MAX_DISKS];
static UINTN                     mDiskCount;
static UINTN                     mDiskChoice;   /* 0 = 自动，N = 第 N 块（从 1 起） */
static SYSTEM_STATUS             mStatus;
static CHARGING_APPLET_PROTOCOL  *mCharging;
static UINTN                     mCols;
static UINTN                     mRows;
static BOOLEAN                   mUsbBound;
static BOOLEAN                   mBuffersReady;
static BOOLEAN                   mAutoStartDisabled;
static UINTN                     mShareDiskIndex;
static BOOLEAN                   mShareScreenUp;
static UINT32                    mShareTick;

static VOID
FlushInput (
  VOID
  )
{
  EFI_INPUT_KEY Key;

  if (gST->ConIn == NULL) {
    return;
  }
  gST->ConIn->Reset (gST->ConIn, FALSE);
  while (gST->ConIn->ReadKeyStroke (gST->ConIn, &Key) == EFI_SUCCESS) {
  }
}

static BOOLEAN
ReadUiKey (
  OUT EFI_INPUT_KEY  *Key
  )
{
  if (gST->ConIn == NULL) {
    return FALSE;
  }
  return (BOOLEAN)(gST->ConIn->ReadKeyStroke (gST->ConIn, Key) == EFI_SUCCESS);
}

static BOOLEAN
IsUpKey (
  IN EFI_INPUT_KEY  *Key
  )
{
  return (BOOLEAN)(Key->ScanCode == SCAN_UP ||
                   Key->UnicodeChar == L'w' || Key->UnicodeChar == L'W');
}

static BOOLEAN
IsDownKey (
  IN EFI_INPUT_KEY  *Key
  )
{
  return (BOOLEAN)(Key->ScanCode == SCAN_DOWN ||
                   Key->UnicodeChar == L's' || Key->UnicodeChar == L'S');
}

static BOOLEAN
IsConfirmKey (
  IN EFI_INPUT_KEY  *Key
  )
{
  return (BOOLEAN)(Key->UnicodeChar == CHAR_CARRIAGE_RETURN ||
                   Key->UnicodeChar == L'\n' ||
                   Key->ScanCode == 0x000D);
}

/*
 * BOT 运行期间怎么返回菜单：
 * ButtonArrayControl 自己会把"长按音量上"映射成 SCAN_ESC、"长按音量下"
 * 映射成 0x0D（与电源键同码），所以这里不用自己识别按住时长。
 * - ESC（长按音量上）随时可退；
 * - 0x0D（长按音量下 / 电源键）只在主机这一帧没在传输时退，避免把
 *   正在进行的读写掐断。
 */
static BOOLEAN
CheckExitKey (
  VOID
  )
{
  EFI_INPUT_KEY Key;

  if (!ReadUiKey (&Key)) {
    return (BOOLEAN)(mPendingExit && mIdleFrames > 0);
  }
  if (Key.ScanCode == SCAN_ESC ||
      Key.UnicodeChar == L'q' || Key.UnicodeChar == L'Q') {
    return TRUE;
  }
  if (IsConfirmKey (&Key)) {
    /* 传输中按下的退出请求先记下，等这一轮传输结束再执行 */
    mPendingExit = TRUE;
  }
  if (mPendingExit && mIdleFrames > 0) {
    return TRUE;
  }
  return FALSE;
}

static VOID
UiFillRect (
  IN UINTN   X,
  IN UINTN   Y,
  IN UINTN   W,
  IN UINTN   H,
  IN UINT32  Rgb
  )
{
  UINTN  Row;
  UINTN  Col;

  if (X >= mGopWidth || Y >= mGopHeight) {
    return;
  }
  if (X + W > mGopWidth) {
    W = mGopWidth - X;
  }
  if (Y + H > mGopHeight) {
    H = mGopHeight - Y;
  }
  for (Row = 0; Row < H; Row++) {
    EFI_GRAPHICS_OUTPUT_BLT_PIXEL *P = &mBack[(Y + Row) * mGopWidth + X];
    for (Col = 0; Col < W; Col++) {
      P[Col].Red      = (UINT8)(Rgb >> 16);
      P[Col].Green    = (UINT8)(Rgb >> 8);
      P[Col].Blue     = (UINT8)Rgb;
      P[Col].Reserved = 0;
    }
  }
}

static VOID
UiBlit (
  IN UINTN  X,
  IN UINTN  Y,
  IN UINTN  W,
  IN UINTN  H
  )
{
  mGop->Blt (mGop, mBack, EfiBltBufferToVideo, X, Y, X, Y, W, H,
             mGopWidth * sizeof (EFI_GRAPHICS_OUTPUT_BLT_PIXEL));
}

static VOID
UiDrawChar (
  IN UINTN   X,
  IN UINTN   Y,
  IN CHAR16  Ch,
  IN UINT32  Fg
  )
{
  CONST UINT8  *Glyph;
  UINTN        Row;
  UINTN        Col;
  UINTN        ScaleX;
  UINTN        ScaleY;

  if (Ch < 0x20 || Ch > 0x7E) {
    Ch = L'?';
  }
  Glyph  = mFont8x16[Ch - 0x20];
  ScaleX = mCellW / UI_FONT_W;
  ScaleY = mCellH / UI_FONT_H;
  for (Row = 0; Row < UI_FONT_H; Row++) {
    UINT8 Bits = Glyph[Row];
    for (Col = 0; Col < UI_FONT_W; Col++) {
      if ((Bits & (UINT8)(0x80U >> Col)) != 0) {
        UiFillRect (X + Col * ScaleX, Y + Row * ScaleY, ScaleX, ScaleY, Fg);
      }
    }
  }
}

/* 图形模式下自绘：8x16 点阵按 200% 放大，内容水平居中 */
static BOOLEAN
UiGopInit (
  VOID
  )
{
  EFI_STATUS  Status;
  UINTN       Scale;
  UINTN       Cols  = 0;
  UINTN       Rows  = 0;

  Status = gBS->LocateProtocol (&gEfiGraphicsOutputProtocolGuid, NULL,
                                (VOID **)&mGop);
  if (EFI_ERROR (Status) || mGop == NULL || mGop->Mode == NULL) {
    mGop = NULL;
    return FALSE;
  }
  mGopWidth  = mGop->Mode->Info->HorizontalResolution;
  mGopHeight = mGop->Mode->Info->VerticalResolution;

  //
  // 重新设置一次当前模式，让硬件视频状态与 GOP 报告保持一致：
  // GRUB gfxterm 切换分辨率后，GOP 可能仍报 1280x800 而硬件实际是
  // 800x600，直接按报告尺寸 Blt 会花屏。
  //
  if (!EFI_ERROR (mGop->SetMode (mGop, mGop->Mode->Mode))) {
    mGopWidth  = mGop->Mode->Info->HorizontalResolution;
    mGopHeight = mGop->Mode->Info->VerticalResolution;
  }

  //
  // 若当前模式放不下界面（固件默认模式过小），
  // 在固件支持的模式里挑一个最大的合规模式切过去。
  //
  if (mGopWidth < (UI_CONTENT_COLS + 4) * UI_FONT_W ||
      mGopHeight < (UI_MAIN_ROWS + 2) * UI_FONT_H) {
    UINT32                               Mode;
    UINT32                               MaxMode;
    UINTN                                Size;
    UINTN                                Best       = 0;
    UINT32                               BestPixels = 0;
    EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *Info;

    MaxMode = mGop->Mode->MaxMode;
    for (Mode = 0; Mode < MaxMode; Mode++) {
      if (EFI_ERROR (mGop->QueryMode (mGop, Mode, &Size, &Info))) {
        continue;
      }
      if (Info->HorizontalResolution < (UI_CONTENT_COLS + 4) * UI_FONT_W ||
          Info->VerticalResolution < (UI_MAIN_ROWS + 2) * UI_FONT_H) {
        continue;
      }
      if ((UINT32)Info->HorizontalResolution * Info->VerticalResolution <=
          BestPixels) {
        continue;
      }
      Best       = Mode;
      BestPixels = (UINT32)Info->HorizontalResolution *
                   Info->VerticalResolution;
    }
    if (BestPixels != 0 && Best != mGop->Mode->Mode) {
      if (!EFI_ERROR (mGop->SetMode (mGop, (UINT32)Best))) {
        mGopWidth  = mGop->Mode->Info->HorizontalResolution;
        mGopHeight = mGop->Mode->Info->VerticalResolution;
      }
    }
  }

  for (Scale = UI_SCALE; Scale >= 1; Scale--) {
    mCellW = UI_FONT_W * Scale;
    mCellH = UI_FONT_H * Scale;
    Cols   = mGopWidth / mCellW;
    Rows   = mGopHeight / mCellH;
    if (Cols >= UI_CONTENT_COLS + 4 && Rows >= UI_MAIN_ROWS + 2) {
      break;
    }
  }
  if (Cols < UI_CONTENT_COLS + 4) {
    mGop = NULL;
    return FALSE;
  }

  mBack = AllocatePool (mGopWidth * mGopHeight *
                        sizeof (EFI_GRAPHICS_OUTPUT_BLT_PIXEL));
  if (mBack == NULL) {
    mGop = NULL;
    return FALSE;
  }

  mCols    = Cols;
  mRows    = Rows;
  mUiWidth = UI_CONTENT_COLS * mCellW;
  if (mUiWidth > mGopWidth) {
    mUiWidth = (mGopWidth / mCellW) * mCellW;
  }
  mUiLeft = ((mGopWidth - mUiWidth) / 2 / 8) * 8;
  mUiTop  = (Rows > UI_MAIN_ROWS) ? (Rows - UI_MAIN_ROWS) / 2 : 0;

  UiFillRect (0, 0, mGopWidth, mGopHeight, mUiPalette[0]);
  UiBlit (0, 0, mGopWidth, mGopHeight);
  return TRUE;
}

static VOID
UiClear (
  VOID
  )
{
  if (mGop != NULL) {
    UiFillRect (0, 0, mGopWidth, mGopHeight, mUiPalette[0]);
    UiBlit (0, 0, mGopWidth, mGopHeight);
    return;
  }
  if (gST->ConOut != NULL) {
    gST->ConOut->ClearScreen (gST->ConOut);
  }
}

static VOID
UiInit (
  VOID
  )
{
  mCols = 80;
  mRows = 25;
  if (UiGopInit ()) {
    return;
  }
  if (gST->ConOut == NULL) {
    return;
  }
  gST->ConOut->SetAttribute (gST->ConOut, UI_TEXT_COLOR);
  gST->ConOut->ClearScreen (gST->ConOut);
  if (gST->ConOut->Mode != NULL) {
    if (EFI_ERROR (gST->ConOut->QueryMode (gST->ConOut,
                                           gST->ConOut->Mode->Mode,
                                           &mCols, &mRows))) {
      mCols = 80;
      mRows = 25;
    }
  }
}

static VOID
UiPutColor (
  IN UINTN         Row,
  IN CONST CHAR16  *Text,
  IN UINTN         Attr
  )
{
  CHAR16  Pad[33];
  UINTN   Len;
  UINTN   i;

  if (mGop != NULL) {
    UINTN   X;
    UINTN   Y;
    UINT32  Fg;
    UINT32  Bg;

    if (Row >= mRows) {
      return;
    }
    Fg = mUiPalette[Attr & 0x0F];
    Bg = mUiPalette[(Attr >> 4) & 0x0F];
    Y  = (mUiTop + Row) * mCellH;
    UiFillRect (mUiLeft, Y, mUiWidth, mCellH, Bg);
    Len = StrLen (Text);
    X   = mUiLeft;
    for (i = 0; i < Len; i++) {
      if ((i + 1) * mCellW > mUiWidth) {
        break;
      }
      UiDrawChar (X, Y, Text[i], Fg);
      X += mCellW;
    }
    UiBlit (mUiLeft, Y, mUiWidth, mCellH);
    return;
  }

  if (gST->ConOut == NULL || Row >= mRows) {
    return;
  }
  gST->ConOut->SetAttribute (gST->ConOut, Attr);
  gST->ConOut->SetCursorPosition (gST->ConOut, 0, Row);
  gST->ConOut->OutputString (gST->ConOut, (CHAR16 *)Text);

  Len = StrLen (Text);
  for (i = 0; i < 32; i++) {
    Pad[i] = L' ';
  }
  Pad[32] = L'\0';
  while (Len < mCols) {
    UINTN Chunk = mCols - Len;
    if (Chunk > 32) {
      Chunk = 32;
    }
    Pad[Chunk] = L'\0';
    gST->ConOut->OutputString (gST->ConOut, Pad);
    Pad[Chunk] = L' ';
    Len += Chunk;
  }
  gST->ConOut->SetAttribute (gST->ConOut, UI_TEXT_COLOR);
}

static VOID
UiPut (
  IN UINTN         Row,
  IN CONST CHAR16  *Text
  )
{
  UiPutColor (Row, Text, UI_TEXT_COLOR);
}

static VOID
FormatSize (
  IN  UINT64  Bytes,
  OUT CHAR16  *Buf,
  IN  UINTN   Chars
  )
{
  UINT64 Mb = Bytes / (1024ULL * 1024ULL);

  if (Mb >= 1024) {
    UINT64 Gb10 = (Bytes * 10) / (1024ULL * 1024ULL * 1024ULL);
    UnicodeSPrint (Buf, Chars * sizeof (CHAR16), L"%ld.%ld GB",
                   (INT64)(Gb10 / 10), (INT64)(Gb10 % 10));
  } else if (Mb > 0) {
    UnicodeSPrint (Buf, Chars * sizeof (CHAR16), L"%ld MB", (INT64)Mb);
  } else {
    UnicodeSPrint (Buf, Chars * sizeof (CHAR16), L"%ld KB",
                   (INT64)(Bytes / 1024));
  }
}

static VOID
EnumerateDisks (
  VOID
  )
{
  EFI_HANDLE  *Handles = NULL;
  UINTN       Count    = 0;
  UINTN       i;

  mDiskCount = 0;
  if (EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid,
                                          NULL, &Count, &Handles))) {
    return;
  }
  for (i = 0; i < Count && mDiskCount < UI_MAX_DISKS; i++) {
    EFI_BLOCK_IO_PROTOCOL *Bio = NULL;

    if (EFI_ERROR (gBS->OpenProtocol (Handles[i], &gEfiBlockIoProtocolGuid,
                                      (VOID **)&Bio, gImageHandle, NULL,
                                      EFI_OPEN_PROTOCOL_GET_PROTOCOL))) {
      continue;
    }
    if (Bio == NULL || Bio->Media == NULL) {
      continue;
    }
    if (!Bio->Media->MediaPresent || Bio->Media->LogicalPartition ||
        Bio->Media->BlockSize == 0) {
      continue;
    }
    mDisks[mDiskCount].Handle    = Handles[i];
    mDisks[mDiskCount].Bio       = Bio;
    mDisks[mDiskCount].SizeBytes = (Bio->Media->LastBlock + 1) *
                                   (UINT64)Bio->Media->BlockSize;
    mDisks[mDiskCount].BlockSize = Bio->Media->BlockSize;
    mDisks[mDiskCount].ReadOnly  = Bio->Media->ReadOnly;
    mDisks[mDiskCount].Removable = Bio->Media->RemovableMedia;
    mDiskCount++;
  }
  if (Handles != NULL) {
    gBS->FreePool (Handles);
  }
}

/*
 * 自动目标按枚举顺序取第一块内置盘。真机上 eMMC 总是最先被枚举到，
 * 排在后面的可移动盘（U 盘、USB 固态）不参与自动选择；如果一块内置盘
 * 都没枚举到，才退而取第一块。
 */
static UINTN
AutoDiskIndex (
  VOID
  )
{
  UINTN i;

  for (i = 0; i < mDiskCount; i++) {
    if (!mDisks[i].Removable) {
      return i;
    }
  }
  return 0;
}

/* ---------------- 电量计：LPSS I2C1 (0x92235000) 上的 bq27520 @0x55 ----------------
 * 寄存器映射取自小米原厂 drivers/power/bq27520_battery.c：
 *   0x06 TEMP(0.1K) 0x08 VOLT(mV) 0x0A FLAGS 0x10 RC 0x12 FCC
 *   0x14 CURRENT(s16, 正=充电) 0x16 TTE 0x1E CYCLECNT
 *   0x20 RSOC(%) 0x2C OPSTATUS 0x2E DESIGNCAP
 * 控制器时序按 S5Charging 固件的 DW I2C 初始化序列。
 */
#define GAUGE_I2C_BASE  ((UINTN)0x92235000)
#define GAUGE_I2C_ADDR  0x55

static UINT32
GaugeRd (
  IN UINT32  Off
  )
{
  return *(volatile UINT32 *)(GAUGE_I2C_BASE + Off);
}

static VOID
GaugeWr (
  IN UINT32  Off,
  IN UINT32  Val
  )
{
  *(volatile UINT32 *)(GAUGE_I2C_BASE + Off) = Val;
}

/* 复位并使能控制器，TAR 设为电量计地址 */
static EFI_STATUS
GaugeReset (
  VOID
  )
{
  UINT32 i;

  GaugeWr (0x6c, 0);
  for (i = 0; i < 200; i++) {
    if ((GaugeRd (0x9c) & 0x01) == 0) {
      break;
    }
    gBS->Stall (10);
  }
  for (i = 0; (i < 16) && ((GaugeRd (0x70) & 0x08) != 0); i++) {
    (VOID)GaugeRd (0x10);
  }
  (VOID)GaugeRd (0x54);
  (VOID)GaugeRd (0x5c);
  (VOID)GaugeRd (0x60);
  (VOID)GaugeRd (0x64);
  GaugeWr (0x14, 0x28f);
  GaugeWr (0x18, 0x2ba);
  GaugeWr (0x1c, 0x71);
  GaugeWr (0x20, 0xce);
  GaugeWr (0x7c, 6);
  GaugeWr (0x94, 6);
  GaugeWr (0x30, 0);
  GaugeWr (0x04, GAUGE_I2C_ADDR);
  GaugeWr (0x38, 0);
  GaugeWr (0x3c, 0);
  GaugeWr (0x00, 0x65);
  GaugeWr (0x6c, 1);
  for (i = 0; i < 200; i++) {
    if ((GaugeRd (0x9c) & 0x01) != 0) {
      return EFI_SUCCESS;
    }
    gBS->Stall (10);
  }
  return EFI_DEVICE_ERROR;
}

/* 读一个标准命令（2 字节小端）：先 RESTART 写命令码，再连续读两字节 */
static EFI_STATUS
GaugeRead2 (
  IN  UINT8   Reg,
  OUT UINT16  *Val
  )
{
  UINT32 i;
  UINT8  B0;
  UINT8  B1;

  *Val = 0;
  i    = 0;
  for (; (i < 16) && ((GaugeRd (0x70) & 0x08) != 0); i++) {
    (VOID)GaugeRd (0x10);
  }
  (VOID)GaugeRd (0x54);
  if ((GaugeRd (0x70) & 0x02) == 0) {
    return EFI_NOT_READY;
  }
  GaugeWr (0x10, 0x400 | Reg);
  GaugeWr (0x10, 0x100);
  GaugeWr (0x10, 0x300);
  for (i = 0; i < 2000; i++) {
    if ((GaugeRd (0x34) & 0x40) != 0) {
      (VOID)GaugeRd (0x80);
      (VOID)GaugeRd (0x54);
      return EFI_DEVICE_ERROR;
    }
    if ((GaugeRd (0x78) >= 2) && (GaugeRd (0x74) == 0)) {
      B0   = (UINT8)GaugeRd (0x10);
      B1   = (UINT8)GaugeRd (0x10);
      *Val = (UINT16)B0 | ((UINT16)B1 << 8);
      return EFI_SUCCESS;
    }
    gBS->Stall (10);
  }
  return EFI_TIMEOUT;
}

/* CPU 温度：Cherry Trail 走 CPUID.06H DTS + MSR 0x19C，TjMax 按 coretemp 表取 90C */
static VOID
ReadSystemStatus (
  VOID
  )
{
  UINT32 Eax;
  UINT32 Ebx;
  UINT32 Ecx;
  UINT32 Edx;

  SetMem (&mStatus, sizeof (mStatus), 0);

  AsmCpuid (0x6, &Eax, &Ebx, &Ecx, &Edx);
  if ((Eax & BIT0) != 0) {
    UINT64 Msr     = AsmReadMsr64 (0x19C);
    UINT32 Readout = (UINT32)((Msr >> 16) & 0x7F);
    mStatus.TempC    = 90 - (INT32)Readout;
    mStatus.TempValid = TRUE;
  }

  if (!EFI_ERROR (GaugeReset ())) {
    UINT16 V;

    if (!EFI_ERROR (GaugeRead2 (0x20, &V)) && (V <= 100)) {
      mStatus.BatValid            = TRUE;
      mStatus.BatCapacityReadable = TRUE;
      mStatus.BatPercent          = (UINT8)V;
    }
    if (!EFI_ERROR (GaugeRead2 (0x08, &V))) {
      mStatus.BatVoltageMv = V;
    }
    if (!EFI_ERROR (GaugeRead2 (0x0a, &V)) && ((V & BIT0) == 0)) {
      UINT16 Cur;

      if (!EFI_ERROR (GaugeRead2 (0x14, &Cur)) && ((INT16)Cur > 50)) {
        mStatus.ChargerPresent = TRUE;
      }
    }
  }

  if (!mStatus.BatValid && (mCharging != NULL)) {
    BATTERY_INFO      Info;
    BOOLEAN           Present     = FALSE;
    BOOLEAN           Valid       = FALSE;
    BOOLEAN           CapReadable = FALSE;
    BATTERY_VOLTAGE   Volt        = 0;
    BATTERY_CAPACITY  Cap         = 0;
    CHARGER_TYPE      Type        = ChargerUndefined;

    SetMem (&Info, sizeof (Info), 0);
    if (!EFI_ERROR (mCharging->GetBatteryInfo (mCharging, &Info, &Present,
                                               &Valid, &CapReadable,
                                               &Volt, &Cap))) {
      if (Present) {
        mStatus.BatValid           = TRUE;
        mStatus.BatCapacityReadable = CapReadable;
        mStatus.BatPercent         = (UINT8)Cap;
        mStatus.BatVoltageMv       = (UINT16)Volt;
      }
    }
    if (!EFI_ERROR (mCharging->GetChargerType (mCharging, &Type))) {
      mStatus.ChargerPresent = (BOOLEAN)(Type != ChargerUndefined);
    }
  }
}

static VOID
RenderStatusLine (
  IN UINTN  Row
  )
{
  CHAR16 Line[UI_LINE_CHARS];
  CHAR16 Temp[64];

  if (mStatus.TempValid) {
    UnicodeSPrint (Temp, sizeof (Temp), L"CPU %d C", mStatus.TempC);
  } else {
    UnicodeSPrint (Temp, sizeof (Temp), L"CPU -- C");
  }

  if (mStatus.BatValid) {
    if (mStatus.BatCapacityReadable) {
      UnicodeSPrint (Line, sizeof (Line), L"  %s    Battery %d%%  %dmV%s",
                     Temp, (INT32)mStatus.BatPercent,
                     (INT32)mStatus.BatVoltageMv,
                     mStatus.ChargerPresent ? L"  CHG" : L"");
    } else {
      UnicodeSPrint (Line, sizeof (Line), L"  %s    Battery --   %dmV%s",
                     Temp, (INT32)mStatus.BatVoltageMv,
                     mStatus.ChargerPresent ? L"  CHG" : L"");
    }
  } else {
    UnicodeSPrint (Line, sizeof (Line), L"  %s    Battery --", Temp);
  }

  UiPutColor (Row, Line, UI_TITLE_COLOR);
}

static VOID
RenderMainMenu (
  IN UINTN  Sel,
  IN UINTN  SecondsLeft
  )
{
  CHAR16  Line[UI_LINE_CHARS];
  CHAR16  Size[32];
  UINTN   i;
  UINTN   Row;

  UiPut (0, L"");
  UiPutColor (1, L"  MiPad2 USB Mass Storage", UI_TITLE_COLOR);
  UiPut (2, L"  =========================================================");
  RenderStatusLine (3);
  UiPut (4, L"  =========================================================");
  UiPut (5, L"");

  for (i = 0; i < MENU_ACT_COUNT; i++) {
    UINTN Attr = (i == Sel) ? UI_HILITE_COLOR : UI_TEXT_COLOR;
    CONST CHAR16 *Mark = (i == Sel) ? L">" : L" ";

    switch (i) {
    case MENU_ACT_START:
      UnicodeSPrint (Line, sizeof (Line), L"  %s Start USB sharing", Mark);
      break;
    case MENU_ACT_DISK:
      if (mDiskChoice == 0) {
        if (mDiskCount > 0) {
          UINTN Auto = AutoDiskIndex ();
          FormatSize (mDisks[Auto].SizeBytes, Size, 32);
          UnicodeSPrint (Line, sizeof (Line),
                         L"  %s Target disk: Auto (%s)", Mark, Size);
        } else {
          UnicodeSPrint (Line, sizeof (Line),
                         L"  %s Target disk: Auto (no disk)", Mark);
        }
      } else if (mDiskChoice <= mDiskCount) {
        UINTN Idx = mDiskChoice - 1;
        FormatSize (mDisks[Idx].SizeBytes, Size, 32);
        UnicodeSPrint (Line, sizeof (Line), L"  %s Target disk: #%d %s%s%s",
                       Mark, (INT32)(Idx + 1), Size,
                       mDisks[Idx].ReadOnly ? L" RO" : L"",
                       mDisks[Idx].Removable ? L" [removable]" : L"");
      } else {
        mDiskChoice = 0;
        UnicodeSPrint (Line, sizeof (Line),
                       L"  %s Target disk: Auto", Mark);
      }
      break;
    case MENU_ACT_MODE:
      UnicodeSPrint (Line, sizeof (Line), L"  %s USB mode: %s", Mark,
                     (mShareMode == USB_SHARE_MODE_BOT) ? L"Legacy BOT" : L"UAS");
      break;
    case MENU_ACT_REBOOT:
      UnicodeSPrint (Line, sizeof (Line), L"  %s Reboot", Mark);
      break;
    case MENU_ACT_POWEROFF:
      UnicodeSPrint (Line, sizeof (Line), L"  %s Power off", Mark);
      break;
    default:
      Line[0] = L'\0';
      break;
    }
    UiPutColor (6 + i, Line, Attr);
  }

  Row = 6 + MENU_ACT_COUNT;
  UiPut (Row, L"");
  UiPut (Row + 1, L"  ---------------------------------------------------------");
  UiPut (Row + 2, L"  Volume Up/Down: move    Power button: select");
  if (mAutoStartDisabled) {
    UiPut (Row + 3, L"");
  } else if (SecondsLeft > 0) {
    UnicodeSPrint (Line, sizeof (Line), L"  Auto start in %d s",
                   (INT32)SecondsLeft);
    UiPut (Row + 3, Line);
  } else {
    UiPut (Row + 3, L"  Starting...");
  }
}

static VOID
RenderDiskMenu (
  IN UINTN  Sel
  )
{
  CHAR16  Line[UI_LINE_CHARS];
  CHAR16  Size[32];
  UINTN   i;
  UINTN   Row;

  UiPut (0, L"");
  UiPutColor (1, L"  Select target disk", UI_TITLE_COLOR);
  UiPut (2, L"  =========================================================");
  Row = 3;

  UnicodeSPrint (Line, sizeof (Line), L"  %s Auto (largest disk)",
                 (Sel == 0) ? L">" : L" ");
  UiPutColor (Row, Line, (Sel == 0) ? UI_HILITE_COLOR : UI_TEXT_COLOR);
  Row++;

  for (i = 0; i < mDiskCount; i++) {
    FormatSize (mDisks[i].SizeBytes, Size, 32);
    UnicodeSPrint (Line, sizeof (Line), L"  %s #%d  %s  bs=%d%s%s",
                   (Sel == i + 1) ? L">" : L" ",
                   (INT32)(i + 1), Size, (INT32)mDisks[i].BlockSize,
                   mDisks[i].ReadOnly ? L" RO" : L"",
                   mDisks[i].Removable ? L" [removable]" : L"");
    UiPutColor (Row, Line, (Sel == i + 1) ? UI_HILITE_COLOR : UI_TEXT_COLOR);
    Row++;
  }

  UnicodeSPrint (Line, sizeof (Line), L"  %s Back",
                 (Sel == mDiskCount + 1) ? L">" : L" ");
  UiPutColor (Row, Line,
              (Sel == mDiskCount + 1) ? UI_HILITE_COLOR : UI_TEXT_COLOR);
  Row++;

  UiPut (Row, L"");
  UiPut (Row + 1, L"  ---------------------------------------------------------");
  UiPut (Row + 2, L"  Volume Up/Down: move    Power button: select");
}

static INTN
RunDiskMenu (
  VOID
  )
{
  UINTN         Sel   = (mDiskChoice == 0) ? 0 : mDiskChoice;
  UINTN         Count = mDiskCount + 2;
  EFI_INPUT_KEY Key;

  if (Sel > mDiskCount + 1) {
    Sel = 0;
  }

  FlushInput ();
  UiClear ();
  RenderDiskMenu (Sel);
  for (;;) {
    if (ReadUiKey (&Key)) {
      if (IsUpKey (&Key)) {
        Sel = (Sel + Count - 1) % Count;
      } else if (IsDownKey (&Key)) {
        Sel = (Sel + 1) % Count;
      } else if (IsConfirmKey (&Key)) {
        if (Sel == mDiskCount + 1) {
          return -1;
        }
        return (INTN)Sel;
      } else if (Key.ScanCode == SCAN_ESC) {
        return -1;
      }
      RenderDiskMenu (Sel);
    }
    gBS->Stall (UI_FRAME_MS * 1000);
  }
}

static MENU_ACTION
RunMainMenu (
  VOID
  )
{
  UINTN          Sel       = 0;
  UINTN          Frame     = 0;
  UINTN          Countdown = mAutoStartDisabled ? 0 : UI_AUTO_START_FRAMES;
  UINTN          LastSec   = 0xFFFFFFFF;
  UINTN          Sec;
  UINTN          CountRow  = 6 + MENU_ACT_COUNT + 3;
  SYSTEM_STATUS  LastStatus;
  BOOLEAN        NeedFull  = TRUE;
  BOOLEAN        NeedClear = TRUE;
  CHAR16         Line[UI_LINE_CHARS];
  EFI_INPUT_KEY  Key;

  SetMem (&LastStatus, sizeof (LastStatus), 0);
  FlushInput ();

  for (;;) {
    Sec = Countdown / (1000 / UI_FRAME_MS);

    if (NeedFull) {
      if (NeedClear) {
        UiClear ();
        NeedClear = FALSE;
      }
      ReadSystemStatus ();
      CopyMem (&LastStatus, &mStatus, sizeof (mStatus));
      RenderMainMenu (Sel, Sec);
      LastSec  = Sec;
      NeedFull = FALSE;
    } else {
      if ((Frame % UI_REFRESH_FRAMES) == 0) {
        ReadSystemStatus ();
        if (CompareMem (&LastStatus, &mStatus, sizeof (mStatus)) != 0) {
          CopyMem (&LastStatus, &mStatus, sizeof (mStatus));
          RenderStatusLine (3);
        }
      }
      if (!mAutoStartDisabled && (Sec != LastSec)) {
        if (Sec > 0) {
          UnicodeSPrint (Line, sizeof (Line), L"  Auto start in %d s",
                         (INT32)Sec);
          UiPut (CountRow, Line);
        } else {
          UiPut (CountRow, L"  Starting...");
        }
        LastSec = Sec;
      }
    }

    if (ReadUiKey (&Key)) {
      /* 任何按键都取消自动启动 */
      mAutoStartDisabled = TRUE;
      Countdown          = 0;
      NeedFull           = TRUE;
      if (IsUpKey (&Key)) {
        Sel = (Sel + MENU_ACT_COUNT - 1) % MENU_ACT_COUNT;
      } else if (IsDownKey (&Key)) {
        Sel = (Sel + 1) % MENU_ACT_COUNT;
      } else if (IsConfirmKey (&Key)) {
        if (Sel == MENU_ACT_DISK) {
          INTN Pick = RunDiskMenu ();
          if (Pick >= 0) {
            mDiskChoice = (UINTN)Pick;
          }
          FlushInput ();
          NeedClear = TRUE;
        } else if (Sel == MENU_ACT_MODE) {
          mShareMode = (mShareMode == USB_SHARE_MODE_BOT) ?
                       USB_SHARE_MODE_UAS : USB_SHARE_MODE_BOT;
          NeedFull = TRUE;
        } else {
          return (MENU_ACTION)Sel;
        }
      }
    }

    gBS->Stall (UI_FRAME_MS * 1000);
    Frame++;
    if (Countdown > 0) {
      Countdown--;
      if (Countdown == 0) {
        return MENU_ACT_START;
      }
    }
  }
}

static VOID
ShowMessage (
  IN CONST CHAR16  *Text,
  IN BOOLEAN       WaitKey
  )
{
  EFI_INPUT_KEY Key;
  UINTN         Spins = 0;
  UINTN         Row   = 2;
  CHAR16        Line[UI_LINE_CHARS];
  CHAR16        Out[UI_LINE_CHARS];
  CONST CHAR16  *P    = Text;

  UiClear ();
  while (*P != L'\0' && Row < mRows) {
    UINTN i = 0;

    while (*P != L'\0' && *P != L'\n' && i + 3 < UI_LINE_CHARS) {
      Line[i++] = *P++;
    }
    Line[i] = L'\0';
    UnicodeSPrint (Out, sizeof (Out), L"  %s", Line);
    UiPut (Row, Out);
    Row++;
    if (*P == L'\n') {
      P++;
    }
  }
  if (WaitKey && gST->ConIn != NULL) {
    FlushInput ();
    while (EFI_ERROR (gST->ConIn->ReadKeyStroke (gST->ConIn, &Key))) {
      gBS->Stall (100000);
      if (++Spins > 50) {
        break;
      }
    }
  } else {
    gBS->Stall (1500000);
  }
  UiClear ();
}

/* ---------------- 共享中画面 ---------------- */

static CONST CHAR16 mShareSpin[4] = { L'|', L'/', L'-', L'\\' };

/* 500ms 定时器回调：只置刷新标志，绘制始终留在主循环里做 */
static VOID EFIAPI
ShareTimerNotify (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  (VOID)Event;
  (VOID)Context;
  mSharePhase++;
  mShareRefresh = TRUE;
}

/* 共享开始前先画一次完整画面，避免传数据时整屏全黑 */
/* 读固件的 XDCI 轮询定时器句柄：非 NULL 表示固件认为设备已进入 Configured 状态 */
static UINTN
SharePollTimerState (
  VOID
  )
{
  EFI_EVENT  Poll;

  if (mUsb == NULL) {
    return 0;
  }
  if (*(UINTN *)((UINT8 *)mUsb - 0x20) != XDCI_CTX_SIGNATURE) {
    return 2;
  }
  Poll = *(EFI_EVENT *)((UINT8 *)mUsb - sizeof (EFI_EVENT));
  return (Poll != NULL) ? 1 : 0;
}

static VOID
SharingScreenDraw (
  VOID
  )
{
  CHAR16      Line[UI_LINE_CHARS];
  CHAR16      Size[32];
  UINTN       Idx;
  EFI_STATUS  St;

  UiClear ();
  UiPut (0, L"");
  UiPutColor (1, L"  MiPad2 USB Mass Storage", UI_TITLE_COLOR);
  RenderStatusLine (2);
  UiPut (3, L"  =========================================================");
  UiPut (4, L"");

  Idx = (mShareDiskIndex < mDiskCount) ? mShareDiskIndex : 0;
  if (mDiskCount > 0) {
    FormatSize (mDisks[Idx].SizeBytes, Size, 32);
    UnicodeSPrint (Line, sizeof (Line), L"  Target: disk #%d  %s%s",
                   (INT32)(Idx + 1), Size,
                   mDisks[Idx].ReadOnly ? L"  (read-only)" : L"");
  } else {
    UnicodeSPrint (Line, sizeof (Line), L"  Target: none");
  }
  UiPut (5, Line);

  UiPut (6, L"");
  UiPut (7, L"  Waiting for the host ...");
  UnicodeSPrint (Line, sizeof (Line), L"  Protocol: %s",
                 (mXferMode == USB_XFER_MODE_BOT) ? L"BOT" : L"UAS");
  UiPut (8, Line);
  UiPut (9, L"  Long-press Volume Up/Down or Power to stop.");

  UnicodeSPrint (Line, sizeof (Line), L"  Setups: %d  type %02x req %02x",
                 (INT32)mSetupCount, (UINTN)mLastSetupType, (UINTN)mLastSetupReq);
  UiPut (10, Line);
  UnicodeSPrint (Line, sizeof (Line), L"  v%04x i%04x  CDB %02x tag %d",
                 (UINTN)mLastSetupVal, (UINTN)mLastSetupIdx, (UINTN)mLastCmdOp, (INT32)mLastCmdTag);
  UiPut (11, Line);
  UnicodeSPrint (Line, sizeof (Line), L"  XDCI timer %d  Cfg %d",
                 (UINTN)SharePollTimerState (), (INT32)(mConfigured ? 1 : 0));
  UiPut (12, Line);
  UnicodeSPrint (Line, sizeof (Line), L"  arena %d/%dKB hk%d",
                 (INT32)(mLowArenaPeak / 1024), (INT32)(mLowArenaSize / 1024),
                 (INT32)(mHooksInstalled ? 1 : 0));
  UiPut (13, Line);

  mShareScreenUp  = TRUE;
  mShareTick      = 0;
  mShareBytes     = 0;
  mShareLastBytes = 0;
  mSharePhase     = 0;
  mShareRefresh   = FALSE;
  mKeyPollTick    = 0;
  if (mShareTimer == NULL) {
    St = gBS->CreateEvent (EVT_TIMER | EVT_NOTIFY_SIGNAL, TPL_CALLBACK,
                           ShareTimerNotify, NULL, &mShareTimer);
    if (EFI_ERROR (St)) {
      mShareTimer = NULL;
    } else {
      gBS->SetTimer (mShareTimer, TimerPeriodic, 5000000);  /* 500 ms，单位 100ns */
    }
  }
}

/* BOT 循环里每圈调一次，但只有定时器置了标志才真正重画一行 */
static VOID
SharingScreenTick (
  VOID
  )
{
  CHAR16  Line[UI_LINE_CHARS];
  UINT32  Phase;
  UINT64  Delta;
  UINT64  Rate10;

  if (!mShareScreenUp) {
    return;
  }
  mShareTick++;
  if (mShareTimer == NULL) {
    /* 定时器创建失败时的退化路径：约每 64 圈刷新一次 */
    if ((mShareTick & 0x3F) != 0) {
      return;
    }
    mShareRefresh = TRUE;
  }
  if (!mShareRefresh) {
    return;
  }
  mShareRefresh = FALSE;

  Phase = (mShareTimer != NULL) ? ((UINT32)mSharePhase & 3) : ((mShareTick >> 6) & 3);

  Delta           = mShareBytes - mShareLastBytes;
  mShareLastBytes = mShareBytes;
  /* 500ms 窗口：每秒字节数 = Delta * 2；保留一位小数的 MB/s = Delta * 20 / 1MB */
  Rate10          = (Delta * 20) / (1024 * 1024);

  if (!mConfigured) {
    UnicodeSPrint (Line, sizeof (Line),
                   L"  Waiting for the host ... %c", mShareSpin[Phase]);
  } else {
    UnicodeSPrint (Line, sizeof (Line),
                   L"  %d cmds, %d.%d MB/s, %d MB %c",
                   (INT32)mShareOps,
                   (INT32)(Rate10 / 10), (INT32)(Rate10 % 10),
                   (INT32)(mShareBytes / (1024 * 1024)),
                   mShareSpin[Phase]);
  }
  UiPut (7, Line);

  UnicodeSPrint (Line, sizeof (Line), L"  Protocol: %s",
                 (mXferMode == USB_XFER_MODE_BOT) ? L"BOT" : L"UAS");
  UiPut (8, Line);

  UnicodeSPrint (Line, sizeof (Line), L"  Setups: %d  type %02x req %02x",
                 (INT32)mSetupCount, (UINTN)mLastSetupType, (UINTN)mLastSetupReq);
  UiPut (10, Line);
  UnicodeSPrint (Line, sizeof (Line), L"  v%04x i%04x  CDB %02x tag %d",
                 (UINTN)mLastSetupVal, (UINTN)mLastSetupIdx, (UINTN)mLastCmdOp, (INT32)mLastCmdTag);
  UiPut (11, Line);
  UnicodeSPrint (Line, sizeof (Line), L"  XDCI timer %d  Cfg %d",
                 (UINTN)SharePollTimerState (), (INT32)(mConfigured ? 1 : 0));
  UiPut (12, Line);
  UnicodeSPrint (Line, sizeof (Line), L"  arena %d/%dKB hk%d",
                 (INT32)(mLowArenaPeak / 1024), (INT32)(mLowArenaSize / 1024),
                 (INT32)(mHooksInstalled ? 1 : 0));
  UiPut (13, Line);
}

/* 结束共享：停掉节拍定时器，避免退出后还在跑 */
static VOID
SharingScreenStop (
  VOID
  )
{
  mShareScreenUp = FALSE;
  if (mShareTimer != NULL) {
    gBS->SetTimer (mShareTimer, TimerCancel, 0);
    gBS->CloseEvent (mShareTimer);
    mShareTimer = NULL;
  }
}

static EFI_STATUS
UseDiskEntry (
  IN DISK_ENTRY  *Entry
  )
{
  if (Entry == NULL || Entry->Bio == NULL || Entry->Bio->Media == NULL) {
    return EFI_NOT_FOUND;
  }
  if (!Entry->Bio->Media->MediaPresent || Entry->Bio->Media->BlockSize == 0) {
    return EFI_NOT_FOUND;
  }
  mBlockIo     = Entry->Bio;
  mBlockSize   = Entry->Bio->Media->BlockSize;
  mTotalBlocks = Entry->Bio->Media->LastBlock + 1;
  return EFI_SUCCESS;
}

static EFI_STATUS
PrepareBuffers (
  VOID
  )
{
  if (mBuffersReady) {
    return EFI_SUCCESS;
  }

  mLowCbw = AllocLow (512);
  mLowCsw = AllocLow (512);
  if (mLowCbw == NULL || mLowCsw == NULL) {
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
    return EFI_OUT_OF_RESOURCES;
  }

  BuildDescriptors ();
  mDevObj.ConfigCallback = BotConfigCallback;
  mDevObj.SetupCallback  = BotSetupCallback;
  mDevObj.DataCallback   = BotDataCallback;

  mBuffersReady = TRUE;
  return EFI_SUCCESS;
}

static EFI_STATUS
StartUsb (
  VOID
  )
{
  EFI_STATUS St;

  if (mUsb == NULL) {
    return EFI_NOT_FOUND;
  }

  St = PrepareBuffers ();
  if (EFI_ERROR (St)) {
    return St;
  }

  /* 描述符和固件端点对象依赖菜单选定的模式，而 mBuffersReady 之后
     PrepareBuffers 不会重跑，所以每次 StartUsb 都按当前模式重建。 */
  BuildDescriptors ();
  /* BuildDescriptors 会清零 mDevObj，这里把三个回调补回去 */
  mDevObj.ConfigCallback = BotConfigCallback;
  mDevObj.SetupCallback  = BotSetupCallback;
  mDevObj.DataCallback   = BotDataCallback;

  if (!mUsbBound) {
    /* 把 gBS->AllocatePool/AllocatePages 钩到 4GB 以下（低地址重定向）。
       这样固件的 XDCI_CORE_HANDLE（约 13KB，内嵌事件环/TRB）与 EP0/描述符
       缓冲(512B) 一律落到低位。 */
    if (!InstallLowMemRedirect ()) {
      return EFI_OUT_OF_RESOURCES;
    }
    St = mUsb->InitXdci (mUsb);
    if (EFI_ERROR (St) && St != EFI_ALREADY_STARTED) {
      return St;
    }
    St = mUsb->Bind (mUsb, &mDevObj);
    if (EFI_ERROR (St)) {
      return St;
    }
    mUsbBound = TRUE;
  }

  mConfigured = FALSE;
  mBotReset   = FALSE;
  mXferDone   = FALSE;
  mXferMode   = (mShareMode == USB_SHARE_MODE_BOT) ?
                USB_XFER_MODE_BOT : USB_XFER_MODE_UAS;
  mIdleFrames = 0;
  mShareOps   = 0;
  mShareTick  = 0;
  ClearSense ();

  return mUsb->Connect (mUsb);
}

static VOID
StopUsb (
  VOID
  )
{
  if (mUsb != NULL && mUsbBound) {
    mUsb->Stop (mUsb);
    mUsb->DisConnect (mUsb);
    /* DisConnect 会把 SWID 切回主机模式（XhciSwitchSwid(FALSE)），而重新把
       SWID 切回设备模式只发生在 UsbdInit 里——它只在 InitXdci 且驱动内部
       XdciInitialized==FALSE 时才被调用。所以这里必须 UnBind 让驱动把内部
       状态清回“未初始化”，并把 mUsbBound 复位，下次 StartUsb 才会重新
       InitXdci（重新切 SWID、重新软复位控制器、重新布事件缓冲）再 Bind。
       否则会出现“第一次能枚举、第二次失败”的现象。 */
    mUsb->UnBind (mUsb);
    mUsbBound = FALSE;
  }
  mConfigured = FALSE;
  mXferDone   = FALSE;
  mBotReset   = FALSE;
}


/* ---------------- ACPI S5 关机 ---------------- */

#define ACPI_SLP_TYP_OFFSET  10
#define ACPI_SLP_EN          BIT13
/* 本机 DSDT: Name(_S5, Package{0x07,0,0,0})，解析失败时用它兜底 */
#define ACPI_S5_SLP_TYP_DFLT 7

/**
  在 AML 表里查找 Name(_S5, Package{...}) 的第一个元素，返回 SLP_TYP。
  找不到返回 -1。
**/
static INTN
AcpiFindS5SleepType (
  IN EFI_ACPI_DESCRIPTION_HEADER  *Table
  )
{
  UINT8   *Base;
  UINT8   *End;
  UINT8   *P;
  UINT32  Len;
  UINT32  I;

  if (Table == NULL || Table->Length < sizeof (EFI_ACPI_DESCRIPTION_HEADER)) {
    return -1;
  }
  Base = (UINT8 *)Table;
  Len  = Table->Length;
  End  = Base + Len;

  for (I = 0; I + 12 < Len; I++) {
    if (CompareMem (Base + I, "_S5_", 4) != 0) {
      continue;
    }
    /* 必须是 Name(_S5, Package{...})：NameOp 0x08 + _S5_ + PackageOp 0x12 */
    if (I == 0 || Base[I - 1] != 0x08 || Base[I + 4] != 0x12) {
      continue;
    }
    P = Base + I + 5;
    if (P >= End) {
      return -1;
    }
    /* 跳过 PkgLength（高两位表示后续长度字节数） */
    P += 1 + (*P >> 6);
    if (P + 2 >= End) {
      return -1;
    }
    P++;                      /* 跳过 NumElements */
    switch (*P) {
      case 0x00: return 0;    /* ZeroOp */
      case 0x01: return 1;    /* OneOp */
      case 0x0A: return P[1]; /* BytePrefix */
      default:   return -1;
    }
  }
  return -1;
}

/**
  直接按 ACPI 规范写 PM1 控制寄存器进入 S5（软关机）。
  参考 GRUB grub_acpi_halt：从 RSDP 找 FACP，取 PM1a_CNT_BLK 与 DSDT 里的 _S5 SLP_TYP，
  写 (SLP_TYP << 10) | SLP_EN。成功时机器应立刻断电；返回表示尚未断电。
**/
static VOID
AcpiS5PowerOff (
  VOID
  )
{
  EFI_ACPI_2_0_ROOT_SYSTEM_DESCRIPTION_POINTER  *Rsdp;
  EFI_ACPI_DESCRIPTION_HEADER                   *Root;
  EFI_ACPI_DESCRIPTION_HEADER                   *Table;
  EFI_ACPI_2_0_FIXED_ACPI_DESCRIPTION_TABLE     *Fadt;
  EFI_ACPI_DESCRIPTION_HEADER                   *Dsdt;
  UINTN                                         EntryCount;
  UINTN                                         Index;
  UINT64                                        Address;
  UINTN                                         Pm1aCnt;
  INTN                                          SleepType;
  BOOLEAN                                       UseXsdt;

  Rsdp = NULL;
  if (EFI_ERROR (EfiGetSystemConfigurationTable (&gEfiAcpi20TableGuid, (VOID **)&Rsdp)) ||
      Rsdp == NULL) {
    if (EFI_ERROR (EfiGetSystemConfigurationTable (&gEfiAcpi10TableGuid, (VOID **)&Rsdp))) {
      Rsdp = NULL;
    }
  }
  if (Rsdp == NULL) {
    return;
  }

  UseXsdt = (BOOLEAN)(Rsdp->Revision >= 2 && Rsdp->XsdtAddress != 0);
  Root    = (EFI_ACPI_DESCRIPTION_HEADER *)(UINTN)(UseXsdt ? Rsdp->XsdtAddress : Rsdp->RsdtAddress);
  if (Root == NULL || Root->Length < sizeof (EFI_ACPI_DESCRIPTION_HEADER)) {
    return;
  }
  EntryCount = (Root->Length - sizeof (EFI_ACPI_DESCRIPTION_HEADER)) /
               (UseXsdt ? sizeof (UINT64) : sizeof (UINT32));

  Fadt = NULL;
  Dsdt = NULL;
  for (Index = 0; Index < EntryCount; Index++) {
    if (UseXsdt) {
      Address = ((UINT64 *)(Root + 1))[Index];
    } else {
      Address = ((UINT32 *)(Root + 1))[Index];
    }
    if (Address == 0) {
      continue;
    }
    Table = (EFI_ACPI_DESCRIPTION_HEADER *)(UINTN)Address;
    if (Table->Signature == SIGNATURE_32 ('F', 'A', 'C', 'P') && Fadt == NULL) {
      Fadt = (EFI_ACPI_2_0_FIXED_ACPI_DESCRIPTION_TABLE *)Table;
    } else if (Table->Signature == SIGNATURE_32 ('D', 'S', 'D', 'T') && Dsdt == NULL) {
      Dsdt = Table;
    }
  }
  if (Fadt == NULL || Fadt->Header.Length < sizeof (EFI_ACPI_2_0_FIXED_ACPI_DESCRIPTION_TABLE)) {
    return;
  }

  Pm1aCnt = Fadt->Pm1aCntBlk;
  if (Fadt->XPm1aCntBlk.AddressSpaceId == EFI_ACPI_2_0_SYSTEM_IO &&
      Fadt->XPm1aCntBlk.Address != 0) {
    Pm1aCnt = (UINTN)Fadt->XPm1aCntBlk.Address;
  }
  if (Pm1aCnt == 0) {
    return;
  }

  if (Dsdt == NULL) {
    if (Fadt->XDsdt != 0) {
      Dsdt = (EFI_ACPI_DESCRIPTION_HEADER *)(UINTN)Fadt->XDsdt;
    } else if (Fadt->Dsdt != 0) {
      Dsdt = (EFI_ACPI_DESCRIPTION_HEADER *)(UINTN)Fadt->Dsdt;
    }
  }
  SleepType = -1;
  if (Dsdt != NULL) {
    SleepType = AcpiFindS5SleepType (Dsdt);
  }
  if (SleepType < 0) {
    SleepType = ACPI_S5_SLP_TYP_DFLT;
  }

  IoWrite16 (Pm1aCnt, (UINT16)((SleepType << ACPI_SLP_TYP_OFFSET) | ACPI_SLP_EN));
  gBS->Stall (1500000);
}


/* ---------------- 入口 ---------------- */

EFI_STATUS
EFIAPI
UefiMain (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS   St;
  MENU_ACTION  Action;

  gImageHandle = ImageHandle;
  gST          = SystemTable;

  UiInit ();

  /* USB Device Mode 协议：没有也能进菜单看状态 */
  mUsb = NULL;
  St = gBS->LocateProtocol (&gEfiUsbDeviceModeProtocolGuid, NULL, (VOID **)&mUsb);
  if (EFI_ERROR (St)) {
    mUsb = NULL;
  }

  /* 充电协议：拿不到则电池显示 -- */
  mCharging = NULL;
  St = gBS->LocateProtocol (&gChargingAppletProtocolGuid, NULL, (VOID **)&mCharging);
  if (EFI_ERROR (St)) {
    mCharging = NULL;
  }

  mDiskCount  = 0;
  mDiskChoice = 0;
  mShareMode  = USB_SHARE_MODE_UAS;   /* 默认 UAS，可在菜单里切到传统 BOT */
  EnumerateDisks ();

  for (;;) {
    Action = RunMainMenu ();

    if (Action == MENU_ACT_REBOOT) {
      ShowMessage (L"Rebooting ...", FALSE);
      gRT->ResetSystem (EfiResetWarm, EFI_SUCCESS, 0, NULL);
      gBS->Stall (2000000);
      continue;
    }
    if (Action == MENU_ACT_POWEROFF) {
      ShowMessage (L"Powering off ...", FALSE);
      gBS->SetWatchdogTimer (0, 0, 0, NULL);
      /* 先按 ACPI 规范直接进 S5；GRUB 的 halt 也是这条路 */
      AcpiS5PowerOff ();
      /* 若还没断电，交给固件 ResetSystem 兜底 */
      gRT->ResetSystem (EfiResetShutdown, EFI_SUCCESS, 0, NULL);
      gBS->Stall (2000000);
      continue;
    }

    /* MENU_ACT_START：重新枚举，磁盘可能被插拔 */
    EnumerateDisks ();
    if (mDiskChoice > mDiskCount) {
      mDiskChoice = 0;
    }
    if (mDiskCount == 0) {
      ShowMessage (L"No suitable disk found.", TRUE);
      continue;
    }
    if (mDiskChoice == 0) {
      mShareDiskIndex = AutoDiskIndex ();
    } else {
      mShareDiskIndex = mDiskChoice - 1;
    }
    St = UseDiskEntry (&mDisks[mShareDiskIndex]);
    if (EFI_ERROR (St)) {
      ShowMessage (L"No suitable disk found.", TRUE);
      continue;
    }

    if (mUsb == NULL) {
      ShowMessage (L"USB Device Mode protocol not available.", TRUE);
      continue;
    }

    /* 先画共享画面：传输期间不会整屏全黑 */
    SharingScreenDraw ();

    St = StartUsb ();
    if (EFI_ERROR (St)) {
      SharingScreenStop ();
      ShowMessage (L"USB start failed.", TRUE);
      StopUsb ();
      continue;
    }

    mExitRequest = FALSE;
    mPendingExit = FALSE;
    (VOID)ShareLoop ();
    mExitRequest   = FALSE;
    mPendingExit   = FALSE;
    SharingScreenStop ();
    StopUsb ();

    ShowMessage (L"USB sharing stopped.", FALSE);
  }
}
