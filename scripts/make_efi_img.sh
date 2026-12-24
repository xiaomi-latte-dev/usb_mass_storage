#!/bin/bash
# 生成 efi.img：一个可以直接当 U 盘 ESP 用的 FAT32 镜像，里面放
#   shim(BOOTX64.EFI) -> grubx64.efi -> /EFI/BOOT/grub.cfg 菜单
#   /USB_Mass_Storage.efi、/setup_var.efi（链式加载用）
#   /EFI/BOOT/mmx64.efi（MOK 管理器，grub 签名校验失败时由 shim 拉起）
#   /KeyTool.efi（第三方 efitools 证书管理，MOK 签名）
#
# 思路：shim、mmx64 与 grubx64 都用 Fedora 官方签名的版本（证书链挂在微软 db 上，
# Secure Boot 打开也能过），只有我们自己编的 USB_Mass_Storage.efi 和第三方
# KeyTool.efi 用本仓库 MOK 签名。MOK 没导入时 USB_Mass_Storage.efi 会被 Secure Boot
# 拒绝，需先从菜单进“MOK 管理”（mmx64.efi）或固件设置导入 MOK 证书。
#
# 菜单用英文、不加载外置字体：Fedora 版 grub 在 Secure Boot 开启时会进入 lockdown，
# loadfont 会被 shim_lock 拒绝；英文菜单配 grub 内置字体在两种状态下都能显示。
#
# 用法：
#   scripts/make_efi_img.sh [-o OUT] [-s SIZE] [-c CACHE] [-k KEYDIR] [--cert FILE] [--refresh] [--no-disk]
#
#   -o, --out FILE     输出镜像，默认 efi.img（相对仓库根）
#   -s, --size SIZE    FAT 镜像大小，默认 64M
#   -c, --cache DIR    下载缓存目录，默认 build/efi-img-cache
#   -k, --key-dir DIR  MOK.key/MOK.crt/MOK.cer 所在目录，默认当前目录
#       --cert FILE    放进镜像根、给 mmx64 导入用的证书，默认取 --key-dir 下的
#                      MOK.cer（退回 MOK.crt）
#   -e, --efi FILE     USB_Mass_Storage.efi 路径，默认 <仓库根>/USB_Mass_Storage.efi
#       --refresh      重新下载（默认缓存命中就复用）
#       --no-disk      不生成 GPT 整盘镜像，只输出 OUT（默认会生成 OUT 同名加 -disk 后缀的整盘镜像）
#       --no-sign      不签名（产物只能在 Secure Boot 关闭时用）
#   -h, --help         显示本帮助
set -eu

REPO=$(cd "$(dirname -- "$0")/.." && pwd)
OUT=$REPO/efi.img
SIZE=64M
CACHE=$REPO/build/efi-img-cache
KEY_DIR=$PWD
CERT_FILE=
EFI_FILE=$REPO/USB_Mass_Storage.efi
REFRESH=0
MAKE_DISK=1
DO_SIGN=1

# 上游地址（换版本只改这里）
SETUP_VAR_URL=https://github.com/datasone/setup_var.efi/releases/download/0.3.1/setup_var.efi
# KeyTool.efi 取 pbatard 维护的 efitools 1.9.4（上游原版没适配 gnu-efi 3.0，编不过）
KEYTOOL_ZIP_URL=https://github.com/pbatard/efitools/releases/download/v1.9.4/x64.zip
SHIM_URL=https://dl.fedoraproject.org/pub/fedora/linux/releases/45/Everything/x86_64/os/EFI/BOOT/BOOTX64.EFI
MMX64_URL=https://dl.fedoraproject.org/pub/fedora/linux/releases/45/Everything/x86_64/os/EFI/BOOT/mmx64.efi
GRUB_URL=https://dl.fedoraproject.org/pub/fedora/linux/releases/45/Everything/x86_64/os/EFI/BOOT/grubx64.efi

usage() {
    awk 'NR > 1 { if ($0 == "set -eu") exit; sub(/^# ?/, ""); print }' "$0"
}

need() {
    command -v "$1" >/dev/null 2>&1 || { echo "错误：缺少命令 $1" >&2; exit 1; }
}

while [ $# -gt 0 ]; do
    case "$1" in
        -o|--out)     [ $# -ge 2 ] || { echo "错误：$1 需要参数" >&2; exit 2; }; OUT=$2; shift 2 ;;
        --out=*)      OUT=${1#*=}; shift ;;
        -s|--size)    [ $# -ge 2 ] || { echo "错误：$1 需要参数" >&2; exit 2; }; SIZE=$2; shift 2 ;;
        --size=*)     SIZE=${1#*=}; shift ;;
        -c|--cache)   [ $# -ge 2 ] || { echo "错误：$1 需要参数" >&2; exit 2; }; CACHE=$2; shift 2 ;;
        --cache=*)    CACHE=${1#*=}; shift ;;
        -k|--key-dir) [ $# -ge 2 ] || { echo "错误：$1 需要参数" >&2; exit 2; }; KEY_DIR=$2; shift 2 ;;
        --key-dir=*)  KEY_DIR=${1#*=}; shift ;;
        --cert)       [ $# -ge 2 ] || { echo "错误：$1 需要参数" >&2; exit 2; }; CERT_FILE=$2; shift 2 ;;
        --cert=*)     CERT_FILE=${1#*=}; shift ;;
        -e|--efi)     [ $# -ge 2 ] || { echo "错误：$1 需要参数" >&2; exit 2; }; EFI_FILE=$2; shift 2 ;;
        --efi=*)      EFI_FILE=${1#*=}; shift ;;
        --refresh)    REFRESH=1; shift ;;
        --no-disk)    MAKE_DISK=0; shift ;;
        --no-sign)    DO_SIGN=0; shift ;;
        -h|--help)    usage; exit 0 ;;
        -*)           echo "错误：未知参数 $1" >&2; usage >&2; exit 2 ;;
        *)            echo "错误：多余的参数 $1" >&2; usage >&2; exit 2 ;;
    esac
done

for t in mformat mcopy mmd mkfs.vfat curl sha256sum unzip; do need "$t"; done
[ -f "$EFI_FILE" ] || { echo "错误：找不到 $EFI_FILE（先构建并签名）" >&2; exit 1; }

mkdir -p "$CACHE"
WORK=$(mktemp -d "$CACHE/work-XXXXXX")
trap 'rm -rf "$WORK"' EXIT

download() {
    url=$1
    dst=$2
    if [ "$REFRESH" = 0 ] && [ -s "$dst" ]; then
        echo "复用缓存：$dst"
        return 0
    fi
    echo "下载：$url"
    tmp=$dst.part
    curl -fL --retry 3 --retry-delay 2 --connect-timeout 20 -o "$tmp" "$url" >/dev/null
    [ -s "$tmp" ] || { echo "错误：下载为空：$url" >&2; rm -f "$tmp"; exit 1; }
    mv -f "$tmp" "$dst"
}

# ---------------------------------------------------------------- 1. 依赖文件
download "$SETUP_VAR_URL" "$CACHE/setup_var.efi"
download "$SHIM_URL"      "$CACHE/BOOTX64.EFI"
download "$MMX64_URL"     "$CACHE/mmx64.efi"
download "$GRUB_URL" "$CACHE/grubx64.efi"
download "$KEYTOOL_ZIP_URL" "$CACHE/efitools-x64.zip"

# 证书：mmx64 只能从磁盘导入用户自己的证书，镜像根要放一份（DER/PEM 都行）。
if [ -z "$CERT_FILE" ]; then
    for c in MOK.cer MOK.crt MOK.pem; do
        if [ -f "$KEY_DIR/$c" ]; then CERT_FILE=$KEY_DIR/$c; break; fi
    done
fi
if [ -n "$CERT_FILE" ] && [ -f "$CERT_FILE" ]; then
    # mmx64 认 DER；给的是 PEM（MOK.crt）就先转一下，统一以 MOK.cer 入镜像。
    if head -c 10 "$CERT_FILE" | grep -q -- "-----BEGIN"; then
        need openssl
        openssl x509 -in "$CERT_FILE" -outform der -out "$WORK/MOK.cer"
        echo "导入证书：$CERT_FILE（PEM -> DER）-> /MOK.cer"
    else
        cp -f "$CERT_FILE" "$WORK/MOK.cer"
        echo "导入证书：$CERT_FILE -> /MOK.cer"
    fi
else
    echo "警告：没找到 MOK 证书（MOK.cer/MOK.crt），镜像里不会有证书，mmx64 无从导入" >&2
fi

cp -f "$EFI_FILE"            "$WORK/USB_Mass_Storage.efi"
cp -f "$CACHE/setup_var.efi" "$WORK/setup_var.efi"
cp -f "$CACHE/BOOTX64.EFI"   "$WORK/BOOTX64.EFI"
cp -f "$CACHE/mmx64.efi"     "$WORK/mmx64.efi"
# 使用 Fedora grubx64.efi（自带 Fedora 签名，prefix=/EFI/BOOT）
cp -f "$CACHE/grubx64.efi" "$WORK/grubx64.efi"
# KeyTool.efi 是 efitools 的证书/密钥管理工具，可离线增删 MokList/db/dbx/KEK/PK
unzip -p "$CACHE/efitools-x64.zip" KeyTool.efi > "$WORK/KeyTool.efi"

# ---------------------------------------------------------------- 2. grub.cfg
# Fedora grub 的 prefix 是 /EFI/BOOT，菜单放在 /EFI/BOOT/grub.cfg。
cat > "$WORK/grub.cfg" <<'GRUBCFG'
set timeout=8

menuentry "USB Mass Storage (UEFI)" {
    chainloader /USB_Mass_Storage.efi
}

menuentry "Enable OTG (disable Secure Boot first, reboot to apply)" {
    if chainloader /setup_var.efi --reboot=auto Setup:0x2a2=0x1; then
        boot
    else
        echo "Cannot load unsigned setup_var.efi."
        echo "If Secure Boot is enabled, disable it in UEFI Firmware Setup first."
        sleep 10
    fi
}

menuentry "Disable OTG (disable Secure Boot first, reboot to apply)" {
    if chainloader /setup_var.efi --reboot=auto Setup:0x2a2=0x3; then
        boot
    else
        echo "Cannot load unsigned setup_var.efi."
        echo "If Secure Boot is enabled, disable it in UEFI Firmware Setup first."
        sleep 10
    fi
}

menuentry "MOK Management (certificates/keys)" {
    terminal_output console
    chainloader /EFI/BOOT/mmx64.efi
}

menuentry "KeyTool (certificate manager)" {
    terminal_output console
    if chainloader /KeyTool.efi; then
        boot
    else
        echo "Cannot load KeyTool.efi: enroll MOK certificate first under Secure Boot."
        sleep 10
    fi
}

menuentry "Reboot" {
    reboot
}

menuentry "Shut down" {
    halt
}

menuentry "UEFI Firmware Setup" {
    fwsetup
}
GRUBCFG

# ---------------------------------------------------------------- 3. 签名
SIGN_ARGS=()
if [ -n "$KEY_DIR" ]; then
    SIGN_ARGS=(--key-dir "$KEY_DIR")
fi
if [ "$DO_SIGN" = 1 ]; then
    # 只签自己编的 USB_Mass_Storage.efi 与第三方 KeyTool.efi。
    # shim(BOOTX64.EFI)、mmx64.efi、grubx64.efi 都自带 Fedora 官方签名，
    # 不再追加 MOK 签名。 setup_var.efi 故意不签：Secure Boot 开着时 chainloader
    # 会失败，菜单负责提示用户先关 Secure Boot 再执行。
    for f in USB_Mass_Storage.efi KeyTool.efi; do
        "$REPO/scripts/sign.sh" "${SIGN_ARGS[@]}" "$WORK/$f"
    done
else
    echo "跳过签名（--no-sign）：只适用于 Secure Boot 关闭" >&2
fi

# ---------------------------------------------------------------- 4. FAT 镜像
OUT_ABS=$(realpath -m -- "$OUT")
mkdir -p "$(dirname -- "$OUT_ABS")"
echo "创建 FAT32 镜像：$OUT_ABS（$SIZE）"
rm -f "$OUT_ABS"
truncate -s "$SIZE" "$OUT_ABS"
mkfs.vfat -F 32 -n EFIBOOT "$OUT_ABS" >/dev/null

mmd -i "$OUT_ABS" ::/EFI ::/EFI/BOOT
mcopy -i "$OUT_ABS" "$WORK/BOOTX64.EFI"          ::/EFI/BOOT/BOOTX64.EFI
mcopy -i "$OUT_ABS" "$WORK/mmx64.efi"            ::/EFI/BOOT/mmx64.efi
mcopy -i "$OUT_ABS" "$WORK/grubx64.efi"          ::/EFI/BOOT/grubx64.efi
mcopy -i "$OUT_ABS" "$WORK/USB_Mass_Storage.efi" ::/USB_Mass_Storage.efi
mcopy -i "$OUT_ABS" "$WORK/setup_var.efi"        ::/setup_var.efi
mcopy -i "$OUT_ABS" "$WORK/KeyTool.efi"          ::/KeyTool.efi
mcopy -i "$OUT_ABS" "$WORK/grub.cfg"             ::/EFI/BOOT/grub.cfg
if [ -f "$WORK/MOK.cer" ]; then
    mcopy -i "$OUT_ABS" "$WORK/MOK.cer"           ::/MOK.cer
fi

# ---------------------------------------------------------------- 5. 可选：GPT 整盘
if [ "$MAKE_DISK" = 1 ]; then
    need sgdisk
    DISK=${OUT_ABS%.img}-disk.img
    SECTORS=$(( $(stat -c %s "$OUT_ABS") / 512 ))
    echo "创建 GPT 整盘镜像：$DISK（分区 1 从 2048 扇区起，长 $SECTORS 扇区）"
    rm -f "$DISK"
    truncate -s $(( (2048 + SECTORS + 2048) * 512 )) "$DISK"
    # 只放一个 ESP；末尾 2048 扇区留给备份 GPT。
    sgdisk --clear --set-alignment=2048 \
        --new=1:2048:$(( 2048 + SECTORS - 1 )) --typecode=1:ef00 --change-name=1:EFIBOOT \
        "$DISK" >/dev/null
    dd if="$OUT_ABS" of="$DISK" bs=512 seek=2048 conv=notrunc status=none
    sgdisk -p "$DISK" | sed -n '1,20p'
fi

# ---------------------------------------------------------------- 6. 汇总
echo
echo "=== 内容 ==="
mdir -/ -i "$OUT_ABS" ::/ | sed 's/^/  /'
echo
echo "=== 产物 ==="
ls -l "$OUT_ABS"
sha256sum "$OUT_ABS"
if [ "$MAKE_DISK" = 1 ]; then
    ls -l "${OUT_ABS%.img}-disk.img"
    sha256sum "${OUT_ABS%.img}-disk.img"
fi
echo
echo "写 U 盘（FAT 镜像写进 ESP 分区；只有整盘镜像才 dd 整盘）："
echo "  sudo dd if=$OUT_ABS of=/dev/sdX bs=4M conv=fsync"
