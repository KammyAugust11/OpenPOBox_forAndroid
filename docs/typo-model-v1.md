# Personal typo model v1 — the learned table

Status: v1, developed on the 9080X line and merged into the
public line in fix118 (see docs/typo-model-v0.md for the
merge note), built on v0 (docs/typo-model-v0.md). The seed table and tier numbering
of this document are superseded by the research edition,
docs/typo-model-v2.md (measured seed v2 + transposition
rescue); the learned tier, thresholds and persistence
described here are unchanged there. Design: Amazon Quick consult
2026-12-03 (conversation c6976d49) with Anko's binding edits;
Kammy's request: "タイポモデルを学べるようにできない？
QUICKと一緒に開発してみて".

## What it does

v0's confusion table is a fixed prior — which substitutions
people in general make. v1 learns which substitutions *this*
user makes, and promotes rescues whose substitution pair the
user has confirmed repeatedly.

## The signal

Evidence is a selection, recorded engine-side in
`pobox_searchctx_select()` — the existing selection/learn
hook, so the JNI surface stays minimal. An event is recorded
only when ALL of these hold:

- the typo model is on;
- the selected candidate sits strictly inside the
  approximate/fallback group of the final (ordered,
  truncated) candidate list — past the group's leader. The
  engine records the group's start index at the end of
  search finalization (`ctx->approx_start`). Selections of
  the group leader, of exact-group candidates, and of
  pinned candidates (context-segment and learning-dictionary
  promotions sit ahead of the group) are NOT evidence: the
  word was already on top, so the selection says nothing
  about the substitution;
- the candidate's pattern differs from the query pattern by
  exactly one substituted character (extracted with the same
  classification `typo_tier()` uses; prefix reach, indels,
  multi-difference patterns and non-ASCII queries yield no
  pair).

One event per selection. The pair is extracted from the
engine's own copies (the canonical query pattern is copied
into the search context at search time, because the caller's
buffer does not outlive the search).

A consequence of the pinning rule, by design: after a word
is selected once, the learning dictionary pins it, so
selecting the same word again records nothing. A pair's
evidence therefore accumulates across *different* words
sharing the substitution — diversity of rescues is what the
table learns from, which is also what generalises to words
never selected.

## Representation

Position/context-independent ordered char pairs
(typed → intended), Quick's struct:

- `count`: saturating, cap **31**;
- `epochs_seen`: distinct epochs with at least one event;
- `last_epoch`: the most recent event's epoch.

An **epoch is one IME input session**: the service calls
`pobox_typo_epoch_bump()` (JNI `nativeTypoEpochBump`) from
`onStartInput`. Epoch numbers restart with the process; a
stored `last_epoch` ahead of the current epoch therefore
reads as "no time passed", never as a huge gap.

## Combination (tiers)

Inside the approximate/fallback group only, `candpen`
becomes:

- **0 — learned**: the rescue's pair is promoted
  (count ≥ **3** across ≥ **2** distinct epochs);
- **1 — seed-plausible**: v0's tier 0, and also every
  non-rescue candidate of the group;
- **2 — other**: v0's tier 1.

The renumbering partitions identically to v0 while the
table is empty, so **an empty table is byte-identical to
v0** — this is gate (c), a permanent regression property.
Nothing is additive-scored; the learned tier is a separate
rung above the seed tier, as Quick recommended. The exact
group and the pinned partition never consult the tier, and
no candidate is ever filtered out — the candidate *set* is
untouched (modulo the group's internal order at the
MAXCANDS truncation boundary, the standing caveat).

## Forgetting

- Saturating count (31) bounds any pair's dominance.
- Lazy idle decay: on an event for a pair, if
  `now − last_epoch > 300` epochs, the count is halved
  *before* the new event is applied. (Quick proposed 30
  app-foreground sessions; input sessions are far more
  frequent, hence 300.)
- Table cap **128** entries; a new pair at the cap evicts
  the lowest-count, then oldest (smallest `last_epoch`,
  then earliest inserted) entry.

## Persistence

A separate fixed-width file **next to the learning
dictionary**: `<learndic path>.typo` (on device:
`filesDir/learndic.typo`). The learning dictionary's own
format is untouched. Layout: magic/version tag `PTL1` +
u32le entry count, then 8-byte records (typed, intended,
count, epochs_seen, u32le last_epoch); maximum 1,032
bytes. A tag, count or size mismatch discards the file's
contents (the file is a cache of habits, never worth
misreading). Writes go through a `.tmp` sibling + rename,
on each recorded event (events are user selections — rare
and small). On-device only, the same privacy surface as
the learning dictionary. Settings gains a
「タイポ学習をリセット」 button (`nativeResetTypoLearning`)
that clears the table and deletes the file.

## Switches and harness hooks

- The learned tier and the recording both require the
  typo model itself (`pobox_set_typo_model`) and the v1
  stage flag: default ON, lazily read from
  `POBOX_TYPO_LEARN` ("0" = off), `pobox_set_typo_learn()`
  overrides. With either off, no event is recorded, no
  tier is consulted, and behaviour is v0 (or pre-v0)
  exactly.
- `POBOX_TYPO_TABLE` overrides the table file path;
  `POBOX_TYPO_EPOCH` seeds the epoch;
  `pobox_typo_set_epoch()` sets it directly.
- regtest pre-step verbs: `epoch:<n>`, `tnote:<typed><intended>`
  (record a pair event directly, for table-mechanics
  scripts), `tlcheck:<pair>:<count>:<epochs>` (minimums),
  `tlcheckx:` (exact count), `tlgone:<pair>` (absence).

## Deliberately NOT implemented (deferred)

Quick's two noise/forgetting refinements, skipped by
Anko's binding decision and recorded here so they are not
re-litigated silently:

- **Undo pending buffer** — a selection revoked by an
  immediate backspace would not count. v1's noise control
  is the promotion gate instead (≥ 3 events, ≥ 2 epochs,
  buried rescues only).
- **Active negative evidence** — decrementing promoted
  pairs that are repeatedly shown but never chosen.
  Rejected for v1: it risks suppressing real habits on
  weak evidence; idle decay covers drift.

Also unchanged from v0: no indel modelling, no position
weighting, no context/position splitting of pairs (events
are dozens per week; splitting would starve every cell).

## Verification (2026-12-03, host harness)

`regtest/typo_learn_gates.sh` runs all gates; the private
repository's CI builds APKs on `main` pushes only, so the
host harness is the verification for this branch.

- (a) Promotion: selections of 登校 (toukoi, idx 5),
  精巧 (seikoi, idx 5) in epoch 1 and 最高裁 (saikoi,
  idx 3) in epoch 2 record pair (i,u) 3× over 2 epochs
  (asserted in-line by `tlcheck`); 高校 (koukoi, never
  selected) lifts 3 → 1, behind only 高効率 — itself an
  (i,u) prefix-reach rescue, ordered within the learned
  tier by pblex cost. Candidate set unchanged.
- (b) Isolation: `horadas` (no `i` typed, so no candidate
  can carry the pair) is byte-identical to the
  `POBOX_TYPO_LEARN=0` run after the teaching chain.
- (c) Cold start: the main suite (193 queries) diffs
  GREEN against the committed baseline with a fresh
  empty table — set 0 / order 0. `queries_typo.tsv`
  (50 queries) snapshot is likewise unchanged.
- (d) Decay: count 3 over epochs {10,11} promotes; after
  an idle jump to epoch 400, one event halves 3 → 1
  before applying (exact count 2, epochs 3, asserted by
  `tlcheckx`) and the koukoi list returns byte-identical
  to the pre-learning list.
- (e) Eviction: 130 scripted pair inserts fill the table
  to exactly 1,032 bytes (128 entries); the two oldest
  lowest-count pairs are evicted, the third-oldest and
  the newest remain (asserted by `tlgone`/`tlcheck`).
- (f) The existing branch suite stays green — same run
  as (c). No snapshot was regenerated: with an empty
  table nothing legitimately changes.
- (g) Timing: search median-of-medians over the main
  suite 0.515 ms (pre-v1 binary) → 0.517 ms (v1),
  ×1.004 — no material movement. (Load timing is a
  single sample and moved within its usual noise.)
