#!/bin/sh
# Typo model, solo-process gates (fix127), host harness.
#
#   (a) rigau, model ON: 違う at the head of the list.
#   (b) rigau, model OFF: 違う absent (pre-model behaviour).
#   (c) kotoro, model ON (control): ところ present - the
#       transposition pass has no kunrei gate, so it must
#       work solo too.
#
# Why solo processes: queries_typo.tsv runs every row in ONE
# regtest_bin process, and its ktypo001 row (tukue, a kunrei
# spelling) sets the engine's sticky typed_kunrei_seen flag,
# switching the typed-spelling substitution pass on for every
# row below it.  The shipped ktypo003 probe (rigau -> 違う)
# therefore passed in the harness while the rescue never
# fired on device: in automatic mode (the engine default)
# the pass waits for a kunrei spelling, a hepburn typist
# never types one, and nothing set the mode explicitly.
# Each run below is its own regtest_bin invocation with a
# single query row and a fresh, empty learned table, so no
# row can prime another.
#
# The ON runs set POBOX_TYPO_KUNREI=1 to mirror exactly what
# the Android side does after fix127: nativeSetTypoModel(true)
# calls pobox_set_typo_kunrei(1) alongside
# pobox_set_typo_model(1) - the settings switch is the
# opt-in for the pass.  The OFF run sets neither variable
# (shipped defaults).
#
# Usage: sh regtest/typo_solo_gates.sh   (from the repo root)
# Exit: 0 = all gates pass, 1 = a gate failed, 3 = setup failure.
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

printf 'solo_rigau\ttypo_solo\tsearch\trigau\t\tfix127 solo probe: rigau alone in a fresh process (no priming rows).\n' > "$TMP/rigau.tsv"
printf 'solo_kotoro\ttypo_solo\tsearch\tkotoro\t\tfix127 solo control: transposition rescue has no kunrei gate.\n' > "$TMP/kotoro.tsv"

# ---- (a) rigau, model ON (kunrei always, as wired by fix127) ----
POBOX_TYPO_MODEL=1 POBOX_TYPO_KUNREI=1 POBOX_TYPO_TABLE=$TMP/on.typo "$BIN" \
    --dict "$DICT" --lexicon "$LEX" --queries "$TMP/rigau.tsv" \
    --mode snapshot --repeat 1 --out "$TMP/rigau_on.json" >/dev/null 2>&1
[ $? -eq 0 ] || note "(a)" FAIL
python3 - "$TMP/rigau_on.json" <<'PYEOF'
import json, sys
c = json.load(open(sys.argv[1]))['queries']['solo_rigau']['candidates']
ok = len(c) > 0 and c[0] == '違う'
print('    rigau ON: %d candidates, 違う rank %s'
      % (len(c), (c.index('違う') + 1) if '違う' in c else 'ABSENT'))
print('gate (a): ' + ('PASS' if ok else 'FAIL'))
sys.exit(0 if ok else 1)
PYEOF
[ $? -eq 0 ] || FAIL=1

# ---- (b) rigau, model OFF (shipped defaults) ----
POBOX_TYPO_TABLE=$TMP/off.typo "$BIN" \
    --dict "$DICT" --lexicon "$LEX" --queries "$TMP/rigau.tsv" \
    --mode snapshot --repeat 1 --out "$TMP/rigau_off.json" >/dev/null 2>&1
[ $? -eq 0 ] || note "(b)" FAIL
python3 - "$TMP/rigau_off.json" <<'PYEOF'
import json, sys
c = json.load(open(sys.argv[1]))['queries']['solo_rigau']['candidates']
ok = '違う' not in c
print('    rigau OFF: %d candidates, 違う %s'
      % (len(c), 'present (unexpected)' if not ok else 'absent'))
print('gate (b): ' + ('PASS' if ok else 'FAIL'))
sys.exit(0 if ok else 1)
PYEOF
[ $? -eq 0 ] || FAIL=1

# ---- (c) kotoro, model ON (control) ----
POBOX_TYPO_MODEL=1 POBOX_TYPO_KUNREI=1 POBOX_TYPO_TABLE=$TMP/ctl.typo "$BIN" \
    --dict "$DICT" --lexicon "$LEX" --queries "$TMP/kotoro.tsv" \
    --mode snapshot --repeat 1 --out "$TMP/kotoro_on.json" >/dev/null 2>&1
[ $? -eq 0 ] || note "(c)" FAIL
python3 - "$TMP/kotoro_on.json" <<'PYEOF'
import json, sys
c = json.load(open(sys.argv[1]))['queries']['solo_kotoro']['candidates']
ok = 'ところ' in c
print('    kotoro ON: %d candidates, ところ rank %s'
      % (len(c), (c.index('ところ') + 1) if ok else 'ABSENT'))
print('gate (c): ' + ('PASS' if ok else 'FAIL'))
sys.exit(0 if ok else 1)
PYEOF
[ $? -eq 0 ] || FAIL=1

if [ $FAIL -eq 0 ]; then echo "typo_solo_gates: ALL PASS"; else echo "typo_solo_gates: FAILURES"; fi
exit $FAIL
