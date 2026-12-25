#!/usr/bin/env bash
# Build enlarged-font Chinese (zh-CN) + lightweight read-only WebSocket telemetry (:8080/ws, /api/live, /mon)
# Usage: [STEAM_TEMP=200] ./build_zh_cn_ws.sh [SIZES] [BPP]
# Example: ./build_zh_cn_ws.sh 18,22,26 4
#          STEAM_TEMP=200 ./build_zh_cn_ws.sh 18,22,26 4
set -euo pipefail

KIT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SIZES="${1:-18,22,26}"
BPP="${2:-4}"
STEAM_TEMP="${STEAM_TEMP:-190}"
if ! [[ "$STEAM_TEMP" =~ ^[0-9]+$ ]] || [ "$STEAM_TEMP" -lt 175 ] || [ "$STEAM_TEMP" -gt 200 ]; then
    echo "ERROR: STEAM_TEMP must be an integer in [175, 200] C (got: $STEAM_TEMP)" >&2
    exit 1
fi
IFS=',' read -r SM_SIZE MD_SIZE LG_SIZE <<< "$SIZES"
OUT="$KIT/out-zhCN-ws"
PKG="${PLATFORMIO_PACKAGES_DIR:-$HOME/.platformio/packages}"
PENV_PYTHON="$HOME/.platformio/penv/bin/python"
[ -x "$PENV_PYTHON" ] || PENV_PYTHON=python3
PYTHON="${PYTHON:-$PENV_PYTHON}"

lines() { LINES_OUT=(); while IFS= read -r l; do [ -n "$l" ] && LINES_OUT+=("$l"); done < "$KIT/link/$1"; }
find_package() {
    local d
    for d in "$PKG/$1" "$PKG/$1"@*; do
        [ -f "$d/package.json" ] || continue
        if grep -q "\"version\": *\"$2\"" "$d/package.json"; then echo "$d"; return; fi
    done
    echo "${0##*/}: $1 $2 not found in $PKG" >&2
    exit 1
}
want() { sed -n "s/^$1 //p" "$KIT/link/packages.txt"; }

FRAMEWORK_DIR="${FRAMEWORK_DIR:-$(find_package framework-arduinoespressif32 "$(want framework-arduinoespressif32)")}"
TOOLCHAIN_DIR="${TOOLCHAIN_DIR:-$(find_package toolchain-xtensa-esp32s3 "$(want toolchain-xtensa-esp32s3)")}"
ESPTOOL_DIR="${ESPTOOL_DIR:-$(find_package tool-esptoolpy "$(want tool-esptoolpy)")}"
FRAMEWORK_DIR="$(cd "$FRAMEWORK_DIR" && pwd -P)"

if [ ! -f "$KIT/zh_cn/oli_symbols.h" ]; then
    echo "ERROR: $KIT/zh_cn/oli_symbols.h is missing. Run zh_cn/discover_symbols.py against an existing firmware ELF/map first." >&2
    exit 1
fi

echo "==> Step 1: Generating Chinese fonts (sizes=$SIZES, bpp=$BPP) & translation hooks..."
python3 "$KIT/zh_cn/gen_zh_cn.py" --sizes "$SIZES" --bpp "$BPP" --outdir "$KIT/zh_cn"

echo "==> Step 1.5: Packing /mon single-file Web SPA (gzip -> Flash DROM header)..."
python3 "$KIT/zh_cn/pack_mon_html.py" --src "$KIT/zh_cn/cuizhi-web.html" --out "$KIT/zh_cn/zh_cn_mon_gz.h" --copy-to "$OUT/cuizhi-web.html"

mkdir -p "$OUT"
echo "==> Step 2: Compiling zh_cn_fonts.c, zh_cn_patch.c & zh_cn_ws.cpp..."
CFLAGS=(-mlongcalls -ffunction-sections -fdata-sections -Os -Wall -I"$KIT/zh_cn")
"$TOOLCHAIN_DIR/bin/xtensa-esp32s3-elf-gcc" "${CFLAGS[@]}" -c "$KIT/zh_cn/zh_cn_fonts.c" -o "$OUT/zh_cn_fonts.o"
"$TOOLCHAIN_DIR/bin/xtensa-esp32s3-elf-gcc" "${CFLAGS[@]}" -c "$KIT/zh_cn/zh_cn_patch.c" -o "$OUT/zh_cn_patch.o"

# Reuse exact ESPAsyncWebServer C++ flags + Preferences include path
CXXFLAGS=()
while IFS= read -r f; do
    f="${f//@FRAMEWORK_DIR@/$FRAMEWORK_DIR}"
    f="${f//@TOOLCHAIN_DIR@/$TOOLCHAIN_DIR}"
    f="${f//@KIT@/$KIT}"
    CXXFLAGS+=("$f")
done < "$KIT/lgpl/compile/libESPAsyncWebServer.a.xtensa-esp32s3-elf-g++.flags"
CXXFLAGS+=("-I$KIT/lgpl/src/pkg/framework-arduinoespressif32@3.20014.231204/libraries/Preferences/src")
CXXFLAGS+=("-I$KIT/lgpl/src/pkg/framework-arduinoespressif32@3.20014.231204/libraries/LittleFS/src")
CXXFLAGS+=("-I$KIT/lgpl/src/pkg/framework-arduinoespressif32@3.20014.231204/libraries/Update/src")

ENABLE_LAN_OTA="${ENABLE_LAN_OTA:-0}"
LAN_OTA_TOKEN="${LAN_OTA_TOKEN:-}"
if [ "$ENABLE_LAN_OTA" = "1" ]; then
    if [ "${#LAN_OTA_TOKEN}" -lt 8 ]; then
        echo "ERROR: ENABLE_LAN_OTA=1 requires explicit LAN_OTA_TOKEN (>=8 chars), refusing default token!" >&2
        exit 1
    fi
    CXXFLAGS+=("-DENABLE_LAN_OTA=1" "-DLAN_OTA_TOKEN=\"$LAN_OTA_TOKEN\"")
    echo "    [LAN OTA] ENABLED (POST :8080/api/ota, custom token length=${#LAN_OTA_TOKEN})"
else
    CXXFLAGS+=("-DENABLE_LAN_OTA=0")
    echo "    [LAN OTA] disabled (set ENABLE_LAN_OTA=1 LAN_OTA_TOKEN=<secret> to enable)"
fi

ENABLE_FULL_FLASH_DUMP="${ENABLE_FULL_FLASH_DUMP:-0}"
FLASH_DUMP_TOKEN="${FLASH_DUMP_TOKEN:-}"
if [ "$ENABLE_FULL_FLASH_DUMP" = "1" ]; then
    if [ "${#FLASH_DUMP_TOKEN}" -lt 8 ]; then
        echo "ERROR: ENABLE_FULL_FLASH_DUMP=1 requires explicit FLASH_DUMP_TOKEN (>=8 chars)!" >&2
        exit 1
    fi
    CXXFLAGS+=("-DENABLE_FULL_FLASH_DUMP=1" "-DFLASH_DUMP_TOKEN=\"$FLASH_DUMP_TOKEN\"")
    echo "    [FULL FLASH DUMP] ENABLED (?part=full & nvs require X-Dump-Token)"
else
    CXXFLAGS+=("-DENABLE_FULL_FLASH_DUMP=0")
fi

ENABLE_SNTP="${ENABLE_SNTP:-1}"
CXXFLAGS+=("-DENABLE_SNTP=$ENABLE_SNTP")

cd "$KIT"
"$TOOLCHAIN_DIR/bin/xtensa-esp32s3-elf-g++" "${CXXFLAGS[@]}" -c "$KIT/zh_cn/zh_cn_ws.cpp" -o "$OUT/zh_cn_ws.o"

lines objects.txt;        OBJECTS=("${LINES_OUT[@]}")
lines archives.txt;       ARCHIVES=("${LINES_OUT[@]}")
lines framework-libs.txt; LIBS=("${LINES_OUT[@]}")
lines linkflags.txt;      LINKFLAGS=("${LINES_OUT[@]}")
lines elf2image.txt;      ELF2IMAGE=("${LINES_OUT[@]}")
lines libpath.txt;        LIBPATH=()
for d in "${LINES_OUT[@]}"; do LIBPATH+=(-L "$FRAMEWORK_DIR/$d"); done

WRAPFLAGS=(
    -Wl,--wrap=_k163b
    -Wl,--wrap=_k163e
    -Wl,--wrap=_k163d
    -Wl,--wrap=_k6c5
    -Wl,--wrap=snprintf
    -Wl,--wrap=vsnprintf
    -Wl,-u,zh_font_sm
    -Wl,-u,zh_font_md
    -Wl,-u,zh_font_lg
    -Wl,--wrap=_Z4loopv
    -Wl,--wrap=_ZN12WiFiSTAClass10disconnectEbb
    -Wl,--wrap=_ZN16WiFiGenericClass4modeE11wifi_mode_t
)

echo "==> Step 3: Relinking firmware.elf (with WS telemetry)..."
"$TOOLCHAIN_DIR/bin/xtensa-esp32s3-elf-g++" -o "$OUT/firmware.elf" \
    "${LINKFLAGS[@]}" "${WRAPFLAGS[@]}" \
    "-Wl,-Map=$OUT/firmware.map" \
    "${OBJECTS[@]}" "$OUT/zh_cn_patch.o" "$OUT/zh_cn_fonts.o" "$OUT/zh_cn_ws.o" \
    "${LIBPATH[@]}" \
    -Wl,--start-group "${ARCHIVES[@]}" "${LIBS[@]}" -Wl,--end-group

STEAM_SUFFIX=""
if [ "$STEAM_TEMP" != "190" ]; then
    STEAM_SUFFIX="-steam${STEAM_TEMP}"
fi
if [ "$ENABLE_LAN_OTA" = "1" ]; then
    BIN_OUT="$OUT/Oliware-v0.23.0-zhCN-large-ws-ota${STEAM_SUFFIX}-${SIZES//,/-}.bin"
else
    BIN_OUT="$OUT/Oliware-v0.23.0-zhCN-large-ws${STEAM_SUFFIX}-${SIZES//,/-}.bin"
fi
echo "==> Step 3.5: Expanding UI font line_heights in firmware.elf..."
python3 "$KIT/zh_cn/patch_small_lh.py" "$OUT/firmware.elf" "$OUT/firmware.map" "$SM_SIZE" "$MD_SIZE" "$LG_SIZE"

if [ "$STEAM_TEMP" != "190" ]; then
    echo "==> Step 3.6: Patching steam target temperature to ${STEAM_TEMP} C in firmware.elf..."
    python3 "$KIT/zh_cn/patch_steam_temp.py" "$OUT/firmware.elf" "$OUT/firmware.map" "$STEAM_TEMP"
else
    echo "==> Step 3.6: Steam target temperature = 190 C (default, unchanged)"
fi

echo "==> Step 4: Converting ELF to ESP32-S3 image..."
"$PYTHON" "$ESPTOOL_DIR/esptool.py" "${ELF2IMAGE[@]}" -o "$BIN_OUT" "$OUT/firmware.elf" > "$OUT/elf2image.log"

SHA=$("$PYTHON" -c 'import hashlib, sys; print(hashlib.sha256(open(sys.argv[1], "rb").read()).hexdigest())' "$BIN_OUT")
SIZE=$(stat -f%z "$BIN_OUT")
echo "==> SUCCESS!"
echo "    Output: $BIN_OUT"
echo "    Size  : $SIZE bytes"
echo "    SHA256: $SHA"
