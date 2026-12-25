#!/usr/bin/env python3
"""
Patch Oliware v0.23.0 steam active target temperature (and standby upper limit)
inside firmware.elf before esptool elf2image, aligning with WPM 1.2.11 (200 C).

Safety invariants enforced:
  1. Target temperature is strictly clamped to [175, 200] C.
  2. The 213 C (0xD5) hard over-temperature cutoff in _k3e7 is verified intact
     and NEVER modified.
  3. Pattern matching asserts exactly one unique match between _k3a8 and _k3be
     and verifies _k3e7 instruction bytes before patching.

Usage: patch_steam_temp.py <firmware.elf> <firmware.map> <steam_temp_c>
"""
import re
import struct
import sys

if len(sys.argv) != 4:
    print("Usage: patch_steam_temp.py <firmware.elf> <firmware.map> <steam_temp_c>", file=sys.stderr)
    sys.exit(2)

elf_path, map_path = sys.argv[1], sys.argv[2]
target_c = int(sys.argv[3])

if not (175 <= target_c <= 200):
    print(f"  [error] STEAM_TEMP={target_c} out of safe range [175, 200] C!", file=sys.stderr)
    sys.exit(1)

standby_limit_c = max(190, target_c)

map_txt = open(map_path, errors="ignore").read()
elf = bytearray(open(elf_path, "rb").read())

# Parse ELF32 program headers to map vaddr -> file offset
e_phoff = struct.unpack_from("<I", elf, 28)[0]
e_phentsize, e_phnum = struct.unpack_from("<HH", elf, 42)
phdrs = []
for i in range(e_phnum):
    p_type, p_off, p_vaddr, p_paddr, p_filesz, p_memsz, p_flags, p_align = struct.unpack_from(
        "<8I", elf, e_phoff + i * e_phentsize
    )
    if p_type == 1 and p_filesz > 0:  # PT_LOAD
        phdrs.append((p_vaddr, p_filesz, p_off))

def vaddr_to_foff(va):
    for p_vaddr, p_filesz, p_off in phdrs:
        if p_vaddr <= va < p_vaddr + p_filesz:
            return p_off + (va - p_vaddr)
    raise RuntimeError(f"vaddr 0x{va:08X} not in PT_LOAD")

def find_sym(sym):
    m = re.search(rf"0x00000000(42[0-9a-f]{{6}})\s+{re.escape(sym)}\b", map_txt)
    if not m:
        print(f"  [error] symbol {sym} not found in map!", file=sys.stderr)
        sys.exit(1)
    return int(m.group(1), 16)

# 1. Locate steam active target getter between _k3a8 and _k3be:
#    l8ui   a2, a8, 0xa0   (22 08 a0)
#    movi   a9, 190 (0xbe) (92 a0 be)   <-- patch byte +5 (0xbe -> target_c)
#    movi   a8, 175 (0xaf) (82 a0 af)
#    movnez a8, a9, a2     (20 89 93)
va_start = find_sym("_k3a8")
va_end = find_sym("_k3be")
foff_start = vaddr_to_foff(va_start)
foff_end = vaddr_to_foff(va_end)
region = bytes(elf[foff_start:foff_end])

sig_prefix = bytes([0x22, 0x08, 0xA0, 0x92, 0xA0])
sig_suffix = bytes([0x82, 0xA0, 0xAF, 0x20, 0x89, 0x93])

matches = []
pos = 0
while True:
    idx = region.find(sig_prefix, pos)
    if idx < 0:
        break
    if idx + 12 <= len(region) and region[idx + 6 : idx + 12] == sig_suffix:
        matches.append(idx)
    pos = idx + 1

if len(matches) != 1:
    print(f"  [error] expected 1 steam target sequence between _k3a8 and _k3be, found {len(matches)}", file=sys.stderr)
    sys.exit(1)

target_imm_foff = foff_start + matches[0] + 5
target_imm_va = va_start + matches[0] + 5
cur_target = elf[target_imm_foff]
if cur_target not in (190, target_c):
    print(f"  [error] unexpected steam target byte 0x{cur_target:02X} at 0x{target_imm_va:08X}", file=sys.stderr)
    sys.exit(1)

# 2. Locate _k3e7 (steam upper limit getter):
#    +0:  entry  a1, 32       (36 41 00)
#    +3:  l32r   a2, [...]    (21 xx xx)
#    +6:  movi   a9, 213      (92 a0 d5)  <-- HARD CUTOFF: verify intact, NEVER modify
#    +9:  l8ui   a2, a2, 0xa0 (22 02 a0)
#    +12: movi   a8, 190      (82 a0 be)  <-- standby upper limit (+14: 0xbe -> standby_limit_c)
#    +15: movnez a8, a9, a2   (20 89 93)
va_k3e7 = find_sym("_k3e7")
foff_k3e7 = vaddr_to_foff(va_k3e7)

assert elf[foff_k3e7 : foff_k3e7 + 3] == bytes([0x36, 0x41, 0x00]), "_k3e7 entry mismatch"
assert elf[foff_k3e7 + 6 : foff_k3e7 + 9] == bytes([0x92, 0xA0, 0xD5]), "_k3e7 213 C hard cutoff mismatch!"
assert elf[foff_k3e7 + 9 : foff_k3e7 + 14] == bytes([0x22, 0x02, 0xA0, 0x82, 0xA0]), "_k3e7 standby movi mismatch"
assert elf[foff_k3e7 + 15 : foff_k3e7 + 18] == bytes([0x20, 0x89, 0x93]), "_k3e7 movnez mismatch"

standby_imm_foff = foff_k3e7 + 14
standby_imm_va = va_k3e7 + 14
cur_standby_lim = elf[standby_imm_foff]
if cur_standby_lim not in (190, standby_limit_c):
    print(f"  [error] unexpected _k3e7 standby limit byte 0x{cur_standby_lim:02X} at 0x{standby_imm_va:08X}", file=sys.stderr)
    sys.exit(1)

elf[target_imm_foff] = target_c
elf[standby_imm_foff] = standby_limit_c

# Post-patch safety verification
assert elf[foff_k3e7 + 6 : foff_k3e7 + 9] == bytes([0x92, 0xA0, 0xD5]), "213 C cutoff altered!"
assert elf[target_imm_foff] == target_c
assert elf[standby_imm_foff] == standby_limit_c

with open(elf_path, "wb") as f:
    f.write(elf)

print(
    f"  Patched steam target @ 0x{target_imm_va:08X}: {cur_target} C -> {target_c} C | "
    f"_k3e7 standby limit @ 0x{standby_imm_va:08X}: {cur_standby_lim} C -> {standby_limit_c} C | "
    f"hard cutoff: 213 C (intact)"
)
