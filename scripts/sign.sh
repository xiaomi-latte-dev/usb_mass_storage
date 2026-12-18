#!/bin/bash
# 给 UEFI 产物做 Secure Boot 签名（本仓库 MOK）。
#
# 只处理自己的产物：已用同一份 MOK 签过的就跳过，没签过才补签。
# shim 和 grub 是 Fedora 的东西，这里不碰也不验签 —— shim 由微软签名，
# 它内嵌的 fedoraca 会替我们校验 grub 的签名。
#
# 用法：
#   scripts/sign.sh [--key-dir DIR] <FILE> [<OUT>]
#
#   --key-dir DIR  MOK.key / MOK.crt 所在目录，默认当前目录
#   FILE           要签名的文件
#   OUT            输出路径，默认原地签名
#
# 目录里没有 MOK 密钥、或没装 sbsign/sbverify 时只警告并跳过，
# 退出码仍为 0：签名是可选的，缺密钥不该让构建失败。
set -eu

usage() {
    awk 'NR > 1 { if ($0 == "set -eu") exit; sub(/^# ?/, ""); print }' "$0"
}

KEY_DIR=.
while [ $# -gt 0 ]; do
    case "$1" in
        --key-dir|-k)
            [ $# -ge 2 ] || { echo "错误：$1 需要参数" >&2; exit 2; }
            KEY_DIR=$2; shift 2 ;;
        --key-dir=*|-k=*)
            KEY_DIR=${1#*=}; shift ;;
        -h|--help)
            usage; exit 0 ;;
        --)
            shift; break ;;
        -*)
            echo "错误：未知参数 $1" >&2; usage >&2; exit 2 ;;
        *)
            break ;;
    esac
done

[ $# -ge 1 ] || { usage >&2; exit 2; }
SRC=$1
OUT=${2:-$SRC}

[ -f "$SRC" ] || { echo "错误：找不到 $SRC" >&2; exit 1; }

KEY=$KEY_DIR/MOK.key
CERT=$KEY_DIR/MOK.crt

# 先看密钥：没有就什么都不做。
if [ ! -f "$KEY" ] || [ ! -f "$CERT" ]; then
    echo "跳过签名：$KEY_DIR 下没有 MOK.key / MOK.crt（$SRC）" >&2
    exit 0
fi

if ! command -v sbsign >/dev/null 2>&1 || ! command -v sbverify >/dev/null 2>&1; then
    echo "跳过签名：未安装 sbsign / sbverify（efitools）：$SRC" >&2
    exit 0
fi

# 用仓库自己的证书判断，而不是 sbverify 默认的系统密钥环：
# 系统里通常没有 MOK 的私钥，默认校验会把签过的文件误判成未签名。
if sbverify --cert "$CERT" "$SRC" >/dev/null 2>&1; then
    echo "已由 MOK 签名，跳过：$SRC"
    if [ "$OUT" != "$SRC" ]; then
        cp -f "$SRC" "$OUT"
    fi
    exit 0
fi

# sbsign 其实支持 --output 指向源文件本身（先把整个文件读进内存，之后才
# open(O_TRUNC) 写回），这里仍然写临时文件再 mv：签名中途失败时不会把原产物
# 截断成半个文件。
TMP=$(mktemp "$(dirname -- "$OUT")/.sign-XXXXXX")
trap 'rm -f "$TMP"' EXIT

if ! sbsign --key "$KEY" --cert "$CERT" --output "$TMP" "$SRC"; then
    echo "错误：sbsign 失败：$SRC" >&2
    exit 1
fi

chmod "$(stat -c %a -- "$SRC")" "$TMP"
mv -f "$TMP" "$OUT"
trap - EXIT

if ! sbverify --cert "$CERT" "$OUT" >/dev/null 2>&1; then
    echo "错误：签名后校验失败：$OUT" >&2
    exit 1
fi

echo "已用 MOK 签名：$OUT"
