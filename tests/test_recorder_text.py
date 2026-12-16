#!/usr/bin/env python3
"""Guard the recorder UI's font subset against text drift.

The UI fonts are generated subsets (``tools/gen_recorder_fonts.py``): a new
character in ``main/app_recorder_text.h`` without regenerating compiles fine
and renders as a blank box on the device. This check fails the static gate
instead:

* every printable code point of every string literal must appear in
  ``assets/fonts/rec_font_chars.txt`` (the inventory produced at generation time);
* a code point that is known *not* to be covered must stay absent, so the check
  cannot pass vacuously when the inventory is empty or the parser breaks.

It cannot prove the glyph bitmaps were rasterised correctly — that is the
generator's own check plus on-device verification.
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
TEXT_HEADER = ROOT / "main" / "app_recorder_text.h"
CHARS_TXT = ROOT / "assets" / "fonts" / "rec_font_chars.txt"
FONT_SOURCES = (
    ROOT / "assets" / "fonts" / "rec_font_12.c",
    ROOT / "assets" / "fonts" / "rec_font_14.c",
    ROOT / "assets" / "fonts" / "rec_font_44.c",
)

STRING_LITERAL_RE = re.compile(r'"(?:[^"\\\n]|\\.)*"')
INVENTORY_RE = re.compile(r"^U\+([0-9A-F]{4,6})\t")

# Deliberately not in the application text: a classic missing-glyph probe.
NEGATIVE_CONTROL = 0x9F98


def text_codepoints() -> set[int]:
    source = TEXT_HEADER.read_text(encoding="utf-8")
    points: set[int] = set()
    for literal in STRING_LITERAL_RE.findall(source):
        for char in literal[1:-1]:
            if char.isprintable():
                points.add(ord(char))
    return points


def inventory_codepoints() -> set[int]:
    points: set[int] = set()
    for line in CHARS_TXT.read_text(encoding="utf-8").splitlines():
        match = INVENTORY_RE.match(line)
        if match:
            points.add(int(match.group(1), 16))
    return points


def main() -> int:
    for path in (TEXT_HEADER, CHARS_TXT, *FONT_SOURCES):
        if not path.is_file():
            print(f"ERROR: missing {path.relative_to(ROOT)}", file=sys.stderr)
            return 1

    text = text_codepoints()
    inventory = inventory_codepoints()

    if not inventory:
        print("ERROR: font inventory is empty", file=sys.stderr)
        return 1
    if NEGATIVE_CONTROL in inventory:
        print(
            f"ERROR: inventory unexpectedly contains U+{NEGATIVE_CONTROL:04X}; "
            "the negative control must stay absent",
            file=sys.stderr,
        )
        return 1

    missing = sorted(text - inventory)
    if missing:
        detail = ", ".join(f"U+{point:04X} ({chr(point)!r})" for point in missing)
        print(
            "ERROR: application text uses code points the generated fonts do not "
            f"cover: {detail}\n"
            "run: python tools/gen_recorder_fonts.py",
            file=sys.stderr,
        )
        return 1

    print(
        f"Font coverage: PASS ({len(text)} text code points covered by "
        f"{len(inventory)} inventory entries)"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
