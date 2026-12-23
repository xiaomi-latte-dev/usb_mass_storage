#!/bin/bash
# 生成 efi.img：一个可以直接当 U 盘 ESP 用的 FAT32 镜像，里面放
#   shim(BOOTX64.EFI) -> grubx64.efi -> /grub.cfg 菜单
#   /USB_Mass_Storage.efi、/setup_var.efi（链式加载用）
#   /EFI/BOOT/mmx64.efi（MOK 管理器，grub 签名校验失败时由 shim 拉起）
#
# 思路：shim 用 Fedora 官方签名的那份（微软证书链，Secure Boot 打开也能过），
# 但它内嵌的 fedoraca 只认 Fedora 签的 grub，所以 grub 一律用上游
# grub-mkstandalone 现场生成、再用本仓库 MOK 签名。这样：
#   - MOK 已导入：shim 验 MOK 签名通过 -> 进 grub 菜单；
#   - MOK 没导入：shim 验签失败 -> 自动拉起 mmx64.efi 让用户导入证书。
#
# 用法：
#   scripts/make_efi_img.sh [-o OUT] [-s SIZE] [-c CACHE] [-k KEYDIR] [--cert FILE] [--refresh] [--disk]
#
#   -o, --out FILE     输出镜像，默认 efi.img（相对仓库根）
#   -s, --size SIZE    FAT 镜像大小，默认 64M
#   -c, --cache DIR    下载缓存目录，默认 build/efi-img-cache
#   -k, --key-dir DIR  MOK.key/MOK.crt/MOK.cer 所在目录，默认当前目录
#       --cert FILE    放进镜像根、给 mmx64 导入用的证书，默认取 --key-dir 下的
#                      MOK.cer（退回 MOK.crt）
#   -e, --efi FILE     USB_Mass_Storage.efi 路径，默认 <仓库根>/USB_Mass_Storage.efi
#       --grub FILE    用现成的 grubx64.efi，跳过 grub-mkstandalone
#       --refresh      重新下载（默认缓存命中就复用）
#       --disk         额外套一层 GPT 整盘镜像（OUT 同名加 -disk 后缀）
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
GRUB_EFI=
REFRESH=0
MAKE_DISK=0
DO_SIGN=1

# 上游地址（换版本只改这里）
SETUP_VAR_URL=https://github.com/datasone/setup_var.efi/releases/download/0.3.1/setup_var.efi
SHIM_URL=https://dl.fedoraproject.org/pub/fedora/linux/releases/45/Everything/x86_64/os/EFI/BOOT/BOOTX64.EFI
MMX64_URL=https://dl.fedoraproject.org/pub/fedora/linux/releases/45/Everything/x86_64/os/EFI/BOOT/mmx64.efi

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
        --grub)       [ $# -ge 2 ] || { echo "错误：$1 需要参数" >&2; exit 2; }; GRUB_EFI=$2; shift 2 ;;
        --grub=*)     GRUB_EFI=${1#*=}; shift ;;
        --refresh)    REFRESH=1; shift ;;
        --disk)       MAKE_DISK=1; shift ;;
        --no-sign)    DO_SIGN=0; shift ;;
        -h|--help)    usage; exit 0 ;;
        -*)           echo "错误：未知参数 $1" >&2; usage >&2; exit 2 ;;
        *)            echo "错误：多余的参数 $1" >&2; usage >&2; exit 2 ;;
    esac
done

for t in mformat mcopy mmd mkfs.vfat curl sha256sum; do need "$t"; done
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

# ---------------------------------------------------------------- 2. grub.cfg
# 镜像根上的 /grub.cfg 就是菜单本体，改这一份就行（不用重做镜像里的 grub）。
cat > "$WORK/grub.cfg" <<'GRUBCFG'
set timeout=5

menuentry "USB Mass Storage UEFI" {
    chainloader /USB_Mass_Storage.efi
}

menuentry "enable OTG - need disabled SecureBoot and reboot" {
    chainloader /setup_var.efi Setup:0x2a2=0x1
}

menuentry "disable OTG - need disabled SecureBoot and reboot" {
    chainloader /setup_var.efi Setup:0x2a2=0x3
}

menuentry "reboot" {
    reboot
}

menuentry "shutdown" {
    halt
}

menuentry "UEFI Firmware Setup" {
    fwsetup
}
GRUBCFG

# ---------------------------------------------------------------- 3. grubx64.efi
if [ -z "$GRUB_EFI" ]; then
    need grub-mkstandalone
    [ -d /usr/lib/grub/x86_64-efi ] || { echo "错误：缺 /usr/lib/grub/x86_64-efi（装 grub-efi-amd64-bin）" >&2; exit 1; }

    # 内嵌引导壳：先把 root 指到含 /grub.cfg 的盘，再读真正的菜单；
    # 否则 chainloader /USB_Mass_Storage.efi 会去 memdisk 里找路径。
    cat > "$WORK/loader.cfg" <<'LOADER'
search --no-floppy --file --set=root /grub.cfg
if [ "$root" = "" ]; then
    echo "找不到含 /grub.cfg 的分区"
    sleep 10
fi
configfile /grub.cfg
LOADER

    MODULES="normal search search_fs_file part_gpt part_msdos fat chain reboot halt efifwsetup all_video efi_gop font minicmd test echo ls cat sleep"
    echo "grub-mkstandalone 生成 grubx64.efi"
    grub-mkstandalone -O x86_64-efi -d /usr/lib/grub/x86_64-efi \
        --modules="$MODULES" --locales="" --themes="" --fonts="" \
        -o "$WORK/grubx64.efi" \
        "boot/grub/grub.cfg=$WORK/loader.cfg"
else
    cp -f "$GRUB_EFI" "$WORK/grubx64.efi"
    echo "使用现成 grub：$GRUB_EFI（它得自己会读 /grub.cfg）"
fi

# ---------------------------------------------------------------- 4. 签名
SIGN_ARGS=()
if [ -n "$KEY_DIR" ]; then
    SIGN_ARGS=(--key-dir "$KEY_DIR")
fi
if [ "$DO_SIGN" = 1 ]; then
    # 三个链式加载的二进制都得是 MOK 签的，否则 Secure Boot 下验签不过。
    for f in grubx64.efi USB_Mass_Storage.efi setup_var.efi; do
        "$REPO/scripts/sign.sh" "${SIGN_ARGS[@]}" "$WORK/$f"
    done
else
    echo "跳过签名（--no-sign）：只适用于 Secure Boot 关闭" >&2
fi

# ---------------------------------------------------------------- 5. FAT 镜像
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
mcopy -i "$OUT_ABS" "$WORK/grub.cfg"             ::/grub.cfg
if [ -f "$WORK/MOK.cer" ]; then
    mcopy -i "$OUT_ABS" "$WORK/MOK.cer"           ::/MOK.cer
fi

# ---------------------------------------------------------------- 6. 可选：GPT 整盘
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

# ---------------------------------------------------------------- 7. 汇总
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
