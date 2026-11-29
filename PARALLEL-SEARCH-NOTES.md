# Parallel search branch — design and measurement notes

Branch: `parallel-search` (from main `dee380c`). Not merged; adoption is
Kammy's call. All work is in `app/src/main/cpp/engine/`
(`asearch.c/.h`, `poboxlib.c/.h`). No README change, no Kotlin/JNI change.

## Phase 1 — state localization (commit 2927041)

The engine was single-thread-only by construction: the asearch pattern
state (`mismatch/epsilon/acceptpat/shiftpat`) and poboxlib's candidate
list, search mode and context string were file-static globals.

- `asearch.h/.c`: state moved into `AsearchState`;
  `asearch_makepat_st()` / `asearch_match_st()` take it explicitly.
  The matching algorithm is byte-for-byte the original. Legacy
  `asearch_makepat()` / `asearch_match()` remain as wrappers on one
  shared state (still not thread-safe, as before).
- `poboxlib.c`: the same for `PoBoxSearchContext` (candidates, mode,
  context string, embedded `AsearchState`). New API in `poboxlib.h`:
  `pobox_searchctx_new/free/searchmode/context`,
  `pobox_search_ctx`, `pobox_searchctx_getcands`,
  `pobox_searchctx_select`. The legacy API runs on a built-in default
  context, so pbserver and the JNI bridge are untouched.
- Registration and learning (`pobox_regword`, `pobox_select`, dict
  mutation generally) stay serial, as specified. During a search the
  dictionary arrays are read-only, so independent contexts can search
  concurrently; two searches sharing one context cannot (the context
  owns the result list).

Deliberate, behaviour-preserving guards added while refactoring:

- `addcand_ctx()` returns -1 when the candidate list is full instead of
  performing the original's out-of-bounds write at `cands[MAXCANDS]`
  (reachable only from the unguarded spaced/okurigana loops; never
  triggered by the verification battery).
- The okurigana predicate skips zero-length patterns instead of reading
  `s[-1]` (no dictionary entry has an empty pattern).

## Phase 2 — parallel scan

New entry points: `pobox_search_par(pat, nthreads)` and
`pobox_search_ctx_par(ctx, pat, nthreads)`.

Design: a *scan segment* is one pass over one dictionary with one fixed
asearch pattern (Phase-A context scan, Phase-A word scan, Phase-B
approximate scan, spaced-pattern fallback, okurigana scan). Sequential
segments behave exactly as the original loops, including early exit at
MAXCANDS. A parallel segment splits the entry range into contiguous
chunks; each worker scans its chunk with a private `AsearchState` copy
and records matching entry indices; the caller then replays the hits to
`addcand_ctx()` in dictionary order. Because candidates are replayed in
the original order with the original dedup and cap, the resulting list —
content and order, i.e. "dictionary order = priority" and "the first
MAXCANDS candidates overall" — is identical to the sequential search.
Segments are still executed in the original phase/dictionary order, and
the `ncands == 0` fallbacks trigger under the same conditions.

Trade-off: a parallel segment always scans its full range, so queries
whose sequential form exits early (matches concentrated at the head of
the dictionary) do *more* total work in parallel. See measurements.

Portability: pthreads, enabled by default; define `POBOX_NO_PARALLEL`
to compile it out (searches then ignore `nthreads`). Segments under
8192 entries always run sequentially. Worker count is capped at 64.

## Verification (this VM, merged dictionary of 234,772 entries)

- pbserver built from branch sources (legacy API path):
  the 21-query battery of the earlier performance task is
  **byte-identical** to the baseline (md5 `d6c2fadf1280ccc18e56d2c48c330ba8`),
  for both the Phase 1 and Phase 2 builds. `verify_query.py`: **8/8 HIT**.
- Direct-link harness (no network), same 21 queries, response bytes:
  sequential output matches the server battery for the 19 queries the
  server survives; `par1`/`par2`/`par4` outputs are byte-identical to
  the sequential output for **all 21 queries**
  (dump md5 `4a17d6b0051d92da2162c692fa14e98c` for every variant).
- The two 8-digit+space postal queries (`1006001 `, `11000001 `) crash
  the *server process* before responding (the pre-existing stack
  smashing owned by the crash-fix task on main; the Phase 1/2 server
  builds reproduce the baseline battery bytes exactly, crash included).
  In the direct-link harness all variants return the full, identical
  candidate lists for these queries — the parallel code neither fixes
  nor worsens that server-side crash.
- Dictionary load time: 0.18–0.21 s (unchanged from main's ~0.2 s).

## Measured search latency (direct-link harness, median of 15, 3 warmups)

Measured twice on this VM (4 vCPUs visible, but the sandbox is
CPU-shared at roughly 1.5 cores, so parallel scaling is capped here;
max values show tenancy noise up to ~65 ms and are not quoted).

| query | seq | par1 | par2 | par4 |
|---|---|---|---:|---:|
| `kanj ` (prefix, early exit) | 10.2 ms | 10.1–10.2 | 12.0–13.0 | 11.3–12.2 |
| `zzzqqq` (worst case, all phases) | 20.7–21.0 | 20.5–21.4 | 13.7–18.7 | 10.9–16.1 |
| `1000001 ` (postal, hits near dict tail) | 21.1 | 20.7 | 14.6–15.8 | 6.7–10.6 |

Honest reading:

- `par1` tracks sequential everywhere (sanity check of the machinery).
- Full-scan workloads speed up ~1.3–1.9x (`zzzqqq`) and ~2.0–3.2x
  (postal) at 4 workers *on this throttled VM*; a real multicore phone
  CPU should scale better, but that is unmeasured.
- Early-exit workloads (`kanj `) get ~10–25% *slower* in parallel:
  the sequential search stops after a few thousand entries, the
  parallel one scans all 234,772 and pays thread-spawn cost. If this
  branch is ever adopted, the natural refinement is chunked merging
  with early termination (merge chunk results in order and stop
  spawning once MAXCANDS is plausibly reached), or engaging parallel
  mode only when the sequential scan passes an entry threshold.
- In absolute terms even the worst sequential case is ~21 ms on this
  VM; the practical win today is headroom for larger dictionaries,
  not a user-visible difference at the current size.

## Files

- `app/src/main/cpp/engine/asearch.h`, `asearch.c` — Phase 1.
- `app/src/main/cpp/engine/poboxlib.h`, `poboxlib.c` — Phase 1 + 2.
- This memo. Verification harness/servers were built out-of-tree
  (`~/workspace/openpobox-parallel-work/` on the VM, not in the repo).
