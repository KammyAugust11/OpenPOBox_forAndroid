# Personal typo model v0

Status: v0. Developed as a branch-only experiment on the
9080X line (`9080x-engine`), approved by Kammy 2026-12-03 as
the first "poison" for 9080X: an engine trait personal enough
that it was not originally going to be ported to the public
line as-is. Merged into the public line in fix118
(2026-12-03, Kammy's decision — the two lines are now one;
the 9080X branch is frozen as the experiment archive). On
the merged line the model ships behind its settings switch,
default OFF.

## What it does

The approximate pass (fix90's gate, `pobox_set_approx_pass`) rescues
dictionary words whose reading differs from the typed reading by
one character (the mismatch-1 scan in `search_impl`).  The scan
treats every 1-character substitution as equally likely, so the
rescued candidates compete purely on the step-8 pblex cost sort
inside the approximate/fallback group.

The typo model scores *which* substitution happened.  A rescue
whose substitution is a plausible finger slip (a seeded confusion
pair) is placed ahead of a rescue whose substitution is
implausible, inside the approximate/fallback group only.

## Where it hooks in

- Collection is unchanged: the same scans visit the same entries
  in the same order and `addcand_ctx()` collects the same
  candidates.  No extra dictionary scan is added (the fix114 scan
  speed is preserved); the only added work is one bounded string
  comparison per *collected* approximate candidate.
- While the mismatch-1 segment runs, `search_impl` sets
  `ctx->collect_approx`; `addcand_ctx()` then records a per-
  candidate tier in the parallel array `ctx->candpen[]`, computed
  by `typo_tier(querypat, entrypat)` from the canonical query and
  the entry's own pattern (both are post-normalization, i.e. the
  space the engine actually matches in).
- Ordering: in `rank_candidates()`, the approximate/fallback
  group's tail sort gains the tier as its primary key; the
  existing rule (costed before uncosted, pblex cost ascending,
  scan order on ties) is unchanged inside each tier.  The exact
  group and the pinned partition (context / learned candidates)
  never consult the tier.  When ranking is off, the same tier
  order is applied to the approximate segment by a stable sort
  before truncation, so the toggle means the same thing in both
  paths.

## Tier definition

`typo_tier()` returns 0 (plausible) or 1 (other):

- Entry pattern has the query as a prefix (the automaton spent
  its mismatch outside the typed characters): tier 0 — this is
  prefix reach, not a substitution.
- Exactly one substitution at position i, the rest of the query
  a prefix of the rest of the pattern: tier 0 when the pair
  (typed[i], intended[i]) is in the confusion table, else tier 1.
- Length difference (indel), more than one differing position,
  or anything unclassifiable: tier 1.
- Queries containing non-ASCII bytes (kanji/kana patterns, which
  the approximate scan matches on the word side): tier 0 — the
  table is a romaji concept and must not penalize them.

Candidates that are not approximate-scan products but share the
second ranking group (okurigana segment, kana fallback) get
tier 0: they are not typo rescues, and this keeps their mutual
order governed by the existing cost rule.  (The okurigana
segment only runs when the approximate segment found nothing,
so the interaction is mostly theoretical.)

## Confusion table (seed)

v0 is seeded from priors only — no per-user learning yet:

- QWERTY adjacency: for each letter, the keys physically next
  to it (same-row neighbours plus the offset keys of the rows
  above and below, computed from key coordinates with the usual
  row stagger).  Digit row: horizontal neighbours only.
- Vowel confusions: every ordered pair of distinct vowels
  {a,i,u,e,o} — romaji vowel slips are the classic rescue case,
  e.g. Kammy's known `seikoi` for `seikou` (成功): typed i for
  intended u is both a vowel pair and QWERTY-adjacent.

The seed table is symmetric; real typing confusion is not, but
directionality is a property the learned table (next stage) can
carry — the seed does not pretend to have it.

## Switch

`pobox_set_typo_model(on)` (JNI `nativeSetTypoModel`, Kotlin
`PoBoxEngine.setTypoModel`, settings switch "個人タイポモデル
を使う", pref `typo_model`).  Engine default is OFF on the
merged line (it was ON on the 9080X line), lazily initialised
from the `POBOX_TYPO_MODEL` environment variable ("1" = on);
the setter overrides it, and the Android side drives it from
the settings switch (whose default is also off).  regtest
uses the env var to run the ON/OFF gates.

OFF equivalence: with the model off, no tier is recorded as
anything but 0 and neither ordering path consults the tier, so
collection and ordering are byte-identical to the pre-v0
engine.  Gate (a) of the verification (regtest OFF vs the
pre-v0 branch baseline: set/order fully identical) is the
standing proof.

## What v0 deliberately does not do

- No learning from the user's corrections.  That stage now
  exists as v1 (docs/typo-model-v1.md): the pair evidence is
  gathered engine-side at the selection hook, so no data
  path out of the IME was needed after all.
- No filtering: implausible rescues are demoted within their
  group, never removed.  The candidate *set* is identical ON
  and OFF (modulo the group's internal order at the MAXCANDS
  truncation boundary, the same caveat the cost sort already
  has).
- No indel modelling: insertions/deletions are tier 1 uniformly.
- No position weighting: a word-final vowel slip (the seikou
  case) is not yet scored above a mid-word one.

## Verification summary (2026-12-03, host)

- Gate a: OFF vs pre-v0 baseline (193 regtest queries) —
  set 0 / order 0 (GREEN).  OFF equivalence holds.
- Gate b: ON vs OFF — the harness diff reports 46 set changes
  and 42 order changes, all confined to the approximate class:
  a pattern-level analysis (every candidate's pattern checked
  against the canonical query) shows the subsequence of
  prefix-anchored candidates (exact matches, okurigana, kana
  fallback) is identical in membership and relative order for
  all 193 queries, and every set change is a rescue-for-rescue
  swap at the MAXCANDS truncation boundary (the caveat noted
  above).  Conversion (pbconv) results are untouched.
- Gate c: `regtest/queries_typo.tsv` — 50 canonical readings
  mutated by one seeded confusion each.  Intended word
  reachable 50/50 under both ON and OFF; ranks: improved 5,
  unchanged 45, worse 0.  Of the 9 cases not already rank 1
  under OFF, 5 improve and none regress (the rest are decided
  by pblex cost between two plausible rescues, which a binary
  tier cannot separate — that is the learned table's job).
  Spot check of the known case: `seikoi` ranks 成功 2nd with
  OFF, 1st with ON.
- Gate d: timings unchanged in order — dictionary load
  185 ms (OFF) vs 175 ms (ON); search median-of-medians
  0.426 ms (OFF) vs 0.441 ms (ON), same order as post-fix114.
