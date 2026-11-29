#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Build app/src/main/assets/pblex.bin, the conversion lexicon.

The sentence converter (app/src/main/cpp/engine/pbconv.c) needs what
the POBox dictionary does not have: a cost for every word and a cost
for every pair of adjacent word classes.  Both come from the open
source Mozc dictionary (BSD 3-Clause; its vocabulary derives from
IPAdic, see the licence notes in README.md).  This script downloads
the Mozc data files at a pinned commit and packs them into the one
binary file the engine maps into memory (format: engine/pblex.h).

Usage:
    python3 tools/build_lexicon.py [--src DIR] [--out FILE]

    --src DIR   directory holding the Mozc data files (they are
                downloaded into it when missing; default: a
                "mozc-data" directory next to this script)
    --out FILE  output file (default: the app's assets directory)

Only the Python standard library is used.  The output is the same
for the same input (no timestamps), so a rebuild can be verified by
comparing files.
"""
import argparse
import array
import os
import re
import struct
import sys
import urllib.request

# The Mozc revision the data is taken from.
MOZC_COMMIT = "add20269d1d3ad433139364dd6f5444c0f3a6c92"
MOZC_RAW = "https://raw.githubusercontent.com/google/mozc/" + MOZC_COMMIT + "/"
MOZC_FILES = (
    ["src/data/dictionary_oss/dictionary%02d.txt" % i for i in range(10)]
    + [
        "src/data/dictionary_oss/connection_single_column.txt",
        "src/data/dictionary_oss/id.def",
        "src/data/zero_query/zero_query.def",
    ]
)

# ---- what is kept -----------------------------------------------------
#
# The full dictionary has 1.28 million entries; most of them are
# proper nouns and rare katakana words.  A phone IME does not need
# all of them, and every entry costs storage, so the rare tail of
# each class is cut.  Costs are -500 * ln(probability): a word that
# costs 700 more is four times rarer.
COST_MAX = 9000             # nothing rarer than this is kept
COST_MAX_KATAKANA = 7500    # katakana written exactly as read
COST_MAX_PERSON = 6500      # person names
COST_MAX_PLACE = 7000       # place names
COST_MAX_PROPER = 7000      # other proper nouns, organisations

# Connection costs are stored in one byte: cost / MATRIX_SCALE.
MATRIX_SCALE = 60

# Next-word suggestions (see build_next()).
NEXT_PER_ID = 8
NEXT_SCORE_MAX = 2400
NEXT_WORD_COST_MAX = 7000

MAGIC = b"PBLX0002"
SURF_SAME = 0xFFFFFFFF      # the word is its reading, in hiragana
SURF_KATA = 0xFFFFFFFE      # the word is its reading, in katakana

HIRA_KEY = re.compile("[ぁ-ゖー]+")
HIRA_WORD = re.compile("[ぁ-ゖー]+")
# Zero-query candidates worth offering on a candidate strip: text,
# no emoji.
ZQ_TEXT = re.compile("[ぁ-ゖァ-ヺー一-鿿々"
                     "a-zA-Z0-9.@_\\-。、!?！？]+")


def fetch(src):
    os.makedirs(src, exist_ok=True)
    for rel in MOZC_FILES:
        dst = os.path.join(src, os.path.basename(rel))
        if os.path.exists(dst) and os.path.getsize(dst) > 0:
            continue
        sys.stderr.write("downloading %s\n" % rel)
        tmp = dst + ".part"
        with urllib.request.urlopen(MOZC_RAW + rel, timeout=300) as r, \
                open(tmp, "wb") as f:
            while True:
                buf = r.read(1 << 20)
                if not buf:
                    break
                f.write(buf)
        os.replace(tmp, dst)


def key_bytes(key):
    """Reading -> one byte per kana (hiragana U+3041.. -> 1..86,
    the long-vowel mark -> 87)."""
    out = bytearray()
    for ch in key:
        cp = ord(ch)
        out.append(87 if cp == 0x30FC else cp - 0x3040)
    return bytes(out)


def to_katakana(s):
    return "".join(chr(ord(c) + 0x60) if "ぁ" <= c <= "ゖ" else c
                   for c in s)


def load_ids(src):
    ids = {}
    with open(os.path.join(src, "id.def"), encoding="utf-8") as f:
        for line in f:
            line = line.rstrip("\n")
            if not line:
                continue
            num, pos = line.split(" ", 1)
            ids[int(num)] = pos.split(",")
    return ids


def load_matrix(src):
    with open(os.path.join(src, "connection_single_column.txt"),
              encoding="ascii") as f:
        dim = int(f.readline())
        vals = array.array("i", (int(x) for x in f))
    if len(vals) != dim * dim:
        raise SystemExit("connection matrix: %d values for dimension %d"
                         % (len(vals), dim))
    return dim, vals


def keep(pos, key, surface, cost):
    if cost > COST_MAX:
        return False
    if pos[1] == "固有名詞":
        if pos[2] == "人名":
            return cost <= COST_MAX_PERSON
        if pos[2] == "地域":
            return cost <= COST_MAX_PLACE
        return cost <= COST_MAX_PROPER
    if pos[0] == "名詞" and surface == to_katakana(key):
        return cost <= COST_MAX_KATAKANA
    return True


def load_entries(src, ids, dim):
    best = {}
    total = 0
    for i in range(10):
        path = os.path.join(src, "dictionary%02d.txt" % i)
        with open(path, encoding="utf-8") as f:
            for line in f:
                parts = line.rstrip("\n").split("\t")
                if len(parts) < 5:
                    continue
                key, lid, rid, cost, surface = parts[:5]
                total += 1
                lid = int(lid)
                rid = int(rid)
                cost = int(cost)
                if not HIRA_KEY.fullmatch(key) or len(key) > 40:
                    continue
                if not surface or "\t" in surface or "\n" in surface:
                    continue
                if lid >= dim or rid >= dim or lid not in ids:
                    continue
                if not keep(ids[lid], key, surface, cost):
                    continue
                cost = max(0, min(cost, 65535))
                ident = (key, surface, lid, rid)
                if ident not in best or cost < best[ident]:
                    best[ident] = cost
    entries = [(key_bytes(k), c, s, lid, rid, k)
               for (k, s, lid, rid), c in best.items()]
    # Reading order, then cheapest first; the rest only makes the
    # order (and so the file) reproducible.
    entries.sort(key=lambda e: (e[0], e[1], e[2], e[3], e[4]))
    sys.stderr.write("entries: %d of %d kept\n" % (len(entries), total))
    return entries


def is_function_word(pos):
    if pos[0] in ("助詞", "助動詞"):
        return True
    return pos[0] in ("動詞", "形容詞", "名詞") and pos[1] in ("非自立", "接尾")


def build_next(entries, ids, dim, matrix):
    """For every right-id, the function words most likely to follow
    a word of that class: particles after a noun, endings after an
    inflected form, ...  A word in a non-final form (the "mashi" of
    "mashita") is extended by the one that best completes it, so
    whole endings are offered."""
    pool = []
    for kb, cost, surface, lid, rid, key in entries:
        pos = ids[lid]
        if not is_function_word(pos) or surface != key:
            continue
        if cost > NEXT_WORD_COST_MAX or not HIRA_WORD.fullmatch(surface):
            continue
        # Classical and invariable auxiliaries (u, n, ji, mai ...)
        # are grammar glue, not something one picks from a strip.
        if pos[4].startswith("文語") or pos[4] == "不変化型":
            continue
        final = pos[5] in ("*", "基本形")
        pool.append((surface, lid, rid, cost, final))
    finals = [p for p in pool if p[4]]

    def conn(r, l):
        return matrix[r * dim + l]

    ext_cache = {}

    def extensions(r):
        if r not in ext_cache:
            scored = sorted((conn(r, p[1]) + p[3], p[0], p[2]) for p in finals)
            ext_cache[r] = scored[:2]
        return ext_cache[r]

    used = sorted({e[4] for e in entries})
    table = {}
    for r in used:
        scored = sorted((conn(r, p[1]) + p[3], i) for i, p in enumerate(pool))
        found = {}
        for score, i in scored[:40]:
            surface, lid, rid, cost, final = pool[i]
            if final:
                items = [(score, surface, rid)]
            else:
                items = [(score + s2, surface + w2, r2)
                         for s2, w2, r2 in extensions(rid)]
            for sc, word, wrid in items:
                if word not in found or sc < found[word][0]:
                    found[word] = (sc, wrid)
        ranked = sorted((sc, word, wrid) for word, (sc, wrid) in found.items())
        table[r] = [(word, wrid) for sc, word, wrid in ranked
                    if sc <= NEXT_SCORE_MAX][:NEXT_PER_ID]
    return table


def load_zero_query(src):
    rules = {}
    with open(os.path.join(src, "zero_query.def"), encoding="utf-8") as f:
        for line in f:
            line = line.rstrip("\n")
            if not line or line.startswith("#") or "\t" not in line:
                continue
            trigger, cands = line.split("\t", 1)
            words = [w for w in cands.split(",") if ZQ_TEXT.fullmatch(w)]
            if trigger and words:
                rules.setdefault(trigger, [])
                for w in words:
                    if w not in rules[trigger]:
                        rules[trigger].append(w)
    return sorted(rules.items())


class Pool:
    """NUL-terminated strings, each stored once."""

    def __init__(self):
        self.buf = bytearray()
        self.seen = {}

    def add(self, s):
        if s not in self.seen:
            self.seen[s] = len(self.buf)
            self.buf += s.encode("utf-8") + b"\0"
        return self.seen[s]


def pad4(b):
    return bytes(b) + b"\0" * (-len(b) % 4)


def build(src, out):
    ids = load_ids(src)
    dim, matrix = load_matrix(src)
    entries = load_entries(src, ids, dim)
    next_table = build_next(entries, ids, dim, matrix)
    zero_query = load_zero_query(src)

    pool = Pool()
    key_off = array.array("I")
    key_first = array.array("I")
    key_pool = bytearray()
    e_surf = array.array("I")
    e_lid = array.array("H")
    e_rid = array.array("H")
    e_cost = array.array("H")
    last = None
    for kb, cost, surface, lid, rid, key in entries:
        if kb != last:
            key_off.append(len(key_pool))
            key_first.append(len(e_surf))
            key_pool += kb
            last = kb
        if surface == key:
            e_surf.append(SURF_SAME)
        elif surface == to_katakana(key):
            e_surf.append(SURF_KATA)
        else:
            e_surf.append(pool.add(surface))
        e_lid.append(lid)
        e_rid.append(rid)
        e_cost.append(cost)
    nkeys = len(key_off)
    key_off.append(len(key_pool))
    key_first.append(len(e_surf))

    # Next-word table: per right-id a run of (word offset, word's
    # own right-id) pairs.
    next_off = array.array("I")
    next_items = array.array("I")
    for r in range(dim):
        next_off.append(len(next_items) // 2)
        for word, wrid in next_table.get(r, ()):
            next_items.append(pool.add(word))
            next_items.append(wrid)
    next_off.append(len(next_items) // 2)

    # Zero-query rules: (trigger offset, first candidate, count),
    # candidates as word offsets.
    zq_rules = array.array("I")
    zq_cands = array.array("I")
    for trigger, words in zero_query:
        zq_rules.append(pool.add(trigger))
        zq_rules.append(len(zq_cands))
        zq_rules.append(len(words))
        for w in words:
            zq_cands.append(pool.add(w))

    # Per class id: bit 0 = function word (particle, auxiliary,
    # dependent verb/adjective/noun, suffix).
    id_flags = bytearray(dim)
    for i, pos in ids.items():
        if i < dim and is_function_word(pos):
            id_flags[i] |= 1

    mat = bytearray(dim * dim)
    for i, v in enumerate(matrix):
        q = (max(v, 0) + MATRIX_SCALE // 2) // MATRIX_SCALE
        mat[i] = min(q, 255)

    if sys.byteorder != "little":
        for a in (key_off, key_first, e_surf, e_lid, e_rid, e_cost,
                  next_off, next_items, zq_rules, zq_cands):
            a.byteswap()

    sections = [
        pad4(key_off.tobytes()),
        pad4(key_first.tobytes()),
        pad4(key_pool),
        pad4(e_surf.tobytes()),
        pad4(e_lid.tobytes()),
        pad4(e_rid.tobytes()),
        pad4(e_cost.tobytes()),
        pad4(pool.buf),
        pad4(mat),
        pad4(next_off.tobytes()),
        pad4(next_items.tobytes()),
        pad4(zq_rules.tobytes()),
        pad4(zq_cands.tobytes()),
        pad4(id_flags),
    ]
    header_size = 8 + 4 * 24
    offsets = []
    pos = header_size
    for s in sections:
        offsets.append(pos)
        pos += len(s)
    header = MAGIC + struct.pack(
        "<24I",
        pos,                    # file size
        nkeys,
        len(e_surf),            # entries
        dim,
        MATRIX_SCALE,
        len(key_pool),
        len(pool.buf),
        len(next_items) // 2,
        len(zq_rules) // 3,
        len(zq_cands),
        *offsets,
    )
    assert len(header) == header_size
    os.makedirs(os.path.dirname(os.path.abspath(out)), exist_ok=True)
    tmp = out + ".part"
    with open(tmp, "wb") as f:
        f.write(header)
        for s in sections:
            f.write(s)
    os.replace(tmp, out)
    sys.stderr.write(
        "%s: %d bytes, %d readings, %d entries, %d next-word items, "
        "%d zero-query rules\n"
        % (out, pos, nkeys, len(e_surf), len(next_items) // 2,
           len(zq_rules) // 3))


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--src", default=os.path.join(here, "mozc-data"))
    ap.add_argument("--out", default=os.path.join(
        here, "..", "app", "src", "main", "assets", "pblex.bin"))
    args = ap.parse_args()
    fetch(args.src)
    build(args.src, args.out)


if __name__ == "__main__":
    main()
