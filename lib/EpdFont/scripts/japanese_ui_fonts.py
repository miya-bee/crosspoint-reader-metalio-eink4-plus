"""Merge the bundled Japanese UI glyphs into Metalio's native 2-bit faces."""

import argparse
import gzip
import hashlib
import json
from pathlib import Path
import re

FACES = {
    "ubuntu_12_regular_2bit": (12, 400),
    "ubuntu_15_regular_2bit": (15, 400),
    "ubuntu_15_bold_2bit": (15, 700),
    "ubuntu_18_regular_2bit": (18, 400),
    "ubuntu_18_bold_2bit": (18, 700),
}
SOURCE_SHA256 = "5113756f8a3b5d01b2211025e267c50121e3b36f465b7bbaf3cdaf4c3430bfd0"
ASSET_NAME = "japanese-ui-glyphs.json.gz"


def characters(translations):
    # The translation generator's quoted strings contain the literal Unicode
    # characters. Metadata other than the display name is ASCII.
    return sorted({ord(c) for c in translations.read_text(encoding="utf-8")
                   if ord(c) >= 128 and not c.isspace()})


def rasterize(font_path, translations, asset):
    from PIL import ImageFont

    if hashlib.sha256(font_path.read_bytes()).hexdigest() != SOURCE_SHA256:
        raise ValueError("Unexpected Noto Sans JP source font revision")
    faces = {}
    for name, (size, weight) in FACES.items():
        font = ImageFont.truetype(str(font_path), round(size * 150 / 72))
        font.set_variation_by_axes([weight])
        missing = bytes(font.getmask(chr(0x10FFFF), mode="L"))
        glyphs = {}
        for cp in characters(translations):
            char = chr(cp)
            mask, (left, top) = font.getmask2(char, mode="L", anchor="ls")
            if bytes(mask) == missing:
                raise ValueError(f"{name}: missing glyph U+{cp:04X}")
            width, height = mask.size
            pixels = [value >> 6 for value in mask]
            # Crop after quantization: pixels rounded to zero are transparent.
            ink = [(i % width, i // width) for i, value in enumerate(pixels) if value]
            if ink:
                xs, ys = zip(*ink)
                x0, x1, y0, y1 = min(xs), max(xs) + 1, min(ys), max(ys) + 1
                pixels = [pixels[y * width + x] for y in range(y0, y1) for x in range(x0, x1)]
                left += x0
                top += y0
                width, height = x1 - x0, y1 - y0
            else:
                width = height = 0
                pixels = []
            pixels.extend([0] * (-len(pixels) % 4))
            packed = bytes((a << 6) | (b << 4) | (c << 2) | d
                           for a, b, c, d in zip(*(iter(pixels),) * 4))
            glyphs[cp] = [width, height, round(font.getlength(char) * 16), left, -top, packed.hex()]
        faces[name] = glyphs
    asset.write_bytes(gzip.compress(json.dumps(faces).encode("ascii"), mtime=0))


def merge_face(base, name, glyphs):
    bitmap = re.search(rf"({name}Bitmaps)\[(\d+)\] = \{{\n(.*?)^\}};", base, re.M | re.S)
    glyph = re.search(rf"({name}Glyphs)\[\] = \{{\n(.*?)^\}};", base, re.M | re.S)
    interval = re.search(rf"({name}Intervals)\[\] = \{{\n(.*?)^\}};", base, re.M | re.S)
    if not (bitmap and glyph and interval):
        raise ValueError(f"{name}: unrecognized native font format")
    base_rows = re.findall(r"^\s*(\{[^{}]+\},)", glyph[2], re.M)
    rows = {}
    for first, last, offset in re.findall(r"\{\s*(0x[0-9A-Fa-f]+),\s*(0x[0-9A-Fa-f]+),\s*(0x[0-9A-Fa-f]+)", interval[2]):
        first, last, offset = (int(x, 16) for x in (first, last, offset))
        for cp in range(first, last + 1):
            rows[cp] = base_rows[offset + cp - first]
    if len(rows) != len(base_rows):
        raise ValueError(f"{name}: native glyphs and intervals disagree")

    extra = bytearray()
    for cp, (width, height, advance, left, top, encoded) in glyphs.items():
        cp = int(cp)
        if cp in rows:
            continue
        data = bytes.fromhex(encoded)
        offset = int(bitmap[2]) + len(extra)
        rows[cp] = f"{{ {width}, {height}, {advance}, {left}, {top}, {len(data)}, {offset} }},"
        extra.extend(data)
    intervals = []
    for index, cp in enumerate(sorted(rows)):
        if intervals and intervals[-1][1] + 1 == cp:
            intervals[-1][1] = cp
        else:
            intervals.append([cp, cp, index])
    bitmap_rows = "\n".join("    " + ", ".join(f"0x{b:02X}" for b in extra[i:i + 16]) + ","
                            for i in range(0, len(extra), 16))
    glyph_rows = "\n".join("    " + rows[cp] for cp in sorted(rows))
    interval_rows = "\n".join(f"    {{ 0x{first:X}, 0x{last:X}, 0x{offset:X} }},"
                              for first, last, offset in intervals)
    base = base.replace(bitmap[0], f"{bitmap[1]}[{int(bitmap[2]) + len(extra)}] = {{\n{bitmap[3]}{bitmap_rows}\n}};")
    base = base.replace(glyph[0], f"{glyph[1]}[] = {{\n{glyph_rows}\n}};")
    base = base.replace(interval[0], f"{interval[1]}[] = {{\n{interval_rows}\n}};")
    count = rf"({name}Intervals,\s*)\d+,"
    base, updated = re.subn(count, lambda match: f"{match[1]}{len(intervals)},", base)
    if updated != 1:
        raise ValueError(f"{name}: could not update interval count")
    return base


def generate(source, translations, output):
    asset = source / ASSET_NAME
    faces = json.loads(gzip.decompress(asset.read_bytes()))
    expected = set(characters(translations))
    output.mkdir(parents=True, exist_ok=True)
    for name in FACES:
        if set(map(int, faces[name])) != expected:
            raise ValueError(f"{name}: Japanese translation changed; regenerate the UI glyph asset")
        base = (source / f"{name}.h").read_text(encoding="utf-8")
        path = output / f"{name}_ja.generated.h"
        content = merge_face(base, name, faces[name])
        if not path.exists() or content != path.read_text(encoding="utf-8"):
            path.write_text(content, encoding="utf-8", newline="\n")


try:
    Import("env")  # PlatformIO/SCons
except NameError:
    if __name__ == "__main__":
        parser = argparse.ArgumentParser(description=__doc__)
        parser.add_argument("source", type=Path)
        parser.add_argument("translations", type=Path)
        parser.add_argument("output", type=Path)
        parser.add_argument("--rasterize", type=Path, metavar="NOTO_SANS_JP")
        args = parser.parse_args()
        if args.rasterize:
            rasterize(args.rasterize, args.translations, args.source / ASSET_NAME)
        generate(args.source, args.translations, args.output)
else:
    project = Path(env.subst("$PROJECT_DIR"))
    output = Path(env.subst("$BUILD_DIR")) / "japanese_ui_fonts"
    generate(project / "lib/EpdFont/builtinFonts", project / "lib/I18n/translations/japanese.yaml", output)
    env.Append(CPPPATH=[str(output)])
