#!/usr/bin/env bash
# End-to-end automated build & security/integrity verification for all Oliware v0.23.0 custom firmwares.
# Usage: ./verify.sh [SIZES] [BPP]
set -euo pipefail

KIT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SIZES="${1:-18,22,26}"
BPP="${2:-4}"
TAG="${SIZES//,/-}"
PKG="${PLATFORMIO_PACKAGES_DIR:-$HOME/.platformio/packages}"
PENV_PYTHON="$HOME/.platformio/penv/bin/python"
[ -x "$PENV_PYTHON" ] || PENV_PYTHON=python3
ESPTOOL="$(ls -d "$PKG/tool-esptoolpy"*/esptool.py 2>/dev/null | head -n 1)"

if [ -z "$ESPTOOL" ]; then
    echo "ERROR: esptool.py not found under $PKG" >&2
    exit 1
fi

cd "$KIT"

echo "============================================================"
echo "[1/5] Building 3 firmware variants (sizes=$SIZES, bpp=$BPP)"
echo "============================================================"
./build_zh_cn.sh "$SIZES" "$BPP"

VERIFY_OTA_TOKEN="verify-ephemeral-ota-$(date +%s)"
VERIFY_DUMP_TOKEN="verify-ephemeral-dump-$(date +%s)"
TOOLCHAIN_NM="$(ls -d "$PKG/toolchain-xtensa-esp32s3"*/bin/xtensa-esp32s3-elf-nm 2>/dev/null | head -n 1)"

# 1a. Verify OTA + Full-Flash-Dump combined build
ENABLE_LAN_OTA=1 LAN_OTA_TOKEN="$VERIFY_OTA_TOKEN" \
ENABLE_FULL_FLASH_DUMP=1 FLASH_DUMP_TOKEN="$VERIFY_DUMP_TOKEN" \
    ./build_zh_cn_ws.sh "$SIZES" "$BPP"
if [ -n "$TOOLCHAIN_NM" ]; then
    "$TOOLCHAIN_NM" -u "$KIT/out-zhCN-ws/zh_cn_ws.o" | grep -q "esp_ota_end" || {
        echo "FAIL: zh_cn_ws.o does not directly reference esp_ota_end!" >&2; exit 1;
    }
fi
BIN_OTA="$KIT/out-zhCN-ws/Oliware-v0.23.0-zhCN-large-ws-ota-${TAG}.bin"
if ! LC_ALL=C grep -q "/api/ota" "$BIN_OTA" || ! LC_ALL=C grep -q "X-Dump-Token" "$BIN_OTA"; then
    echo "FAIL: OTA/Full-Dump markers missing from combined test image!" >&2
    exit 1
fi
INFO_OTA=$("$PENV_PYTHON" "$ESPTOOL" --chip esp32s3 image_info "$BIN_OTA")
echo "$INFO_OTA" | grep -q "Checksum: .* (valid)" || { echo "FAIL: Invalid checksum in OTA image"; exit 1; }
echo "$INFO_OTA" | grep -q "Validation Hash: .* (valid)" || { echo "FAIL: Invalid SHA256 hash in OTA image"; exit 1; }
rm -f "$BIN_OTA"

# 1b. Build standard WS variant last so out-zhCN-ws/firmware.elf/map/zh_cn_ws.o match the clean standard bin
./build_zh_cn_ws.sh "$SIZES" "$BPP"

BIN_PURE="$KIT/out-zhCN-large/Oliware-v0.23.0-zhCN-large-${TAG}.bin"
BIN_WS="$KIT/out-zhCN-ws/Oliware-v0.23.0-zhCN-large-ws-${TAG}.bin"

echo "============================================================"
echo "[2/5] Validating ESP32-S3 image checksums & SHA256 headers"
echo "============================================================"
for f in "$BIN_PURE" "$BIN_WS"; do
    echo "  Checking $(basename "$f")..."
    INFO=$("$PENV_PYTHON" "$ESPTOOL" --chip esp32s3 image_info "$f")
    echo "$INFO" | grep -q "Entry point: 4037" || { echo "FAIL: Unexpected entry point in $f"; exit 1; }
    echo "$INFO" | grep -q "Checksum: .* (valid)" || { echo "FAIL: Invalid checksum in $f"; exit 1; }
    echo "$INFO" | grep -q "Validation Hash: .* (valid)" || { echo "FAIL: Invalid SHA256 hash in $f"; exit 1; }
done
echo "  ALL images valid!"

echo "============================================================"
echo "[3/5] Security assertions (no OTA/token/full-dump leakage in standard builds)"
echo "============================================================"
for f in "$BIN_PURE" "$BIN_WS" "$KIT/out-zhCN-ws/firmware.elf"; do
    if LC_ALL=C grep -q "/api/ota" "$f"; then
        echo "FAIL: /api/ota string leaked into non-OTA artifact: $f" >&2
        exit 1
    fi
    if LC_ALL=C grep -q "X-Dump-Token" "$f"; then
        echo "FAIL: X-Dump-Token leaked into non-full-dump artifact: $f" >&2
        exit 1
    fi
    if LC_ALL=C grep -q "$VERIFY_OTA_TOKEN" "$f" || LC_ALL=C grep -q "$VERIFY_DUMP_TOKEN" "$f"; then
        echo "FAIL: ephemeral token leaked into standard artifact: $f" >&2
        exit 1
    fi
done
echo "  Security assertions PASS!"

echo "============================================================"
echo "[4/5] Running cross-version symbol fingerprint verification"
echo "============================================================"
python3 "$KIT/zh_cn/discover_symbols.py" \
    "$KIT/out-zhCN-ws/firmware.elf" \
    "$KIT/out-zhCN-ws/firmware.map" \
    --out-header "$KIT/zh_cn/oli_symbols.h" \
    --verify-v0230

echo "============================================================"
echo "[5/5] Final Release Manifest (Sizes & SHA-256)"
echo "============================================================"
for f in "$BIN_PURE" "$BIN_WS"; do
    SZ=$(stat -f%z "$f")
    SHA=$(shasum -a 256 "$f" | awk '{print $1}')
    printf "  %-52s  %9d B  %s\n" "$(basename "$f")" "$SZ" "$SHA"
done
echo "ALL CHECKS PASSED!"
