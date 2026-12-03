#!/bin/sh
# Typo model v1 (learning) acceptance gates, host harness.
#
#   (a) promotion: scripted selections of three different
#       buried (o -> u) rescues across 2 epochs promote the
#       pair; a never-selected word with the pair (koukou)
#       lifts inside the approximate group, set unchanged.
#       (Probe pair re-chosen in the research edition:
#       (i -> u) is now a strong seed pair - see
#       docs/typo-model-v2.md.)
#   (b) isolation: a query with no 'o' typed keeps the
#       LEARN=0 candidate order byte-identically after the
#       teaching chain ran.
#   (c) cold start / (f) suite green: the main query set
#       diffs GREEN against the committed baseline with a
#       fresh, empty learned table (no epoch ever advances
#       in that run, so no pair can promote - this is the
#       permanent "empty table == v0" regression property).
#   (d) decay: after a > 300-epoch idle gap the count
#       halves on touch (exact counts asserted in the TSV
#       via tlcheckx) and the promotion drops.
#   (e) eviction: 130 pair inserts into the 128-entry cap
#       evict the two oldest lowest-count pairs.
#   (g) timing: the (c) run must show no TIMING HARD
#       FAILURE; medians are printed for eyeballing.
#
# Usage: sh regtest/typo_learn_gates.sh   (from the repo root)
# Exit: 0 = all gates pass, 1 = a gate failed, 3 = setup failure.
#
# Merged-line adaptation (fix118): the typo model defaults OFF
# here (it defaulted on on the 9080X line), so the learning
# runs below set POBOX_TYPO_MODEL=1 explicitly. The (c)+(f)
# main-suite run deliberately does NOT: it verifies the main
# suite stays green at the shipped default (model off, fresh
# empty table).
set -u
cd "$(dirname "$0")/.." || exit 3
BIN=regtest/regtest_bin
DICT=app/src/main/assets/fugodic-utf8.txt
LEX=app/src/main/assets/pblex.bin
make -C regtest >/dev/null || { echo "SETUP: harness build failed"; exit 3; }
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
FAIL=0
note() { echo "gate $1: $2"; [ "$2" = PASS ] || FAIL=1; }

# ---- (c) + (f) + (g): main suite, fresh empty table ----
POBOX_TYPO_TABLE=$TMP/main.typo "$BIN" --dict "$DICT" --lexicon "$LEX" \
    --queries regtest/queries.tsv --mode run \
    --out "$TMP/main.json" --timing warn > "$TMP/main_run.txt" 2>&1
if [ $? -eq 0 ]; then note "(c)+(f)" PASS; else note "(c)+(f)" FAIL; fi
if grep -q "TIMING HARD FAILURE" "$TMP/main_run.txt"; then
    note "(g)" FAIL
else
    note "(g)" PASS
    grep "regtest diff summary" "$TMP/main_run.txt" | sed 's/^/    /'
fi

# ---- (a) + (b): promotion + isolation ----
POBOX_TYPO_MODEL=1 POBOX_TYPO_LEARN=0 POBOX_TYPO_TABLE=$TMP/a0.typo "$BIN" --dict "$DICT" \
    --lexicon "$LEX" --queries regtest/queries_typolearn.tsv \
    --mode snapshot --repeat 1 --out "$TMP/a_base.json" >/dev/null 2>&1
# (the LEARN=0 baseline run exits 3 by design: tl_state's
# assertion cannot hold with learning off; the snapshot is
# still written and is what we compare against.)
POBOX_TYPO_MODEL=1 POBOX_TYPO_TABLE=$TMP/a1.typo "$BIN" --dict "$DICT" --lexicon "$LEX" \
    --queries regtest/queries_typolearn.tsv \
    --mode snapshot --repeat 1 --out "$TMP/a_after.json" >/dev/null 2>&1
[ $? -eq 0 ] || { note "(a)+(b)" FAIL; }
python3 - "$TMP/a_base.json" "$TMP/a_after.json" <<'PYEOF'
import json, sys
b = json.load(open(sys.argv[1]))['queries']
a = json.load(open(sys.argv[2]))['queries']
ok = True
for qid in ('tl_s_toukoo', 'tl_s_seikoo', 'tl_s_saikoo', 'tl_iso'):
    if b[qid]['candidates'] != a[qid]['candidates']:
        print('    %s: candidate list changed (isolation breach)' % qid)
        ok = False
bc, ac = b['tl_teach']['candidates'], a['tl_teach']['candidates']
if sorted(bc) != sorted(ac):
    print('    tl_teach: candidate SET changed')
    ok = False
ib, ia = bc.index('高校'), ac.index('高校')
if not (ia < ib and ia <= 1):
    print('    tl_teach: 高校 index %d -> %d (expected a lift to <= 1)' % (ib, ia))
    ok = False
print('gate (a)+(b): ' + ('PASS' if ok else 'FAIL'))
sys.exit(0 if ok else 1)
PYEOF
[ $? -eq 0 ] || FAIL=1

# ---- (d): decay ----
POBOX_TYPO_MODEL=1 POBOX_TYPO_TABLE=$TMP/d.typo "$BIN" --dict "$DICT" --lexicon "$LEX" \
    --queries regtest/queries_typolearn_decay.tsv \
    --mode snapshot --repeat 1 --out "$TMP/d.json" >/dev/null 2>&1
DECAY_EXIT=$?
python3 - "$TMP/d.json" <<'PYEOF'
import json, sys
q = json.load(open(sys.argv[1]))['queries']
plain = q['tl_d_plain']['candidates']
before = q['tl_d_before']['candidates']
main = q['tl_d_main']['candidates']
ok = (before != plain and sorted(before) == sorted(plain)
      and before.index('高校') < plain.index('高校')
      and main == plain)
print('gate (d): ' + ('PASS' if ok else 'FAIL'))
sys.exit(0 if ok else 1)
PYEOF
PY_OK=$?
if [ $PY_OK -ne 0 ]; then FAIL=1;
elif [ $DECAY_EXIT -ne 0 ]; then echo "gate (d): FAIL (tlcheckx run exit $DECAY_EXIT)"; FAIL=1; fi

# ---- (e): eviction ----
python3 - "$TMP/evict.tsv" <<'PYEOF'
import sys
pairs = [(chr(97 + a), chr(97 + b)) for a in range(26)
         for b in range(26) if a != b][:130]
rows = []
for r in range(13):
    notes = ';'.join('tnote:' + p[0] + p[1] for p in pairs[r * 10:(r + 1) * 10])
    pre = ('epoch:1;' + notes) if r == 0 else notes
    rows.append('tl_e_%02d\ttypolearn_evict\tsearch\thoradas\t%s\tTeach pairs.' % (r + 1, pre))
rows.append('tl_e_final\ttypolearn_evict\tsearch\thoradas\t'
            'tlgone:ab;tlgone:ac;tlcheck:ad:1:1;tlcheck:fe:1:1\t'
            'Eviction assertions.')
open(sys.argv[1], 'w').write('\n'.join(rows) + '\n')
PYEOF
POBOX_TYPO_MODEL=1 POBOX_TYPO_TABLE=$TMP/e.typo "$BIN" --dict "$DICT" --lexicon "$LEX" \
    --queries "$TMP/evict.tsv" \
    --mode snapshot --repeat 1 --out "$TMP/e.json" >/dev/null 2>&1
[ $? -eq 0 ] && note "(e)" PASS || note "(e)" FAIL

if [ $FAIL -eq 0 ]; then echo "typo_learn_gates: ALL PASS"; else echo "typo_learn_gates: FAILURES"; fi
exit $FAIL
