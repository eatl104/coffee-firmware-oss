#!/usr/bin/env bash
# Build enlarged-font Chinese (zh-CN) Oliware v0.23.0 firmware using the official relink kit.
# Usage: [STEAM_TEMP=200] ./build_zh_cn.sh [SIZES] [BPP]
# Example: ./build_zh_cn.sh 18,22,26 4
#          STEAM_TEMP=200 ./build_zh_cn.sh 18,22,26 4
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
OUT="$KIT/out-zhCN-large"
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

if [ ! -f "$KIT/zh_cn/oli_symbols.h" ]; then
    echo "ERROR: $KIT/zh_cn/oli_symbols.h is missing. Run zh_cn/discover_symbols.py against an existing firmware ELF/map first." >&2
    exit 1
fi

echo "==> Step 1: Generating Chinese fonts (sizes=$SIZES, bpp=$BPP) & translation hooks..."
python3 "$KIT/zh_cn/gen_zh_cn.py" --sizes "$SIZES" --bpp "$BPP" --outdir "$KIT/zh_cn"

mkdir -p "$OUT"
echo "==> Step 2: Compiling zh_cn_fonts.c & zh_cn_patch.c with xtensa-esp32s3-elf-gcc..."
CFLAGS=(-mlongcalls -ffunction-sections -fdata-sections -Os -Wall -I"$KIT/zh_cn")
"$TOOLCHAIN_DIR/bin/xtensa-esp32s3-elf-gcc" "${CFLAGS[@]}" -c "$KIT/zh_cn/zh_cn_fonts.c" -o "$OUT/zh_cn_fonts.o"
"$TOOLCHAIN_DIR/bin/xtensa-esp32s3-elf-gcc" "${CFLAGS[@]}" -c "$KIT/zh_cn/zh_cn_patch.c" -o "$OUT/zh_cn_patch.o"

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
)

echo "==> Step 3: Relinking firmware.elf..."
cd "$KIT"
"$TOOLCHAIN_DIR/bin/xtensa-esp32s3-elf-g++" -o "$OUT/firmware.elf" \
    "${LINKFLAGS[@]}" "${WRAPFLAGS[@]}" \
    "-Wl,-Map=$OUT/firmware.map" \
    "${OBJECTS[@]}" "$OUT/zh_cn_patch.o" "$OUT/zh_cn_fonts.o" \
    "${LIBPATH[@]}" \
    -Wl,--start-group "${ARCHIVES[@]}" "${LIBS[@]}" -Wl,--end-group

STEAM_SUFFIX=""
if [ "$STEAM_TEMP" != "190" ]; then
    STEAM_SUFFIX="-steam${STEAM_TEMP}"
fi
BIN_OUT="$OUT/Oliware-v0.23.0-zhCN-large${STEAM_SUFFIX}-${SIZES//,/-}.bin"
echo "==> Step 3.5: Expanding UI font line_heights in firmware.elf to prevent vertical clipping..."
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
