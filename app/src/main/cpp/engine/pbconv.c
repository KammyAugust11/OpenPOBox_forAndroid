//
//	pbconv.c - sentence (multi-word) conversion on top of the
//	POBox dictionaries.  See pbconv.h for the purpose.
//
//	Model
//	-----
//	1. The romaji reading is converted to kana syllables, with
//	   the same rules as Roma2Kana(), remembering which romaji
//	   characters each syllable came from.
//	2. Every dictionary reading is converted to kana the same
//	   way and indexed by that kana string.  Matching on kana
//	   makes the spelling of the romaji irrelevant ("si"/"shi",
//	   "nn"/"n", ...), which the engine's own romaji matching
//	   cannot do.
//	3. A lattice is built: one node for every dictionary word
//	   whose reading matches a stretch of syllables, plus
//	   okurigana nodes (SKK-style stem entries such as
//	   "hashir" + one kana) and a fallback node that leaves a
//	   syllable as typed.
//	4. The cheapest paths through the lattice are the
//	   conversions.  The dictionary carries no part-of-speech
//	   or connection data, so the cost model is a deliberately
//	   simple one:
//	     - a word costs more the later it stands in its
//	       dictionary (the bundled dictionary is roughly
//	       frequency-ordered at the front; the learning
//	       dictionary is most-recent-first),
//	     - every word adds a fixed cost, so fewer, longer
//	       words win,
//	     - a short built-in list of particles and auxiliary
//	       forms supplies the little grammar there is.
//	   Learned words (and learned word pairs, the engine's
//	   context entries) are cheap, so the conversion follows
//	   what the user actually picks.
//
//	This is not a full kana-kanji converter; it is the
//	strongest thing the existing dictionary can support.
//
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "romakana.h"
#include "poboxlib.h"
#include "pblex.h"
#include "pbconv.h"

extern int pobox_euc_to_utf8(unsigned char *in, unsigned char *out, int outcap);

typedef unsigned char UC;

/////////////////////////////////////////////////////////////////
//
//	Cost model constants
//
/////////////////////////////////////////////////////////////////

#define COST_WORD	3.0f	// added per word: fewer words win
#define COST_RARE	13.0f	// a word past the frequency-ordered part
				// of the dictionary (PRED_RANK_LIMIT):
				// its position says nothing about how
				// common it is
#define COST_UNKNOWN	12.0f	// a syllable left as typed
#define COST_RAW	1.0f	// a non-kana character passed through
#define COST_FRAGMENT	4.0f	// lone kana that is not a particle
#define COST_SINGLE	1.5f	// one-syllable non-kana word
#define COST_OKURI	1.0f	// stem + okurigana composite
#define COST_OKURI_BASE	13.0f	// ... its dictionary cost
#define COST_BUILTIN	4.0f	// built-in particle / ending
#define COST_GREETING	2.0f	// built-in set phrase
#define COST_CHUNK	2.5f	// short all-kana entry that is no known word
#define COST_BARE	3.0f	// bare kanji where "kanji + kana" is a word
#define COST_NAME	3.0f	// single kanji with a long, rare reading
#define COST_ASCII	2.0f	// a word written in Latin letters
#define COST_TAIL	2.0f	// kana before an unfinished syllable
#define TAIL_SYLLABLES	3
#define WHOLE_MARGIN	3.0f	// alternatives this close to the best are shown
#define COST_LEARN_BASE	0.8f	// learned word, most recent
#define COST_LEARN_STEP	0.25f	// ... growing with ln(position)
#define COST_LEARN_PAIR	0.3f	// learned (previous word -> word)
#define COST_BOS_FUNC	4.0f	// particle/auxiliary opening a sentence
#define COST_BOS_FRAG	2.0f	// ... a fragment even more so
#define COST_PART_PART	2.5f	// two lone-kana particles in a row
#define COST_NOUN_VERBAL	3.5f	// verb ending right after a noun
#define LEAD_MARGIN	4.0f	// see pbconv_leads()
#define FORBIDDEN	(-1.0e9f)	// trans_cost(): step not allowed
#define IS_FORBIDDEN(t)	((t) < -1.0e8f)
#define PRED_RANK_LIMIT	8000	// frequency-ordered part of the dictionary

//
//	Cost model with the conversion lexicon (pblex) loaded.  Costs
//	are the lexicon's: -500 * ln(probability), so 700 more means
//	four times rarer.  A path costs the sum of its words plus the
//	connection cost of every adjacent pair of word classes.
//
#define LX_UNKNOWN	9000.0f	// a syllable left as typed
#define LX_TAIL		1500.0f	// kana before an unfinished syllable
#define LX_SYMBOL	500.0f	// punctuation, a non-kana character
#define LX_LEARN_LONG	300.0f	// cost of the most recently learned word,
#define LX_LEARN_TWO	1000.0f	// ... of one that is two syllables long,
#define LX_LEARN_ONE	2000.0f	// ... and of a single syllable
#define LX_LEARN_STEP	250.0f	// ... rising with ln(position)
#define LX_PAIR		1500.0f	// discount of a learned (previous -> word)
#define LX_NEWWORD	800.0f	// surcharge of a learned word the lexicon lacks
#define LX_EXTRA	7000.0f	// a POBox dictionary word the lexicon lacks
#define LX_EXTRA_ASCII	2500.0f	// ... written in Latin letters
#define LX_WHOLE_MARGIN	3000.0f	// alternatives this close to the best are shown
#define LX_LEAD_MARGIN	1500.0f	// see pbconv_leads()
#define LX_BEAM		16000.0f	// paths this far behind the best are dropped
#define LX_PRED_KEYS	3000	// keys looked at for the predictive cost
#define LX_SPAN_HEAD	40	// lexicon words kept per span at the start
#define LX_SPAN		20	// ... and elsewhere
#define LX_SPAN_EXTRA	4	// POBox-only words kept per span

#define KBEST		5	// paths kept per node
#define MAXSPAN		16	// longest word, in syllables
#define MAXKEY		120	// longest reading key, in bytes
#define BI_SIZE		2048	// built-in word table: a power of two,
				// well above the list sizes
#define MAXUNITS	PBCONV_MAXROMA
#define MAXWHOLE	4	// whole-sentence candidates returned
#define MAXHEADS	24	// first-segment candidates returned
#define SPAN_CAP_HEAD	30	// words kept per span at the start
#define SPAN_CAP	12	// ... and elsewhere
#define SPAN_CAP_OKURI	6

/////////////////////////////////////////////////////////////////
//
//	Romaji -> kana with position tracking
//
//	Same table and same fallback rules as Roma2Kana() in
//	romakana_he.c (kept in step by the desktop check that
//	compares the two over the whole dictionary), plus one
//	addition: "n'" is a syllabic n, the dictionary's way of
//	writing it before a vowel ("kin'you").
//
/////////////////////////////////////////////////////////////////

#define RKN 240

typedef struct {
	const UC *roma;
	int len;
	UC kana[8];	// UTF-8
	int klen;
} RkEnt;

static RkEnt rkent[RKN];
static int rkfirst[256];	// first table entry per leading byte
static int rknext[RKN];		// next entry with the same leading byte
static int rk_ready = 0;

static void rk_init(void)
{
	RomaKana *t;
	int i, last[256];
	if(rk_ready) return;
	t = InitRomaTable();
	if(t == NULL) return;
	for(i=0;i<256;i++){ rkfirst[i] = -1; last[i] = -1; }
	for(i=0;i<RKN;i++){
		UC tmp[16];
		int c;
		rkent[i].roma = t[i].roma;
		rkent[i].len = strlen((char*)t[i].roma);
		pobox_euc_to_utf8(t[i].kana, tmp, sizeof(tmp));
		rkent[i].klen = strlen((char*)tmp);
		if(rkent[i].klen > 7) rkent[i].klen = 7;
		memcpy(rkent[i].kana, tmp, rkent[i].klen);
		rkent[i].kana[rkent[i].klen] = '\0';
		// Chain per leading byte in table order: the first
		// matching entry must win, as in Roma2Kana().
		c = rkent[i].roma[0];
		rknext[i] = -1;
		if(last[c] < 0) rkfirst[c] = i; else rknext[last[c]] = i;
		last[c] = i;
	}
	// The romaji strings are literals; only the table array
	// itself was allocated.
	free(t);
	rk_ready = 1;
}

// One syllable of the reading.
typedef struct {
	UC k[8];	// UTF-8 text of the syllable
	UC klen;
	UC kana;	// 1 = kana, 0 = a character left as typed
	short roff;	// offset of its romaji in the reading
	short rlen;
} Unit;

#define HIRA_N		"\343\202\223"	/* hiragana n */
#define HIRA_TSU	"\343\201\243"	/* small tsu */

static int in_set(const char *set, int c)
{
	// strchr() semantics on purpose: the terminator is "in" the
	// set, which is what Roma2Kana()'s StrChr calls rely on.
	return strchr(set, c) != NULL;
}

static void unit_set(Unit *u, const char *k, int kana, int roff, int rlen)
{
	int n = strlen(k);
	if(n > 7) n = 7;
	memcpy(u->k, k, n);
	u->k[n] = '\0';
	u->klen = n;
	u->kana = kana;
	u->roff = roff;
	u->rlen = rlen;
}

// Convert roma[0..len) (already lower-case, NUL-terminated at
// len) to syllables.  Returns the syllable count, -1 on overflow.
// With alt=0 this is THE romaji rule of the app (the same as
// Roma2Kana() in romakana_he.c and as pbconv_roma2kana_utf8()
// shows): "nn" is always a syllabic n and a vowel after it
// stands alone.  alt=1 selects the traditional reading of "nn"
// before a vowel or y (the second n starts a na-row syllable);
// it exists only so pbconv_convert() can also offer the words
// that reading names (konna, konnyaku), whose dictionary
// readings keep the "nn" spelling.  The display conversion and
// the dictionary index never use alt=1.
static int rk_track_mode(const UC *r, int len, Unit *u, int maxu, int alt)
{
	static const char *cons_n = "bcdfghjklmnpqrstvwxz";
	static const char *cons_y = "bcdfghjklmpqrstvwxyz";
	int i = 0, n = 0;
	while(i < len){
		int e, c = r[i], c1, c2;
		char raw[2];
		if(n >= maxu) return -1;
		for(e=rkfirst[c]; e>=0; e=rknext[e]){
			if(strncmp((char*)r+i, (char*)rkent[e].roma, rkent[e].len) == 0)
				break;
		}
		if(e >= 0){
			unit_set(&u[n++], (char*)rkent[e].kana, 1, i, rkent[e].len);
			i += rkent[e].len;
			continue;
		}
		c1 = r[i+1];
		c2 = c1 ? r[i+2] : 0;
		if(alt && c == 'n' && c1 == 'n' && (c2 == 0 || in_set(cons_n, c2))){
			unit_set(&u[n++], HIRA_N, 1, i, 2); i += 2;
		}
		else if(alt && c == 'n' && c1 == 'n' && c2 == 'i' && r[i+3] == 0){
			unit_set(&u[n++], HIRA_N, 1, i, 2); i += 2;
		}
		else if(!alt && c == 'n' && c1 == 'n'){
			// "nn" is always a syllabic n, both n's
			// consumed, whatever follows: a vowel after
			// it stands alone (itibannue -> ichiban'ue).
			// Same rule as Roma2Kana() in romakana_he.c.
			unit_set(&u[n++], HIRA_N, 1, i, 2); i += 2;
		}
		else if(c == 'n' && in_set(cons_n, c1)){
			unit_set(&u[n++], HIRA_N, 1, i, 1); i += 1;
		}
		else if(c != 0 && in_set(cons_y, c) && c == c1){
			unit_set(&u[n++], HIRA_TSU, 1, i, 1); i += 1;
		}
		else if(c == 't' && c1 == 'c' && c2 == 'h'){
			// Hepburn "tch" (metcha, itchi): a small tsu.
			unit_set(&u[n++], HIRA_TSU, 1, i, 1); i += 1;
		}
		else if(c == 'n' && c1 == '\''){
			unit_set(&u[n++], HIRA_N, 1, i, 2); i += 2;
		}
		else {
			raw[0] = c; raw[1] = '\0';
			unit_set(&u[n++], raw, 0, i, 1); i += 1;
		}
	}
	return n;
}

static int rk_track(const UC *r, int len, Unit *u, int maxu)
{
	return rk_track_mode(r, len, u, maxu, 0);
}

static void lower_copy(UC *dst, const UC *src, int len)
{
	int i;
	for(i=0;i<len;i++){
		UC c = src[i];
		dst[i] = (c >= 'A' && c <= 'Z') ? c - 'A' + 'a' : c;
	}
	dst[len] = '\0';
}

int pbconv_roma2kana_utf8(const UC *roma, UC *out, int outcap)
{
	static Unit units[MAXUNITS];
	UC buf[PBCONV_MAXROMA + 1];
	int len, n, i, o = 0;
	if(outcap <= 0) return 0;
	out[0] = '\0';
	if(roma == NULL) return 0;
	rk_init();
	len = strlen((char*)roma);
	if(!rk_ready || len > PBCONV_MAXROMA){
		// Too long to convert: hand the input back unchanged.
		if(len >= outcap) len = outcap - 1;
		memcpy(out, roma, len);
		out[len] = '\0';
		return len;
	}
	lower_copy(buf, roma, len);
	n = rk_track(buf, len, units, MAXUNITS);
	for(i=0;i<n;i++){
		if(o + units[i].klen >= outcap) break;
		memcpy(out+o, units[i].k, units[i].klen);
		o += units[i].klen;
	}
	out[o] = '\0';
	return o;
}

/////////////////////////////////////////////////////////////////
//
//	Kana index of a dictionary
//
//	Key = the entry's reading in kana (UTF-8).  Okurigana stem
//	entries (reading ends in a consonant, e.g. "hashir") are
//	keyed by the stem's kana followed by that consonant letter.
//	Entries whose reading is not kana at all (postal codes,
//	symbols) are not indexed.  Chains keep dictionary order.
//
/////////////////////////////////////////////////////////////////

#define MAXDICT 10

typedef struct {
	int built;
	int generation;
	int n, cap;		// indexed entries
	int *ent;		// entry number in the dictionary
	unsigned int *koff;	// key offset in keys[]
	unsigned char *klen;
	int *next;		// next entry with the same hash
	int *bucket;
	unsigned int nbucket;	// power of two
	UC *keys;
	unsigned int keysize, keycap;
} Index;

static Index idx[MAXDICT];

static unsigned int key_hash(const UC *k, int len)
{
	unsigned int h = 2166136261u;
	int i;
	for(i=0;i<len;i++){ h ^= k[i]; h *= 16777619u; }
	return h;
}

static int is_okuri_cons(int c)
{
	// The engine's own okurigana rule (consonant() in poboxlib.c).
	return c != 0 && strchr("bcdfghjklmpqrstvwxyz", c) != NULL;
}

// Kana key of a dictionary reading; 0 when the reading is not
// indexable.
static int reading_key(const UC *pat, const UC *word, UC *key)
{
	static Unit units[MAXKEY];
	UC buf[MAXKEY + 1];
	int len = strlen((char*)pat), n, i, o = 0, okuri = 0;
	if(len == 0 || len > MAXKEY / 2) return 0;
	lower_copy(buf, pat, len);
	if(is_okuri_cons(buf[len-1]) && len >= 2 &&
	   !(buf[len-1] == buf[len-2])){
		// Candidate okurigana stem: only when the plain
		// conversion below fails and the word is not ASCII.
		okuri = buf[len-1];
	}
	n = rk_track(buf, len, units, MAXKEY);
	if(n <= 0) return 0;
	for(i=0;i<n;i++) if(!units[i].kana) break;
	if(i < n){
		if(!okuri || !(word[0] & 0x80)) return 0;
		buf[len-1] = '\0';
		n = rk_track(buf, len-1, units, MAXKEY);
		if(n <= 0) return 0;
		for(i=0;i<n;i++) if(!units[i].kana) return 0;
	} else {
		okuri = 0;
	}
	for(i=0;i<n;i++){
		if(o + units[i].klen + 2 > MAXKEY) return 0;
		memcpy(key+o, units[i].k, units[i].klen);
		o += units[i].klen;
	}
	if(okuri) key[o++] = okuri;
	key[o] = '\0';
	return o;
}

static void index_free(Index *x)
{
	free(x->ent); free(x->koff); free(x->klen);
	free(x->next); free(x->bucket); free(x->keys);
	memset(x, 0, sizeof(*x));
}

static void index_build(int d)
{
	Index *x = &idx[d];
	int nent = pobox_internal_nentries(d);
	int gen = pobox_internal_generation(d);
	int i;
	unsigned int nb;
	index_free(x);
	x->generation = gen;
	x->built = 1;
	if(nent <= 0) return;
	x->cap = nent;
	x->ent = (int*)malloc(sizeof(int) * nent);
	x->koff = (unsigned int*)malloc(sizeof(unsigned int) * nent);
	x->klen = (unsigned char*)malloc(nent);
	x->next = (int*)malloc(sizeof(int) * nent);
	x->keycap = 1 << 16;
	x->keys = (UC*)malloc(x->keycap);
	if(!x->ent || !x->koff || !x->klen || !x->next || !x->keys){
		index_free(x); x->built = 1; x->generation = gen;
		return;
	}
	for(i=0;i<nent;i++){
		const UC *pat, *word, *ctx;
		UC key[MAXKEY + 4];
		int kl;
		if(pobox_internal_entry(d, i, &pat, &word, &ctx) < 0) continue;
		if(pat == NULL || word == NULL || !*word) continue;
		kl = reading_key(pat, word, key);
		if(kl <= 0) continue;
		if(x->keysize + kl + 1 > x->keycap){
			UC *nk;
			x->keycap *= 2;
			nk = (UC*)realloc(x->keys, x->keycap);
			if(nk == NULL) break;
			x->keys = nk;
		}
		memcpy(x->keys + x->keysize, key, kl + 1);
		x->ent[x->n] = i;
		x->koff[x->n] = x->keysize;
		x->klen[x->n] = kl;
		x->keysize += kl + 1;
		x->n++;
	}
	// Memory: the arrays were sized for every entry and the key
	// pool grows by doubling; give back what the build did not
	// use (not every entry is indexable, and the pool's last
	// doubling is mostly empty - over 1 MB for the bundled
	// dictionary).  A failed shrink keeps the larger block.
	if(x->n > 0 && x->n < x->cap){
		int *ni; unsigned int *nu; unsigned char *nc;
		if((ni = (int*)realloc(x->ent, sizeof(int) * x->n)) != NULL) x->ent = ni;
		if((nu = (unsigned int*)realloc(x->koff, sizeof(unsigned int) * x->n)) != NULL) x->koff = nu;
		if((nc = (unsigned char*)realloc(x->klen, x->n)) != NULL) x->klen = nc;
		if((ni = (int*)realloc(x->next, sizeof(int) * x->n)) != NULL) x->next = ni;
		x->cap = x->n;
	}
	if(x->keysize > 0 && x->keysize < x->keycap){
		UC *nk = (UC*)realloc(x->keys, x->keysize);
		if(nk != NULL){ x->keys = nk; x->keycap = x->keysize; }
	}
	for(nb=256; nb < (unsigned int)x->n * 2; nb <<= 1);
	x->nbucket = nb;
	x->bucket = (int*)malloc(sizeof(int) * nb);
	if(x->bucket == NULL){ x->n = 0; return; }
	for(i=0;i<(int)nb;i++) x->bucket[i] = -1;
	// Insert back to front so that each chain runs in
	// dictionary (priority) order.
	for(i=x->n-1;i>=0;i--){
		unsigned int h = key_hash(x->keys + x->koff[i], x->klen[i]) & (nb - 1);
		x->next[i] = x->bucket[h];
		x->bucket[h] = i;
	}
}

static void index_refresh(void)
{
	int d, nd = pobox_internal_ndicts();
	if(nd > MAXDICT) nd = MAXDICT;
	rk_init();
	if(!rk_ready) return;
	for(d=0;d<nd;d++){
		if(!idx[d].built ||
		   idx[d].generation != pobox_internal_generation(d))
			index_build(d);
	}
}

void pbconv_prepare(void)
{
	index_refresh();
}

/////////////////////////////////////////////////////////////////
//
//	Word classes
//
//	The only grammar in the model: which hiragana words are
//	particles / auxiliary forms.  They may follow a word freely
//	but should not open a sentence, and a lone kana that is in
//	neither list is a fragment, not a word.
//
/////////////////////////////////////////////////////////////////

#define CLS_CONTENT	0
#define CLS_PART	1	// particle
#define CLS_AUX		2	// auxiliary / inflection ending
#define CLS_FRAG	3	// lone kana, neither of the above
#define CLS_UNKNOWN	4	// syllable left as typed
#define CLS_RAW		5	// non-kana character

static const char *particles[] = {
	"は","が","を","に","で","と","も","の","へ","や","か","ね","よ","な",
	"わ","ぞ","さ","ば","て",
	"から","まで","より","など","だけ","しか","ほど","くらい","ぐらい",
	"ばかり","には","では","とは","にも","でも","へは","へも","とも",
	"のは","のが","のを","のに","ので","のも","のか","かも","かな","よね",
	"けど","けれど","けれども","って","なら","たら","ながら","つつ",
	"こそ","さえ","すら","のみ","とか","やら","ずつ","からは","からの",
	"までの","までに","への","との","での","について","によって",
	"により","において","として","にて","については",
	NULL
};

static const char *auxiliaries[] = {
	"です","ます","でした","ました","ません","ませんでした","でしょう",
	"ましょう","だ","だった","だろう","である","であり","ない","なかった",
	"なく","なくて","たい","たく","た","ている","ています","ていた",
	"ていました","ていない","ていません","てる","てた","ており",
	"ております","ておく","てある","てくる","ていく","てみる",
	"てしまう","てください","ちゃう","ちゃった","れる","られる","れた",
	"られた","せる","させる","する","した","して","します","しました",
	"しません","しましょう","しまして","しない","しよう","すれば",
	"しています","していました","しております",
	"され","される","された","されて","されます","されました",
	"されています","でき","できる","できた","できて","できます",
	"できました","できない","できません","いる","いた","いて","います",
	"いました","いません","ある","あった","あり","あります",
	"ありました","ありません","なる","なった","なり","なって",
	"なります","なりました","なりません","ください","ございます",
	"ございました","ございません","いたします","いたしました",
	"おります","よう","ような","ように","そう","そうな","そうに",
	"そうだ","そうです","らしい","みたい","はず","べき","ん","んだ",
	"んです","のだ","のです","ですね","ですよ","ですか","ですが",
	"ですので","でしたら","でしょうか","ますね","ますよ","ますか",
	"ますが","ますので","ましたら","ましたが","ませんか","ませんが",
	"ましょうか","ではありません","ではない","じゃない",
	"かもしれません","かもしれない","たり","だり","ず","ぬ","う",
	NULL
};

// Endings that attach to an inflected form (kai + tai,
// okuri + masu), never directly to a noun.
static const char *verb_endings[] = {
	"たい","たく","ます","ました","ません","ませんでした","ましょう",
	"た","て","ている","ています","ていた","ていました","ていない",
	"ていません","てる","てた","ており","ております","ておく","てある",
	"てくる","ていく","てみる","てしまう","てください","ちゃう",
	"ちゃった","れる","られる","れた","られた","せる","させる",
	"ますね","ますよ","ますか","ますが","ますので","ましたら",
	"ましたが","ませんか","ませんが","ましょうか","たり","ながら",
	NULL
};

// Set phrases that are normally written in kana.
static const char *greetings[] = {
	"こんにちは","こんばんは","おはよう","おはようございます",
	"ありがとう","ありがとうございます","ありがとうございました",
	"すみません","ごめんなさい","よろしく","はい","いいえ",
	NULL
};

// Ordinary words that are normally written in kana.  The
// dictionary also holds many short kana chunks that are not
// words (pieces of phrases); a short all-kana entry outside
// these lists is treated as such a chunk.
static const char *kanawords[] = {
	"お","ご",
	"こと","もの","ため","とき","ところ","ほう","わけ","つもり",
	"まま","うち","ほか","あと","たび","かた","ふう",
	"これ","それ","あれ","どれ","ここ","そこ","あそこ","どこ","この",
	"その","あの","どの","こう","どう","ああ","こんな","そんな",
	"あんな","どんな","こちら","そちら","あちら","どちら","だれ","なに",
	"なぜ","いつ","いくつ","いくら","どなた",
	"いい","よい","よく","やる","くる","いく","みる","おく","しまう",
	"もらう","くれる","あげる","わかる","わかり","わかった","やすい",
	"にくい","ほしい",
	"また","まだ","もう","ただ","すぐ","すぐに","かなり","とても",
	"ぜひ","もし","もっと","ずっと","きっと","やはり","やっぱり",
	"たぶん","ちょっと","すこし","たくさん","いろいろ","さらに",
	"すでに","まず","つまり","なお","ほぼ","ほとんど","ちゃんと",
	"しかし","そして","それで","だから","ただし","および",
	"または","なので","ところで","ちなみに","さて","それでは",
	"みんな","みなさん","あなた","ぼく","おれ",
	"きれい","だめ","すごい","うれしい","おいしい","ありがたい",
	"おかげ","おすすめ","おそらく","いつも",
	NULL
};

static const char *bi_word[BI_SIZE];
static UC bi_class[BI_SIZE];
static UC bi_kind[BI_SIZE];	// 1 = set phrase, 2 = known kana word (class only)
static UC bi_verbal[BI_SIZE];	// 1 = attaches to an inflected form
static int bi_ready = 0;

static void bi_add(const char *w, int cls, int kind)
{
	unsigned int h = key_hash((const UC*)w, strlen(w)) & (BI_SIZE - 1);
	while(bi_word[h]){
		if(strcmp(bi_word[h], w) == 0) return;	// first list wins
		h = (h + 1) & (BI_SIZE - 1);
	}
	bi_word[h] = w;
	bi_class[h] = cls;
	bi_kind[h] = kind;
}

// Slot of a built-in word, -1 when s[0..len) is not one.
static int bi_find(const UC *s, int len)
{
	unsigned int h = key_hash(s, len) & (BI_SIZE - 1);
	while(bi_word[h]){
		if((int)strlen(bi_word[h]) == len && memcmp(bi_word[h], s, len) == 0)
			return (int)h;
		h = (h + 1) & (BI_SIZE - 1);
	}
	return -1;
}

static void bi_init(void)
{
	int i;
	if(bi_ready) return;
	for(i=0;particles[i];i++) bi_add(particles[i], CLS_PART, 0);
	for(i=0;auxiliaries[i];i++) bi_add(auxiliaries[i], CLS_AUX, 0);
	for(i=0;greetings[i];i++) bi_add(greetings[i], CLS_CONTENT, 1);
	for(i=0;kanawords[i];i++) bi_add(kanawords[i], CLS_CONTENT, 2);
	bi_ready = 1;
	for(i=0;verb_endings[i];i++){
		int b = bi_find((const UC*)verb_endings[i], strlen(verb_endings[i]));
		if(b >= 0) bi_verbal[b] = 1;
	}
}

// 1 when s consists of hiragana only (U+3041..U+309F, or the
// long-vowel mark).
static int all_hiragana(const UC *s)
{
	if(!*s) return 0;
	while(*s){
		if(s[0] == 0xE3 && s[1] == 0x81 && s[2] >= 0x81 && s[2] <= 0xBF){ s += 3; continue; }
		if(s[0] == 0xE3 && s[1] == 0x82 && s[2] >= 0x80 && s[2] <= 0x9F){ s += 3; continue; }
		if(s[0] == 0xE3 && s[1] == 0x83 && s[2] == 0xBC){ s += 3; continue; }
		return 0;
	}
	return 1;
}

// 1 when s is exactly one CJK ideograph.
static int single_kanji(const UC *s)
{
	return s[0] >= 0xE4 && s[0] <= 0xE9 && s[1] && s[2] && s[3] == '\0';
}

/////////////////////////////////////////////////////////////////
//
//	Lattice
//
/////////////////////////////////////////////////////////////////

typedef struct {
	short s, e;		// syllable span [s, e)
	float cost;
	UC cls;
	UC learn;		// may be learned when selected
	UC lone;		// lone-kana particle (see COST_PART_PART)
	UC stem;		// kanji word ending in kana (an inflecting stem)
	UC nounlike;		// word that does not end in kana
	UC verbal;		// ending that attaches to an inflected form
	UC plain;		// plain dictionary word (no okurigana tail, no context)
	UC bare;		// COST_BARE already applied
	unsigned short lid, rid;	// lexicon class ids (lexicon model only)
	float base;		// cost before any learning discount
	const UC *ctx;		// required end of the previous text, or NULL
	UC *surf;
	int nextend;		// next node ending at the same position
	float best[KBEST];
	int bp[KBEST];		// previous node (-1 = start)
	signed char bk[KBEST];	// ... and which of its paths
	int nbest;
	float bw;		// cheapest completion from this node on
} Node;

static int all_hiragana(const UC *s);
static int bi_find(const UC *s, int len);
static UC bi_verbal[BI_SIZE];

static Node *nodes = NULL;
static int nnodes = 0, nodecap = 0;

static Unit units[MAXUNITS];
static int nunits;
static UC romabuf[PBCONV_MAXROMA + 1];
static int romalen;
static const UC *bos_context;
static int bos_clen;

static void nodes_clear(void)
{
	int i;
	for(i=0;i<nnodes;i++) free(nodes[i].surf);
	nnodes = 0;
}

static Node *node_new(void)
{
	if(nnodes >= nodecap){
		int nc = nodecap ? nodecap * 2 : 1024;
		Node *nn = (Node*)realloc(nodes, sizeof(Node) * nc);
		if(nn == NULL) return NULL;
		nodes = nn;
		nodecap = nc;
	}
	memset(&nodes[nnodes], 0, sizeof(Node));
	return &nodes[nnodes++];
}

// Add a word node, or lower the cost of an identical one
// (same span, text and context requirement; the dictionary
// lists a word once per romaji spelling of its reading).
// from is the first node of the current start position.
static void node_add(int from, int s, int e, const UC *word, const UC *tail,
	const UC *ctx, float cost, int cls, int learn)
{
	Node *n;
	int i, wl = strlen((char*)word), tl = tail ? strlen((char*)tail) : 0;
	for(i=from;i<nnodes;i++){
		n = &nodes[i];
		if(n->e != e) continue;
		if((int)strlen((char*)n->surf) != wl + tl) continue;
		if(memcmp(n->surf, word, wl) != 0) continue;
		if(tl && memcmp(n->surf + wl, tail, tl) != 0) continue;
		if((n->ctx == NULL) != (ctx == NULL)) continue;
		if(ctx && strcmp((char*)n->ctx, (char*)ctx) != 0) continue;
		if(cost < n->cost){
			// The cheaper reading of the same text wins, class
			// and all (a kana syllable is first entered as the
			// "left as typed" fallback and then found in the
			// dictionary as a particle).
			n->cost = cost;
			n->learn = learn;
			n->cls = cls;
			n->lone = (cls == CLS_PART && e - s == 1);
			n->plain = (tail == NULL && ctx == NULL && cls == CLS_CONTENT);
		}
		return;
	}
	n = node_new();
	if(n == NULL) return;
	n->surf = (UC*)malloc(wl + tl + 1);
	if(n->surf == NULL){ nnodes--; return; }
	memcpy(n->surf, word, wl);
	if(tl) memcpy(n->surf + wl, tail, tl);
	n->surf[wl + tl] = '\0';
	n->s = s; n->e = e;
	n->cost = cost;
	n->cls = cls;
	n->learn = learn;
	n->ctx = ctx;
	n->lone = (cls == CLS_PART && e - s == 1);
	n->plain = (tail == NULL && ctx == NULL && cls == CLS_CONTENT);
	n->stem = (cls == CLS_CONTENT && wl + tl >= 6 &&
		!all_hiragana(n->surf) && all_hiragana(n->surf + wl + tl - 3));
	n->nounlike = (cls == CLS_CONTENT &&
		!(wl + tl >= 3 && all_hiragana(n->surf + wl + tl - 3)));
	i = bi_find(n->surf, wl + tl);
	n->verbal = (i >= 0 && bi_verbal[i]);
}

static float freq_cost(int d, int rank, int hasctx)
{
	float c;
	if(d == 0){
		// Learning dictionary: most recent first.
		if(hasctx) return COST_LEARN_PAIR;
		return COST_LEARN_BASE + COST_LEARN_STEP * (float)log(1.0 + rank);
	}
	c = rank < PRED_RANK_LIMIT ? (float)log(2.0 + rank) : COST_RARE;
	if(hasctx){ c -= 2.0f; if(c < 0.5f) c = 0.5f; }
	return c;
}

// Add the nodes of every entry whose key is key[0..kl): plain
// words when tail is NULL, okurigana composites (word + tail)
// otherwise.
static void add_matches(int from, int s, int e, const UC *key, int kl,
	const UC *tail, int cap)
{
	int d, nd = pobox_internal_ndicts(), added = 0;
	unsigned int h = key_hash(key, kl);
	if(nd > MAXDICT) nd = MAXDICT;
	for(d=0;d<nd;d++){
		Index *x = &idx[d];
		int i;
		if(!x->built || x->n == 0) continue;
		for(i=x->bucket[h & (x->nbucket - 1)]; i>=0; i=x->next[i]){
			const UC *pat, *word, *ctx;
			float cost;
			int cls, nsyll = e - s;
			if(x->klen[i] != kl || memcmp(x->keys + x->koff[i], key, kl) != 0)
				continue;
			if(pobox_internal_entry(d, x->ent[i], &pat, &word, &ctx) < 0)
				continue;
			if(ctx && !*ctx) ctx = NULL;
			if(!ctx && d != 0 && added >= cap) break;
			cost = COST_WORD + freq_cost(d, x->ent[i], ctx != NULL);
			if(tail){
				// Stem entries all sit in the unordered part
				// of the dictionary; a composite is a whole
				// inflected word, so it gets a fixed cost a
				// little below a rare word's.
				cls = CLS_CONTENT;
				if(d != 0) cost = COST_WORD + COST_OKURI_BASE;
				cost += COST_OKURI;
			} else if(all_hiragana(word)){
				int b;
				// An all-kana entry must spell its own reading;
				// the dictionary has a few that do not
				// (reading "arigatou" for a longer phrase).
				if((int)strlen((char*)word) != kl || memcmp(word, key, kl) != 0)
					continue;
				b = bi_find(word, kl);
				if(b >= 0) cls = bi_class[b];
				else if(nsyll == 1) cls = CLS_FRAG;
				else cls = CLS_CONTENT;
				if(cls == CLS_FRAG) cost += COST_FRAGMENT;
				else if(b < 0 && nsyll <= 3 && d != 0) cost += COST_CHUNK;
			} else {
				cls = CLS_CONTENT;
				if(word[0] < 0x80) cost += COST_ASCII;
				else if(nsyll == 1) cost += COST_SINGLE;
				else if(d != 0 && nsyll >= 3 && single_kanji(word) &&
					x->ent[i] >= PRED_RANK_LIMIT) cost += COST_NAME;
			}
			node_add(from, s, e, word, tail, ctx, cost, cls, 1);
			if(!ctx) added++;
		}
	}
}

// Consonant letter(s) an okurigana syllable can be keyed by:
// the row of its first kana (both spellings where romaji has
// two: ji/zi, chi/ti, fu/hu).
static const char *okuri_letters(const UC *k)
{
	unsigned int cp;
	if(k[0] != 0xE3) return "";
	cp = ((k[0] & 0x0F) << 12) | ((k[1] & 0x3F) << 6) | (k[2] & 0x3F);
	if(cp >= 0x304B && cp <= 0x3054) return (cp & 1) ? "k" : "g";
	if(cp >= 0x3055 && cp <= 0x305E) return (cp & 1) ? "s" : "zj";
	if(cp == 0x3061) return "tc";
	if(cp == 0x305F || cp == 0x3064 || cp == 0x3066 || cp == 0x3068) return "t";
	if(cp == 0x3060 || cp == 0x3062 || cp == 0x3065 || cp == 0x3067 || cp == 0x3069) return "d";
	if(cp >= 0x306A && cp <= 0x306E) return "n";
	if(cp >= 0x306F && cp <= 0x307D){
		switch((cp - 0x306F) % 3){
		case 0: return cp == 0x3075 ? "hf" : "h";
		case 1: return "b";
		default: return "p";
		}
	}
	if(cp >= 0x307E && cp <= 0x3082) return "m";
	if(cp == 0x3084 || cp == 0x3086 || cp == 0x3088) return "y";
	if(cp >= 0x3089 && cp <= 0x308D) return "r";
	if(cp == 0x308F || cp == 0x3092) return "w";
	if(cp == 0x3094) return "v";
	return "";
}

// The dictionary lists some verb stems as bare kanji under the
// reading of the whole word (reading "yasumi": both the kanji
// alone and kanji + "mi").  Where the span has a "kanji + kana"
// word whose kana is the end of the reading, the bare form is
// the unlikely one.
static void bare_kanji_rule(int from, int e, const UC *key, int kl)
{
	int a, b;
	for(a=from;a<nnodes;a++){
		Node *na = &nodes[a];
		int al;
		if(na->e != e || !na->plain || na->bare) continue;
		al = strlen((char*)na->surf);
		if(al < 3 || all_hiragana(na->surf + al - 3)) continue;
		for(b=from;b<nnodes;b++){
			Node *nb = &nodes[b];
			int bl, tl;
			if(b == a || nb->e != e || nb->ctx) continue;
			bl = strlen((char*)nb->surf);
			tl = bl - al;
			if(tl <= 0 || tl > kl) continue;
			if(memcmp(nb->surf, na->surf, al) != 0) continue;
			if(!all_hiragana(nb->surf + al)) continue;
			if(memcmp(key + kl - tl, nb->surf + al, tl) != 0) continue;
			na->cost += COST_BARE;
			na->bare = 1;
			break;
		}
	}
}

// Build the nodes over syllables [0, end).
static void lattice_build(int end, int complete, int *startfirst)
{
	int s, e;
	for(s=0;s<end;s++){
		UC key[MAXKEY + 8];
		int kl = 0, from = nnodes;
		startfirst[s] = from;
		// Fallback: the syllable as typed.  Just before an
		// unfinished syllable the kana are most likely the
		// start of a word still being typed, so leaving them
		// alone is cheap there: the path must not be forced
		// through some word that happens to end at that point.
		if(units[s].kana)
			node_add(from, s, s+1, units[s].k, NULL, NULL,
				(!complete && s >= end - TAIL_SYLLABLES)
					? COST_TAIL : COST_WORD + COST_UNKNOWN,
				CLS_UNKNOWN, 0);
		else
			node_add(from, s, s+1, units[s].k, NULL, NULL,
				COST_RAW, CLS_RAW, 0);
		if(!units[s].kana) continue;
		for(e=s+1; e<=end && e-s<=MAXSPAN; e++){
			if(!units[e-1].kana) break;
			if(kl + units[e-1].klen + 2 > MAXKEY) break;
			memcpy(key+kl, units[e-1].k, units[e-1].klen);
			kl += units[e-1].klen;
			add_matches(from, s, e, key, kl, NULL,
				s == 0 ? SPAN_CAP_HEAD : SPAN_CAP);
			// Built-in particles, endings and kana words.
			{
				int b = bi_find(key, kl);
				// (Known kana words only from three syllables
				// up: shorter ones compete with kanji words of
				// the same reading and are left to the
				// dictionary's own order.)
				if(b >= 0 && (bi_kind[b] != 2 || e - s >= 3)){
					key[kl] = '\0';
					node_add(from, s, e, key, NULL, NULL,
						COST_WORD + (bi_kind[b] ? COST_GREETING : COST_BUILTIN),
						bi_class[b], 1);
				}
			}
			bare_kanji_rule(from, e, key, kl);
			// Okurigana: a stem entry for [s,e) followed by
			// one syllable of its consonant row; a small tsu
			// takes the next syllable with it (hashi + tta).
			if(e < end && units[e].kana){
				int oe = e + 1;
				const UC *first = units[e].k;
				const char *letters;
				UC tail[20];
				if(strcmp((char*)units[e].k, HIRA_TSU) == 0){
					if(e + 1 >= end || !units[e+1].kana) continue;
					first = units[e+1].k;
					oe = e + 2;
				}
				strcpy((char*)tail, (char*)units[e].k);
				if(oe == e + 2) strcat((char*)tail, (char*)units[e+1].k);
				for(letters = okuri_letters(first); *letters; letters++){
					key[kl] = *letters;
					add_matches(from, s, oe, key, kl + 1, tail, SPAN_CAP_OKURI);
				}
			}
		}
	}
	startfirst[end] = nnodes;
}

static int ends_with(const UC *text, int tlen, const UC *suffix);

/////////////////////////////////////////////////////////////////
//
//	Lattice with the conversion lexicon
//
//	Used instead of lattice_build() when pblex.bin is loaded.
//	Every lexicon word whose reading matches a stretch of
//	syllables becomes a node carrying the word's cost and class
//	ids; trans_cost() then charges the connection cost between
//	neighbours.  The lexicon lists inflected forms as words, so
//	the okurigana machinery of the simple model is not needed.
//	The POBox dictionaries still take part:
//	  - the learning dictionary makes the words the user picked
//	    cheaper (and adds the ones the lexicon does not have),
//	  - the bundled dictionary contributes the words the lexicon
//	    lacks (modern words, English words), as plain nouns.
//
/////////////////////////////////////////////////////////////////

static int lexmode = 0;		// the current lattice uses the lexicon model
static int lat_complete = 0;	// ... and covers a complete reading
static int bos_rid = 0;		// class the sentence start connects from

// Kana codes of a syllable (one or two kana); 0 when it holds
// anything the lexicon has no code for.
static int unit_codes(const Unit *u, UC *codes)
{
	int i, n = 0;
	if(!u->kana || u->klen == 0 || u->klen % 3 != 0 || u->klen > 6) return 0;
	for(i=0;i<u->klen;i+=3){
		int c = pblex_kana_code(u->k + i);
		if(c == 0) return 0;
		codes[n++] = (UC)c;
	}
	return n;
}

// Add a node of the lexicon model, or lower the cost of an
// identical one (same span, text, classes and context).
// Returns its index, -1 when out of memory.
static int lex_node_add(int from, int s, int e, const UC *word, const UC *ctx,
	float cost, int lid, int rid, int cls, int learn)
{
	Node *n;
	int i, wl = strlen((char*)word);
	for(i=from;i<nnodes;i++){
		n = &nodes[i];
		if(n->e != e || n->lid != lid || n->rid != rid) continue;
		if((n->ctx == NULL) != (ctx == NULL)) continue;
		if(ctx && strcmp((char*)n->ctx, (char*)ctx) != 0) continue;
		if(strcmp((char*)n->surf, (char*)word) != 0) continue;
		if(cost < n->cost){
			n->cost = cost;
			n->cls = cls;
			n->learn = learn;
		}
		return i;
	}
	n = node_new();
	if(n == NULL) return -1;
	n->surf = (UC*)malloc(wl + 1);
	if(n->surf == NULL){ nnodes--; return -1; }
	memcpy(n->surf, word, wl + 1);
	n->s = s; n->e = e;
	n->cost = n->base = cost;
	n->lid = lid; n->rid = rid;
	n->cls = cls;
	n->learn = learn;
	n->ctx = ctx;
	return nnodes - 1;
}

// The learning dictionary's say on span [s,e) with kana key
// key[0..kl).  A learned word costs what its position in the
// learning dictionary says (most recent first) instead of its
// lexicon cost, when that is less: among words with the same
// reading, the one picked last is then always the cheapest -
// the property that makes learning feel like learning.  Short
// words are learned more weakly: a one-syllable word that
// became nearly free would be found inside every other word.
// A learned pair (previous word -> word) is cheaper still.
static void lex_add_learned(int from, int s, int e, const UC *key, int kl)
{
	Index *x = &idx[0];
	unsigned int h = key_hash(key, kl);
	int i;
	if(pobox_internal_ndicts() < 1 || !x->built || x->n == 0) return;
	for(i=x->bucket[h & (x->nbucket - 1)]; i>=0; i=x->next[i]){
		const UC *pat, *word, *ctx;
		int match[8], nmatch = 0, m, j;
		float learned;
		if(x->klen[i] != kl || memcmp(x->keys + x->koff[i], key, kl) != 0)
			continue;
		if(pobox_internal_entry(0, x->ent[i], &pat, &word, &ctx) < 0)
			continue;
		if(ctx && !*ctx) ctx = NULL;
		learned = (e - s >= 3 ? LX_LEARN_LONG :
			e - s == 2 ? LX_LEARN_TWO : LX_LEARN_ONE) +
			LX_LEARN_STEP * (float)log(1.0 + x->ent[i]);
		// The plain nodes for this word (one per class the
		// lexicon lists it under).
		for(j=from;j<nnodes && nmatch<8;j++){
			Node *n = &nodes[j];
			if(n->e != e || n->ctx || n->cls != CLS_CONTENT) continue;
			if(strcmp((char*)n->surf, (char*)word) != 0) continue;
			match[nmatch++] = j;
		}
		if(nmatch == 0){
			// Not a lexicon word: a noun of the user's own.
			float c = learned + LX_NEWWORD - (ctx ? LX_PAIR : 0);
			lex_node_add(from, s, e, word, ctx, c < 0 ? 0 : c,
				PBLEX_ID_NOUN, PBLEX_ID_NOUN, CLS_CONTENT, 1);
			continue;
		}
		for(m=0;m<nmatch;m++){
			// (Copied out: adding a node may move the array.)
			float base = nodes[match[m]].base;
			int lid = nodes[match[m]].lid, rid = nodes[match[m]].rid;
			float c = (learned < base ? learned : base) - (ctx ? LX_PAIR : 0);
			if(c < 0) c = 0;
			if(ctx){
				j = lex_node_add(from, s, e, word, ctx, c, lid, rid,
					CLS_CONTENT, 1);
				if(j >= 0) nodes[j].base = base;
			} else if(c < nodes[match[m]].cost){
				nodes[match[m]].cost = c;
			}
		}
	}
}

// Words of the bundled POBox dictionary that the lexicon does
// not have for this reading (modern words, English words).
// Only from the part past PRED_RANK_LIMIT: the front of that
// dictionary is a frequency list full of phrase fragments
// ("tsukaikata" -> the first half of the word), which the
// lexicon replaces altogether.
static void lex_add_extras(int from, int s, int e, const UC *key, int kl)
{
	int d, nd = pobox_internal_ndicts(), added = 0;
	unsigned int h = key_hash(key, kl);
	if(nd > MAXDICT) nd = MAXDICT;
	for(d=1;d<nd;d++){
		Index *x = &idx[d];
		int i;
		if(!x->built || x->n == 0) continue;
		for(i=x->bucket[h & (x->nbucket - 1)]; i>=0 && added<LX_SPAN_EXTRA; i=x->next[i]){
			const UC *pat, *word, *ctx;
			float cost;
			int j;
			if(x->klen[i] != kl || memcmp(x->keys + x->koff[i], key, kl) != 0)
				continue;
			if(pobox_internal_entry(d, x->ent[i], &pat, &word, &ctx) < 0)
				continue;
			if(x->ent[i] < PRED_RANK_LIMIT) continue;
			if((ctx && *ctx) || all_hiragana(word)) continue;
			for(j=from;j<nnodes;j++)
				if(nodes[j].e == e && strcmp((char*)nodes[j].surf, (char*)word) == 0)
					break;
			if(j < nnodes) continue;
			cost = LX_EXTRA;
			if(word[0] < 0x80) cost += LX_EXTRA_ASCII;
			lex_node_add(from, s, e, word, NULL, cost,
				PBLEX_ID_NOUN, PBLEX_ID_NOUN, CLS_CONTENT, 1);
			added++;
		}
	}
}

// Build the nodes over syllables [0, end), lexicon model.
static void lex_build(int end, int complete, int *startfirst)
{
	int s, e;
	for(s=0;s<end;s++){
		UC key[MAXKEY + 8], codes[2 * MAXSPAN + 4], ucodes[4];
		UC word[256];
		PbLexRange range;
		int kl = 0, nc = 0, alive = 1, from = nnodes;
		startfirst[s] = from;
		// Fallback: the syllable as typed.  Punctuation and
		// characters that are not kana pass through as
		// themselves; a kana syllable no word covers is
		// expensive - except just before an unfinished
		// syllable, where the kana are most likely the start of
		// a word still being typed.
		if(!units[s].kana || unit_codes(&units[s], ucodes) == 0)
			lex_node_add(from, s, s+1, units[s].k, NULL, LX_SYMBOL,
				0, 0, CLS_RAW, 0);
		else
			lex_node_add(from, s, s+1, units[s].k, NULL,
				(!complete && s >= end - TAIL_SYLLABLES) ? LX_TAIL : LX_UNKNOWN,
				PBLEX_ID_NOUN, PBLEX_ID_NOUN, CLS_UNKNOWN, 0);
		if(!units[s].kana) continue;
		pblex_range_all(&range);
		for(e=s+1; e<=end && e-s<=MAXSPAN; e++){
			unsigned int first, count, i;
			int n, c;
			if(!units[e-1].kana) break;
			if(kl + units[e-1].klen + 2 > MAXKEY) break;
			memcpy(key+kl, units[e-1].k, units[e-1].klen);
			kl += units[e-1].klen;
			key[kl] = '\0';
			n = alive ? unit_codes(&units[e-1], ucodes) : 0;
			if(n == 0) alive = 0;
			for(c=0;alive && c<n;c++){
				codes[nc++] = ucodes[c];
				if(!pblex_range_step(&range, ucodes[c])) alive = 0;
			}
			if(alive && pblex_range_exact(&range, &first, &count)){
				unsigned int cap = s == 0 ? LX_SPAN_HEAD : LX_SPAN;
				if(count > cap) count = cap;	// cheapest first
				for(i=0;i<count;i++){
					if(pblex_ent_word(first + i, codes, nc, word, sizeof(word)) <= 0)
						continue;
					lex_node_add(from, s, e, word, NULL,
						(float)pblex_ent_cost(first + i),
						pblex_ent_lid(first + i), pblex_ent_rid(first + i),
						CLS_CONTENT, 1);
				}
			}
			lex_add_learned(from, s, e, key, kl);
			if(e - s >= 2) lex_add_extras(from, s, e, key, kl);
			// (No early exit when the lexicon range runs dry:
			// the POBox dictionaries may still hold longer
			// readings.)
		}
	}
	startfirst[end] = nnodes;
}

// Cost of ending the sentence after n.
static float lex_eos(const Node *n)
{
	return (float)pblex_conn(n->rid, 0);
}

static int ends_with(const UC *text, int tlen, const UC *suffix)
{
	int sl = strlen((char*)suffix);
	if(sl > tlen) return 0;
	return memcmp(text + tlen - sl, suffix, sl) == 0;
}

// Cost of placing cur after prev (prev == NULL: sentence
// start); FORBIDDEN when the step is not allowed.
static float trans_cost(const Node *prev, const Node *cur)
{
	float c = 0;
	if(cur->ctx){
		if(prev){
			if(!ends_with(prev->surf, strlen((char*)prev->surf), cur->ctx))
				return FORBIDDEN;
		} else {
			if(!ends_with(bos_context, bos_clen, cur->ctx))
				return FORBIDDEN;
		}
	}
	if(lexmode){
		// The lexicon's connection cost is the whole grammar.
		return (float)pblex_conn(prev ? prev->rid : bos_rid, cur->lid);
	}
	if(prev == NULL){
		// A particle or an ending does not open a sentence -
		// unless text was committed just before (the context),
		// in which case this reading continues it.
		if(bos_clen == 0){
			if(cur->cls == CLS_PART || cur->cls == CLS_AUX) c += COST_BOS_FUNC;
			else if(cur->cls == CLS_FRAG) c += COST_BOS_FUNC + COST_BOS_FRAG;
		}
	} else {
		// Real particle pairs (niha, deha, ...) are dictionary
		// words; two lone ones in a row usually mean a word
		// was cut in pieces.
		if(prev->lone && cur->lone) c += COST_PART_PART;
		// A lone kana right after an inflecting stem
		// (atarashi + i, kangae + ru) is its ending, not a
		// stray fragment.
		if(cur->cls == CLS_FRAG && prev->stem) c -= COST_FRAGMENT;
		// -tai, -masu, -ta ... follow an inflected form, not a
		// noun: "kai|tai" is kanji+kana + tai, never a bare
		// kanji + tai.
		if(cur->verbal && prev->nounlike) c += COST_NOUN_VERBAL;
	}
	return c;
}

static void path_insert(Node *n, float cost, int bp, int bk)
{
	int i, j;
	// Equal cost: the path through the earlier node (earlier in
	// the dictionary) stays ahead.
	for(i=0;i<n->nbest;i++)
		if(cost < n->best[i] || (cost == n->best[i] && bp < n->bp[i])) break;
	if(i >= KBEST) return;
	if(n->nbest < KBEST) n->nbest++;
	for(j=n->nbest-1;j>i;j--){
		n->best[j] = n->best[j-1];
		n->bp[j] = n->bp[j-1];
		n->bk[j] = n->bk[j-1];
	}
	n->best[i] = cost; n->bp[i] = bp; n->bk[i] = bk;
}

// Forward pass: the KBEST cheapest paths to every node.
static void lattice_forward(int end, int *startfirst, int *endhead)
{
	// Cheapest path cost reaching each position.  Every node
	// ending at s is complete before any node starting at s is
	// processed (nodes are in order of start position).
	static float reach[MAXUNITS + 2];
	static UC reached[MAXUNITS + 2];
	int s, i, k;
	for(s=0;s<=end;s++){ endhead[s] = -1; reached[s] = 0; reach[s] = 0; }
	for(s=0;s<end;s++){
		for(i=startfirst[s];i<startfirst[s+1];i++){
			Node *n = &nodes[i];
			if(s == 0){
				float t = trans_cost(NULL, n);
				if(!IS_FORBIDDEN(t)) path_insert(n, t + n->cost, -1, 0);
			} else {
				int m;
				for(m=endhead[s]; m>=0; m=nodes[m].nextend){
					float t;
					// Beam (lexicon model): a path far behind the
					// best one reaching this point cannot win.
					if(lexmode && nodes[m].best[0] > reach[s] + LX_BEAM)
						continue;
					t = trans_cost(&nodes[m], n);
					if(IS_FORBIDDEN(t)) continue;
					for(k=0;k<nodes[m].nbest;k++){
						float c = nodes[m].best[k] + t + n->cost;
						// Paths of m are sorted: once one is too
						// expensive to enter, the rest are too.
						if(n->nbest >= KBEST && c > n->best[KBEST-1]) break;
						path_insert(n, c, m, k);
					}
				}
			}
			if(n->nbest > 0){
				n->nextend = endhead[n->e];
				endhead[n->e] = i;
				if(!reached[n->e] || n->best[0] < reach[n->e]){
					reach[n->e] = n->best[0];
					reached[n->e] = 1;
				}
			}
		}
	}
}

// Backward pass: the cheapest completion from every node.
static void lattice_backward(int end, int *startfirst)
{
	int i, m;
	for(i=nnodes-1;i>=0;i--){
		Node *n = &nodes[i];
		float best = 0;
		int found = 0;
		if(n->e >= end){
			n->bw = n->cost + ((lexmode && lat_complete) ? lex_eos(n) : 0);
			continue;
		}
		for(m=startfirst[n->e]; m<startfirst[n->e+1]; m++){
			float t = trans_cost(n, &nodes[m]);
			if(IS_FORBIDDEN(t) || IS_FORBIDDEN(nodes[m].bw)) continue;
			if(!found || t + nodes[m].bw < best) best = t + nodes[m].bw;
			found = 1;
		}
		n->bw = found ? n->cost + best : FORBIDDEN;
	}
}

/////////////////////////////////////////////////////////////////
//
//	Results
//
/////////////////////////////////////////////////////////////////

typedef struct {
	UC *word;
	UC *reading;
	int learn;
} Seg;

typedef struct {
	UC *word;
	int kind;
	int consumed;
	int rid;	// class id of its last word (-1 = unknown)
	int nseg;
	Seg *seg;
} Cand;

#define MAXCANDS (MAXWHOLE + 1 + MAXHEADS)
static Cand cands[MAXCANDS];
static int ncands = 0;
static int conv_leads = 0;

static void cands_clear(void)
{
	int i, s;
	for(i=0;i<ncands;i++){
		for(s=0;s<cands[i].nseg;s++){
			free(cands[i].seg[s].word);
			free(cands[i].seg[s].reading);
		}
		free(cands[i].seg);
		free(cands[i].word);
	}
	ncands = 0;
	conv_leads = 0;
}

static int roma_offset(int unit)
{
	return unit >= nunits ? romalen : units[unit].roff;
}

// The reading of syllables [s,e) as the dictionary would write
// it: the typed romaji, with "nn" typed for a syllabic n
// collapsed to "n" wherever that is what it stands for (the
// same rule as PoBoxEngine.normalizePattern on the Kotlin side).
static UC *segment_reading(int s, int e)
{
	int a = roma_offset(s), b = roma_offset(e), len = b - a, changed = 1;
	UC *r = (UC*)malloc(len + 4);
	if(r == NULL) return NULL;
	memcpy(r, romabuf + a, len);
	r[len] = '\0';
	// A segment that ends in a small tsu ends in the first letter
	// of a doubled consonant ("fut|te"), which on its own does
	// not read as that kana.  Spell it out ("fuxtu"), so the
	// reading converts back to the segment's kana and the learned
	// word is found again.
	if(e > s && e <= nunits && units[e-1].kana && units[e-1].rlen == 1 &&
	   len >= 1 && strcmp((char*)units[e-1].k, HIRA_TSU) == 0)
		strcpy((char*)r + len - 1, "xtu");
	while(changed){
		int i = 0, o = 0;
		changed = 0;
		while(r[i]){
			if(r[i] == 'n' && r[i+1] == 'n' &&
			   (r[i+2] == 0 || strchr("aiueoy", r[i+2]) == NULL)){
				r[o++] = 'n'; i += 2; changed = 1;
				continue;
			}
			r[o++] = r[i++];
		}
		r[o] = '\0';
	}
	return r;
}

static UC *dup_str(const UC *s)
{
	int l = strlen((char*)s);
	UC *r = (UC*)malloc(l + 1);
	if(r) memcpy(r, s, l + 1);
	return r;
}

// Build a candidate from the path ending in (node, k).  Runs of
// segments that came from no dictionary are merged into one.
static int cand_from_path(Cand *c, int node, int k, int kind)
{
	int chain[MAXUNITS], n = 0, i, total = 0, o = 0;
	int cn = node, ck = k;
	while(cn >= 0 && n < MAXUNITS){
		int pn = nodes[cn].bp[ck], pk = nodes[cn].bk[ck];
		chain[n++] = cn;
		cn = pn; ck = pk;
	}
	memset(c, 0, sizeof(*c));
	c->seg = (Seg*)calloc(n, sizeof(Seg));
	if(c->seg == NULL) return -1;
	for(i=n-1;i>=0;i--){
		Node *nd = &nodes[chain[i]];
		int s = nd->s, e = nd->e;
		UC *w;
		if(!nd->learn){
			// Merge the following unlearnable nodes.
			int j = i, wl = 0;
			while(j-1 >= 0 && !nodes[chain[j-1]].learn) j--;
			for(cn=i;cn>=j;cn--) wl += strlen((char*)nodes[chain[cn]].surf);
			w = (UC*)malloc(wl + 1);
			if(w == NULL) return -1;
			w[0] = '\0';
			for(cn=i;cn>=j;cn--) strcat((char*)w, (char*)nodes[chain[cn]].surf);
			e = nodes[chain[j]].e;
			i = j;
		} else {
			w = dup_str(nd->surf);
			if(w == NULL) return -1;
		}
		c->seg[c->nseg].word = w;
		c->seg[c->nseg].reading = segment_reading(s, e);
		// A function word written in kana (a particle, an ending)
		// has nothing to learn: it is its own reading, and as an
		// entry of the learning dictionary it would only crowd
		// the predictions with fragments.
		c->seg[c->nseg].learn = nd->learn &&
			!(lexmode && all_hiragana(w) &&
			  (pblex_id_flags(nd->lid) & PBLEX_ID_FUNCTION));
		total += strlen((char*)w);
		c->nseg++;
	}
	c->word = (UC*)malloc(total + 1);
	if(c->word == NULL) return -1;
	for(i=0;i<c->nseg;i++){
		int l = strlen((char*)c->seg[i].word);
		memcpy(c->word + o, c->seg[i].word, l);
		o += l;
	}
	c->word[o] = '\0';
	c->kind = kind;
	c->consumed = roma_offset(nodes[node].e);
	// Text left as typed says nothing about what may follow.
	c->rid = (lexmode && nodes[node].cls == CLS_CONTENT) ? nodes[node].rid : -1;
	return 0;
}

static void cand_drop(Cand *c)
{
	int s;
	for(s=0;s<c->nseg;s++){ free(c->seg[s].word); free(c->seg[s].reading); }
	free(c->seg);
	free(c->word);
	memset(c, 0, sizeof(*c));
}

static int cand_exists(const UC *word, int consumed)
{
	int i;
	for(i=0;i<ncands;i++){
		if(cands[i].consumed == consumed &&
		   strcmp((char*)cands[i].word, (char*)word) == 0) return 1;
	}
	return 0;
}

// Cheapest predictive completion of the kana key: a frequent
// (or learned) dictionary word whose reading starts with the
// whole input and goes on.  Negative when there is none.
static float prediction_cost(const UC *key, int kl)
{
	int d, nd = pobox_internal_ndicts(), i;
	float best = -1;
	if(nd > MAXDICT) nd = MAXDICT;
	for(d=0;d<nd;d++){
		Index *x = &idx[d];
		if(!x->built) continue;
		for(i=0;i<x->n;i++){
			const UC *k = x->keys + x->koff[i];
			const UC *pat, *word, *ctx;
			float c;
			if(d != 0 && x->ent[i] >= PRED_RANK_LIMIT) break;
			if(x->klen[i] <= kl || memcmp(k, key, kl) != 0) continue;
			if(k[x->klen[i]-1] < 0x80) continue;	// okurigana stem
			if(pobox_internal_entry(d, x->ent[i], &pat, &word, &ctx) < 0) continue;
			if(ctx && *ctx) continue;
			c = COST_WORD + freq_cost(d, x->ent[i], 0);
			if(best < 0 || c < best) best = c;
		}
	}
	return best;
}

// The same question for the lexicon model: the cheapest word
// (learned or lexicon) whose reading starts with syllables
// [0,end) and goes on, as the cost of a one-word sentence.
static float lex_prediction_cost(int end)
{
	PbLexRange range;
	UC codes[4];
	float best = -1;
	int i, c, n, lc;
	pblex_range_all(&range);
	for(i=0;i<end;i++){
		n = unit_codes(&units[i], codes);
		if(n == 0) return -1;
		for(c=0;c<n;c++)
			if(!pblex_range_step(&range, codes[c])) return -1;
	}
	lc = pblex_range_longer_cost(&range, LX_PRED_KEYS);
	if(lc >= 0) best = (float)lc;
	return best;
}

typedef struct { float cost; int node; int k; } PathRef;

static int pathref_cmp(const void *a, const void *b)
{
	float x = ((const PathRef*)a)->cost, y = ((const PathRef*)b)->cost;
	if(x < y) return -1;
	if(x > y) return 1;
	// Equal cost: earlier node = earlier in the dictionary.
	if(((const PathRef*)a)->node != ((const PathRef*)b)->node)
		return ((const PathRef*)a)->node - ((const PathRef*)b)->node;
	return ((const PathRef*)a)->k - ((const PathRef*)b)->k;
}

// One conversion pass over the reading already parsed into
// units[] (romabuf/romalen hold its romaji).  Fills cands[].
static int convert_run(const UC *context, int context_rid)
{
	static int startfirst[MAXUNITS + 2];
	static int endhead[MAXUNITS + 2];
	static UC kanakey[MAXUNITS * 8 + 1];
	PathRef *refs;
	int end, i, k, nrefs = 0, complete, kl = 0, nwhole = 0, plainbest = 0;
	float bestwhole = -1;

	cands_clear();
	nodes_clear();
	bos_context = context ? context : (const UC*)"";
	bos_clen = strlen((char*)bos_context);

	// An unfinished syllable at the end (letters that are not
	// kana yet) is left out: the conversion covers what is
	// complete, and the rest stays in the composition.
	end = nunits;
	while(end > 0 && !units[end-1].kana &&
	      units[end-1].k[0] >= 'a' && units[end-1].k[0] <= 'z') end--;
	complete = (end == nunits);
	if(end == 0) return 0;
	// Nothing to convert without at least one kana syllable.
	for(i=0;i<end;i++) if(units[i].kana) break;
	if(i >= end) return 0;

	lexmode = pblex_ready();
	lat_complete = complete;
	// With text committed just before, the reading continues it:
	// connect from that word's class instead of a sentence start.
	bos_rid = (lexmode && bos_clen > 0 && context_rid > 0 &&
		context_rid < pblex_dim()) ? context_rid : 0;
	if(lexmode) lex_build(end, complete, startfirst);
	else lattice_build(end, complete, startfirst);
	lattice_forward(end, startfirst, endhead);
	lattice_backward(end, startfirst);

	for(i=0;i<end;i++){
		memcpy(kanakey + kl, units[i].k, units[i].klen);
		kl += units[i].klen;
	}
	kanakey[kl] = '\0';

	// Whole conversions: the cheapest distinct paths to the end.
	refs = (PathRef*)malloc(sizeof(PathRef) * (nnodes * KBEST + 1));
	if(refs == NULL) return 0;
	for(i=endhead[end]; i>=0; i=nodes[i].nextend){
		for(k=0;k<nodes[i].nbest;k++){
			refs[nrefs].cost = nodes[i].best[k] +
				((lexmode && complete) ? lex_eos(&nodes[i]) : 0);
			refs[nrefs].node = i;
			refs[nrefs].k = k;
			nrefs++;
		}
	}
	qsort(refs, nrefs, sizeof(PathRef), pathref_cmp);
	// Only for a complete reading: with an unfinished syllable
	// at the end the last word is still being typed, and a
	// "conversion" up to that point would end in a wrong word.
	for(i=0;complete && i<nrefs && nwhole < MAXWHOLE;i++){
		Cand c;
		int s, learnable = 0;
		// The margin is measured from the cheapest path, whether
		// or not that one ends up being offered.
		if(bestwhole < 0) bestwhole = refs[i].cost;
		if(refs[i].cost > bestwhole +
		   (lexmode ? LX_WHOLE_MARGIN : WHOLE_MARGIN)) break;
		if(cand_from_path(&c, refs[i].node, refs[i].k, PBCONV_WHOLE) < 0){
			cand_drop(&c);
			continue;
		}
		// A result with no dictionary word in it is just the
		// reading in kana, which the caller offers anyway.
		for(s=0;s<c.nseg;s++) if(c.seg[s].learn) learnable = 1;
		if(!learnable || cand_exists(c.word, c.consumed)){
			// The best reading of the input is the input itself
			// (kana): what follows are lesser alternatives.
			if(!learnable && i == 0) plainbest = 1;
			cand_drop(&c);
			continue;
		}
		cands[ncands++] = c;
		nwhole++;
	}
	free(refs);

	// Should the conversion be shown before the predictions?
	// Yes unless a frequent word that merely STARTS with the
	// input is clearly cheaper than the best conversion of the
	// input as it stands ("arigato": the prediction ARIGATOU
	// beats any conversion of the four kana).
	if(complete && nwhole > 0 && !plainbest){
		if(lexmode){
			float pred = lex_prediction_cost(end);
			conv_leads = (pred < 0 || bestwhole <= pred + LX_LEAD_MARGIN);
		} else {
			float pred = prediction_cost(kanakey, kl);
			conv_leads = (pred < 0 || bestwhole <= pred + LEAD_MARGIN);
		}
	}

	// Heads: every word that can start the reading, ordered by
	// the cheapest whole path that begins with it.
	{
		int nh = startfirst[1] - startfirst[0], added = 0;
		refs = (PathRef*)malloc(sizeof(PathRef) * (nh + 1));
		if(refs == NULL) return ncands;
		nrefs = 0;
		for(i=startfirst[0];i<startfirst[1];i++){
			Node *n = &nodes[i];
			float t;
			if(!n->learn || n->nbest == 0 || IS_FORBIDDEN(n->bw)) continue;
			t = trans_cost(NULL, n);
			if(IS_FORBIDDEN(t)) continue;
			refs[nrefs].cost = t + n->bw;
			refs[nrefs].node = i;
			refs[nrefs].k = 0;
			nrefs++;
		}
		qsort(refs, nrefs, sizeof(PathRef), pathref_cmp);
		for(i=0;i<nrefs && added < MAXHEADS && ncands < MAXCANDS;i++){
			Node *n = &nodes[refs[i].node];
			Cand c;
			// Path of this node alone.
			int savebp = n->bp[0], savebk = n->bk[0];
			n->bp[0] = -1; n->bk[0] = 0;
			k = cand_from_path(&c, refs[i].node, 0, PBCONV_HEAD);
			n->bp[0] = savebp; n->bk[0] = savebk;
			if(k < 0 || cand_exists(c.word, c.consumed)){
				cand_drop(&c);
				continue;
			}
			cands[ncands++] = c;
			added++;
		}
		free(refs);
	}
	return ncands;
}

// Whether the romaji holds an "nn" the traditional reading
// would take differently (an "nn" followed by a vowel or y).
static int nn_ambiguous(const UC *r, int len)
{
	int i;
	for(i=0;i+1<len;i++){
		if(r[i] == 'n' && r[i+1] == 'n' && i+2 < len &&
		   strchr("aiueoy", r[i+2]) != NULL)
			return 1;
	}
	return 0;
}

static int same_kana(const Unit *a, int na, const Unit *b, int nb)
{
	int i;
	if(na != nb) return 0;
	for(i=0;i<na;i++)
		if(a[i].klen != b[i].klen ||
		   memcmp(a[i].k, b[i].k, a[i].klen) != 0) return 0;
	return 1;
}

int pbconv_convert(const UC *roma, const UC *context, int context_rid)
{
	static Unit altunits[MAXUNITS];
	Cand saved[MAXWHOLE];
	int nsaved = 0, altn = -1, i;

	cands_clear();
	nodes_clear();
	if(roma == NULL) return 0;
	romalen = strlen((char*)roma);
	if(romalen == 0 || romalen > PBCONV_MAXROMA) return 0;
	index_refresh();
	if(!rk_ready) return 0;
	bi_init();
	lower_copy(romabuf, roma, romalen);
	nunits = rk_track(romabuf, romalen, units, MAXUNITS);
	if(nunits <= 0) return 0;

	// The unified "nn" rule cannot name the words whose
	// readings are spelled with a na-row syllable after "nn"
	// (konna, konnyaku): as typed, their kana differs from
	// the reading the dictionaries carry.  When the romaji
	// is ambiguous that way, also convert the traditional
	// parse and keep the whole conversions the main parse
	// did not find, so those words stay reachable from the
	// candidate side.  The main (unified) parse keeps its
	// own candidates and its conv_leads verdict.
	if(nn_ambiguous(romabuf, romalen)){
		altn = rk_track_mode(romabuf, romalen, altunits, MAXUNITS, 1);
		if(altn > 0 && same_kana(units, nunits, altunits, altn))
			altn = -1;
	}
	if(altn > 0){
		memcpy(units, altunits, sizeof(Unit) * altn);
		nunits = altn;
		convert_run(context, context_rid);
		for(i=0;i<ncands && nsaved<MAXWHOLE;i++){
			if(cands[i].kind != PBCONV_WHOLE) continue;
			saved[nsaved++] = cands[i];
			cands[i].word = NULL;
			cands[i].seg = NULL;
			cands[i].nseg = 0;
		}
		nunits = rk_track(romabuf, romalen, units, MAXUNITS);
		if(nunits <= 0){
			for(i=0;i<nsaved;i++) cand_drop(&saved[i]);
			return 0;
		}
	}
	convert_run(context, context_rid);
	for(i=0;i<nsaved;i++){
		if(ncands < MAXCANDS &&
		   !cand_exists(saved[i].word, saved[i].consumed))
			cands[ncands++] = saved[i];
		else
			cand_drop(&saved[i]);
	}
	return ncands;
}

int pbconv_leads(void)
{
	return conv_leads;
}

const UC *pbconv_cand_word(int i)
{
	return (i >= 0 && i < ncands) ? cands[i].word : (const UC*)"";
}

int pbconv_cand_kind(int i)
{
	return (i >= 0 && i < ncands) ? cands[i].kind : -1;
}

int pbconv_cand_consumed(int i)
{
	return (i >= 0 && i < ncands) ? cands[i].consumed : 0;
}

int pbconv_cand_rid(int i)
{
	return (i >= 0 && i < ncands) ? cands[i].rid : -1;
}

int pbconv_cand_nsegs(int i)
{
	return (i >= 0 && i < ncands) ? cands[i].nseg : 0;
}

const UC *pbconv_seg_word(int i, int s)
{
	if(i < 0 || i >= ncands || s < 0 || s >= cands[i].nseg) return (const UC*)"";
	return cands[i].seg[s].word;
}

const UC *pbconv_seg_reading(int i, int s)
{
	if(i < 0 || i >= ncands || s < 0 || s >= cands[i].nseg) return (const UC*)"";
	return cands[i].seg[s].reading ? cands[i].seg[s].reading : (const UC*)"";
}

int pbconv_seg_learnable(int i, int s)
{
	if(i < 0 || i >= ncands || s < 0 || s >= cands[i].nseg) return 0;
	return cands[i].seg[s].learn;
}

/////////////////////////////////////////////////////////////////
//
//	Conversion lexicon
//
/////////////////////////////////////////////////////////////////

int pbconv_open_lexicon(const char *path)
{
	return pblex_open(path);
}

int pbconv_lexicon_entries(void)
{
	return pblex_ready() ? (int)pblex_nentries() : -1;
}

// Class id of word, read as roma (romaji; NULL or empty: the
// word is taken as its own reading, which only works for kana).
// -1 when it cannot be told.
int pbconv_word_rid(const UC *word, const UC *roma)
{
	static Unit wunits[PBLEX_MAXKEY + 2];
	UC buf[2 * PBLEX_MAXKEY + 2], codes[PBLEX_MAXKEY + 2], surf[256];
	PbLexRange range;
	unsigned int first, count, i;
	int n = 0, len, u, nu;

	if(!pblex_ready() || word == NULL || !*word) return -1;
	if(roma && *roma){
		len = strlen((char*)roma);
		if(len > 2 * PBLEX_MAXKEY) return -1;
		rk_init();
		if(!rk_ready) return -1;
		lower_copy(buf, roma, len);
		nu = rk_track(buf, len, wunits, PBLEX_MAXKEY);
		if(nu <= 0) return -1;
		for(u=0;u<nu;u++){
			UC uc[4];
			int k, c = unit_codes(&wunits[u], uc);
			if(c == 0 || n + c > PBLEX_MAXKEY) return -1;
			for(k=0;k<c;k++) codes[n++] = uc[k];
		}
	} else {
		len = strlen((char*)word);
		if(len % 3 != 0 || len > 3 * PBLEX_MAXKEY) return -1;
		for(u=0;u<len;u+=3){
			int c = pblex_kana_code(word + u);
			if(c == 0) return -1;
			codes[n++] = (UC)c;
		}
	}
	pblex_range_all(&range);
	for(u=0;u<n;u++)
		if(!pblex_range_step(&range, codes[u])) break;
	if(u == n && pblex_range_exact(&range, &first, &count)){
		// Entries are sorted by cost: the first one written
		// this way is its most common use.
		for(i=0;i<count;i++){
			if(pblex_ent_word(first + i, codes, n, surf, sizeof(surf)) <= 0)
				continue;
			if(strcmp((char*)surf, (char*)word) == 0)
				return pblex_ent_rid(first + i);
		}
	}
	// A word with a reading that the lexicon does not know (a
	// learned word, a POBox dictionary word): a plain noun, as
	// the conversion treats it.  Kana alone could be anything.
	if(roma && *roma && !all_hiragana(word) && (word[0] & 0x80))
		return PBLEX_ID_NOUN;
	return -1;
}

/////////////////////////////////////////////////////////////////
//
//	Next-word candidates
//
//	What to offer right after a commit, before anything is
//	typed.  POBox answers this with an empty-pattern search,
//	which returns the learned (previous word -> word) pairs and
//	then simply the head of the dictionary - the same unrelated
//	words after every commit.  The list built here holds only
//	candidates that have a reason to be there:
//	  1. words the user chose after this very word before
//	     (learned pairs, most recent first),
//	  2. set continuations of the committed text
//	     (lexicon zero-query rules: arigatou -> gozaimasu),
//	  3. the particles and endings most likely to follow a word
//	     of the committed word's class (lexicon next-word table).
//	It is empty when none of these applies.
//
/////////////////////////////////////////////////////////////////

#define MAXNEXT		24
#define MAXNEXT_LEARNED	8

typedef struct {
	UC *word;
	UC *reading;	// romaji, learned pairs only
	int rid;
} NextCand;

static NextCand nexts[MAXNEXT];
static int nnexts = 0;

static void nexts_clear(void)
{
	int i;
	for(i=0;i<nnexts;i++){ free(nexts[i].word); free(nexts[i].reading); }
	nnexts = 0;
}

static void next_add(const UC *word, const UC *reading, int rid)
{
	int i;
	if(nnexts >= MAXNEXT || word == NULL || !*word) return;
	for(i=0;i<nnexts;i++)
		if(strcmp((char*)nexts[i].word, (char*)word) == 0) return;
	nexts[nnexts].word = dup_str(word);
	if(nexts[nnexts].word == NULL) return;
	nexts[nnexts].reading = (reading && *reading) ? dup_str(reading) : NULL;
	nexts[nnexts].rid = rid;
	nnexts++;
}

int pbconv_next(const UC *context, const UC *committed, int context_rid)
{
	int clen, i, n, rule;
	nexts_clear();
	clen = context ? strlen((char*)context) : 0;
	if(clen > 0 && pobox_internal_ndicts() > 0){
		// Learned pairs: the learning dictionary is dictionary 0,
		// most recent first.
		int nent = pobox_internal_nentries(0), found = 0;
		for(i=0;i<nent && found<MAXNEXT_LEARNED;i++){
			const UC *pat, *word, *ctx;
			if(pobox_internal_entry(0, i, &pat, &word, &ctx) < 0) continue;
			if(ctx == NULL || !*ctx || pat == NULL || word == NULL) continue;
			if(!ends_with(context, clen, ctx)) continue;
			n = nnexts;
			next_add(word, pat, pbconv_word_rid(word, pat));
			if(nnexts > n) found++;
		}
	}
	if(pblex_ready()){
		if(committed && *committed){
			rule = pblex_zq_find(committed, strlen((char*)committed));
			n = pblex_zq_count(rule);
			for(i=0;i<n;i++){
				const UC *w = pblex_zq_word(rule, i);
				next_add(w, NULL, pbconv_word_rid(w, NULL));
			}
		}
		if(clen > 0 && context_rid > 0){
			n = pblex_next_count(context_rid);
			for(i=0;i<n;i++){
				int wrid = -1;
				const UC *w = pblex_next_word(context_rid, i, &wrid);
				next_add(w, NULL, wrid);
			}
		}
	}
	return nnexts;
}

const UC *pbconv_next_word(int i)
{
	return (i >= 0 && i < nnexts) ? nexts[i].word : (const UC*)"";
}

const UC *pbconv_next_reading(int i)
{
	return (i >= 0 && i < nnexts && nexts[i].reading) ? nexts[i].reading : (const UC*)"";
}

int pbconv_next_rid(int i)
{
	return (i >= 0 && i < nnexts) ? nexts[i].rid : -1;
}
