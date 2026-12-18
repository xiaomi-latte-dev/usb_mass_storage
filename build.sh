#!/usr/bin/env bash
set -e
BASE="$(cd "$(dirname "$0")" && pwd)"
cd "$BASE/edk2"
export WORKSPACE="$BASE/edk2"
export PACKAGES_PATH="$BASE"
export EDK_TOOLS_PATH="$BASE/edk2/BaseTools"
export PATH="$EDK_TOOLS_PATH/BinWrappers/PosixLike:$PATH"
export CLANG_BIN=/usr/bin/
export CLANG_HOST_BIN=/usr/bin/
source edksetup.sh BaseTools >/dev/null 2>&1
build -p "$BASE/UsbMassStoragePkg/UsbMassStoragePkg.dsc" -a X64 -t CLANGDWARF -b DEBUG
cp -f "$BASE/edk2/Build/UsbMassStoragePkg/DEBUG_CLANGDWARF/X64/USB_Mass_Storage.efi" "$BASE/USB_Mass_Storage.efi"
ls -la "$BASE/USB_Mass_Storage.efi"
