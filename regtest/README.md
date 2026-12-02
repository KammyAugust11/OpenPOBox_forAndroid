# regtest — engine regression baseline harness

Links the engine sources directly (no JNI / Android) and runs a
fixed query set against the bundled dictionary, recording ordered
candidate lists and timings as a JSON snapshot. Purpose: prove
that cleanup-class engine work (dead-code removal, load-time
profiling) does not change what the engine answers.

Design: Amazon Quick deep-job consult, 2026-12-02.
Implementation stages: 1 driver skeleton (done) / 2 full query
set (~200) (done) / 3 diff tool (done) / 4 CI wiring.

## Build & run

```
make -C regtest
./regtest/regtest_bin \
  --dict app/src/main/assets/fugodic-utf8.txt \
  --lexicon app/src/main/assets/pblex.bin \
  --queries regtest/queries.tsv \
  --mode run --out regtest/snapshot/main_dict.json
```

`--mode snapshot` overwrites the baseline (the explicit "accept a
new baseline" action).

## Diffing (stage 3)

`--mode run` prints results, then diffs them against a baseline
snapshot (`--baseline PATH`, default
`regtest/snapshot/main_dict.json`):

1. Identity first: if the baseline's dictionary or lexicon
   sha256 differs from the current files, it reports
   `INFRASTRUCTURE: dictionary identity mismatch` and exits 3 —
   a different dictionary is not a diff result.
2. Per query (matched by id; a query present on only one side
   counts as a set change): a differing candidate set is a
   `SET CHANGE`, the same set in a different order is an
   `ORDER CHANGE`. Candidate strings from the baseline are
   JSON-unescaped before comparison.
3. Timing, median-to-median (first sample is warm-up): per
   query, over x1.5 of baseline is a warning (printed, not a
   failure), over x3 is a hard failure. Load timing likewise
   with soft x1.5 / hard x2.5. A final summary line counts set
   changes, order changes, timing warnings and hard failures.

Cross-machine validity (fix107, after the first CI run failed
with exit 2 on a different machine class): the budgets above
apply only where the measurement is meaningful. A baseline
per-query median below 0.1 ms is timer/scheduler noise on any
other machine, so its ratio is not evaluated (counted in the
summary as skipped). A load hard failure additionally requires
an absolute excess over 100 ms above baseline, because the
fresh load is a single sample and fixed OS/page-cache
overheads differ between machines by tens of ms; real load
regressions are hundreds of ms and still trip it.

Repeat-count consistency (fix109): comparisons are only
valid at the `--repeat` used to generate the snapshot
(default 7). Stateful pre_steps (`select:` learning) run once
per repeat iteration, so a different repeat count accumulates
different learning state before later queries and shows up as
spurious ORDER changes on learn_promo/context rows (observed
at --repeat 15: learn018, learn020). CI therefore uses the
default repeat. (The stage-3 design's "raise --repeat"
advice applies to timing stability only, and is overridden
by this constraint for stateful query sets.)

Even with those rules, the second CI run still failed with
exit 2: a shared CI runner is simply a different machine class
(slower across the board), and baseline timings recorded on
one machine cannot hard-fail another. Timing budgets are a
same-machine before/after instrument. CI therefore runs with
`--timing warn`: every timing comparison is still printed as
a warning, but timing never fails the CI job; candidate
set/order changes and identity mismatches keep their exit
codes there. Local runs keep the default `--timing enforce`.

Exit codes (run mode): 0 green (warnings allowed) / 1 any SET
or ORDER change / 2 hard timing regression (only when there is
no SET/ORDER change — exit 1 takes precedence when both occur)
/ 3 infrastructure failure (identity mismatch, unreadable or
malformed baseline, malformed query rows, failed queries) /
64 usage error. Snapshot mode: 0 ok / 3 / 64 as above.

## queries.tsv

TAB-separated: `id, category, kind (search|convert), input,
pre_steps, note`. `note` is required — a query without a stated
reason does not belong in the set. `pre_steps` tokens:
`approx:on|off`, `select:<query-id>:<index>`, `context:<word>`.

Timing policy (from the design): medians of `--repeat` samples
(first sample is warm-up), relative budgets only — never absolute
millisecond ceilings, and never retry a timing failure away;
raise `--repeat` instead.
