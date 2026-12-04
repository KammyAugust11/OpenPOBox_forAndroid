#ifndef _POBOXLIB_H_
#define _POBOXLIB_H_

typedef int POBOX_INT;
// 初期化
POBOX_INT pobox_init(void);
// 終了
void pobox_finish(void);
typedef enum {
	POBOXDICT_STANDARD,	// 標準辞書
	POBOXDICT_LOCATION,	// 地名辞書
	POBOXDICT_PERSONNAME	// 人名辞書
} POBoxDictKind;

typedef enum {
	POBOXDICT_TEXT,		// テキスト型式(非圧縮/交換型式)
	POBOXDICT_SARY,		// SARY型式
	POBOXDICT_LOOKUP,	// トライ型式
	POBOXDICT_PDB,		// PalmのPDB型式
	POBOXDICT_PDB_VFS	// PalmのVFS(MSなど)のPDB型式
} POBoxDictType;

typedef struct {
	char *name;
	POBoxDictKind kind;
	POBoxDictType type;
	int readonly;
	int backup;		// Palm用: HotSyncでBackupするかどうか
} POBoxDict;

// 使用可能な辞書リストの取得
POBOX_INT pobox_getdictlist(POBoxDict *dictlist[], POBOX_INT limit);
// 使用する辞書の指定
POBOX_INT pobox_usedict(POBoxDict *dict);
// 辞書の属性を設定
POBOX_INT pobox_setattr(POBoxDict *dict, POBoxDict *newdict);
// 辞書に単語を登録
POBOX_INT pobox_regword(POBoxDict *dict, unsigned char *word,
        unsigned char *pattern, unsigned char *context);
// 辞書から単語を削除
POBOX_INT pobox_delword(POBoxDict *dict, unsigned char *word,
        unsigned char *pattern);
// 読みと単語の両方が一致するエントリを全て削除(文脈違い含む)。
// 削除した件数を返す。ユーザー辞書エディタ用。
POBOX_INT pobox_delpair(POBoxDict *dict, unsigned char *word,
        unsigned char *pattern);
// 文脈つきエントリ（つながり学習）だけを全て削除し、件数を返す。
POBOX_INT pobox_clearpairs(POBoxDict *dict);
// 辞書のエントリを全て削除し、件数を返す（学習の全消去用）。
POBOX_INT pobox_clearlearn(POBoxDict *dict);
// 辞書ファイル（書式は辞書本体と同じ: 読み TAB 単語 [TAB 文脈]）を
// 書き込み可能な辞書へ取り込む。登録は pobox_regword の意味論で
// 行うため、既にあるエントリは重複せず、学習上限も効く。
// 戻り値 0=成功、-1=ファイルが開けない/対象が不適。
// added/dups/bad は行単位の件数（新規/既存/不正で読み飛ばし）。
// NULL のカウンタは数えない。
POBOX_INT pobox_import_learn(POBoxDict *dict, const char *path,
        int *added, int *dups, int *bad);
// 登録単語数の取得
POBOX_INT pobox_entries(POBoxDict *dict);
// n番目の登録単語の取得
POBOX_INT pobox_getent(POBoxDict *dict, POBOX_INT nth,
	unsigned char *word, unsigned char *pattern);
// n番目のエントリに単語を登録
POBOX_INT pobox_regent(POBoxDict *dict, POBOX_INT nth,
	unsigned char *word, unsigned char *pattern, unsigned char *context);
// n番目の登録単語の削除
POBOX_INT pobox_delent(POBoxDict *dict, POBOX_INT nth);
// 辞書検索の実行
POBOX_INT pobox_search(unsigned char *pattern);
// インデクスを指定して検索結果の単語を得る
POBOX_INT pobox_getcands(unsigned char **cands,
        unsigned char **patterns, POBOX_INT first, POBOX_INT n);
// 検索モードの指定
void pobox_searchmode(POBOX_INT mode);
// fix90: runtime gate for the approximate (1-mismatch) scan
// pass in search_impl; 1 = on (historical behaviour, default).
void pobox_set_approx_pass(POBOX_INT on);
// Personal typo model v0: weight the
// approximate pass's rescues by substitution plausibility
// (seeded confusion table); default OFF on the merged
// line (env POBOX_TYPO_MODEL=1 enables on the host; the
// Android settings switch drives it on device).  See
// docs/typo-model-v0.md.
void pobox_set_typo_model(POBOX_INT on);
// Personal typo model v1: the
// learned substitution-pair table on top of v0.  The
// engine records a pair whenever a buried approximate
// rescue is selected; pairs confirmed >= 3 times across
// >= 2 epochs (input sessions) promote their rescues
// above the v0 seed tiers.  Default ON (env
// POBOX_TYPO_LEARN=0 also disables); an empty table is
// byte-identical to v0.  See docs/typo-model-v1.md.
void pobox_set_typo_learn(POBOX_INT on);
// Typo model, research edition: the
// syllable-transposition fallback pass and the measured
// seed v2.  When the normal search collects fewer than
// 10 candidates, adjacent-mora swaps of the query are
// searched exactly and join the fallback group at the
// transposition tier.  Default ON with the typo model
// (env POBOX_TYPO_TRANSPO=0 also disables).  See
// docs/typo-model-v2.md.
void pobox_set_typo_transpo(POBOX_INT on);
// Advance the epoch (one IME input session); the
// service calls this at every input start.
void pobox_typo_epoch_bump(void);
// Host harness: set the epoch directly (fake sessions).
void pobox_typo_set_epoch(int epoch);
// Record one event for a (typed -> intended) pair in
// the current epoch.  The selection hook calls this
// after extracting the pair; the harness calls it
// directly to exercise the table mechanics.
void pobox_typo_learn_note(int typed, int intended);
// Forget every learned pair and delete the table file.
void pobox_typo_learn_reset(void);
// Inspection: 1 when the pair is in the table, with
// its saturating count and distinct-epoch count.
int pobox_typo_learn_lookup(int typed, int intended, int *count, int *epochs);
// Context bias v0: stably lift
// candidates whose surface word is in the active context
// boost set inside their ranking group (never across the
// pinned block, a group/tier boundary, or a group leader);
// 1 = on (default; env POBOX_CONTEXT_BIAS=0 also
// disables).  See docs/context-bias-v0.md.
void pobox_set_context_bias(POBOX_INT on);
// Replace the boost set (UTF-8 surface words); an empty
// set makes the bias a no-op.  On the host, the env var
// POBOX_CONTEXT_BOOST (comma-separated words) seeds the
// set when this has never been called.
void pobox_set_context_boost(const char *const *words, POBOX_INT nwords);
// Reading normalization:
// canonicalize a romaji reading (romaji -> kana -> canonical
// romaji) so spelling variants reach the same dictionary
// entries.  Returns 1 on success (out = canonical form),
// 0 on failure.  pobox_set_normalize switches the dictionary
// load-time rewrite and the search-side canonicalization
// on/off (default ON; env POBOX_NORMALIZE=0 also disables).
int pobox_normalize_reading(const unsigned char *in, unsigned char *out, int outcap);

/* The pattern the last search ran with (the canonical form of
 * the input when normalization applied); candidate patterns
 * are in this spelling.  Valid until the next search. */
const unsigned char *pobox_lastquery(void);

/* Typo tiers of the last search's candidates [first, first+n),
 * low four bits: 0 learned, 1 strong / not a rescue, 2 weak,
 * 3 transposition, 4 implausible; all 0 while the typo model
 * is off.  POBOX_TIER_RESCUE is added for a plausible typo
 * rescue of the approximate group. */
#define POBOX_TIER_RESCUE 0x10
POBOX_INT pobox_getcandtiers(unsigned char *tiers, POBOX_INT first, POBOX_INT n);

/* Assist keyboards: letter keys that can follow the input
 * typed, from the last search's candidates (bit c - 'a';
 * bit 30 = at least one key confirmed by a candidate). */
unsigned int pobox_nextkeys(const unsigned char *typed);

/* Typo model, typed-spelling substitutions (kunrei-style
 * input): 0 off, 1 always, 2 automatic (on once a kunrei
 * spelling has been typed; the default). */
void pobox_set_typo_kunrei(POBOX_INT mode);
void pobox_set_normalize(int on);
// pblex ranking: pblex unigram-cost ranking of
// predictive-search candidates in pobox_search/pobox_search_ctx
// (default ON; env POBOX_RANKING=0 also disables).  No-op when
// the lexicon (pblex.bin) is not loaded.
void pobox_set_ranking(int on);
#define POBOX_EXACT 1
#define POBOX_APPROXIMATE 2
// コンテクストの指定
void pobox_context(unsigned char *context, POBOX_INT contextlen);
// 選択単語の指定 / 単語学習処理
void pobox_select(POBOX_INT selindex);

//
//	Search contexts (parallel-search branch, Phase 1).
//	A PoBoxSearchContext carries everything pobox_search() used
//	to keep in file-static variables: the candidate list, the
//	search mode, the context string and the asearch pattern
//	state.  The legacy entry points above run on a built-in
//	default context, so existing callers are unaffected.
//	Dictionary registration and learning (pobox_regword,
//	pobox_select, ...) stay single-threaded; contexts only
//	make the search itself reentrant.
//
typedef struct PoBoxSearchContext PoBoxSearchContext;
PoBoxSearchContext *pobox_searchctx_new(void);
void pobox_searchctx_free(PoBoxSearchContext *ctx);
void pobox_searchctx_searchmode(PoBoxSearchContext *ctx, POBOX_INT mode);
void pobox_searchctx_context(PoBoxSearchContext *ctx, unsigned char *context, POBOX_INT contextlen);
POBOX_INT pobox_search_ctx(PoBoxSearchContext *ctx, unsigned char *pattern);
POBOX_INT pobox_searchctx_getcands(PoBoxSearchContext *ctx,
	unsigned char **cands, unsigned char **patterns, POBOX_INT first, POBOX_INT n);
void pobox_searchctx_select(PoBoxSearchContext *ctx, POBOX_INT selindex);

// Write a dictionary back to its file (a read-only dictionary
// is left alone).  pobox_usedict(NULL) calls this for every
// dictionary.
POBOX_INT pobox_save(POBoxDict *dict);

//
//	Read-only dictionary access for the sentence converter
//	(pbconv.c).  Dictionary d's entries are numbered in
//	priority order; its generation changes whenever the entry
//	array is modified, and entry pointers stay valid until then.
//
int pobox_internal_ndicts(void);
int pobox_internal_nentries(int d);
int pobox_internal_generation(int d);
int pobox_internal_entry(int d, int i, const unsigned char **pat,
	const unsigned char **word, const unsigned char **context);
// Entries dropped at load time for carrying invalid UTF-8 or a
// literal U+FFFD in some field (corrupted learned entries).
int pobox_internal_dropped(void);
#endif
