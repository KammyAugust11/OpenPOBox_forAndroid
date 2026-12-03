# Typo model v2 — research edition

(Developed on the 9080X line; merged into the public line
in fix118 — see docs/typo-model-v0.md for the merge note.)

Builds on v0 (docs/typo-model-v0.md) and v1
(docs/typo-model-v1.md). v1's learned tier, thresholds,
persistence format and settings switches are UNCHANGED.
v2 changes two things, both driven by the 2026-12-03
research (Aalto Typing37K confusion matrix built locally;
Baba & Suzuki, ACL 2012, as surveyed in the crazy-IME
research report):

A. The seed-plausible pair set is rebuilt from MEASURED
   substitution data and graded by measured strength.
B. A new error class is rescued: adjacent-syllable
   transpositions, via a bounded fallback variant pass.
   (Extended by v2.1, section B2: a saturation trigger
   plus window/pool eviction, so common-word
   transpositions — the kotoro class — surface too.)

Same global shape as v0/v1: the typo machinery only
REORDERS the approximate group (plus, for B, appends
fallback rescues under a strict trigger). Group leaders
and pinned (learning-dictionary / context) candidates
never move; the candidate set of the normal search never
changes.

## A. Seed table v2 (measured priors)

### Source data and caveats

The pair grades come from a confusion matrix extracted
from the Aalto Typing37K corpus (mobile typing sessions;
backspace-correction events; strict 1-for-1 substitutions
only): 26,113 substitutions over 586 ordered letter
pairs, from 184,110 correction events. The extraction
pipeline and full report live outside this repo
(~/workspace/typo-corpus); only the derived table is
checked in. Two caveats travel with the data:

- Population skew: in the corpus, Android Chrome reports
  keyCode 229 for most keys, so 48.6% of keystrokes carry
  no letter; the analysed population skews to
  iOS-Safari-like typists.
- English, not romaji: the task was English transcription.
  The matrix is a PRIOR for romaji typing, not ground
  truth; romaji-specific validation is still open.

Headline measurements: the top 30 pairs are all QWERTY-
adjacent; the v0 hand-built seed covered 59.7% of the
strict-substitution mass; direction is asymmetric —
i is an attractor (i->o 467, o->i 408, i->u 379) while
u<->o is weak (u->o 76, o->u 52).

### Generation method

Generator: tools/gen_typo_seed.py (reads the matrix JSON
from the corpus workspace; the corpus itself is NOT in
this repo). Output: app/src/main/cpp/engine/typo_seed.h,
a [26][27] grade table (row = typed letter, columns =
intended a-z plus the digit-neighbour column) with values
0 = not plausible, 1 = weak, 2 = strong. A pair is IN the
seed when any of these holds:

- measured count >= 50, or
- it is a vowel<->vowel pair (the vowel class is kept
  whole, per Baba & Suzuki: vowels are robust, consonants
  carry the errors — the class is cheap insurance), or
- it is a QWERTY-adjacency pair with measured count > 0.

Grade: strong when measured count >= 200, else weak.
The two measured holes in the v0 adjacency table,
s<->c and g<->d (stagger-offset neighbours), enter via
the count >= 50 rule. The only v0 seed pair dropped is
j->m (measured zero); every other zero-measure adjacency
pair was already absent or stays out by the > 0 rule.

Result: 184 graded pairs (27 strong, 157 weak), covering
79.5% of the strict-substitution mass (v0: 59.7%). The
remaining mass is mostly lexical/frequency substitutions
among frequent letters (t->a, a->t, ...) which a
position-independent pair prior should not chase.

### Tier numbering (candpen, group 2 primary key)

    0  learned (v1, promoted pairs)      — unchanged, top
    1  strong seed-plausible; also prefix-reach rescues,
       non-rescue candidates, digit-neighbour pairs
       (no measured digit data exists; kept at the old
       plausible level deliberately)
    2  weak seed-plausible
    3  transposition rescues (part B)
    4  implausible / other (length slips, multi-diffs,
       unmeasured pairs)

Learned stays above ALL seed tiers, as in v1. Direction
matters: grades are per ORDERED pair, so the measured
asymmetry (e.g. i->o strong, o->u weak) is expressed for
the first time; v0's table was symmetric.

## B. Syllable-transposition rescue

Baba & Suzuki (ACL 2012; 4,808 Japanese corrected pairs
from keystroke logs with autocomplete disabled) found
that in Japanese romaji typing, distance-2 SYLLABLE
transpositions are a dominant error class (kotoro for
tokoro): users type CV kana as a unit, so whole syllables
swap. v0/v1 could not rescue these — a swapped syllable
pair is two substitutions, outside the mismatch-1 scan.

### Mechanism

When the typo model is ON and the normal search
(exact + approximate segments) has collected FEWER THAN
10 candidates (counted before the kana fallback trio is
appended), a fallback pass runs. (v2.1 adds a second,
saturation trigger — section B2; the mechanism below
is unchanged.)

1. Split the query romaji into morae with a parser that
   mirrors the engine's own romaji->kana consumption
   exactly (same tables, same ん/n rules, sokuon from
   doubled consonants, x/l small-kana forms, "-" as the
   long-vowel mora). If the split fails anywhere, the
   query is ambiguous for this purpose: NO variants.
2. Generate at most 8 variants, each swapping one
   adjacent mora pair (only the first 8 boundaries are
   swapped; variants identical to the query are
   skipped).
3. Search each variant exactly (word segment).
   Rescued candidates are tagged tier 3: BELOW strong
   and weak seed substitutions, ABOVE implausible ones.
   Leaders and pinned candidates are untouched, as
   everywhere in the typo machinery.

Switch: pobox_set_typo_transpo() / POBOX_TYPO_TRANSPO,
default ON, subordinate to the typo model switch (model
OFF ⇒ behaviour identical to v1, verified byte-identical
on both harness suites).

Cost: zero when not triggered (one counter comparison).
When triggered, at most 8 extra exact scans on a search
that came up nearly empty. Measured on the host harness:
suite median-of-medians 0.511 ms -> 0.544 ms (x1.065,
seed grading included); worst triggered case probed
(shinkanzengokoro, 9 morae, 8 variants) 1.76 -> 2.31 ms;
lng009 0.40 -> 0.53 ms.

### Proof rows (category typo_transpo)

In regtest/queries_typo.tsv on the merged line (they were
in regtest/queries.tsv on the 9080X line, whose main suite
ran with the model on).

- transpo001 nokajo (4 candidates normally): 彼女
  (kanojo) rescued — swap no|ka -> ka|no.
- transpo002 dewan: 電話 family rescued — the swap
  crosses the ん mora (de|wa|n -> de|n|wa).
- transpo003 tokoro: control — 40 candidates; under
  v2.1 the saturation trigger fires but the variants
  (kotoro, toroko) have no exact hits, so the list is
  byte-identical.
- transpo004 kotoro: v2 boundary, RESOLVED by v2.1
  (next section): ところ now surfaces.

### The kotoro boundary (v2, resolved in v2.1)

As shipped in v2 the textbook example did NOT work,
for a structural reason: for "kotoro" the normal
search collects 71 candidates (the approximate group
alone fills the window with last-position
substitutions like ことりっぷ), so the few-candidates
trigger never fired. The v2 pass rescued
transpositions in the LONG TAIL only (unusual strings
with near-empty results: nokajo, dewan), not in
common words. v2.1 below widens the trigger — a
design change Kammy approved explicitly; the
re-tiering alternative (raising rescues above seed
substitutions) remains untaken.

## B2. v2.1 — saturation trigger and window eviction

### Triggers

The pass now fires when EITHER

(a) the normal search collected fewer than
    TYPO_TRANSPO_TRIGGER (10) candidates — the v2
    long-tail trigger, unchanged; OR
(b) the approximate/fallback group ALONE collected
    >= MAXCANDS (40) candidates: the group saturated
    the visible window, so a transposition target
    could never enter the list at all (kotoro: 71
    collected, 67 of them implausible substitutions,
    ところ nowhere).

When neither holds the pass is a no-op (two integer
comparisons on the common path). Tier placement is
unchanged: rescues sit at tier 3, below the learned
and seed tiers, above implausible substitutions;
leaders and pinned candidates never move.

### Eviction

Two levels, both with the same victim class — the
implausible (tier-4) tail:

- Window level (the normal case): finalization
  sorts the approximate group by (tier, cost) before
  truncating to MAXCANDS, so tier-3 rescues
  automatically take window slots from tier-4
  entries. No new code; this is the tier order of
  section A doing its job once the rescues are in
  the pool.
- Pool level: some saturated searches fill the
  whole collection pool (POBOX_COLLECT_MAX = 200;
  deta, meru, gakou, ... in the suite), and the scan
  loops stop at the cap before any rescue can be
  added. There the pass collects the variants into
  a scratch context and merges: each NEW rescue
  evicts exactly one victim — the LAST tier-4
  candidate of the approximate segment
  (transpo_evict_one). The segment leader, the
  exact segment, and learning-dictionary candidates
  (rank-pinned) are never victims; a word already
  collected keeps its tier and costs no slot. A
  saturated search whose variants rescue nothing is
  therefore byte-identical, and victims are taken
  one-for-one, never in bulk.

### kotoro, before / after

Before (c02ff93): final list ことりっぷ, 言問, 小鳥,
Kotlin, 心から, ... — ところ absent.
After: the 13 rescues of the variant "tokoro"
(ところ, 所, ところが, ところで, 所沢, 處, 所々, 処,
常呂, ところてん, 心太, 所番地, 所柄) occupy indices
4–16, immediately behind the 4 strong substitutions;
ところ itself is at index 4. Displaced: the 13
implausible entries at baseline indices 27–39
(心添え ... 心強).

### Timing (host harness, repeat-7 medians)

- kotoro (short saturated query, 2 variants):
  0.98 ms -> 1.10 ms.
- shinkanzengokoro (9 morae, trigger (a), 8
  variants — the v2 worst case): 2.33 ms -> 2.45 ms.
- Suite median-of-medians: 0.543 ms -> 0.618 ms
  raw, but the median PER-QUERY ratio is x1.017,
  and x1.017 again when restricted to queries whose
  candidate lists did not change — the raw move is
  this host's run-to-run noise, not pass cost.
  Triggered searches pay at most 8 extra exact
  scans; untriggered ones pay two comparisons.

### Remaining boundary

Rescues are collected under (b) for every saturated
query, but two shapes still cannot surface them,
by design:

- The exact group alone fills the window (tsuki:
  76 exact collected; moto: 62): no approximate
  candidate of any tier is visible. Exact matches
  outrank rescues — correct as it stands.
- Tiers 0–2 alone overflow the window (deta: 5
  exact + 62 learned/seed; likewise gasu, kaji,
  dena, kaii, yaka): the rescues sort behind the
  seed tiers and truncate away. Surfacing them
  would need the re-tiering that remains
  deliberately untaken.

### Snapshot regeneration (this change)

6 rows, all SET changes, every one of the form
"transpo rescues in, implausible window-tail out";
each added word's reading is an adjacent-mora swap
of the query (or in its prefix family), and each
added word sits exactly at the tier-3 boundary of
its list:

- transpo004 (kotoro): +13 tokoro-family rescues
  (indices 4–16); −13 implausible (baseline 27–39).
- rank019 (taoru): +小樽 (variant otaru, index 14);
  −Tar (baseline 39). The row's #1 guard (タオル)
  is untouched.
- apx014 (sumao): +増岡, 舛岡, 升岡 (masuoka family,
  via variant masuo; indices 8–10); −スマホ修理,
  Smart, Smartphone (baseline 37–39).
- learn003 / learn003b / learn020 (ashita):
  +Theater (シアター, via variant shiata), +私 (via
  variant atashi), indices 28–29; −ました, ましたら
  (baseline 38–39). learn003b's promotion property
  is unchanged (愛鷹: selected at index 2, still on
  top).

A/B attribution: with POBOX_TYPO_TRANSPO=0, exactly
9 rows change against the new baseline (the 6 above
plus lng009, transpo001, transpo002) — every change
in this build is the transposition pass. Typo model
OFF is byte-identical to c02ff93 on both suites
(verified against a HEAD build), and the typo suite
(queries_typo.tsv, incl. typo051) is unchanged with
the model on as well. typo_learn_gates.sh: ALL PASS.

## Gate re-probe (v1 learning gates)

Seed v2 broke the OBSERVABILITY of learning gates
(a) and (d), not the learning itself: their probe pair
(i -> u) measured 379 and became a strong seed pair, so
grading alone lifts 高校 to the position the gate
expected learning to produce (baseline index 3 -> 1 with
an empty table). The gates were re-probed on (o -> u)
(measured 52, weak): teacher rows toukoo/seikoo/saikoo,
probe koukoo (高校 baseline index 5). The mechanism
asserted is identical (strict lift, set unchanged,
isolation, exact decay counts). All gates pass:
sh regtest/typo_learn_gates.sh -> ALL PASS.

## Snapshot regeneration (this change)

Seed grading legitimately reorders the approximate
group. Against the v1 baseline: main suite 62 rows
changed by grading (30 SET — all at the MAXCANDS
truncation boundary, the standing caveat: the collected
pool is re-sorted, so different members survive the
40-cut; collection itself is unchanged — plus 32 ORDER),
1 row changed by the transposition pass (lng009, gate-B
rescues), typo suite 33 rows ORDER-only (grading; the
pass provably does not fire there — TRANSPO=0 diff is
empty). Typo OFF is byte-identical to v1 on both suites.
Every regenerated row is enumerated in the commit
message.

## Provenance of the research inputs

- Aalto Typing37K: research / non-commercial use;
  raw data is not redistributed and is not in this
  repo; only the derived pair-grade table is, with
  attribution in the generated header.
- Baba & Suzuki / MSR Spelling-Correction Data: the
  pair data was NOT downloaded or redistributed; only
  the paper's published aggregate findings (error-class
  shares, the transposition examples) informed the
  design.

## Deliberately NOT done

- Insertion / omission edit-distance rescue (the other
  two Typoist classes): a different engine change
  (the approximate scan is substitution-only); separate
  decision.
- Transposition LEARNING: v1 learning still records
  substitutions only; swapped-syllable selections are
  not pair evidence and are not recorded.
- Look-ahead substitutions (Baba & Suzuki's other
  common class): not modelled; they need context the
  pair prior does not have.
- Re-tiering for common-word transpositions
  (raising rescues above the seed tiers): still not
  done — see the v2.1 remaining boundary. (The
  trigger widening, the other half of the original
  kotoro boundary, WAS taken in v2.1 with Kammy's
  approval.)
