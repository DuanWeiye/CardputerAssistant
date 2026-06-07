#!/bin/bash
# 编译 (可选烧录) Cardputer_CatM 固件。
# 用法: ./build.sh [-f <串口>]
#   ./build.sh                  仅编译
#   ./build.sh -f /dev/ttyACM0  编译并烧录到指定串口
#
# 注意: 下面的 ARDUINO / ESPTOOL / BOOT_APP 路径请按你自己的环境修改。
set -e

# ── 按你的环境修改这三行 ──
ARDUINO="$HOME/Downloads/arduino-1.8.19/arduino"
ESPTOOL="$HOME/.arduino15/packages/m5stack/tools/esptool_py/4.5.1/esptool.py"
BOOT_APP="$HOME/.arduino15/packages/m5stack/hardware/esp32/2.1.4/tools/partitions/boot_app0.bin"

# 脚本所在目录即 sketch 目录
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SKETCH="$SCRIPT_DIR/Cardputer_CatM.ino"
# 自定义分区表(partitions.csv): 保 OTA, 砍 SPIFFS, app 各 ~3.94MB
FQBN="m5stack:esp32:m5stack_cardputer:FlashSize=8M,PartitionScheme=custom"
BUILD_DIR="/tmp/cardputer_build"
OUT_BIN="$SCRIPT_DIR/cardputer.bin"

FLASH_PORT=""
while [[ $# -gt 0 ]]; do
    case "$1" in
        -f) FLASH_PORT="$2"; shift 2 ;;
        *)  echo "Usage: $0 [-f <port>]"; exit 1 ;;
    esac
done

if [[ -n "$FLASH_PORT" && ! -e "$FLASH_PORT" ]]; then
    echo "ERROR: 串口 $FLASH_PORT 不存在"; exit 1
fi

mkdir -p "$BUILD_DIR"

echo "=== Building Cardputer_CatM ==="
"$ARDUINO" --board "$FQBN" --pref build.path="$BUILD_DIR" --verify "$SKETCH"

BIN_SRC="$BUILD_DIR/Cardputer_CatM.ino.bin"
[ -f "$BIN_SRC" ] || { echo "ERROR: .bin not found at $BIN_SRC"; exit 1; }
cp "$BIN_SRC" "$OUT_BIN"
SIZE=$(stat -c%s "$OUT_BIN")
echo "=== Build done: $OUT_BIN ($SIZE bytes) ==="

VER=$(grep 'FIRMWARE_VERSION' "$SKETCH" | head -1 | sed 's/.*"\(.*\)".*/\1/')
echo "version.txt for OTA server: $VER $SIZE"

if [ -n "$FLASH_PORT" ]; then
    echo "=== Flashing to $FLASH_PORT ==="
    python3 "$ESPTOOL" --chip esp32s3 --port "$FLASH_PORT" --baud 921600 \
        --before default_reset --after hard_reset write_flash -z \
        --flash_mode dio --flash_freq 80m --flash_size 8MB \
        0x0000  "$BUILD_DIR/Cardputer_CatM.ino.bootloader.bin" \
        0x8000  "$BUILD_DIR/Cardputer_CatM.ino.partitions.bin" \
        0xe000  "$BOOT_APP" \
        0x10000 "$OUT_BIN"
    echo "=== Flash done ==="
fi
