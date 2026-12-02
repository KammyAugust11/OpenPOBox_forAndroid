# regtest — engine regression baseline harness

Links the engine sources directly (no JNI / Android) and runs a
fixed query set against the bundled dictionary, recording ordered
candidate lists and timings as a JSON snapshot. Purpose: prove
that cleanup-class engine work (dead-code removal, load-time
profiling) does not change what the engine answers.

Design: Amazon Quick deep-job consult, 2026-12-02.
Implementation stages: 1 driver skeleton (done) / 2 full query
set (~200) / 3 diff tool / 4 CI wiring.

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
new baseline" action). `--mode run` currently prints results;
diffing against the snapshot arrives in stage 3.

Exit codes: 0 ok / 1 candidate diff / 2 timing regression /
3 infrastructure failure / 64 usage error.

## queries.tsv

TAB-separated: `id, category, kind (search|convert), input,
pre_steps, note`. `note` is required — a query without a stated
reason does not belong in the set. `pre_steps` tokens:
`approx:on|off`, `select:<query-id>:<index>`, `context:<word>`.

Timing policy (from the design): medians of `--repeat` samples
(first sample is warm-up), relative budgets only — never absolute
millisecond ceilings, and never retry a timing failure away;
raise `--repeat` instead.
