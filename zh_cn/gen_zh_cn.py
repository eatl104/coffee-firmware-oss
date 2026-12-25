#!/usr/bin/env python3
"""
Generate enlarged LVGL v9 Chinese (zh-CN) fonts and C relink hooks for Oliware v0.23.0.
Font sizes can be customized via --sizes (default: 17,22,28, which is +4px larger than zhCN-test1's 13,18,24).
"""
import argparse
import json
import os
import struct
from PIL import Image, ImageDraw, ImageFont

DEFAULT_FONT = "/System/Library/Fonts/Hiragino Sans GB.ttc"
FALLBACK_FONT = "/System/Library/Fonts/STHeiti Medium.ttc"
TRANS_JSON = os.path.join(os.path.dirname(os.path.abspath(__file__)), "translations.json")

# Curated high-frequency Chinese coffee vocabulary (origins, varietals, processes, flavors, recipes)
# so custom Chinese profile/bean names render cleanly on the 480px screen.
COFFEE_EXTRA_CHARS = (
    "耶加雪菲瑰夏花魁西达摩肯尼亚埃塞俄比亚哥伦比亚巴拿马西云南危地马拉哥斯达黎加洪都拉斯"
    "卢旺达苏门答腊曼特宁布隆迪也门牙买加蓝山波旁铁皮卡卡杜拉卡杜艾帕卡马拉粉红黄蜜黑蜜白蜜"
    "日晒水洗蜜处理厌氧酒桶发酵酵素水冲拼配单品豆种庄园微批次"
    "浅烘中浅中烘中深深烘极浅极深意式浓缩美式拿铁澳白卡布奇诺摩卡冰热冷萃手冲"
    "柑橘柠檬佛手柑茉莉白花玫瑰薰衣草白桃黄桃杏李草莓蓝莓覆盆子黑莓樱桃芒果百香果菠萝苹果梨"
    "葡萄干梅子话梅酒香红酒威士忌朗姆白兰地可可黑巧牛奶巧坚果杏仁榛子核桃花生焦糖太妃糖红糖蜂蜜"
    "奶油黄油香草烤面包饼干乌龙绿茶红茶伯爵茶姜糖肉桂香料"
    "高甜酸质明亮柔和清爽干净顺滑醇厚浓郁均衡余韵悠长回甘厚实层次丰富"
    "长萃短萃精萃变压变流拉杆闷蒸经典日常早安午后晚间特调配方测试专用推荐"
)

def c_escape(s: str) -> str:
    b = s.encode("utf-8")
    out = []
    for byte in b:
        if byte == 0x22: out.append('\\"')
        elif byte == 0x5C: out.append('\\\\')
        elif byte == 0x0A: out.append('\\n')
        elif byte == 0x0D: out.append('\\r')
        elif byte == 0x09: out.append('\\t')
        elif 0x20 <= byte < 0x7F: out.append(chr(byte))
        else: out.append(f'\\{byte:03o}')
    return '"' + "".join(out) + '"'

def render_lvgl_font_c(font_path: str, font_index: int, px_size: int, chars: list[str], bpp: int, sym_prefix: str) -> tuple[str, int]:
    font = ImageFont.truetype(font_path, size=px_size, index=font_index)
    ascent, descent = font.getmetrics()
    # Compute clean line_height & base_line
    base_line = max(2, round(px_size * 0.16))
    line_height = px_size

    codepoints = sorted(ord(c) for c in chars)
    range_start = codepoints[0]
    range_end = codepoints[-1]
    range_length = range_end - range_start + 1
    assert range_length <= 0xFFFF, f"range_length {range_length} exceeds uint16_t"
    unicode_list = [cp - range_start for cp in codepoints]

    bitmap_bytes = bytearray()
    glyph_dscs = [(0, 0, 0, 0, 0, 0)]  # glyph_id 0 is reserved

    max_val = (1 << bpp) - 1
    canvas_sz = px_size * 3
    origin_x = px_size
    origin_y = px_size  # baseline y on canvas

    for cp in codepoints:
        ch = chr(cp)
        # Render on grayscale canvas with baseline anchor 'ls'
        img = Image.new("L", (canvas_sz, canvas_sz), 0)
        draw = ImageDraw.Draw(img)
        draw.text((origin_x, origin_y), ch, fill=255, font=font, anchor="ls")
        bbox = img.getbbox()
        adv_px = font.getlength(ch)
        adv_w_fp4 = min(4095, max(16, int(round(adv_px * 16))))

        if bbox is None:
            glyph_dscs.append((len(bitmap_bytes), adv_w_fp4, 0, 0, 0, 0))
            continue

        x0, y0, x1, y1 = bbox
        box_w = x1 - x0
        box_h = y1 - y0
        # Clamp if needed
        if box_w > 255: box_w = 255; x1 = x0 + 255
        if box_h > 255: box_h = 255; y1 = y0 + 255

        # LVGL ofs_x = left bearing relative to pen x
        # LVGL ofs_y = distance from baseline to BOTTOM of glyph box (positive = above baseline, negative = below)
        ofs_x = max(-128, min(127, x0 - origin_x))
        ofs_y = max(-128, min(127, origin_y - y1))

        bmp_idx = len(bitmap_bytes)
        assert bmp_idx < (1 << 20), f"bitmap_index {bmp_idx} overflowed 20-bit limit!"

        # Pack pixels MSB-first, continuous bitstream across (box_w * box_h)
        crop = img.crop((x0, y0, x1, y1))
        pixels = list(crop.getdata())
        acc = 0
        bits_in_acc = 0
        for p in pixels:
            # Quantize 0..255 -> 0..max_val
            q = (p * max_val + 127) // 255
            acc = (acc << bpp) | q
            bits_in_acc += bpp
            if bits_in_acc == 8:
                bitmap_bytes.append(acc)
                acc = 0
                bits_in_acc = 0
        if bits_in_acc > 0:
            bitmap_bytes.append(acc << (8 - bits_in_acc))

        glyph_dscs.append((bmp_idx, adv_w_fp4, box_w, box_h, ofs_x, ofs_y))

    # Format C arrays
    lines = []
    lines.append(f"// Generated LVGL v9 CJK font: size={px_size}px, bpp={bpp}, glyphs={len(codepoints)}, bitmap={len(bitmap_bytes)}B")
    lines.append(f"static const uint8_t {sym_prefix}_bitmap[] = {{")
    for i in range(0, len(bitmap_bytes), 16):
        chunk = ", ".join(f"0x{b:02x}" for b in bitmap_bytes[i:i+16])
        lines.append(f"    {chunk},")
    lines.append("};\n")

    lines.append(f"static const lv_font_fmt_txt_glyph_dsc_t {sym_prefix}_glyph_dsc[] = {{")
    for bmp_idx, adv_w, bw, bh, ox, oy in glyph_dscs:
        lines.append(f"    {{ .bitmap_index = {bmp_idx}, .adv_w = {adv_w}, .box_w = {bw}, .box_h = {bh}, .ofs_x = {ox}, .ofs_y = {oy} }},")
    lines.append("};\n")

    lines.append(f"static const uint16_t {sym_prefix}_unicode_list[] = {{")
    for i in range(0, len(unicode_list), 12):
        chunk = ", ".join(f"0x{u:04x}" for u in unicode_list[i:i+12])
        lines.append(f"    {chunk},")
    lines.append("};\n")

    lines.append(f"static const lv_font_fmt_txt_cmap_t {sym_prefix}_cmaps[] = {{")
    lines.append(f"    {{")
    lines.append(f"        .range_start = 0x{range_start:x},")
    lines.append(f"        .range_length = {range_length},")
    lines.append(f"        .glyph_id_start = 1,")
    lines.append(f"        .unicode_list = {sym_prefix}_unicode_list,")
    lines.append(f"        .glyph_id_ofs_list = NULL,")
    lines.append(f"        .list_length = {len(unicode_list)},")
    lines.append(f"        .type = 3 /* LV_FONT_FMT_TXT_CMAP_SPARSE_TINY */")
    lines.append(f"    }}")
    lines.append("};\n")

    dsc_flags = 16 | (1 << 16) | (bpp << 25)
    lines.append(f"static const lv_font_fmt_txt_dsc_t {sym_prefix}_dsc = {{")
    lines.append(f"    .glyph_bitmap = {sym_prefix}_bitmap,")
    lines.append(f"    .glyph_dsc = {sym_prefix}_glyph_dsc,")
    lines.append(f"    .cmaps = {sym_prefix}_cmaps,")
    lines.append(f"    .kern_dsc = NULL,")
    lines.append(f"    .flags = 0x{dsc_flags:08x}u,")
    lines.append(f"    .cache = NULL")
    lines.append("};\n")

    lines.append(f"const oli_lv_font_t {sym_prefix} = {{")
    lines.append(f"    .dsc = &{sym_prefix}_dsc,")
    lines.append(f"    .fallback = NULL,")
    lines.append(f"    .user_data = NULL,")
    lines.append(f"    .get_glyph_dsc = OLI_SYM_FONT_GET_GLYPH_DSC,")
    lines.append(f"    .get_glyph_bitmap = OLI_SYM_FONT_GET_GLYPH_BITMAP,")
    lines.append(f"    .release_glyph = NULL,")
    lines.append(f"    .line_height = {line_height},")
    lines.append(f"    .base_line = {base_line},")
    lines.append(f"    .cap_height = 0,")
    lines.append(f"    .x_height = 0,")
    lines.append(f"    .flags = 0x0001ff00u")
    lines.append("};\n")

    total_sz = len(bitmap_bytes) + len(glyph_dscs) * 8 + len(unicode_list) * 2 + 24 + 24 + 44
    return "\n".join(lines), total_sz

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--font", default=DEFAULT_FONT)
    ap.add_argument("--font-index", type=int, default=3)
    ap.add_argument("--sizes", default="18,22,26", help="3 comma-separated pixel sizes: small,medium,large")
    ap.add_argument("--bpp", type=int, default=4, choices=[2, 4])
    ap.add_argument("--outdir", default=os.path.dirname(os.path.abspath(__file__)))
    args = ap.parse_args()

    font_path = args.font if os.path.exists(args.font) else FALLBACK_FONT
    sizes = [int(x.strip()) for x in args.sizes.split(",")]
    assert len(sizes) == 3, "Provide exactly 3 sizes: small,medium,large"

    with open(TRANS_JSON, "r", encoding="utf-8") as f:
        trans = json.load(f)

    fmt_pairs = sorted(trans["fmt"], key=lambda x: x[0].encode("utf-8"))
    static_pairs = sorted(trans["static"], key=lambda x: x[0].encode("utf-8"))
    # Merge translation chars + curated coffee vocabulary, ensuring 100% coverage of all translated non-ASCII chars
    char_set = set(trans["chars"])
    for _, zh in fmt_pairs + static_pairs:
        for ch in zh:
            if ord(ch) >= 0x80:
                char_set.add(ch)
    for ch in COFFEE_EXTRA_CHARS:
        if ord(ch) >= 0x80:
            char_set.add(ch)
    chars = sorted(char_set, key=ord)
    print(f"  Charset size: {len(chars)} unique non-ASCII chars (incl. coffee vocabulary)")

    # 1. Generate zh_cn_fonts.c
    header = """// Auto-generated enlarged LVGL v9 Chinese fonts for Oliware v0.23.0
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "zh_cn_types.h"

"""
    bodies = []
    total_bytes = 0
    for tag, sz in zip(["zh_font_sm", "zh_font_md", "zh_font_lg"], sizes):
        code, sz_b = render_lvgl_font_c(font_path, args.font_index, sz, chars, args.bpp, tag)
        bodies.append(code)
        total_bytes += sz_b
        print(f"  Generated {tag} ({sz}px, bpp={args.bpp}): {sz_b} bytes")

    with open(os.path.join(args.outdir, "zh_cn_fonts.c"), "w", encoding="utf-8") as f:
        f.write(header + "\n".join(bodies))
    print(f"Total font data size: {total_bytes} bytes ({total_bytes/1024:.1f} KB)")

    # 2. Generate zh_cn_types.h (driven by oli_symbols.h for cross-version migration)
    types_h = """#ifndef ZH_CN_TYPES_H
#define ZH_CN_TYPES_H
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "oli_symbols.h"

#define OLI_CAT2(a, b) a##b
#define OLI_CAT(a, b)  OLI_CAT2(a, b)
#define OLI_REAL(sym)  OLI_CAT(__real_, sym)
#define OLI_WRAP(sym)  OLI_CAT(__wrap_, sym)

typedef struct oli_lv_font_s oli_lv_font_t;

typedef struct {
    uint32_t bitmap_index : 20;
    uint32_t adv_w : 12;
    uint8_t box_w;
    uint8_t box_h;
    int8_t ofs_x;
    int8_t ofs_y;
} lv_font_fmt_txt_glyph_dsc_t;

typedef struct {
    uint32_t range_start;
    uint16_t range_length;
    uint16_t glyph_id_start;
    const uint16_t *unicode_list;
    const void *glyph_id_ofs_list;
    uint32_t list_length;
    uint32_t type;
} lv_font_fmt_txt_cmap_t;

typedef struct {
    const uint8_t *glyph_bitmap;
    const lv_font_fmt_txt_glyph_dsc_t *glyph_dsc;
    const lv_font_fmt_txt_cmap_t *cmaps;
    const void *kern_dsc;
    uint32_t flags;
    void *cache;
} lv_font_fmt_txt_dsc_t;

struct oli_lv_font_s {
    const void *dsc;
    const oli_lv_font_t *fallback;
    void *user_data;
    bool (*get_glyph_dsc)(const oli_lv_font_t *font, void *dsc_out, uint32_t letter, uint32_t letter_next);
    const void *(*get_glyph_bitmap)(void *g_dsc, void *draw_buf);
    void (*release_glyph)(const oli_lv_font_t *font, void *g_dsc);
    int32_t line_height;
    int32_t base_line;
    int32_t cap_height;
    int32_t x_height;
    uint32_t flags;
};

// Compile-time ABI checks matching Oliware v0.23.0 LVGL v9 binary layout
_Static_assert(sizeof(lv_font_fmt_txt_glyph_dsc_t) == 8, "glyph_dsc size must be 8");
_Static_assert(sizeof(lv_font_fmt_txt_cmap_t) == 24, "cmap size must be 24");
_Static_assert(sizeof(lv_font_fmt_txt_dsc_t) == 24, "dsc size must be 24");
_Static_assert(sizeof(oli_lv_font_t) == 44, "lv_font_t size must be 44");

extern bool OLI_SYM_FONT_GET_GLYPH_DSC(const oli_lv_font_t *font, void *dsc_out, uint32_t letter, uint32_t letter_next);
extern const void *OLI_SYM_FONT_GET_GLYPH_BITMAP(void *g_dsc, void *draw_buf);

extern const oli_lv_font_t zh_font_sm;
extern const oli_lv_font_t zh_font_md;
extern const oli_lv_font_t zh_font_lg;

#endif
"""
    with open(os.path.join(args.outdir, "zh_cn_types.h"), "w", encoding="utf-8") as f:
        f.write(types_h)

    # 3. Generate zh_cn_patch.c
    patch_lines = [
        "// Auto-generated Chinese (zh-CN) UI translation + enlarged-font hooks for Oliware v0.23.0",
        "#include <stdint.h>",
        "#include <stdbool.h>",
        "#include <stddef.h>",
        "#include <stdarg.h>",
        "#include <string.h>",
        "#include <stdio.h>",
        '#include "zh_cn_types.h"',
        "",
        "typedef struct { const char *en; const char *zh; } zh_pair_t;",
        "",
        "static const zh_pair_t k_fmt_table[] = {",
    ]
    for en, zh in fmt_pairs:
        patch_lines.append(f"    {{ {c_escape(en)}, {c_escape(zh)} }},")
    patch_lines.append("};\n")

    patch_lines.append("static const zh_pair_t k_static_table[] = {")
    for en, zh in static_pairs:
        patch_lines.append(f"    {{ {c_escape(en)}, {c_escape(zh)} }},")
    patch_lines.append("};\n")

    # Build O(1) first-byte bitmask for k_fmt_table so >95% of snprintf calls bypass binary search immediately
    fmt_mask = [0] * 8
    for en, _ in fmt_pairs:
        b0 = en.encode("utf-8")[0]
        fmt_mask[b0 >> 5] |= (1 << (b0 & 31))
    mask_str = ", ".join(f"0x{w:08x}u" for w in fmt_mask)
    patch_lines.append(f"static const uint32_t k_fmt_first_mask[8] = {{ {mask_str} }};\n")

    prof_prefixes = [
        ("Manual Pressure · ", "手动压力 · "),
        ("Manual Flow · ", "手动流量 · "),
        ("Classic · ", "经典意式 · "),
        ("Lever · ", "拉杆萃取 · "),
        ("Bloom · ", "闷蒸萃取 · "),
    ]
    prof_rows = []
    for en_p, zh_p in prof_prefixes:
        en_esc = c_escape(en_p)
        zh_esc = c_escape(zh_p)
        prof_rows.append(f"            {{ {en_esc}, sizeof({en_esc}) - 1, {zh_esc} }},")
    prof_table_c = "\n".join(prof_rows)

    patch_lines.append("""static const char *zh_lookup(const zh_pair_t *tbl, size_t n, const char *s) {
    if (!s || !s[0]) return s;
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = lo + ((hi - lo) >> 1);
        int cmp = strcmp(s, tbl[mid].en);
        if (cmp == 0) return tbl[mid].zh;
        if (cmp < 0) hi = mid;
        else lo = mid + 1;
    }
    return s;
}

static inline const char *tr_static(const char *s) {
    return zh_lookup(k_static_table, sizeof(k_static_table) / sizeof(k_static_table[0]), s);
}

static inline const char *tr_fmt(const char *s) {
    if (!s || !s[0]) return s;
    uint8_t c0 = (uint8_t)s[0];
    if ((k_fmt_first_mask[c0 >> 5] & (1u << (c0 & 31))) == 0) return s;
    return zh_lookup(k_fmt_table, sizeof(k_fmt_table) / sizeof(k_fmt_table[0]), s);
}

// Keep CJK fallback fonts alive against --gc-sections (linked via native lv_font_t.fallback in patch_small_lh.py)
const oli_lv_font_t * const zh_font_keep[3] __attribute__((used)) = {
    &zh_font_sm, &zh_font_md, &zh_font_lg
};

// Enlarge Bluetooth scale live weight label ("61.9 g", "0.0 g", "-0.2 g") to 30px bold (_k7fb)
extern const oli_lv_font_t _k7f1;
extern const oli_lv_font_t _k7f3;
extern const oli_lv_font_t _k7f5;
extern const oli_lv_font_t _k7f7;
extern const oli_lv_font_t _k7fb;
extern void OLI_SYM_LV_OBJ_SET_STYLE_TEXT_FONT(void *obj, const oli_lv_font_t *font, uint32_t selector);
extern const void *OLI_SYM_LV_OBJ_GET_STYLE_PROP(void *obj, uint32_t part, uint32_t prop);

// Optional weak hook implemented by zh_cn_ws.cpp to append live STA LAN IP onto the "About this firmware" subtitle
extern bool zh_format_about_ip(char *buf, size_t cap) __attribute__((weak));
static void *s_about_sub_label = NULL;

static bool is_scale_weight_text(const char *s) {
    if (!s) return false;
    const char *p = s;
    if (*p == '-') p++;
    if (*p < '0' || *p > '9') return false;
    while (*p >= '0' && *p <= '9') p++;
    if (*p != '.') return false;
    p++;
    if (*p < '0' || *p > '9') return false;
    p++;
    // Accept 1 or 2 decimal places (e.g. "61.9 g" or "36.25 g")
    if (*p >= '0' && *p <= '9') p++;
    return (p[0] == ' ' && p[1] == 'g' && p[2] == 0);
}

// Track enlarged weight label's original font so non-weight text ("--", status) restores cleanly
static struct { void *obj; const oli_lv_font_t *orig_font; } s_scale_font_slot = { NULL, NULL };

// 1. Wrap lv_label_set_text - copies string internally, so stack buffer is safe!
extern void OLI_REAL(OLI_SYM_LV_LABEL_SET_TEXT)(void *obj, const char *text);
extern int __real_snprintf(char *buf, size_t size, const char *fmt, ...);

// Called from zh_ws_tick() on main loopTask when STA IP becomes available or changes
void zh_refresh_about_ip_label(void) {
    if (!s_about_sub_label) return;
    char about_buf[64];
    if (zh_format_about_ip && zh_format_about_ip(about_buf, sizeof(about_buf))) {
        OLI_REAL(OLI_SYM_LV_LABEL_SET_TEXT)(s_about_sub_label, about_buf);
    } else {
        OLI_REAL(OLI_SYM_LV_LABEL_SET_TEXT)(s_about_sub_label, tr_static("About this firmware"));
    }
}

void OLI_WRAP(OLI_SYM_LV_LABEL_SET_TEXT)(void *obj, const char *text) {
    if (obj) {
        if (is_scale_weight_text(text)) {
            const oli_lv_font_t *cur = (const oli_lv_font_t *)OLI_SYM_LV_OBJ_GET_STYLE_PROP(obj, 0, 77);
            if (cur == &_k7f1 || cur == &_k7f3 || cur == &_k7f5 || cur == &_k7f7) {
                s_scale_font_slot.obj = obj;
                s_scale_font_slot.orig_font = cur;
                OLI_SYM_LV_OBJ_SET_STYLE_TEXT_FONT(obj, &_k7fb, 0);
            }
        } else if (obj == s_scale_font_slot.obj && s_scale_font_slot.orig_font != NULL) {
            const oli_lv_font_t *cur = (const oli_lv_font_t *)OLI_SYM_LV_OBJ_GET_STYLE_PROP(obj, 0, 77);
            if (cur == &_k7fb) {
                OLI_SYM_LV_OBJ_SET_STYLE_TEXT_FONT(obj, s_scale_font_slot.orig_font, 0);
            }
            s_scale_font_slot.obj = NULL;
            s_scale_font_slot.orig_font = NULL;
        }
    }
    if (obj && text && strcmp(text, "About this firmware") == 0) {
        s_about_sub_label = obj;
        if (zh_format_about_ip) {
            char about_buf[64];
            if (zh_format_about_ip(about_buf, sizeof(about_buf))) {
                OLI_REAL(OLI_SYM_LV_LABEL_SET_TEXT)(obj, about_buf);
                return;
            }
        }
    }
    const char *t = tr_static(text);
    if (t == text && text) {
        static const struct { const char *en; size_t len; const char *zh; } k_prof_pfx[] = {
""" + prof_table_c + """
        };
        for (size_t i = 0; i < sizeof(k_prof_pfx) / sizeof(k_prof_pfx[0]); i++) {
            if (strncmp(text, k_prof_pfx[i].en, k_prof_pfx[i].len) == 0) {
                char buf[96];
                __real_snprintf(buf, sizeof(buf), "%s%s", k_prof_pfx[i].zh, text + k_prof_pfx[i].len);
                OLI_REAL(OLI_SYM_LV_LABEL_SET_TEXT)(obj, buf);
                return;
            }
        }
    }
    OLI_REAL(OLI_SYM_LV_LABEL_SET_TEXT)(obj, t);
}

// 2. Wrap lv_label_set_text_static
extern void OLI_REAL(OLI_SYM_LV_LABEL_SET_TEXT_STATIC)(void *obj, const char *text);
void OLI_WRAP(OLI_SYM_LV_LABEL_SET_TEXT_STATIC)(void *obj, const char *text) {
    if (obj && text && strcmp(text, "About this firmware") == 0) {
        s_about_sub_label = obj;
        if (zh_format_about_ip) {
            char about_buf[64];
            if (zh_format_about_ip(about_buf, sizeof(about_buf))) {
                OLI_REAL(OLI_SYM_LV_LABEL_SET_TEXT)(obj, about_buf);
                return;
            }
        }
    }
    OLI_REAL(OLI_SYM_LV_LABEL_SET_TEXT_STATIC)(obj, tr_static(text));
}

// 3. Wrap lv_label_set_text_fmt -> forwards to lv_label_set_text_vfmt
extern void OLI_SYM_LV_LABEL_SET_TEXT_VFMT(void *obj, const char *fmt, va_list args);
void OLI_WRAP(OLI_SYM_LV_LABEL_SET_TEXT_FMT)(void *obj, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    OLI_SYM_LV_LABEL_SET_TEXT_VFMT(obj, tr_fmt(fmt), ap);
    va_end(ap);
}

// 4. Wrap vsnprintf & snprintf (only translates exact UI format strings in k_fmt_table)
extern int __real_vsnprintf(char *buf, size_t size, const char *fmt, va_list ap);
int __wrap_vsnprintf(char *buf, size_t size, const char *fmt, va_list ap) {
    return __real_vsnprintf(buf, size, tr_fmt(fmt), ap);
}

int __wrap_snprintf(char *buf, size_t size, const char *fmt, ...) {
    const char *tfmt = tr_fmt(fmt);
    va_list ap;
    va_start(ap, fmt);
    int r = __real_vsnprintf(buf, size, tfmt, ap);
    va_end(ap);
    return r;
}

// 5. Wrap stock ui_set_label_text (_k6c5):
// Stock _k58f only toggles HIDDEN on 0->1 BLE scale connect edge; if that edge fires
// during a quick-adjust overlay or page switch, s_weight_lbl stays HIDDEN until a profile switch.
// _k58f already gates on vis[7]==1 (idle + non-review) and s_flag_ef0==0 (non-overlay) before
// calling _k6c5(s_weight_lbl, "xx.x g"), so calling ui_set_visible(obj, true) here is a safe
// zero-cost no-op when already visible and immediately recovers stuck HIDDEN labels within 250ms.
extern bool OLI_REAL(OLI_SYM_UI_SET_LABEL_TEXT)(void *obj, const char *text);
extern bool OLI_SYM_UI_SET_VISIBLE(void *obj, bool visible);
extern int32_t OLI_SYM_MACHINE_STATE(void);
extern volatile uint8_t *OLI_SYM_BLE_SCALE_STATE(void);
bool OLI_WRAP(OLI_SYM_UI_SET_LABEL_TEXT)(void *obj, const char *text) {
    bool changed = OLI_REAL(OLI_SYM_UI_SET_LABEL_TEXT)(obj, text);
    if (obj && is_scale_weight_text(text) && OLI_SYM_MACHINE_STATE() == 0) {
        const volatile uint8_t *sc = OLI_SYM_BLE_SCALE_STATE();
        if (sc && sc[0] == 3) {
            const oli_lv_font_t *cur = (const oli_lv_font_t *)OLI_SYM_LV_OBJ_GET_STYLE_PROP(obj, 0, 77);
            if (cur == &_k7f1 || cur == &_k7f3 || cur == &_k7f5 || cur == &_k7f7 || cur == &_k7fb) {
                OLI_SYM_UI_SET_VISIBLE(obj, true);
            }
        }
    }
    return changed;
}
""")
    with open(os.path.join(args.outdir, "zh_cn_patch.c"), "w", encoding="utf-8") as f:
        f.write("\n".join(patch_lines))
    print("Generated zh_cn_types.h, zh_cn_fonts.c, zh_cn_patch.c successfully!")

if __name__ == "__main__":
    main()
