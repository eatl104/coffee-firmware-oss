#!/usr/bin/env python3
"""
Adjust line_height & base_line of built-in LVGL v9 font structs inside firmware.elf
(before esptool elf2image) so enlarged Chinese glyphs across small/medium/large tiers
are never clipped vertically by LVGL's label bounding box. Does not modify any file in app/.

Usage: patch_small_lh.py <firmware.elf> <firmware.map> <sm_size> <md_size> <lg_size>
"""
import re
import struct
import sys

elf_path, map_path = sys.argv[1], sys.argv[2]
sm_size, md_size, lg_size = int(sys.argv[3]), int(sys.argv[4]), int(sys.argv[5])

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

# Map all 13 built-in LVGL v9 font structs to their native CJK fallback font
# and expand line_height/base_line where original line_height < CJK glyph size.
# Format: sym -> (orig_lh, new_lh_or_None, new_bl_or_None, fallback_sym)
targets = {
    # Small tier -> zh_font_sm
    "_k7ef":  (13, max(13, sm_size),     max(2, round(sm_size * 0.16)), "zh_font_sm"),
    "_k7f1":  (16, max(16, sm_size + 1), max(3, round(sm_size * 0.16)), "zh_font_sm"),
    "_k1024": (16, max(16, sm_size + 1), max(3, round(sm_size * 0.16)), "zh_font_sm"),
    # Medium tier -> zh_font_md
    "_k7f3":  (20, max(20, md_size),     max(3, round(md_size * 0.16)), "zh_font_md"),
    "_k7f5":  (22, max(22, md_size),     max(3, round(md_size * 0.16)), "zh_font_md"),
    "_k102a": (22, max(22, md_size),     max(4, round(md_size * 0.16)), "zh_font_md"),
    # Large tier -> zh_font_lg
    "_k7f7":  (24, max(24, lg_size),     max(4, round(lg_size * 0.16)), "zh_font_lg"),
    "_k102d": (27, max(27, lg_size),     max(5, round(lg_size * 0.16)), "zh_font_lg"),
    "_k7f9":  (29, None,                 None,                          "zh_font_lg"),
    "_k7fb":  (30, None,                 None,                          "zh_font_lg"),
    "_k7fd":  (45, None,                 None,                          "zh_font_lg"),
    "_k803":  (47, None,                 None,                          "zh_font_lg"),
    "_k805":  (55, None,                 None,                          "zh_font_lg"),
}

fb_addrs = {}
for fb_sym in ("zh_font_sm", "zh_font_md", "zh_font_lg"):
    m = re.search(rf"0x00000000(3c[0-9a-f]{{6}})\s+{fb_sym}\b", map_txt)
    if not m:
        print(f"  [error] fallback font symbol {fb_sym} not found in map!", file=sys.stderr)
        sys.exit(1)
    fb_addrs[fb_sym] = int(m.group(1), 16)

patched_lh = 0
patched_fb = 0
for sym, (orig_lh, new_lh, new_bl, fb_sym) in targets.items():
    m = re.search(rf"0x00000000(3c[0-9a-f]{{6}})\s+{sym}\b", map_txt)
    if not m:
        print(f"  [error] symbol {sym} not found in map!", file=sys.stderr)
        sys.exit(1)
    va = int(m.group(1), 16)
    foff = vaddr_to_foff(va)
    cur_fb = struct.unpack_from("<I", elf, foff + 4)[0]
    cur_lh, cur_bl = struct.unpack_from("<ii", elf, foff + 24)
    fb_va = fb_addrs[fb_sym]
    if cur_fb == fb_va:
        print(f"  Skipped {sym:6s} @ 0x{va:08X}: already patched (lh={cur_lh}px, fallback=0x{cur_fb:08X})")
        continue
    assert cur_lh == orig_lh, f"{sym} expected line_height={orig_lh}, got {cur_lh}"
    assert cur_fb == 0, f"{sym} expected fallback=NULL, got 0x{cur_fb:08X}"

    struct.pack_into("<I", elf, foff + 4, fb_va)
    patched_fb += 1

    lh_msg = f"lh={cur_lh:2d}px (kept)"
    if new_lh is not None and (new_lh != cur_lh or new_bl != cur_bl):
        struct.pack_into("<ii", elf, foff + 24, new_lh, new_bl)
        lh_msg = f"lh {cur_lh:2d}->{new_lh:2d}px, bl {cur_bl}->{new_bl}px"
        patched_lh += 1

    print(f"  Patched {sym:6s} @ 0x{va:08X}: {lh_msg}, fallback -> {fb_sym} (0x{fb_va:08X})")

with open(elf_path, "wb") as f:
    f.write(elf)
print(f"  Total font structs updated: fallback={patched_fb}, line_height={patched_lh}")
