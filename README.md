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
在 UEFI Shell 或通过 `fastboot boot` 等方式运行：

    USB_Mass_Storage.efi

运行后 Host 会枚举到一个 USB Mass Storage 设备（VID 0x0525 / PID 0xA4A5，
厂商字符串 MiPad2，产品名 USB Mass Storage）。Ctrl+C 或断电退出。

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
- UsbMassStoragePkg/Include/*.h（从 kernelflinger-edge libefiusb 复制的协议定义）
