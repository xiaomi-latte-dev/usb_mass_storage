# USB_Mass_Storage.efi

独立 UEFI 应用：把平板上的块设备（默认选枚举到的第一块内置盘，通常是 eMMC；
可移动盘不参与自动选择，但可以在磁盘菜单里手动指定）
通过固件自带的 EFI_USB_DEVICE_MODE_PROTOCOL（DWC xDCI）以 USB Mass Storage
UAS（USB Attached SCSI）方式暴露给 USB Host。

## 用途
- Host 端直接当普通 U 盘读写，文件系统（NTFS / exFAT / ext4 ...）由 Host 操作系统解析，
  不经过 fastboot 的镜像协议，也不依赖 kernelflinger 的下载缓冲。
- 走 UAS（接口 class 8 / subclass 6 / protocol 0x62，4 条 bulk 管道）：
  命令用 tag 标识、主机不必等 CSW 就能继续排下一条，USB 2.0 上同样支持
  （Linux USB2 下 qdepth 为 32，Windows 8 及以上也支持 USB2 UAS）。
  接口提供两个 alternate setting：alt 0 是 BOT（protocol 0x50，端点
  0x81/0x02），alt 1 是 UAS（0x62，端点 0x01/0x82/0x83/0x04）。
  原来的 BOT 数据处理保留在源码中（`#if 0`）备查。

## 4GB 以下 DMA 约束
BIOS 的 UsbDeviceDxe（dwc_xdci 驱动）TRB 只写 BuffPtrLow、BuffPtrHigh 恒为 0，
纯 32 位 DMA。本应用：
- 所有 bulk 传输缓冲（CBW 512B、CSW 512B、数据缓冲最大 1MB）都用
  gBS->AllocatePages(AllocateMaxAddress, ..., <= 0xFFFFFFFF) 分配，保证 < 4GB；
- InitXdci 之前替换 gBS->AllocatePages/AllocatePool/FreePool：AllocateAnyPages
  改为 AllocateMaxAddress 且上限 4GB-1；<=64KB 的 AllocatePool 从 32MB 低位
  竞技场（EfiBootServicesData）顺序切出，FreePool 忽略竞技场内的地址。固件的
  XDCI_CORE_HANDLE（内嵌事件环/TRB）与 EP0 缓冲因此落到 4GB 以下；竞技场常驻到
  应用退出。共享界面第 13 行显示 `arena <peak>/<size>KB hk<installed>`；
- 每次 bulk 传输限制 1MB 分块，降低突发功耗。

## 传输性能

BIOS 的 UsbDeviceDxe 在设备 Configured（主机 SET_CONFIGURATION）后，不再在
`UsbDeviceRun()` 里直接轮询 XDCI，而是创建一个 20ms 的 TPL_NOTIFY 定时器跑
`UsbdMonitorEvents()`，`Run` 本身只 `Stall(50us)`。这使每条 SCSI 命令都要等若干个
20ms 周期，实测只有 0.3 MB/s。本应用从协议指针反推回固件上下文
（Signature `0x55534244`，`XdciPollTimer` 位于协议指针 -8），在每次等待传输时用
`gBS->SignalEvent` + 临时 `RaiseTPL(TPL_NOTIFY)` 立刻派发同一个通知函数，把事件
处理粒度降到 50us 的轮询。若固件布局不符（Signature 不匹配），自动退回原行为。

### UAS

- 描述符：接口 class 8 / subclass 6，alt 0 = BOT（0x50，2 条 bulk 端点
  0x81/0x02），alt 1 = UAS（0x62，4 条 bulk 端点：CMD 0x01 OUT、
  STATUS 0x82 IN、DATA_IN 0x83 IN、DATA_OUT 0x04 OUT），每个 UAS 端点后跟
  4 字节 pipe usage 描述符（bPipeID 1/2/3/4）。bcdUSB 必须保持 0x0200：
  固件不支持 BOS 描述符（UsbdSetupHdlr 的 BOS 分支包在 SUPPORT_SUPER_SPEED
  里），写 0x0210 会被 Windows 8.1+ 要求 GetDescriptor(BOS)，失败后连设备
  描述符都读不过（抓包里表现为 SET_ADDRESS 后 GET_DESCRIPTOR 返回 0x80000300）。
  Windows 的 uaspstor 要求
  UAS 接口位于 alt 1（只给单 alt 0x62 时 Windows 读完描述符后不会发
  SET_CONFIGURATION）。
- 模式由菜单的 `USB mode` 选择，默认 UAS，可切到传统 BOT（Legacy BOT）。
  描述符按模式裁剪：
  - UAS：alt 0 BOT + alt 1 UAS，wTotalLength=85；固件接口对象 NumEndpoints=6，
    6 条端点（BOT 的 0x81/0x02 和 UAS 的 0x01/0x82/0x83/0x04）都使能。
  - 传统 BOT：只给 alt 0 BOT，wTotalLength=32；固件接口对象 NumEndpoints=2，
    只使能 BOT 的 2 条端点（0x81/0x02）。
  固件不支持 SET_INTERFACE，也收不到主机选 alt 的通知。UAS 模式配置完成后，
  在 Command 端点挂 RX 等第一条 Command IU，同时监听 EP0 的 BOT class 请求
  （usbstor 的 GET_MAX_LUN / BULK_ONLY_RESET）：哪个事件先到就按哪套协议走，
  不设固定超时（主机可能晚很久才接上线）。共享界面第 8 行显示当前协议。
  Windows 在 bcdUSB 0x0200 下只会选 alt 0 的 BOT，所以 Windows 走的是 BOT；
  Linux 的 uas 驱动选 alt 1，走 UAS。
- USB 2.0（非 streams）流程：收 Command IU → 有数据阶段时先在 status 管道发
  READ_READY / WRITE_READY（4 字节）→ 数据收发（复用原 BOT 的 SCSI 处理）→
  发 Status IU（16 字节头；CHECK 时附 18 字节 sense）。
- 命令一次处理一条，但主机可以提前把多条 Command IU 排在 command 管道里，
  设备收下一条时不必等主机重新发 CBW，省掉 BOT 的握手空档。
- 等待 Command IU 时每 ~16ms 调用一次 ReadKeyStroke，长按退出键才能生效。

## 使用
把 `USB_Mass_Storage.efi` 放到 ESP（UEFI Shell 里执行即可；改名成
`\EFI\BOOT\BOOTX64.EFI` 也能被 BDS 直接启动）。启动后是字符界面菜单，
在 7.9 寸 2048x1536 屏上按 200% 字号显示（8x16 点阵放大 2 倍，功能键区
16x32 像素一个字符，整屏 128x48 格，菜单内容 60 列居中）：

    MiPad2 USB Mass Storage
    =========================================================
    CPU 48 C    Battery 76%  3900mV
    =========================================================

    > Start USB sharing
      Target disk: Auto (64 MB)
      USB mode: UAS
      Reboot
      Power off

    ---------------------------------------------------------
    Volume Up/Down: move    Power button: select
    Auto start in 5 s

- 音量键上下移动，电源键确认。固件 ButtonArrayControl 把音量键上报为
  `SCAN_UP` / `SCAN_DOWN`，电源键上报为 `CHAR_CARRIAGE_RETURN`（回车）。
  串口/键盘环境里 w/s/回车 同样可用。
- 状态行显示 CPU 温度与电池：温度读 MSR_IA32_THERM_STATUS(0x19C) 的
  readout 位段，TjMax 取 90 °C（Cherry Trail / Air-Mont，需 CPUID.6:EAX[0]
  指示 DTS 支持）；电量走 I2C1（LPSS 00:18.1，MMIO 0x92235000）上地址 0x55
  的 bq27520 电量计：0x20 RSOC 百分比、0x08 电压 mV、0x06 温度、0x0A FLAGS、
  0x14 电流（s16，正=充电，用来显示 CHG）。寄存器映射与小米原厂
  drivers/power/bq27520_battery.c 一致（RSOC=0x20、OPSTATUS=0x2C、
  DESIGNCAP=0x2E；注意 0x2C 不是电量）。这颗电量计的容量学习已经失效，
  0x10 RC / 0x12 FCC 会读到很小的值（例如 27 mAh），所以只取 RSOC 百分比，
  不做 mAh 换算。固件 ChargingAppletProtocol 的 GetBatteryInfo 在 OSID=1
  的启动路径下返回 Device Error，只作为 RSOC 读不到时的兜底。都不可用时
  显示 `--`。
- Target disk 可选自动（枚举顺序上的第一块内置盘，跳过可移动盘）或列出的具体磁盘。
- 5 秒无操作自动开始共享；按任意键（音量上/下或电源键）就取消自动启动，
- 之后停在菜单不再自己开跑。共享期间屏幕不会全黑，会显示当前目标盘、
- 主机是否已经枚举、已处理的命令数和一个转动的指示符：

      MiPad2 USB Mass Storage
      CPU 41 C    Battery 76%  3900mV
      =========================================================
      Target: disk #1  58 GB
      123 cmds, 24.0 MB/s, 12 MB |
      Long-press Volume Up/Down or Power to stop.

- 状态行每 0.5 秒刷新一次（命令数、实时带宽、累计字节），由 500ms 定时器
  只置刷新标志、绘制仍在共享主循环里做，且只重画这一行，避免拖慢传输：
  带宽按最近 0.5 秒的字节差换算，刷新间隔内的字节累加只是加法。
- 共享期间 Host 会枚举到 USB Mass Storage 设备
  （VID 0x0525 / PID 0xA4A5，厂商字符串 MiPad2，产品名 USB Mass Storage）。
  长按音量上或音量下（或按电源键）返回菜单：固件 ButtonArrayControl 自己
  把长按音量上映射成 SCAN_ESC、长按音量下映射成 0x0D（与电源键同码），
  所以不用软件计时。0x0D 在正在传输时会先挂起，等这一轮读写结束后再退出，
  不会掐断拷贝；串口/键盘环境里 q / ESC 同样可用。
- Reboot 走 `gRT->ResetSystem(EfiResetWarm)`。Power off 不再依赖固件的
  `ResetSystem(EfiResetShutdown)`（本机固件这条路径只会重启、不真正断电），
  而是自己按 ACPI 规范进 S5：从 RSDP 找到 XSDT/RSDT 里的 FACP 与 DSDT，
  取 `PM1a_CNT_BLK`（本机 0x404）和 DSDT 中 `Name(_S5, Package{...})` 的
  `SLP_TYP`（本机 7，解析失败时用 7 兜底），用 `IoWrite16` 写
  `(SLP_TYP << 10) | SLP_EN`（= 0x3C00），然后 `Stall` 1.5 s；仍未断电才
  退回 `gRT->ResetSystem(EfiResetShutdown)`。这条路径与 GRUB 的 `halt`
  （`grub_acpi_halt`）一致。另外关机前会先 `SetWatchdogTimer(0,0,0,NULL)`。
  没有 USB Device Mode 协议的环境（如 QEMU）下菜单仍可用，Start 会给出提示；
  在 OVMF/QEMU 里选 Power off 会让虚拟机直接断电退出，可以拿来做回归。
  这条坑的完整记录（根因反汇编、本机 FADT/DSDT 数值、AML `_S5` 解析要点）见
  `../xiaomi-latte-docs/uefi-acpi-shutdown.md`。

### 显示
菜单不走 ConOut，而是直接操作 GOP：8x16 点阵按 2 倍放大逐像素绘制到
后备缓冲，按行 Blt 到帧缓冲，内容在屏幕上水平、垂直居中，选中行的高亮
条只覆盖内容宽度。屏幕太小时自动退回 100%。找不到 GOP（例如串口控制台）
时回退到原来的文本模式 80x25 输出。

应用启动时会先对当前 GOP 模式再调用一次 `SetMode`（GRUB gfxterm 切分辨率后，
GOP 报告的尺寸可能和硬件实际模式不一致，直接 Blt 会花屏）；若当前模式仍放不下
界面（小于 512x272），会从固件支持的模式里挑最大的合规模式切过去。

### Secure Boot 签名

产物默认不签名。要在开启 Secure Boot 的环境里加载，用本仓库 MOK 补签：

    ./scripts/sign.sh --key-dir ../xiaomi-latte-flash_tools/device_files USB_Mass_Storage.efi

脚本按这个顺序做事：

1. 在 `--key-dir`（默认当前目录）找 `MOK.key` / `MOK.crt`，缺任一个就警告并跳过，
   退出码仍是 0 —— 签名是可选步骤，不该让构建失败；
2. 用 `sbverify --cert MOK.crt` 判断产物是否已经由这份 MOK 签过，签过就跳过。
   不用 sbverify 的默认密钥环：本机通常没有 MOK 私钥对应的证书，默认校验会把
   签过的文件误判成未签名，导致每次构建都重签；
3. 没签过才 `sbsign`，签完再 `sbverify` 回验一次。

shim 和 grub 不在处理范围内，脚本不碰也不验签：shim 是微软签名的，它内嵌的
fedoraca 会替我们校验 grub 的签名。

`sbsign` 允许 `--output` 指向输入文件自身（strace 可确认它先一次 read 完整个
文件、close，之后才 open(O_TRUNC) 写回，签名追加 2288 字节），但脚本仍写到同目录
临时文件再 mv：签名中途失败或断电时，原产物不会被截成半个文件。

## 启动盘（efi.img）

    ./scripts/make_efi_img.sh --key-dir ../xiaomi-latte-flash_tools/device_files
    ./scripts/make_efi_img.sh -k ../xiaomi-latte-flash_tools/device_files --no-disk

生成 FAT32 的 `efi.img`（默认 64M），里面是：

    /EFI/BOOT/BOOTX64.EFI   Fedora shim（Fedora 官方签名）
    /EFI/BOOT/mmx64.efi     MOK 管理器（Fedora 官方签名）
    /EFI/BOOT/grubx64.efi   Fedora 45 GRUB 2.12（Fedora 官方签名，prefix=/EFI/BOOT）
    /EFI/BOOT/grub.cfg      grub 菜单（英文，timeout=8，链式加载下面这些）
    /USB_Mass_Storage.efi   本程序（本仓库 MOK 签名）
    /KeyTool.efi            efitools 1.9.4 pbatard 构建（本仓库 MOK 签名）
    /setup_var.efi          datasone 的 setup_var 0.3.1，用来切 OTG（Setup:0x2a2）
    /MOK.cer                本仓库 MOK 证书（DER），mmx64 从这里“Enroll key from disk”

菜单项（英文）：USB Mass Storage (UEFI) / Enable OTG / Disable OTG /
MOK Management (certificates/keys) / KeyTool (certificate manager) / Reboot /
Shut down / UEFI Firmware Setup（`fwsetup`，直接进固件 setup）。

要点：

- 引导链：shim → `grubx64.efi`（Fedora 官方签名 GRUB 2.12）→ `/EFI/BOOT/grub.cfg`。
  shim、mmx64、grubx64 都用 Fedora 45 官方签名的版本（证书链挂在微软 db 上，
  安全启动打开也能过），脚本不现场生成 grub。
- 只给 `USB_Mass_Storage.efi` 和 `KeyTool.efi` 追加本仓库 MOK 签名；shim、mmx64、
  grub 自带 Fedora 签名，不重复签。setup_var.efi 故意不签：Secure Boot 开着时
  chainloader 会失败，菜单提示用户先关 Secure Boot 再执行。缺 MOK 密钥时只警告。
- 镜像根那枚 `/MOK.cer` 是给 mmx64 导入用的：从菜单选“MOK Management（证书/密钥）”
  （或 shim 验签失败自动拉起 mmx64），选 “Enroll key from disk”、选这块盘、选
  `MOK.cer`、确认、再选 “Reboot”。证书取自 `--key-dir` 下的 `MOK.cer`（没有就用
  `MOK.crt` 转成 DER），也可用 `--cert FILE` 指定。
- 英文菜单、不加载外置字体：Fedora 版 grub 在 Secure Boot 开启时会进入 lockdown，
  `loadfont` 会被 shim_lock 拒绝；英文菜单配 grub 内置字体在两种状态下都能显示。
  菜单文字全部英文，字体不再生成、镜像里不再有 `/fonts/cjk.pf2`。
- 关机：菜单里的 “Shut down” 用 grub 内置 `halt`（`grub_acpi_halt`，写 ACPI S5），
  与本程序 Power off 走同一条路径，在本机能真正断电。
- 默认额外产出一个带 GPT 的整盘镜像 `efi-disk.img`（单 ESP 分区，EF00 / EFIBOOT，
  2048 扇区对齐），可直接 dd 到 U 盘；`--no-disk` 关掉整盘镜像，只用 `efi.img`
  时把它写进现有 ESP 分区。
- 下载缓存在 `build/efi-img-cache/`，`--refresh` 强制重下。上游版本号集中在
  脚本顶部的 `*_URL` 变量里。依赖：mtools（mformat/mcopy/mmd）、mkfs.vfat、curl、
  unzip、openssl；`--no-disk` 之外另需 sgdisk。

QEMU 验证（OVMF，Secure Boot 关）：把 `efi.img` 当 USB 盘挂上，GRUB 2.12 英文菜单
正常显示 8 个菜单项，超时后链式加载 `USB_Mass_Storage.efi`。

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
- UsbMassStoragePkg/Application/UsbMassStorage/Font8x16.h（菜单用 8x16 点阵字库）
- UsbMassStoragePkg/UsbMassStoragePkg.dsc / .dec
- UsbMassStoragePkg/Include/*.h（从 kernelflinger-edge 复制的协议定义：libefiusb 的
  UsbDeviceModeProtocol.h，libkernelflinger/protocol 的 ChargingAppletProtocol.h）
