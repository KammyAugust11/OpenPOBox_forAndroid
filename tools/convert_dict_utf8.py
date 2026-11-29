#!/usr/bin/env python3
"""Convert a POBox/SKK-style text dictionary to UTF-8.

POBox dictionary exchange format (one entry per line):
    pattern<TAB>word[<TAB>{context}]

The pattern is ASCII (romaji reading); only the word/context fields carry
Japanese text. Source encodings in the wild:
  * fugodic (bundled with OpenPOBox 1.2.5) ... Shift_JIS  (verified bytes)
  * SKK dictionaries (SKK-JISYO etc.) ......... EUC-JP
  * OpenPOBox HTML/sources .................... EUC-JP

Usage:
    python3 convert_dict_utf8.py INPUT OUTPUT [--encoding auto|euc-jp|shift_jis]

Encoding detection (--encoding auto): per-line detection is NOT reliable
(some Shift_JIS lines also parse as valid EUC-JP and would mojibake), so
the script first picks a file-wide primary encoding - the candidate that
strictly decodes the most lines - then decodes each line with the primary
encoding, falling back to the other candidate, and finally to a lossy
decode (counted and reported; check the summary before shipping).

Output is UTF-8 with LF line endings.

NOTE: this produces a UTF-8 dictionary for the *future* UTF-8 engine.
The current engine build expects its native (SJIS/EUC) text format;
see README.md "Remaining issues".
"""

import argparse
import sys

CANDIDATES = ("euc-jp", "shift_jis")


def try_decode(raw: bytes, enc: str) -> str | None:
    try:
        return raw.decode(enc)
    except UnicodeDecodeError:
        return None


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("input")
    ap.add_argument("output")
    ap.add_argument("--encoding", default="auto",
                    choices=["auto", "euc-jp", "shift_jis"])
    args = ap.parse_args()

    with open(args.input, "rb") as fin:
        lines = [ln.rstrip(b"\r\n") for ln in fin]
    lines = [ln for ln in lines if ln]

    if args.encoding != "auto":
        primary = args.encoding
    else:
        scores = {
            enc: sum(1 for ln in lines if try_decode(ln, enc) is not None)
            for enc in CANDIDATES
        }
        primary = max(CANDIDATES, key=lambda e: scores[e])
        print(f"detection scores: {scores} -> primary: {primary}")

    fallbacks = 0
    failed = 0
    with open(args.output, "w", encoding="utf-8", newline="\n") as fout:
        for i, raw in enumerate(lines, 1):
            text = try_decode(raw, primary)
            if text is None:
                for enc in CANDIDATES:
                    if enc == primary:
                        continue
                    text = try_decode(raw, enc)
                    if text is not None:
                        fallbacks += 1
                        break
            if text is None:
                failed += 1
                print(f"WARN: undecodable line {i}: {raw[:40]!r}",
                      file=sys.stderr)
                text = raw.decode(primary, errors="replace")
            fout.write(text + "\n")

    print(f"converted {len(lines)} lines -> {args.output} "
          f"(primary: {primary}, fallback lines: {fallbacks}, "
          f"failed: {failed})")
    return 0 if failed == 0 else 2


if __name__ == "__main__":
    sys.exit(main())
