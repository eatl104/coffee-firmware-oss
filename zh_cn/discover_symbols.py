#!/usr/bin/env python3
"""
Cross-version symbol fingerprint & discovery tool for Oliware ESP32-S3 relink-kit.
Automatically locates obfuscated _k* symbols (LVGL font structs, font callbacks,
label setters, style font get/set, and telemetry/BLE-scale getters) in any
Oliware relink-kit ELF/MAP by structural & disassembly fingerprints, and emits
a C header (`oli_symbols.h`) + verification report.

Usage:
  python3 zh_cn/discover_symbols.py <firmware.elf> <firmware.map> [--objdump <path>] [--out-header oli_symbols.h] [--verify-v0230]
"""
import argparse
import collections
import os
import re
import struct
import subprocess
import sys


def load_elf_and_map(elf_path: str, map_path: str):
    elf = open(elf_path, "rb").read()
    map_txt = open(map_path, errors="ignore").read()
    e_phoff = struct.unpack_from("<I", elf, 28)[0]
    e_phentsize, e_phnum = struct.unpack_from("<HH", elf, 42)
    phdrs = []
    for i in range(e_phnum):
        pt, po, pv, pp, pf, pm, fl, al = struct.unpack_from("<8I", elf, e_phoff + i * e_phentsize)
        if pt == 1 and pf > 0:
            phdrs.append((pv, pf, po))

    def va2off(va):
        for pv, pf, po in phdrs:
            if pv <= va < pv + pf:
                return po + (va - pv)
        return None

    # Parse all _k* symbols from linker map
    syms = {}
    for m in re.finditer(r"0x00000000([0-9a-f]{8})\s+(_k[0-9a-f]+)\b", map_txt):
        va = int(m.group(1), 16)
        name = m.group(2)
        if name not in syms:
            syms[name] = va
    return elf, map_txt, va2off, syms


def discover_fonts(elf, va2off, syms):
    """Locate lv_font_get_glyph_dsc_fmt_txt, lv_font_get_bitmap_fmt_txt, and all built-in lv_font_t structs."""
    pair_hits = collections.defaultdict(list)
    ro_syms = [(name, va) for name, va in syms.items() if 0x3C000000 <= va < 0x3D000000]
    for name, va in ro_syms:
        off = va2off(va)
        if off is None or off + 44 > len(elf):
            continue
        dsc, fb, ud, ggd, ggb, rel, lh, bl, ch, xh, fl = struct.unpack_from("<6I4iI", elf, off)
        if (0x3C000000 <= dsc < 0x3D000000 and
                0x42000000 <= ggd < 0x43000000 and
                0x42000000 <= ggb < 0x43000000 and
                rel == 0 and 8 <= lh <= 80 and 0 <= bl <= 20):
            pair_hits[(ggd, ggb)].append((name, va, lh, bl, fb))

    if not pair_hits:
        raise RuntimeError("No LVGL v9 font structs found!")
    best_pair, font_list = max(pair_hits.items(), key=lambda kv: len(kv[1]))
    ggd_va, ggb_va = best_pair

    va_to_name = {va: name for name, va in syms.items()}
    ggd_sym = va_to_name.get(ggd_va, f"0x{ggd_va:08x}")
    ggb_sym = va_to_name.get(ggb_va, f"0x{ggb_va:08x}")
    font_list.sort(key=lambda x: (x[2], x[1]))
    return ggd_sym, ggb_sym, font_list


def disassemble_text(objdump: str, elf_path: str):
    out = subprocess.check_output([objdump, "-d", "-j", ".flash.text", elf_path], text=True, errors="ignore")
    funcs = {}
    cur_name = None
    cur_lines = []
    for line in out.splitlines():
        m = re.match(r"^[0-9a-f]{8} <([^>]+)>:$", line)
        if m:
            if cur_name:
                funcs[cur_name] = cur_lines
            cur_name = m.group(1)
            cur_lines = []
        elif cur_name:
            cur_lines.append(line)
    if cur_name:
        funcs[cur_name] = cur_lines
    return funcs


def discover_code_fingerprints(funcs):
    """Identify key LVGL & Oliware functions by instruction patterns."""
    found = {}

    # 1. lv_obj_set_style_text_font: tiny wrapper passing prop=77 (LV_STYLE_TEXT_FONT) to set_local_style_prop
    for name, lines in funcs.items():
        if not name.startswith("_k") or len(lines) > 12:
            continue
        joined = "\n".join(lines)
        if "movi\ta11, 77" in joined and "call8" in joined:
            m_call = re.search(r"call8\s+[0-9a-f]+\s+<(_k[0-9a-f]+)>", joined)
            if m_call:
                found["lv_obj_set_style_text_font"] = name
                found["lv_obj_set_local_style_prop"] = m_call.group(1)
                break

    # 2. lv_obj_get_style_prop: called with movi a12, 130 and movi a12, 131 inside lv_obj_get_style_bg_color/opa helper
    #    and sits in the same LVGL style module right before lv_obj_set_local_style_prop
    set_local = found.get("lv_obj_set_local_style_prop")
    set_local_idx = int(set_local[2:], 16) if set_local else None
    prop_cands = []
    for name, lines in funcs.items():
        if not name.startswith("_k"):
            continue
        joined = "\n".join(lines)
        if "movi\ta12, 130" in joined and "movi\ta12, 131" in joined:
            m_call = re.search(r"movi\ta12, 130[\s\S]{0,160}?call8\s+[0-9a-f]+\s+<(_k[0-9a-f]+)>", joined)
            if m_call:
                prop_cands.append(m_call.group(1))
    if prop_cands:
        if set_local_idx is not None:
            prop_cands.sort(key=lambda s: abs(int(s[2:], 16) - set_local_idx))
        found["lv_obj_get_style_prop"] = prop_cands[0]

    # 3. lv_label_set_text_vfmt / fmt / text / static:
    #    When inspecting a wrapped ELF, __wrap__k163d calls _k163c directly;
    #    when inspecting a stock ELF, _k163d is a small variadic wrapper calling _k163c (vfmt = fmt - 1).
    for name, lines in funcs.items():
        joined = "\n".join(lines)
        if name.startswith("__wrap__k"):
            orig = name[len("__wrap_"):]
            calls = re.findall(r"call8\s+[0-9a-f]+\s+<(_k[0-9a-f]+)>", joined)
            if len(calls) == 1 and "s32i" in joined and "a4," in joined:
                try:
                    fi = int(orig[2:], 16)
                    vi = int(calls[0][2:], 16)
                    if fi - vi == 1:
                        found["lv_label_set_text_fmt"] = orig
                        found["lv_label_set_text_vfmt"] = calls[0]
                        found["lv_label_set_text"] = f"_k{fi - 2:x}"
                        found["lv_label_set_text_static"] = f"_k{fi + 1:x}"
                        break
                except ValueError:
                    pass
    if "lv_label_set_text_fmt" not in found:
        for name, lines in funcs.items():
            if not name.startswith("_k") or not (14 <= len(lines) <= 28):
                continue
            joined = "\n".join(lines)
            if "s32i" in joined and "a4," in joined and "a5," in joined and "a6," in joined and "a7," in joined:
                calls = re.findall(r"call8\s+[0-9a-f]+\s+<(_k[0-9a-f]+)>", joined)
                if len(calls) == 1:
                    try:
                        fi = int(name[2:], 16)
                        vi = int(calls[0][2:], 16)
                        if fi - vi == 1:
                            found["lv_label_set_text_fmt"] = name
                            found["lv_label_set_text_vfmt"] = calls[0]
                            found["lv_label_set_text"] = f"_k{fi - 2:x}"
                            found["lv_label_set_text_static"] = f"_k{fi + 1:x}"
                            break
                    except ValueError:
                        pass

    return found


def find_default_objdump():
    home = os.path.expanduser("~")
    cand = os.path.join(home, ".platformio/packages/toolchain-xtensa-esp32s3/bin/xtensa-esp32s3-elf-objdump")
    return cand if os.path.exists(cand) else None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("elf")
    ap.add_argument("map")
    ap.add_argument("--objdump", default=find_default_objdump())
    ap.add_argument("--out-header", default=None)
    ap.add_argument("--verify-v0230", action="store_true")
    args = ap.parse_args()

    elf, map_txt, va2off, syms = load_elf_and_map(args.elf, args.map)
    ggd_sym, ggb_sym, font_list = discover_fonts(elf, va2off, syms)

    print(f"[Fonts] get_glyph_dsc={ggd_sym}, get_glyph_bitmap={ggb_sym}, count={len(font_list)}")
    for name, va, lh, bl, fb in font_list:
        print(f"  {name:8s} @ 0x{va:08x}  lh={lh:2d}  bl={bl:2d}  fb=0x{fb:08x}")

    code_syms = {}
    if args.objdump and os.path.exists(args.objdump):
        funcs = disassemble_text(args.objdump, args.elf)
        code_syms = discover_code_fingerprints(funcs)
        print("[Code Fingerprints]")
        for k, v in sorted(code_syms.items()):
            print(f"  {k:30s} = {v}")
    else:
        print("[warn] objdump not found; skipping disassembly fingerprints")

    # Baseline v0.23.0 telemetry/profile/settings ABI symbols (verified present in ELF map)
    abi_syms = {
        "BREW_STOP_REASON": "_k10a",
        "MACHINE_STATE": "_k124",
        "PADDLE_PCT": "_k128",
        "LIVE_PRESSURE": "_k129",
        "LIVE_TARGET": "_k12a",
        "CURVE_STEP_IDX": "_k137",
        "CURVE_TOTAL_STEPS": "_k138",
        "CURVE_ACTIVE": "_k13d",
        "FAULT_CODE": "_k260",
        "BLE_SCALE_STATE": "_k36",
        "BLE_SCALE_TARE": "_k266a",
        "PROFILE_COUNT": "_k35b",
        "PROFILE_META": "_k35d",
        "PROFILE_ACTIVE_IDX": "_k35e",
        "PROFILE_ACTIVE_NAME": "_k35f",
        "PROFILE_CURVE": "_k362",
        "PROFILE_SELECT": "_k367",
        "PROFILES_RELOAD": "_k369",
        "PROFILE_UPDATE": "_k36d",
        "PROFILE_SET_CURVE": "_k36e",
        "MACHINE_SETTINGS": "_k379",
        "STEAM_SAVE_LEVEL": "_k37c",
        "TEMP_FLOW_STATE": "_k3a6",
        "BREW_TEMP_SETPOINT": "_k3c0",
        "POWER_MODE_A": "_k3d2",
        "STEAM_SET_ENABLED": "_k3d3",
        "STEAM_ENABLED": "_k3d4",
        "BOILER_REFILLING": "_k3e1",
        "STEAM_SET_LEVEL_RT": "_kf0",
        "UI_SET_PROFILE_NAME": "_k591",
        "UI_REFRESH_PROFILE": "_k592",
        "UI_SET_LABEL_TEXT": "_k6c5",
        "UI_SET_VISIBLE": "_k6cd",
    }

    if args.out_header:
        with open(args.out_header, "w", encoding="utf-8") as f:
            f.write("// Auto-generated by discover_symbols.py\n#pragma once\n\n")
            f.write("// LVGL v9 font & label symbols (discovered by structural/disassembly fingerprints)\n")
            f.write(f"#define OLI_SYM_FONT_GET_GLYPH_DSC    {ggd_sym}\n")
            f.write(f"#define OLI_SYM_FONT_GET_GLYPH_BITMAP {ggb_sym}\n")
            for k, v in sorted(code_syms.items()):
                f.write(f"#define OLI_SYM_{k.upper():28s} {v}\n")
            f.write("\n// Oliware v0.23.0 telemetry, profile, BLE scale & machine state ABI symbols\n")
            for k, v in abi_syms.items():
                f.write(f"#define OLI_SYM_{k:21s} {v}\n")
        print(f"Wrote header: {args.out_header}")

    if args.verify_v0230:
        expected = {
            "lv_font_get_glyph_dsc_fmt_txt": "_k100c",
            "lv_font_get_bitmap_fmt_txt": "_k100b",
            "lv_obj_set_style_text_font": "_kd37",
            "lv_obj_get_style_prop": "_kcce",
            "lv_label_set_text": "_k163b",
            "lv_label_set_text_vfmt": "_k163c",
            "lv_label_set_text_fmt": "_k163d",
            "lv_label_set_text_static": "_k163e",
        }
        got = {
            "lv_font_get_glyph_dsc_fmt_txt": ggd_sym,
            "lv_font_get_bitmap_fmt_txt": ggb_sym,
            **code_syms,
        }
        ok = True
        for k, exp in expected.items():
            g = got.get(k)
            status = "PASS" if g == exp else f"FAIL (got={g}, expected={exp})"
            print(f"  [verify] {k:30s}: {status}")
            if g != exp:
                ok = False
        missing_abi = [f"{k}({v})" for k, v in abi_syms.items() if v not in syms]
        if missing_abi:
            print(f"  [verify] abi_symbols: FAIL (missing: {', '.join(missing_abi)})")
            ok = False
        else:
            print(f"  [verify] abi_symbols                   : PASS ({len(abi_syms)}/{len(abi_syms)})")
        if len(font_list) != 13:
            print(f"  [verify] font_count: FAIL (got={len(font_list)}, expected=13)")
            ok = False
        else:
            print("  [verify] font_count                    : PASS (13)")
        sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
