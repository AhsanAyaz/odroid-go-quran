#!/usr/bin/env python3
"""Pre-render Mushaf-quality Arabic Surah names and UI labels as 4-bit alpha bitmaps."""

import json
from pathlib import Path
from PIL import Image, ImageDraw, ImageFont

ROOT = Path(__file__).resolve().parent.parent
FONT_PATH = ROOT / "assets" / "Amiri-Bold.ttf"
API_JSON = ROOT / "assets" / "surahs_api.json"
OUT_HEADER = ROOT / "include" / "arabic_assets.h"
PREVIEW_PNG = ROOT / "assets" / "preview.png"


def normalize_arabic(s: str) -> str:
    # Keep authentic tashkeel, normalize Quranic-specific codepoints that some
    # fonts render with quirky spacing into standard crisp Naskh equivalents.
    s = s.replace("\u0671", "\u0627")  # alif wasla -> alif
    s = s.replace("\u06e1", "\u0652")  # small high dotless head of khah -> sukun
    s = s.replace("\u0670", "")        # drop dagger alif if it collides, wait: Amiri handles \u0670 nicely!
    return s


def clean_surah_name(raw_name: str) -> str:
    # Strip the "سُورَةُ " prefix so only the Surah name itself is displayed (bigger & cleaner!)
    s = raw_name.strip()
    for prefix in ("سُورَةُ ", "سُورَة ", "سورة "):
        if s.startswith(prefix):
            s = s[len(prefix):].strip()
            break
    # Drop trailing genitive kasrah/tanwin-kasr that only existed due to "سُورَةُ" idafah
    while s and s[-1] in ("\u0650", "\u064D"):
        s = s[:-1]
    s = s.replace("\u0671", "\u0627")  # alif wasla -> alif (clearer for a 5yo)
    s = s.replace("\u06e1", "\u0652")  # Quranic sukun -> standard sukun
    return s


def render_bitmap(text: str, max_w: int, max_h: int, start_size: int) -> Image.Image:
    size = start_size
    while size >= 14:
        font = ImageFont.truetype(str(FONT_PATH), size)
        canvas = Image.new("L", (max_w * 2, max_h * 2), 0)
        draw = ImageDraw.Draw(canvas)
        draw.text(
            (max_w, max_h),
            text,
            fill=255,
            font=font,
            anchor="mm",
            direction="rtl",
            language="ar",
        )
        bbox = canvas.getbbox()
        if bbox is None:
            return Image.new("L", (2, 2), 0)
        w = bbox[2] - bbox[0]
        h = bbox[3] - bbox[1]
        if w <= max_w and h <= max_h:
            # Pad slightly to even width for clean 4-bit packing
            x0, y0, x1, y1 = bbox
            if (x1 - x0) % 2 == 1:
                x1 += 1
            return canvas.crop((x0, y0, x1, y1))
        size -= 2
    raise RuntimeError(f"Could not fit text: {text}")


def pack_4bit(img: Image.Image) -> bytes:
    w, h = img.size
    assert w % 2 == 0
    px = img.tobytes()
    out = bytearray((w // 2) * h)
    idx = 0
    for i in range(0, len(px), 2):
        hi = px[i] >> 4
        lo = px[i + 1] >> 4
        out[idx] = (hi << 4) | lo
        idx += 1
    return bytes(out)


def main():
    data = json.loads(API_JSON.read_text(encoding="utf-8"))["data"]
    assert len(data) == 114
    assert sum(s["numberOfAyahs"] for s in data) == 6236

    surah_imgs = []
    for s in data:
        ar_name = clean_surah_name(s["name"])
        img = render_bitmap(ar_name, max_w=276, max_h=72, start_size=54)
        surah_imgs.append((s, ar_name, img))

    ui_specs = [
        ("LBL_SURAH",      "سُورَة",             96, 36, 22),
        ("LBL_MAKKI",      "مَكِّيَّة",           88, 32, 18),
        ("LBL_MADANI",     "مَدَنِيَّة",          88, 32, 18),
        ("LBL_AYAT_PLUR",  "آيَات",              80, 38, 24),
        ("LBL_AYAT_SING",  "آيَة",               80, 38, 24),
        ("LBL_SHOW_AYAT",  "عَدَدُ الآيَات",      180, 34, 20),
        ("LBL_RECITER",    "مَشَارِي العَفَاسِي", 210, 34, 19),
        ("LBL_PLAYING",    "جَارِي التَّشْغِيل",  180, 32, 17),
        ("LBL_PAUSED",     "مُتَوَقِّف",          140, 32, 18),
        ("LBL_CONNECTING", "جَارِي الاتِّصَال...", 190, 32, 17),
        ("LBL_NO_AUDIO",   "بِدُونِ صَوْت",       160, 32, 17),
    ]
    ui_imgs = []
    for cname, text, mw, mh, sz in ui_specs:
        ui_imgs.append((cname, text, render_bitmap(text, mw, mh, sz)))

    # Save visual preview sheet so we can verify Arabic shaping & harakat
    prev = Image.new("RGB", (320, 480), (18, 22, 25))
    y = 12
    sample_idxs = [0, 1, 17, 35, 111, 113]
    for idx in sample_idxs:
        s, _, im = surah_imgs[idx]
        x = (320 - im.width) // 2
        colored = Image.new("RGB", im.size, (232, 226, 212))
        prev.paste(colored, (x, y), im)
        y += im.height + 12
    for cname, _, im in ui_imgs[:6]:
        x = (320 - im.width) // 2
        colored = Image.new("RGB", im.size, (212, 180, 100))
        prev.paste(colored, (x, y), im)
        y += im.height + 8
    prev.save(PREVIEW_PNG)

    # Emit C++ header
    blob = bytearray()
    surah_entries = []
    for s, ar_name, im in surah_imgs:
        packed = pack_4bit(im)
        off = len(blob)
        blob.extend(packed)
        surah_entries.append(
            (s["number"], s["numberOfAyahs"], s["revelationType"] == "Meccan", im.width, im.height, off, ar_name)
        )

    ui_entries = []
    for cname, text, im in ui_imgs:
        packed = pack_4bit(im)
        off = len(blob)
        blob.extend(packed)
        ui_entries.append((cname, im.width, im.height, off, text))

    print(f"Total packed 4-bit Arabic bitmap blob: {len(blob):,} bytes ({len(blob)/1024:.1f} KB)")

    lines = [
        "#pragma once",
        "#include <stdint.h>",
        "#include <pgmspace.h>",
        "",
        "struct ArBitmap {",
        "    uint16_t width;",
        "    uint16_t height;",
        "    uint32_t offset;",
        "};",
        "",
        "struct SurahMeta {",
        "    uint8_t number;",
        "    uint16_t ayahs;",
        "    bool isMeccan;",
        "    ArBitmap nameBmp;",
        "};",
        "",
        f"static const uint8_t ARABIC_BITMAP_BLOB[{len(blob)}] PROGMEM = {{",
    ]

    for i in range(0, len(blob), 24):
        chunk = blob[i : i + 24]
        lines.append("    " + ",".join(f"0x{b:02x}" for b in chunk) + ",")
    lines.append("};")
    lines.append("")

    for cname, w, h, off, text in ui_entries:
        lines.append(f"static constexpr ArBitmap {cname} = {{ {w}, {h}, {off} }}; // {text}")
    lines.append("")

    lines.append("static constexpr SurahMeta SURAHS[114] = {")
    for num, ayahs, is_meccan, w, h, off, ar_name in surah_entries:
        mk = "true" if is_meccan else "false"
        lines.append(f"    {{ {num:3d}, {ayahs:3d}, {mk:5s}, {{ {w:3d}, {h:2d}, {off:6d} }} }}, // {ar_name}")
    lines.append("};")
    lines.append("")

    OUT_HEADER.write_text("\n".join(lines), encoding="utf-8")
    print(f"Wrote {OUT_HEADER}")


if __name__ == "__main__":
    main()
