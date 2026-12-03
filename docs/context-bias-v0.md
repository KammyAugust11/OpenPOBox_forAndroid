# Context bias v0

Status: public-line feature as of fix115 (2026-12-03).
Developed and proven as a 9080X experiment on
`9080x-engine`, then ported by Kammy's decision: the
keyboard colours its candidates by where and when it is
being used. The design history below is kept as written
for the experiment (v0.2–v0.4 notes included); where the
9080X engine and the public engine differ, the public
behaviour is the one described under "Public-line
adaptation" below.

## What it does

The candidate order is normally context-free: the same reading
produces the same list in a work chat and in a private chat.
Context bias resolves a *category* for the current input target
— work chat, work documents, private, SNS or gaming — and hands
the engine a small boost set of
words typical for that category. Candidates whose surface word
is in the boost set are lifted forward inside their own ranking
group. Nothing is added, removed, or re-scored; the bias is a
pure reordering of the visible list, and a weak one by design
(see the cap below).

## Layer decision: engine side

The boost is applied in the engine (`poboxlib.c`), with the
resolved word set delivered through a JNI setter — the fix90
pattern. Reasons:

- The ordering authority is the engine. Pins and the exact /
  approximate groups are engine-internal
  concepts; a Kotlin post-sort of the returned list cannot see
  those boundaries and would have to guess them, which is
  exactly how a bias ends up displacing a pinned or top exact
  candidate. In the engine, the lift runs inside
  `rank_candidates()` where the boundaries are known values.
- Host-verifiable: the boost set can be injected through an
  environment variable, so regtest exercises the real code path
  (see Verification).
- No extra dictionary scan: the lift touches only the final
  visible list (at most MAXCANDS candidates), one hash lookup
  per candidate. Collection, the fix114 scan structure and the
  conversion path (pbconv) are untouched.

The category knowledge — package names, the clock — is
Android-side by nature, so resolution lives in Kotlin
(`ContextBias.kt`); the engine only ever sees the resolved
word set. That is the same separation as fix90's setter.

## Category resolution (Kotlin, `ContextBias.kt`)

Re-evaluated on every `onStartInput`; the engine boost set is
replaced only when the resolved category changes.

- Package table (code-level table in `ContextBias.kt`,
  replaceable in one place; the per-app genre settings
  screen overrides it per app):
  - Work chat: Chatwork `jp.co.chatwork`, Slack `com.Slack`,
    Teams `com.microsoft.teams`.
  - Work documents: Outlook `com.microsoft.office.outlook`,
    Gmail `com.google.android.gm`, Google Docs
    `com.google.android.apps.docs`.
  - Private: LINE `jp.naver.line.android`, Messenger
    `com.facebook.orca`, WhatsApp `com.whatsapp`.
  - SNS: Instagram `com.instagram.android`, X
    `com.twitter.android`, Facebook `com.facebook.katana`,
    Threads `com.instagram.barcelona`, Bluesky
    `xyz.blueskyweb.app`, Mastodon `org.joinmastodon.android`,
    TikTok `com.zhiliaoapp.musically`.
  - Gaming: Discord `com.discord`.
  `EditorInfo.packageName` needs no extra permission.
- Anything else (unknown package, null) falls back to a time
  band: Monday–Friday 09:00–18:00 local → work chat,
  otherwise private. Deliberately crude; it is only the
  fallback for unlisted apps. SNS and gaming are never
  guessed from the clock — they are defined by audience
  structure, which the time of day says nothing about.

## Taxonomy (v0.2, 2026-12-03)

Six genres, flat. Decided by Kammy with an Amazon Quick
design consult the same day. Work splits into chat and
documents because the registers genuinely differ (short
acknowledgements vs formal written Japanese); SNS is its
own genre because casual, broken-register expressions
belong to public posting, not to private chat — and an
SNS-for-work user pins the app to a work genre instead.
Gaming chat was Kammy's addition over Quick's conditional
recommendation. A two-axis model (scene × register) was
considered and rejected: the boost is weak and bounded, so
doubling the per-app decision buys a capped gain. Stop
rule for any future split: if the new genre's seed examples
would overlap an existing genre's by more than half, do
not split. Deliberately not genres: shopping/marketplace
(low frequency), notes/memos (no audience — no boost is
the right answer), per-platform SNS splits (seeds would
rot within a year).

v0.3 (same day): two manual-only misc genres —
その他・ビジネス (MISC_BUSINESS) and その他・砕け
(MISC_CASUAL) — as per-app settings for apps whose scene
fits no named genre but whose register should lean
business or casual. The stop rule does not apply to them:
it guards automatic classification, and these are never
in the package table and never guessed from the clock;
a manual choice cannot misclassify. 自動 (unset) stays a
separate state of its own, not part of the その他 family.

v0.4 (same day): その他（寄せない） is simply the per-app
bias off. A broader "initial-conformance" coupling —
also switching the personal typo model off for その他
apps — was implemented and then reverted the same day
on Kammy's word: the typo model has its own settings
switch, so it stays governed by that alone. One switch,
one feature.

## Public-line adaptation (fix115)

The 9080X engine ordered the approximate group by personal
typo-model tiers and applied the bias lift inside each tier
run. The public engine has no typo tiers, so the port lifts
the approximate/fallback group as a single ranking group:
the exact group and the approximate group are lifted
separately, group leaders stay immovable, and the candidate
set is unchanged. No other ordering layer was added.

## Boost application (engine)

Priority order, strongest first:

1. Pinned candidates (context / learned) — never moved by bias.
2. Group boundary: exact group before approximate/fallback
   group — bias never crosses it.
3. **Context bias** — inside one group, boosted candidates
   are stably lifted ahead of non-boosted ones.
4. pblex cost / scan order — unchanged inside each class.

Cap: the leader of each group is immovable by bias. If the
leader is not itself boosted, lifts stop below it; if it is
boosted, it stays leader anyway (it is the first boosted
candidate in stable order). A boosted candidate can therefore
never take the top exact-match slot — or any group head —
from a non-boosted leader.

The lift runs *after* the MAXCANDS truncation, in
`rank_candidates()` and, on the no-ranking fallback path,
after that path's truncation (there the list head is protected
the same way and the lift stays inside maximal unpinned runs
of the exact segment and of the approximate segment). Because
the lift only permutes the already-truncated list, the visible
candidate **set is identical with the bias on and off**.

## Boost set

- Engine: a static hash set (FNV-1a, open addressing, cap 256
  words), replaced wholesale by
  `pobox_set_context_boost(words, n)`. Membership is an exact
  surface-word match against the candidate string (UTF-8).
  An empty set makes the bias a no-op.
- Host injection: `POBOX_CONTEXT_BOOST` (comma-separated UTF-8
  words), loaded lazily when the setter has never been called;
  regtest uses this.
- Seeds live in `ContextBias.kt` (~18 words per category,
  generic vocabulary — no personal data):
  - Work chat: 了解 承知 進捗 確認 共有 対応 相談 報告 連絡
    調整 依頼 返信 会議 資料 承認 申請 納期 ミーティング
  - Work documents: 何卒 恐れ入ります 添付 資料 見積 見積書
    請求 請求書 送付 確認 申請 承認 契約 納期 発注 受注 拝見
    返信 (compact surfaces only — long set phrases rarely
    appear as a single candidate, so they could never match
    the exact-surface boost)
  - Private: 了解 ありがとう ごめん お疲れ様 またね 楽しみ
    美味しい 写真 映画 週末 旅行 買い物 電車 今日 明日 昨日
    今夜 おやすみ
  - SNS: 草 笑 やばい すごい わかる いいね おはよう おつかれ
    推し 動画 投稿 最高 楽しい うれしい おめでとう がんばれ
    ありがとう 写真
  - Gaming: 乙 草 ワンチャン gg ナイス 助かる ごめん 強い
    弱い 敵 味方 リスポーン 回復 攻撃 防御 行く 来る 待って
  - その他・ビジネス (manual only): 確認 対応 連絡 資料
    申請 承認 請求 見積 納期 送付 共有 依頼 報告 相談 調整
    返信 会議 契約
  - その他・砕け (manual only): 了解 ありがとう ごめん
    すごい わかる 大丈夫 なるほど うれしい 楽しみ 写真 映画
    旅行 買い物 今日 明日 昨日 今夜 またね
  The bundled dictionary (fugodic) is not modified; the lists
  are a separate small table, as specified.

## Switch

`pobox_set_context_bias(on)` (JNI `nativeSetContextBias`,
Kotlin `PoBoxEngine.setContextBias`, settings switch
「コンテキストバイアスを使う」, pref `context_bias`).
Engine default is ON, lazily initialised
from `POBOX_CONTEXT_BIAS` ("0" = off); the setter overrides
it. With the bias off, no lift
runs anywhere and behaviour is byte-identical to the
pre-bias engine.

Privacy: the boost lists are generic seed vocabulary. The
bias reads no user input and stores nothing; the category is
derived from the target package name on-device only. Unlike
learning, it is therefore not gated on private input fields.

## Composition note

On the 9080X branch the bias composed with that branch's
personal typo model (bias lift inside typo-tier runs). That
composition is not part of the public port: the public
engine has no typo tiers, and its approximate group is
lifted as one group (see "Public-line adaptation").

## What v0 deliberately does not do

- No per-app vocabulary learning, no usage statistics: the
  lists are hand seeds. Learning which words Kammy actually
  picks per app is the obvious next stage and a separate
  design (same privacy question as the typo model's next
  stage).
- No settings UI for the word lists; they stay code tables
  in `ContextBias.kt`. (A settings UI for the package
  table's classification arrived later — see the addendum
  at the end of this document.)
- No cross-group promotion, ever: a boosted approximate
  rescue cannot pass an exact candidate. The bias is a
  within-group nudge, not a re-ranking.
- The time band is a two-state fallback, not a schedule
  system.

## Verification summary (2026-12-03, host, 9080X branch)

The measurements in this section are the experiment's
record on the branch, kept for provenance; the public
port's gates are recorded separately at the end of this
document.

- Gate a: OFF (`POBOX_CONTEXT_BIAS=0`) vs the pre-v0 branch
  baseline at 50281ef (193 regtest queries) — set 0 / order
  0, GREEN. The default run (bias ON, empty boost set) is
  likewise 0 / 0 GREEN. OFF equivalence holds.
- Gate b: with the WORK seed injected via
  `POBOX_CONTEXT_BOOST`, the candidate set is identical to
  the baseline for all 193 queries and the first candidate
  is identical for all 193. Boost-word ranks: improved 3,
  unchanged 2, worse 0 — 請求 40→2 (`se`), 相談 27→2
  (`so`), 申請 17→2 (`shin`); all three stop at rank 2,
  the group-leader cap made visible. With the PRIVATE
  seed: set and first candidate again identical for all
  193; improved 4, unchanged 19, worse 0 — ありがとう
  14→2 (`a`), 映画 17→2 (`e`), and 電車 13→9 (`dena`) /
  8→5 (`denha`), the latter two lifting inside the
  approximate segment only, as designed. Composition
  check (typo model OFF × bias ON): set diffs 0, first
  diffs 0.
  Caveat: regtest loads no learning dictionary and sets
  no tsunagari context, so the pinned block is empty in
  the harness. Pin non-interference is by construction —
  in `rank_candidates()` the lift ranges begin after the
  pinned block; on the no-ranking path `ctxpin` positions
  are skipped exactly — and is not exercised against a
  live pin here; the device check with real learning data
  is Kammy's usual pass.
- Gate c: search median-of-medians 0.434 ms (baseline) /
  0.438 (OFF) / 0.449 (ON, work) / 0.426 (ON, private) —
  same order as post-fix114; the harness timing comparison
  in gate a reported 0 warnings and 0 hard failures. Load
  medians fluctuated 172–256 ms across runs on this host
  (single-sample instrument); the bias adds no load-time
  work.
- Kotlin side: the full app sources pass the kotlinc
  triage compile (android-34), and `pobox_jni.c` passes a
  host syntax check against the JDK headers. The Android
  CMake build itself is CI's job and is not covered here;
  on-device behaviour (category resolution against real
  apps, the settings switch) is likewise unverified until
  Kammy's device pass.

## Addendum (2026-12-03): per-app genre settings screen

Kammy asked for a dedicated screen to choose each app's
genre, rather than living with the code table alone.
`AppCategoryActivity` (reached from the context-bias
section of the settings screen) lists apps and gives each
a nine-way in-row choice: 仕事チャット / 仕事文書 / 私用 /
SNS / ゲーム / その他・ビジネス / その他・砕け /
その他（寄せない） / 自動.

Resolution order is now:

1. the user's per-app setting (SharedPreferences key
   `appgenre_<packageName>` -> a `ContextBias.Genre`
   name; その他 resolves to no category, i.e. an empty
   boost set),
2. the built-in package table,
3. the time-band fallback.

`ContextBias.resolve(packageName, userGenres)` implements
the order and stays pure JVM; the service reads the
settings into a map on every input start. With nothing
stored, resolution is byte-for-byte the v0 behaviour.

The list on the screen is the union of (a) packages the
IME has actually served — the service records each input
target's package name at `onStartInput` into an
on-device StringSet (`genre_seen_packages`), never sent
anywhere; (b) the built-in table, so an app can be
classified before first use; (c) packages with a setting
stored, and packages added by hand on the screen (they
join the same set). No QUERY_ALL_PACKAGES: labels resolve
through the PackageManager for packages visible to the
app (the manifest declares a MAIN/LAUNCHER `<queries>`
block), and anything invisible shows its package name.

Verification (host): the full app sources pass the
kotlinc triage compile (android-34), and `resolve`'s
order is exercised by a JVM harness against
`ContextBias.kt` alone — user WORK_CHAT overrides the
table's PRIVATE for LINE, user OTHER yields no category
over both a PRIVATE and a WORK_CHAT table entry, an unset
listed app resolves through the table. On-device behaviour
of the screen itself is Kammy's usual pass.

## Public port verification (fix115, 2026-12-03, host)

- No boost set: the full regtest run against the current
  public snapshot (193 queries) is GREEN — set changes 0,
  order changes 0 (one timing warning, no hard failures).
  The port is a no-op until a genre actually resolves.
- WORK_CHAT seed injected via `POBOX_CONTEXT_BOOST`: set
  changes 0 across all 193 queries; order changes 2 —
  相談 lifts to index 1 for `so` and 申請 to index 1 for
  `shin`, while both group leaders （その / 新） stay at
  index 0, the leader cap working as designed on the
  public engine's two ranking groups.
