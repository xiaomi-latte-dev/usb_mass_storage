# USB_Mass_Storage.efi

独立 UEFI 应用：把平板上的块设备（默认选最大的非分区、非可移动块设备，通常是 eMMC）
通过固件自带的 EFI_USB_DEVICE_MODE_PROTOCOL（DWC xDCI）以 USB Mass Storage
BOT（Bulk-Only Transport）方式暴露给 USB Host。

## 用途
- Host 端直接当普通 U 盘读写，文件系统（NTFS / exFAT / ext4 ...）由 Host 操作系统解析，
  不经过 fastboot 的镜像协议，也不依赖 kernelflinger 的下载缓冲。
- 走 BOT 而非 UAS：USB 2.0 + eMMC 场景下 UAS 多队列/NCQ 优势无法发挥，
  而 BOT 端点少、事件少、CPU 轮询负担低，更省电、发热更低、兼容性更好。

## 4GB 以下 DMA 约束
BIOS 的 UsbDeviceDxe（dwc_xdci 驱动）TRB 只写 BuffPtrLow、BuffPtrHigh 恒为 0，
纯 32 位 DMA。本应用：
- 所有 bulk 传输缓冲（CBW 512B、CSW 512B、数据缓冲最大 1MB）都用
  gBS->AllocatePages(AllocateMaxAddress, ..., <= 0xFFFFFFFF) 分配，保证 < 4GB；
- 每次 bulk 传输限制 1MB 分块，降低突发功耗。

## 使用
把 `USB_Mass_Storage.efi` 放到 ESP（UEFI Shell 里执行即可；改名成
`\EFI\BOOT\BOOTX64.EFI` 也能被 BDS 直接启动）。启动后是字符界面菜单：

    MiPad2 USB Mass Storage
    =========================================================
    CPU 48 C    Battery 76% (3.9 V)
    =========================================================

    > Start USB sharing
      Target disk: Auto (64 MB)
      Reboot
      Power off

    ---------------------------------------------------------
    Volume Up/Down: move    Power button: select
    Auto start in 20 s

- 音量键上下移动，电源键确认。固件 ButtonArrayControl 把音量键上报为
  `SCAN_UP` / `SCAN_DOWN`，电源键上报为 `CHAR_CARRIAGE_RETURN`（回车）。
  串口/键盘环境里 w/s/回车 同样可用。
- 状态行显示 CPU 温度与电池：温度读 MSR_IA32_THERM_STATUS(0x19C) 的
  readout 位段，TjMax 取 90 °C（Cherry Trail / Air-Mont，需 CPUID.6:EAX[0]
  指示 DTS 支持）；电池走固件 ChargingAppletProtocol 的 GetBatteryInfo。
  协议或硬件不可用时显示 `--`。
- Target disk 可选自动（最大的非可移动磁盘）或枚举出的具体磁盘。
- 20 秒无操作自动开始共享。共享期间 Host 会枚举到 USB Mass Storage 设备
  （VID 0x0525 / PID 0xA4A5，厂商字符串 MiPad2，产品名 USB Mass Storage）；
  按电源键（BOT 空闲 500 帧后生效）或 q / ESC 返回菜单。
- Reboot / Power off 走 `gRT->ResetSystem`。没有 USB Device Mode 协议的
  环境（如 QEMU）下菜单仍可用，Start 会给出提示。

## 构建

    cd usb_mass_storage/edk2
    export WORKSPACE=$(pwd) PACKAGES_PATH=/home/qs315490/mipad2/usb_mass_storage
    export EDK_TOOLS_PATH=$(pwd)/BaseTools
    export PATH=$EDK_TOOLS_PATH/BinWrappers/PosixLike:$PATH
    export CLANG_BIN=/usr/bin/ CLANG_HOST_BIN=/usr/bin/
    source edksetup.sh BaseTools
    build -p /home/qs315490/mipad2/usb_mass_storage/UsbMassStoragePkg/UsbMassStoragePkg.dsc -a X64 -t CLANGDWARF -b DEBUG

产物：
- USB_Mass_Storage.efi（本目录，由 edk2 构建产物复制而来）
- edk2/Build/UsbMassStoragePkg/DEBUG_CLANGDWARF/X64/USB_Mass_Storage.efi

## 源码
- UsbMassStoragePkg/Application/UsbMassStorage/UsbMassStorage.c
- UsbMassStoragePkg/Application/UsbMassStorage/UsbMassStorage.inf
- UsbMassStoragePkg/UsbMassStoragePkg.dsc / .dec
- UsbMassStoragePkg/Include/*.h（从 kernelflinger-edge 复制的协议定义：libefiusb 的
  UsbDeviceModeProtocol.h，libkernelflinger/protocol 的 ChargingAppletProtocol.h）
