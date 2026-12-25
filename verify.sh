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
echo "[1/6] Building 3 firmware variants (sizes=$SIZES, bpp=$BPP)"
echo "============================================================"
./build_zh_cn.sh "$SIZES" "$BPP"

VERIFY_OTA_TOKEN="verify-ephemeral-ota-$(date +%s)"
VERIFY_DUMP_TOKEN="verify-ephemeral-dump-$(date +%s)"
TOOLCHAIN_NM="$(ls -d "$PKG/toolchain-xtensa-esp32s3"*/bin/xtensa-esp32s3-elf-nm 2>/dev/null | head -n 1)"

# 1a. Verify OTA + Full-Flash-Dump combined build (preserve any pre-existing release OTA bin)
BIN_OTA="$KIT/out-zhCN-ws/Oliware-v0.23.0-zhCN-large-ws-ota-${TAG}.bin"
OTA_BACKUP=""
if [ -f "$BIN_OTA" ]; then
    OTA_BACKUP="$(mktemp "${TMPDIR:-/tmp}/oliware-ota-backup.XXXXXX")"
    cp -p "$BIN_OTA" "$OTA_BACKUP"
    echo "  [preserve] Backed up existing $(basename "$BIN_OTA") before ephemeral OTA test"
fi
restore_release_ota() {
    if [ -n "$OTA_BACKUP" ] && [ -f "$OTA_BACKUP" ]; then
        mv -f "$OTA_BACKUP" "$BIN_OTA"
        echo "  [preserve] Restored pre-existing $(basename "$BIN_OTA")"
        OTA_BACKUP=""
    fi
}
trap restore_release_ota EXIT

ENABLE_LAN_OTA=1 LAN_OTA_TOKEN="$VERIFY_OTA_TOKEN" \
ENABLE_FULL_FLASH_DUMP=1 FLASH_DUMP_TOKEN="$VERIFY_DUMP_TOKEN" \
    ./build_zh_cn_ws.sh "$SIZES" "$BPP"
if [ -n "$TOOLCHAIN_NM" ]; then
    "$TOOLCHAIN_NM" -u "$KIT/out-zhCN-ws/zh_cn_ws.o" | grep -q "esp_ota_end" || {
        echo "FAIL: zh_cn_ws.o does not directly reference esp_ota_end!" >&2; exit 1;
    }
fi
if ! LC_ALL=C grep -q "/api/ota" "$BIN_OTA" || ! LC_ALL=C grep -q "X-Dump-Token" "$BIN_OTA"; then
    echo "FAIL: OTA/Full-Dump markers missing from combined test image!" >&2
    exit 1
fi
INFO_OTA=$("$PENV_PYTHON" "$ESPTOOL" --chip esp32s3 image_info "$BIN_OTA")
echo "$INFO_OTA" | grep -q "Checksum: .* (valid)" || { echo "FAIL: Invalid checksum in OTA image"; exit 1; }
echo "$INFO_OTA" | grep -q "Validation Hash: .* (valid)" || { echo "FAIL: Invalid SHA256 hash in OTA image"; exit 1; }
rm -f "$BIN_OTA"
restore_release_ota

# 1b. Build standard WS variant last so out-zhCN-ws/firmware.elf/map/zh_cn_ws.o match the clean standard bin
./build_zh_cn_ws.sh "$SIZES" "$BPP"

BIN_PURE="$KIT/out-zhCN-large/Oliware-v0.23.0-zhCN-large-${TAG}.bin"
BIN_WS="$KIT/out-zhCN-ws/Oliware-v0.23.0-zhCN-large-ws-${TAG}.bin"

echo "============================================================"
echo "[2/6] Validating ESP32-S3 image checksums & SHA256 headers"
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
echo "[3/6] Security assertions (no OTA/token/full-dump leakage in standard builds)"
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
echo "[4/6] Running cross-version symbol fingerprint verification"
echo "============================================================"
python3 "$KIT/zh_cn/discover_symbols.py" \
    "$KIT/out-zhCN-ws/firmware.elf" \
    "$KIT/out-zhCN-ws/firmware.map" \
    --out-header "$KIT/zh_cn/oli_symbols.h" \
    --verify-v0230

echo "============================================================"
echo "[5/6] ELF stack-frame, DRAM budget & active --wrap= gates"
echo "============================================================"
TOOLCHAIN_BIN="$(dirname "$TOOLCHAIN_NM")"
python3 - "$KIT" "$TOOLCHAIN_BIN" <<'PYEOF'
import os, re, subprocess, sys

kit, tbin = sys.argv[1], sys.argv[2]
elf = os.path.join(kit, "out-zhCN-ws", "firmware.elf")
objdump = os.path.join(tbin, "xtensa-esp32s3-elf-objdump")
nm = os.path.join(tbin, "xtensa-esp32s3-elf-nm")
size_bin = os.path.join(tbin, "xtensa-esp32s3-elf-size")

errors = []

# 1. Collect all custom function symbols defined in zh_cn_ws.o and zh_cn_patch.o
custom_syms = set()
for obj_name in ("zh_cn_ws.o", "zh_cn_patch.o"):
    obj_path = os.path.join(kit, "out-zhCN-ws", obj_name)
    out = subprocess.check_output([nm, "--defined-only", obj_path], text=True)
    for line in out.splitlines():
        parts = line.split()
        if len(parts) >= 3 and parts[1] in ("T", "t", "W", "w"):
            custom_syms.add(parts[2])

# 2. Parse stack frame sizes (entry a1, <size>) in final linked firmware.elf
dis = subprocess.check_output([objdump, "-d", elf], text=True)
frames = {}
cur_fn = None
scan_left = 0
for line in dis.splitlines():
    if line.endswith(">:"):
        m = re.match(r"^[0-9a-f]+\s+<([^>]+)>:$", line)
        if m:
            cur_fn = m.group(1)
            scan_left = 4
        continue
    if scan_left > 0:
        m = re.search(r"\bentry\s+a1,\s*(0x[0-9a-fA-F]+|\d+)", line)
        if m:
            frames[cur_fn] = int(m.group(1), 0)
            scan_left = 0
        else:
            scan_left -= 1

# 2a. Strict stack-frame limits for loopTask & UI hot paths
tick_sz = frames.get("_ZL10zh_ws_tickv")
loop_sz = frames.get("__wrap__Z4loopv")
if tick_sz is None:
    errors.append("Missing _ZL10zh_ws_tickv in firmware.elf")
else:
    print(f"  [stack] _ZL10zh_ws_tickv     : {tick_sz:4d} B (limit 640 B)")
    if tick_sz > 640:
        errors.append(f"_ZL10zh_ws_tickv stack frame {tick_sz} B exceeds 640 B limit!")

if loop_sz is None:
    errors.append("Missing __wrap__Z4loopv in firmware.elf")
else:
    print(f"  [stack] __wrap__Z4loopv      : {loop_sz:4d} B (limit  64 B)")
    if loop_sz > 64:
        errors.append(f"__wrap__Z4loopv stack frame {loop_sz} B exceeds 64 B limit!")

max_wrap = ("", 0)
max_custom = ("", 0)
for fn, sz in frames.items():
    if fn.startswith("__wrap_"):
        if sz > max_wrap[1]:
            max_wrap = (fn, sz)
        if sz > 256:
            errors.append(f"Wrapper {fn} stack frame {sz} B exceeds 256 B limit!")
    if fn in custom_syms:
        if sz > max_custom[1]:
            max_custom = (fn, sz)
        if sz > 1536:
            errors.append(f"Custom function {fn} stack frame {sz} B exceeds 1536 B limit!")

print(f"  [stack] max __wrap_*         : {max_wrap[1]:4d} B ({max_wrap[0]}, limit 256 B)")
print(f"  [stack] max custom func      : {max_custom[1]:4d} B ({max_custom[0]}, limit 1536 B)")

# 3. Static DRAM budget (.dram0.data + .dram0.bss)
sz_out = subprocess.check_output([size_bin, "-A", elf], text=True)
dram_data = dram_bss = 0
for line in sz_out.splitlines():
    parts = line.split()
    if len(parts) >= 2:
        if parts[0] == ".dram0.data":
            dram_data = int(parts[1])
        elif parts[0] == ".dram0.bss":
            dram_bss = int(parts[1])
dram_total = dram_data + dram_bss
print(f"  [dram]  data+bss             : {dram_total:5d} B (data={dram_data}, bss={dram_bss}, limit 96000 B)")
if dram_total > 96000:
    errors.append(f"Static DRAM {dram_total} B exceeds 96000 B budget!")

# 4. Verify every -Wl,--wrap=<sym> in build_zh_cn_ws.sh AND build_zh_cn.sh is actually linked (non-GC'd)
for label, sh_name, elf_rel in (
    ("ws", "build_zh_cn_ws.sh", os.path.join("out-zhCN-ws", "firmware.elf")),
    ("pure", "build_zh_cn.sh", os.path.join("out-zhCN-large", "firmware.elf")),
):
    sh_txt = open(os.path.join(kit, sh_name), encoding="utf-8").read()
    cur_elf = os.path.join(kit, elf_rel)
    elf_nm = subprocess.check_output([nm, cur_elf], text=True)
    linked_text = set()
    for line in elf_nm.splitlines():
        parts = line.split()
        if len(parts) >= 3 and parts[1] in ("T", "t") and int(parts[0], 16) != 0:
            linked_text.add(parts[2])
    wraps = sorted(set(re.findall(r"-Wl,--wrap=([A-Za-z0-9_]+)", sh_txt)))
    for sym in wraps:
        wname = "__wrap_" + sym
        if wname not in linked_text:
            errors.append(f"Dead/GC'd wrapper in {sh_name}: {wname} is NOT linked in {elf_rel}!")
    print(f"  [wrap]  {label:4s} active wrappers : {len(wraps)}/{len(wraps)} linked ({', '.join(wraps)})")

# 4b. Pure-zhCN static DRAM budget
pure_sz_out = subprocess.check_output([size_bin, "-A", os.path.join(kit, "out-zhCN-large", "firmware.elf")], text=True)
p_data = p_bss = 0
for line in pure_sz_out.splitlines():
    parts = line.split()
    if len(parts) >= 2:
        if parts[0] == ".dram0.data":
            p_data = int(parts[1])
        elif parts[0] == ".dram0.bss":
            p_bss = int(parts[1])
print(f"  [dram]  pure data+bss        : {p_data + p_bss:5d} B (data={p_data}, bss={p_bss}, limit 96000 B)")
if (p_data + p_bss) > 96000:
    errors.append(f"Pure static DRAM {p_data + p_bss} B exceeds 96000 B budget!")

if errors:
    for e in errors:
        print(f"FAIL: {e}", file=sys.stderr)
    sys.exit(1)
print("  ELF stack/DRAM/wrap gates PASS!")
PYEOF

echo "============================================================"
echo "[6/6] Final Release Manifest (Sizes & SHA-256)"
echo "============================================================"
for f in "$BIN_PURE" "$BIN_WS"; do
    SZ=$(stat -f%z "$f")
    SHA=$(shasum -a 256 "$f" | awk '{print $1}')
    printf "  %-52s  %9d B  %s\n" "$(basename "$f")" "$SZ" "$SHA"
done
echo "ALL CHECKS PASSED!"
