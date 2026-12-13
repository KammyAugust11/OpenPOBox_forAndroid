//
//	$Date: 2002/02/16 09:15:50 $
//	$Revision: 1.24 $
//
//	POBox API$B$N(BUNIX$B>e$G$N<BAuNc(B
//

#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <unistd.h>
#include "asearch.h"
#include "romakana.h"
#include "poboxlib.h"
#include "pblex.h"

/*
////////////////////////////////////////////////////////////////////////////////////////////
#include <sys/time.h>
struct timeval ts,te;
static void timebegin()
{
  gettimeofday(&ts,NULL);
}
static long timeend()
{
  long t;
  gettimeofday(&te,NULL);
  t = (te.tv_sec - ts.tv_sec) * 1000000 + (te.tv_usec - ts.tv_usec);
  return t;
}
////////////////////////////////////////////////////////////////////////////////////////////
*/

#define UCHAR unsigned char

#define MAXWORDLEN 200

/* Reading normalization: switch state and
 * the canonicalizer are defined in the search section below
 * (they need rktable); pobox_usedict() above that section
 * already calls them, hence these forward declarations.
 * pobox_normalize_reading() itself is declared in poboxlib.h. */
static int norm_on(void);
static int norm_normalize_uncached(const unsigned char *in, unsigned char *out, int outcap);
struct Dict;
static void dict_head_refresh(struct Dict *dict);

/* pblex ranking: pblex-cost ranking of predictive
 * candidates, defined in the ranking section below (it needs
 * the step-7 romaji parser).  pinned[] marks, per candidate
 * index, the candidates the context segment added. */
static void rank_candidates(struct PoBoxSearchContext *ctx, const int *pinned,
	int exact_end);
static int rank_on(void);

/* Typo model v2 (research edition): the syllable-
 * transposition fallback segment, defined in the typo
 * section below and called from search_impl. */
static void transpo_segment(struct PoBoxSearchContext *ctx, UCHAR *pat,
	int exact_end);

/* Typo model: learning-dictionary membership test,
 * defined in the ranking section below; the
 * transposition pool eviction consults it so a
 * rank-pinned candidate is never a victim. */
static int rank_is_learned(struct PoBoxSearchContext *ctx, int idx);

/* Typo model: the typed-spelling substitution pass
 * (kunrei-style input), defined in the typo section. */
static void typed_sub_segment(struct PoBoxSearchContext *ctx, int exact_end);
static int norm_normalize_partial(const unsigned char *in, unsigned char *out, int outcap);

/* Most entries a writable (learning) dictionary keeps.  Every
 * selection adds up to two entries and nothing ever removed
 * one, so the dictionary - and with it the cost of every search,
 * of every registration and of every save - grew without bound.
 * Entries are kept most recent first; past the limit the oldest
 * are dropped. */
#define MAXLEARNENTRIES 20000

/*
 * Load-time rejection of corrupted dictionary entries.
 *
 * A learned dictionary written by an older build could be cut
 * short in the middle of a write, leaving an entry whose word is
 * a torn UTF-8 sequence; once decoded for display it surfaces as
 * U+FFFD replacement characters in the candidate list, and since
 * the learning dictionary is searched first, the garbage ranks
 * ahead of real candidates.  Dictionary files are UTF-8 (the
 * bundled one is verified clean), so an entry whose pattern,
 * word or context is not strictly valid UTF-8 - overlong forms,
 * surrogates and truncated sequences included - or that already
 * carries a literal U+FFFD is dropped while loading and never
 * reaches the search, the converter index or a later save.
 * pobox_internal_dropped() reports how many entries were dropped
 * since pobox_init(), for diagnostics.
 */
static int dropped_entries = 0;

static int utf8_field_ok(const char *s)
{
	const unsigned char *p = (const unsigned char*)s;
	while(*p){
		unsigned int cp;
		int extra, i;
		if(*p < 0x80){ p++; continue; }
		if((*p & 0xE0) == 0xC0){
			cp = *p & 0x1F; extra = 1;
			if(cp < 2) return 0;	/* overlong */
		}
		else if((*p & 0xF0) == 0xE0){ cp = *p & 0x0F; extra = 2; }
		else if((*p & 0xF8) == 0xF0){
			cp = *p & 0x07; extra = 3;
			if(cp > 4) return 0;	/* beyond U+10FFFF */
		}
		else return 0;
		for(i=1;i<=extra;i++){
			if((p[i] & 0xC0) != 0x80) return 0;
			cp = (cp << 6) | (p[i] & 0x3F);
		}
		if(extra == 2){
			if(cp < 0x800) return 0;	/* overlong */
			if(cp >= 0xD800 && cp <= 0xDFFF) return 0;
		}
		if(extra == 3 && (cp < 0x10000 || cp > 0x10FFFF)) return 0;
		if(cp == 0xFFFD) return 0;
		p += extra + 1;
	}
	return 1;
}

int pobox_internal_dropped(void)
{
	return dropped_entries;
}

/*
 * EUC-JP -> UTF-8 conversion for engine-generated kana.
 *
 * The engine predates UTF-8: Roma2Kana() emits EUC-JP kana, while
 * the bundled dictionary is UTF-8. Candidates therefore used to
 * leave the engine in mixed encodings (dictionary word in UTF-8 +
 * okurigana tail in EUC-JP, kana fallbacks in EUC-JP), and the
 * receiving side had to guess an encoding per candidate - which
 * mis-decoded UTF-8 words whose bytes also parse as EUC-JP.
 * Converting at the exact points where the engine itself produces
 * kana makes every candidate that leaves the engine UTF-8.
 *
 * The table covers exactly the JIS X 0208 pairs the romakana
 * table can emit (rows 1, 4 and 5: symbols, hiragana, katakana),
 * measured from romakana_he.c - 167 pairs including the A4->A5
 * lead flip the candidate code applies for katakana forms, plus
 * A4F4 (hiragana "vu", a JIS X 0213 addition the table emits).
 * ASCII bytes pass through unchanged; a pair outside the table
 * is copied verbatim (defensive - unreachable for Roma2Kana
 * output), so conversion never destroys data.
 */
typedef struct { unsigned short euc; unsigned short ucs; } PobEucUcs;
static PobEucUcs pob_euc_ucs[] = {
	{0xA1A2,0x3001}, {0xA1A3,0x3002}, {0xA1BC,0x30FC}, {0xA4A1,0x3041}, {0xA4A2,0x3042}, {0xA4A3,0x3043},
	{0xA4A4,0x3044}, {0xA4A5,0x3045}, {0xA4A6,0x3046}, {0xA4A7,0x3047}, {0xA4A8,0x3048}, {0xA4A9,0x3049},
	{0xA4AA,0x304A}, {0xA4AB,0x304B}, {0xA4AC,0x304C}, {0xA4AD,0x304D}, {0xA4AE,0x304E}, {0xA4AF,0x304F},
	{0xA4B0,0x3050}, {0xA4B1,0x3051}, {0xA4B2,0x3052}, {0xA4B3,0x3053}, {0xA4B4,0x3054}, {0xA4B5,0x3055},
	{0xA4B6,0x3056}, {0xA4B7,0x3057}, {0xA4B8,0x3058}, {0xA4B9,0x3059}, {0xA4BA,0x305A}, {0xA4BB,0x305B},
	{0xA4BC,0x305C}, {0xA4BD,0x305D}, {0xA4BE,0x305E}, {0xA4BF,0x305F}, {0xA4C0,0x3060}, {0xA4C1,0x3061},
	{0xA4C2,0x3062}, {0xA4C3,0x3063}, {0xA4C4,0x3064}, {0xA4C5,0x3065}, {0xA4C6,0x3066}, {0xA4C7,0x3067},
	{0xA4C8,0x3068}, {0xA4C9,0x3069}, {0xA4CA,0x306A}, {0xA4CB,0x306B}, {0xA4CC,0x306C}, {0xA4CD,0x306D},
	{0xA4CE,0x306E}, {0xA4CF,0x306F}, {0xA4D0,0x3070}, {0xA4D1,0x3071}, {0xA4D2,0x3072}, {0xA4D3,0x3073},
	{0xA4D4,0x3074}, {0xA4D5,0x3075}, {0xA4D6,0x3076}, {0xA4D7,0x3077}, {0xA4D8,0x3078}, {0xA4D9,0x3079},
	{0xA4DA,0x307A}, {0xA4DB,0x307B}, {0xA4DC,0x307C}, {0xA4DD,0x307D}, {0xA4DE,0x307E}, {0xA4DF,0x307F},
	{0xA4E0,0x3080}, {0xA4E1,0x3081}, {0xA4E2,0x3082}, {0xA4E3,0x3083}, {0xA4E4,0x3084}, {0xA4E5,0x3085},
	{0xA4E6,0x3086}, {0xA4E7,0x3087}, {0xA4E8,0x3088}, {0xA4E9,0x3089}, {0xA4EA,0x308A}, {0xA4EB,0x308B},
	{0xA4EC,0x308C}, {0xA4ED,0x308D}, {0xA4EE,0x308E}, {0xA4EF,0x308F}, {0xA4F2,0x3092}, {0xA4F3,0x3093},
	{0xA4F4,0x3094}, {0xA5A1,0x30A1}, {0xA5A2,0x30A2}, {0xA5A3,0x30A3}, {0xA5A4,0x30A4}, {0xA5A5,0x30A5},
	{0xA5A6,0x30A6}, {0xA5A7,0x30A7}, {0xA5A8,0x30A8}, {0xA5A9,0x30A9}, {0xA5AA,0x30AA}, {0xA5AB,0x30AB},
	{0xA5AC,0x30AC}, {0xA5AD,0x30AD}, {0xA5AE,0x30AE}, {0xA5AF,0x30AF}, {0xA5B0,0x30B0}, {0xA5B1,0x30B1},
	{0xA5B2,0x30B2}, {0xA5B3,0x30B3}, {0xA5B4,0x30B4}, {0xA5B5,0x30B5}, {0xA5B6,0x30B6}, {0xA5B7,0x30B7},
	{0xA5B8,0x30B8}, {0xA5B9,0x30B9}, {0xA5BA,0x30BA}, {0xA5BB,0x30BB}, {0xA5BC,0x30BC}, {0xA5BD,0x30BD},
	{0xA5BE,0x30BE}, {0xA5BF,0x30BF}, {0xA5C0,0x30C0}, {0xA5C1,0x30C1}, {0xA5C2,0x30C2}, {0xA5C3,0x30C3},
	{0xA5C4,0x30C4}, {0xA5C5,0x30C5}, {0xA5C6,0x30C6}, {0xA5C7,0x30C7}, {0xA5C8,0x30C8}, {0xA5C9,0x30C9},
	{0xA5CA,0x30CA}, {0xA5CB,0x30CB}, {0xA5CC,0x30CC}, {0xA5CD,0x30CD}, {0xA5CE,0x30CE}, {0xA5CF,0x30CF},
	{0xA5D0,0x30D0}, {0xA5D1,0x30D1}, {0xA5D2,0x30D2}, {0xA5D3,0x30D3}, {0xA5D4,0x30D4}, {0xA5D5,0x30D5},
	{0xA5D6,0x30D6}, {0xA5D7,0x30D7}, {0xA5D8,0x30D8}, {0xA5D9,0x30D9}, {0xA5DA,0x30DA}, {0xA5DB,0x30DB},
	{0xA5DC,0x30DC}, {0xA5DD,0x30DD}, {0xA5DE,0x30DE}, {0xA5DF,0x30DF}, {0xA5E0,0x30E0}, {0xA5E1,0x30E1},
	{0xA5E2,0x30E2}, {0xA5E3,0x30E3}, {0xA5E4,0x30E4}, {0xA5E5,0x30E5}, {0xA5E6,0x30E6}, {0xA5E7,0x30E7},
	{0xA5E8,0x30E8}, {0xA5E9,0x30E9}, {0xA5EA,0x30EA}, {0xA5EB,0x30EB}, {0xA5EC,0x30EC}, {0xA5ED,0x30ED},
	{0xA5EE,0x30EE}, {0xA5EF,0x30EF}, {0xA5F2,0x30F2}, {0xA5F3,0x30F3}, {0xA5F4,0x30F4},
};
#define POB_EUC_UCS_N (sizeof(pob_euc_ucs) / sizeof(pob_euc_ucs[0]))

/* Convert a NUL-terminated EUC-JP kana string to UTF-8.
 * Returns the output length (excluding the NUL). */
int
pobox_euc_to_utf8(UCHAR *in, UCHAR *out, int outcap)
{
	int i, o = 0;
	if(outcap <= 0) return 0;
	for(i = 0; in[i]; ){
		if(in[i] < 0x80){
			if(o + 1 >= outcap) break;
			out[o++] = in[i++];
			continue;
		}
		if(in[i+1]){
			unsigned short key = (in[i] << 8) | in[i+1];
			int lo = 0, hi = (int)POB_EUC_UCS_N - 1, found = -1;
			while(lo <= hi){
				int mid = (lo + hi) / 2;
				if(pob_euc_ucs[mid].euc == key){ found = mid; break; }
				if(pob_euc_ucs[mid].euc < key) lo = mid + 1; else hi = mid - 1;
			}
			if(found >= 0){
				unsigned int u = pob_euc_ucs[found].ucs;
				if(o + 3 >= outcap) break;
				out[o++] = 0xE0 | (u >> 12);
				out[o++] = 0x80 | ((u >> 6) & 0x3F);
				out[o++] = 0x80 | (u & 0x3F);
				i += 2;
				continue;
			}
		}
		/* Unknown pair: copy verbatim rather than dropping it. */
		if(o + 2 >= outcap) break;
		out[o++] = in[i++];
		if(in[i]) out[o++] = in[i++];
	}
	out[o] = '\0';
	return o;
}


#ifdef USELOOKUP
#include "lookup.h"
#endif

#ifdef USESARY
#include <sary.h>
#endif

#ifdef USEGC
//
//	$B4JC1$N$?$a(BBoehm GC$B$r;HMQ$7$F$$$k!#(B
//	Boehm GC$B%i%$%V%i%j$r;HMQ$9$k$H!"3d$jEv$F$?NN0h$O(B
//	$B<+F0E*$K(BFree$B$5$l$k$N$G!"(B
//	free()$B$NI,MW$,L5$$(Bmalloc()$B$d(Bstrdup()$B$r;H$&$3$H$,$G$-$k!#(B
//

#include "gc.h" 

#define malloc(n) GC_malloc(n)
#define calloc(m,n) GC_malloc((m)*(n))

#define strdup(x) strdup_gc(x)

static UCHAR *strdup_gc(const char *s)
{
	UCHAR *buf;
	if(s == NULL) return NULL;
	buf = (UCHAR*)GC_malloc(strlen(s)+1);
	strcpy((char*)buf,(char*)s);
	return buf;
}

#endif

/////////////////////////////////////////////////////////////////
//
//		$B<-=qA`:n(BAPI
//
/////////////////////////////////////////////////////////////////

typedef struct { // $B<-=q%(%s%H%j(B
	char *pat;
	char *word;
	char *context;
} DicEntry;

typedef struct Dict Dict;
struct Dict {
	POBoxDict *poboxdict;
	//
	// $B3X=,<-=q$N$?$a$N%(%s%H%j(B
	// 
	DicEntry *entry;	// $B<-=q%G!<%?(B
	int nentries;		// $B<-=q$N%(%s%H%j?t(B
	int generation;		// bumped on every change to entry[] (see pbconv.c)
	int maxentries;		// $B<-=q%5%$%:!#B-$j$J$/$J$k$H(Bmalloc()	$B$GA}$d$9(B
	//
	// Performance additions (see "String arena" and "Scan
	// acceleration" below).  None of them changes what a
	// search returns.
	//
	int arena;		// entry strings live in the arena: never free()d
	char *arena_cur;	// next free byte of the current arena block
	size_t arena_left;	// bytes left in the current arena block
	UCHAR *head;		// 2 bytes per entry: pat[0], pat[1]
	int headcap;		// entries head[] has room for
	int *ctxlist;		// numbers of the entries with a context, ascending
	int nctx, ctxcap;
	int head_valid;		// head[] / ctxlist[] are usable
	int head_generation;	// ... and describe this generation
	// perf (read-only dictionaries only): exact duplicates and
	// a per-leading-pair index of the remaining entries.
	UCHAR *dup;		// 1 = exact duplicate of an earlier entry
	int npairs;		// distinct leading pairs
	unsigned short *pairkey;	// (pat[0] << 8) | pat[1], ascending
	int *pairbeg;		// npairs + 1 offsets into pairent
	int *pairent;		// entry numbers, ascending within a pair
#ifdef USESARY
	//
	// Sary$B$N$?$a$N%(%s%H%j(B
	//
	Saryer *saryer;
#endif
#ifdef USELOOKUP
	//
	// Trie$B8!:w$N$?$a$N%(%s%H%j(B
	//
	Lookup *lookup;
#endif
};

#define MAXDICTIONARIES 10
static Dict dictionaries[MAXDICTIONARIES];
static int ndictionaries = 0;	// $B<-=q?t(B

static Dict *findpbdict(POBoxDict *pbdict)
{
	int i;
	for(i=0;i<ndictionaries;i++){
		if(dictionaries[i].poboxdict == pbdict)
			return &(dictionaries[i]);
	}
	return NULL;
}

/////////////////////////////////////////////////////////////////
//
//	String arena (memory).
//
//	Every entry used to cost three malloc()s (word, pattern,
//	context).  For the bundled dictionary that is ~470,000 tiny
//	blocks, each carrying the allocator's per-block header and
//	rounding - about as much again as the text itself.  The
//	strings of a read-only dictionary are never changed or
//	freed one by one, so they are packed back to back into
//	large blocks instead.  A dictionary is marked "arena" when
//	it is loaded read-only; the free() calls of the deletion
//	paths skip arena dictionaries.  Packing the strings in file
//	order also keeps a scan's memory accesses sequential.
//
/////////////////////////////////////////////////////////////////

#define ARENA_BLOCK (256 * 1024)

static char *arena_strdup(Dict *dict, const char *s)
{
	size_t n = strlen(s) + 1;
	char *p;
	if(n > dict->arena_left){
		size_t block = (n > ARENA_BLOCK ? n : ARENA_BLOCK);
		/* Plain malloc: the block lives as long as the process
		 * (dictionaries are never unloaded). */
		p = (char*)malloc(block);
		if(p == NULL) return NULL;
		dict->arena_cur = p;
		dict->arena_left = block;
	}
	p = dict->arena_cur;
	memcpy(p,s,n);
	dict->arena_cur += n;
	dict->arena_left -= n;
	return p;
}

/* Free an entry's strings unless they belong to the arena. */
static void entry_free_strings(Dict *dict, DicEntry *e)
{
#ifndef USEGC
	if(dict->arena) return;
	if(e->word) free(e->word);
	if(e->pat) free(e->pat);
	if(e->context) free(e->context);
#endif
}

//
// $BEPO?C18l?t$N<hF@(B
//
POBOX_INT pobox_entries(POBoxDict *pbdict)
{
	Dict *dict;

	if(pbdict->type != POBOXDICT_STANDARD)
		return -1;
	dict = findpbdict(pbdict);
	return (POBOX_INT)(dict ? dict->nentries : -1);
}

//
// n$BHVL\$N%(%s%H%j$KC18l$rEPO?(B
//
POBOX_INT pobox_regent(POBoxDict *pbdict, POBOX_INT nth,
	UCHAR *word, UCHAR *pat, UCHAR *context)
{
	DicEntry *d;
	Dict *dict;
	int newsize;
	int i;
//printf("pobox_regent(%d,%s,%s,%s)\n",nth,word,pat,context);

	if(pbdict->type != POBOXDICT_STANDARD)
		return -1;	

	dict = findpbdict(pbdict);
	if(dict == NULL) return -1;

	if(nth >= dict->maxentries){
		// Grow the entry array geometrically (start at 256, then x1.5)
		// so registration cost stays O(n) instead of O(n^2).
		newsize = dict->maxentries ? dict->maxentries + dict->maxentries / 2 : 256;
		while(newsize <= nth){
			newsize += newsize / 2;
		}
#ifdef USEGC
		d = (DicEntry*)GC_realloc(dict->entry, sizeof(DicEntry) * newsize);
#else
		d = (DicEntry*)realloc(dict->entry, sizeof(DicEntry) * newsize);
#endif
		if(d == NULL){
			fprintf(stderr,"Can't alloc dict data space!\n");
			return -1;
		}
		for(i=dict->nentries;i<newsize;i++){
			d[i].word =
			d[i].pat =
			d[i].context = (UCHAR*)NULL;
		}
		dict->entry = d;
		dict->maxentries = newsize;
	}

	// $B?7$7$$%(%s%H%j$rEPO?(B
	{
		/* An entry with a NULL word or pattern would crash the
		 * first strcmp() over the dictionary: on an allocation
		 * failure the entry is not registered at all. */
		char *nw, *np, *nc;
		if(dict->arena){
			/* Pattern first: a scan reads the patterns, and
			 * this keeps them in entry order in memory. */
			np = arena_strdup(dict,pat);
			nw = arena_strdup(dict,word);
			nc = (context ? arena_strdup(dict,context) : NULL);
			if(nw == NULL || np == NULL || (context && nc == NULL))
				return -1;
		}
		else {
			nw = strdup(word); np = strdup(pat);
			nc = (context ? strdup(context) : NULL);
			if(nw == NULL || np == NULL || (context && nc == NULL)){
				free(nw); free(np); free(nc);
				return -1;
			}
		}
		dict->entry[nth].word = nw;
		dict->entry[nth].pat = np;
		dict->entry[nth].context = nc;
	}

	if(nth >= dict->nentries){
		dict->nentries = nth + 1;
	}
	dict->generation++;

	return 0;
}

//
// n$BHVL\$N%(%s%H%jC18l$r<hF@(B
//
POBOX_INT pobox_getent(POBoxDict *pbdict, POBOX_INT nth,
	UCHAR *word, UCHAR *pat)
{
	Dict *dict;

	if(pbdict->type != POBOXDICT_STANDARD)
		return -1;
	dict = findpbdict(pbdict);
	if(dict == NULL) return -1;

	if(nth >= dict->nentries) return -1;

	if(dict->entry[nth].word) strcpy((char*)word,(char*)(dict->entry[nth].word));
	if(dict->entry[nth].pat) strcpy((char*)pat,(char*)(dict->entry[nth].pat));
	return 0;
}

//
// n$BHVL\$NEPO?C18l$N:o=|(B
//
POBOX_INT pobox_delent(POBoxDict *pbdict, POBOX_INT nth)
{
	Dict *dict;
	int i;

	if(pbdict->type != POBOXDICT_STANDARD)
		return -1;
	dict = findpbdict(pbdict);
	if(dict == NULL) return -1;

	if(nth < 0 || nth >= dict->nentries) return -1;

	entry_free_strings(dict,&(dict->entry[nth]));
	for(i=nth;i<dict->nentries-1;i++){
		dict->entry[i] = dict->entry[i+1];
	}
	dict->nentries--;
	dict->generation++;

	return 0;
}

//
// $B;HMQ$9$k<-=q$N;XDj(B
//
POBOX_INT pobox_usedict(POBoxDict *pbdict)
{
	FILE *f;
	char buf[1000];
	int i;
	int nwords = 0;
	Dict *dict;

// printf("pobox_usedict(%x)\n",pbdict);

	if(pbdict == NULL){
		// save all dictionaries
		for(i=0;i<ndictionaries;i++){
			dict = &(dictionaries[i]);
			pobox_save(dict->poboxdict);
		}
		return 0;
	}

	for(i=0;i<ndictionaries;i++){
		if(dictionaries[i].poboxdict == pbdict){
			// $BM%@hEY$rJQ$($k$Y$-$+$b(B ***
			break;
		}
	}
	if(ndictionaries >= MAXDICTIONARIES-1)
		return -1;

	if(pbdict->type == POBOXDICT_STANDARD){
		if(i >= ndictionaries){
			dict = &(dictionaries[i]);
			dict->entry = NULL;
			dict->nentries = 0;
			dict->maxentries = 0;
			dict->generation = 0;
			dict->poboxdict = pbdict;
			/* Read-only dictionaries pack their strings (see
			 * "String arena").  Decided once, here: the flag
			 * must not follow later changes of pbdict->readonly,
			 * or arena strings could reach free(). */
#ifdef USEGC
			dict->arena = 0;
#else
			dict->arena = (pbdict->readonly ? 1 : 0);
#endif
			dict->arena_cur = NULL;
			dict->arena_left = 0;
			dict->head = NULL;
			dict->headcap = 0;
			dict->ctxlist = NULL;
			dict->nctx = dict->ctxcap = 0;
			dict->head_valid = 0;
			dict->head_generation = 0;
			dict->dup = NULL;
			dict->npairs = 0;
			dict->pairkey = NULL;
			dict->pairbeg = NULL;
			dict->pairent = NULL;
			f = fopen(pbdict->name,"r");
			if(f == NULL) return -1;
			ndictionaries++;
			nwords = 0;
			/* One entry per line: pattern TAB word [TAB context].
			 * The fields used to be read with sscanf("%s") into
			 * 200-byte buffers with no width limit, so a single
			 * long field (a long learned word is enough) overran
			 * the stack; "%s" also stopped at any space, which
			 * turned the rest of a word containing one into its
			 * "context".  Lines are now split at the TABs, and an
			 * entry with an empty or over-long field is skipped. */
			while(fgets(buf,sizeof(buf),f)){
				char *p, *w, *c, *t;
				size_t len = strlen(buf);
				if(len > 0 && buf[len-1] != '\n' && !feof(f)){
					/* Longer than any valid entry: drop the
					 * whole line, not just its first part. */
					int ch;
					while((ch = fgetc(f)) != EOF && ch != '\n');
					continue;
				}
				while(len > 0 && (buf[len-1] == '\n' || buf[len-1] == '\r'))
					buf[--len] = '\0';
				if(buf[0] == '#' || buf[0] == '\0') continue;
				p = buf;
				w = strchr(p,'\t');
				if(w == NULL) continue;
				*w++ = '\0';
				c = strchr(w,'\t');
				if(c){
					*c++ = '\0';
					if((t = strchr(c,'\t')) != NULL) *t = '\0';
					if(*c == '\0') c = NULL;
				}
				if(*p == '\0' || *w == '\0') continue;
				if(strlen(p) >= MAXWORDLEN || strlen(w) >= MAXWORDLEN ||
				   (c && strlen(c) >= MAXWORDLEN)) continue;
				if(!utf8_field_ok(p) || !utf8_field_ok(w) ||
				   (c && !utf8_field_ok(c))){
					dropped_entries++;
					continue;
				}
				if(pobox_regent(pbdict,nwords,w,p,c) == 0)
					nwords++;
			}
			fclose(f);
#ifndef USEGC
			/* The entry array grows by half each time, so after
			 * the load up to a third of it is unused.  A
			 * read-only dictionary never grows again: give the
			 * slack back (about 2 MB for the bundled one). */
			if(dict->arena && dict->nentries > 0 &&
			   dict->maxentries > dict->nentries){
				DicEntry *d = (DicEntry*)realloc(dict->entry,
					sizeof(DicEntry) * dict->nentries);
				if(d != NULL){
					dict->entry = d;
					dict->maxentries = dict->nentries;
				}
			}
#endif
			/* Reading normalization (see the
			 * normalization section below): with the switch
			 * on, a READ-ONLY dictionary's patterns are
			 * rewritten to canonical romaji once, here,
			 * after the load is complete, so every spelling
			 * variant of a reading reaches its entries.
			 * Patterns that do not parse as romaji (the
			 * postal-code digit readings, anything else
			 * unparseable) fail canonicalization and stay
			 * untouched.  The replacement is a plain
			 * strdup(): the old pattern string belongs to
			 * the arena and is simply abandoned - arena
			 * memory is never free()d (see "String arena").
			 * The writable learning dictionary
			 * (readonly == 0) is NEVER rewritten. */
			if(norm_on() && pbdict->readonly){
				int j;
				char *prev_in = NULL, *prev_out = NULL;
				for(j=0;j<dict->nentries;j++){
					UCHAR canon[1024];
					char *old = dict->entry[j].pat;
					if(old == NULL) continue;
					/* perf/memory: consecutive entries very
					 * often share a pattern; reuse the
					 * previous answer instead of the memo
					 * cache (which would keep every
					 * dictionary pattern resident). */
					if(j > 0 && prev_in != NULL &&
					   strcmp(old,prev_in) == 0){
						if(prev_out != NULL)
							dict->entry[j].pat = prev_out;
						continue;
					}
					prev_in = old;
					prev_out = NULL;
					if(norm_normalize_uncached((UCHAR*)old,
						canon,sizeof(canon)) &&
					   strcmp(old,(char*)canon) != 0){
						char *np = dict->arena ?
							arena_strdup(dict,(char*)canon) :
							strdup((char*)canon);
						if(np != NULL){
							dict->entry[j].pat = np;
							prev_out = np;
						}
					}
				}
			}
			/* perf: build the scan side tables now, at load,
			 * rather than on the first keystroke. */
			if(dict->arena) dict_head_refresh(dict);
		}
	}
#ifdef USESARY
	else if(pbdict->type == POBOXDICT_SARY){
		if(i >= ndictionaries){
			dict = &(dictionaries[i]);
			dict->poboxdict = pbdict;
			dict->saryer = saryer_new(pbdict->name);
			if(dict->saryer == NULL) return -1;
			ndictionaries++;
		}
	}
#endif
#ifdef USELOOKUP
	else if(pbdict->type == POBOXDICT_LOOKUP){
		if(i >= ndictionaries){
			dict = &(dictionaries[i]);
			dict->poboxdict = pbdict;
printf("lookup dict init begin\n");
			dict->lookup = lookup_new(pbdict->name);
printf("lookup dict init end\n");
			if(dict->lookup == NULL) return -1;
			ndictionaries++;
		}
	}
#endif
	else {
		return -1;
	}
	return 0;
}

//
// $B<-=q%;!<%V(B
//
POBOX_INT pobox_save(POBoxDict *pbdict)
{
	FILE *f;
	int i,j;
	int failed = 0;
	UCHAR *c,*w,*p;
	Dict *dict;

	/* A read-only dictionary is never written back.  "Save all"
	 * (pobox_usedict(NULL)) used to rewrite the bundled
	 * dictionary too: megabytes of needless writing on every
	 * shutdown, and the rewritten file differed in size from the
	 * shipped one, so the app took it for a damaged copy and
	 * extracted the dictionary again on the next start. */
	if(pbdict == NULL || pbdict->readonly) return 0;

	for(i=0;i<ndictionaries;i++){
		dict = &(dictionaries[i]);
		if(dict->poboxdict == pbdict){
			if(pbdict->type == POBOXDICT_STANDARD){
				f = fopen(pbdict->name,"w");
				if(f == NULL) return -1;
				/* (The entry loop used to reuse the dictionary
				 * loop's own counter.) */
				for(j=0;j< dict->nentries;j++){
					w = dict->entry[j].word;
					p = dict->entry[j].pat;
					c = dict->entry[j].context;
					if(w && *w && p && *p && c && *c){
						fprintf(f,"%s\t%s\t%s\n",p,w,c);
					}
					else if(w && *w && p && *p){
						fprintf(f,"%s\t%s\n",p,w);
					}
				}
				/* A failed write (storage full) must be reported:
				 * the caller replaces the real file with this one
				 * only when it is complete. */
				if(fflush(f) != 0 || ferror(f)) failed = 1;
				if(!failed && fsync(fileno(f)) != 0) failed = 1;
				if(fclose(f) != 0) failed = 1;
			}

#ifdef USESARY
		 	else if(dict->poboxdict->type == POBOXDICT_SARY){
				saryer_destroy(dict->saryer);
			}
#endif
		}
	}
	return failed ? -1 : 0;
}

//
// $B;HMQ2DG=$J<-=q%j%9%H$N<hF@(B
//
POBOX_INT pobox_getdictlist(POBoxDict *dictlist[], int limit)
{
	int i;
	for(i=0;i<limit && i<MAXDICTIONARIES;i++){
		dictlist[i] = dictionaries[i].poboxdict;
	}
	return i;
}

//
// $B<-=q$NB0@-$r@_Dj(B
//
POBOX_INT pobox_setattr(POBoxDict *dict, POBoxDict *newdict)
{
	return 0;	/* not implemented (the original returned nothing) */
}

//
// $B<-=q$KC18l$rEPO?(B
//
static int field_ok(const UCHAR *s, int ispattern);

POBOX_INT pobox_regword(POBoxDict *pbdict, UCHAR *word,
        UCHAR *pat, UCHAR *context)
{
	int i,j;
	DicEntry de;
	Dict *dict;

//printf("regword(%s,%s,%s)\n",word,pat,context);

	if(pbdict->type != POBOXDICT_STANDARD)
		return -1;
	dict = findpbdict(pbdict);
	if(dict == NULL) return -1;

	if(! (word && *word && pat && *pat)) return -1;

	/* The dictionary file is one entry per line with TAB-separated
	 * fields: a field containing a TAB or a line break would split
	 * into bogus entries when the file is read back, and an
	 * over-long one cannot be read back at all. */
	if(!field_ok(word,0) || !field_ok(pat,1)) return -1;
	if(context && *context && !field_ok(context,0)) context = NULL;

	// $BC18l3X=,(B
	for(i=0;i< dict->nentries;i++){
		if(strcmp(dict->entry[i].word,word)==0 && strcmp(dict->entry[i].pat,pat)==0 &&
		   (dict->entry[i].context == NULL || *(dict->entry[i].context) == '\0'))
			break;
	}
	if(i == dict->nentries){ // $B?7$?$KEPO?(B
		if(pobox_regent(pbdict,i,word,pat,NULL) < 0) return -1;
	}
//printf("i=%d\n",i);
	de = dict->entry[i];
	for(j=i-1;j>=0;j--) dict->entry[j+1] = dict->entry[j];
	dict->entry[0] = de;

	// $BNcJ83X=,(B
	if(context && *context){
		for(i=0;i< dict->nentries;i++){
			if(strcmp(dict->entry[i].word,word)==0 &&
			   strcmp(dict->entry[i].pat,pat)==0 &&
			   dict->entry[i].context &&
			   strcmp(dict->entry[i].context,context)==0)
				break;
		}
		if(i == dict->nentries){
			if(pobox_regent(pbdict,i,word,pat,context) < 0){
				dict->generation++;
				return -1;
			}
		}
		de = dict->entry[i];
		for(j=i-1;j>=0;j--) dict->entry[j+1] = dict->entry[j];
		dict->entry[0] = de;
	}
	/* Keep the learning dictionary bounded: drop the oldest. */
	if(!pbdict->readonly){
		while(dict->nentries > MAXLEARNENTRIES)
			pobox_delent(pbdict,dict->nentries - 1);
	}
	dict->generation++;	/* entries were reordered */
	return 0;
}

//
// $B<-=q$+$iC18l$r:o=|(B
//
/* 1 when s can be stored as a dictionary field: shorter than
 * MAXWORDLEN and free of control characters (a pattern must not
 * contain a space either: the search pattern syntax uses it as
 * a wildcard). */
static int field_ok(const UCHAR *s, int ispattern)
{
	int n = 0;
	for(;*s;s++){
		if(*s < 0x20 || *s == 0x7f) return 0;
		if(ispattern && *s == ' ') return 0;
		if(++n >= MAXWORDLEN) return 0;
	}
	return 1;
}

POBOX_INT pobox_delword(POBoxDict *pbdict, UCHAR *word, UCHAR *pat)
{
	int i,j;
	Dict *dict;
	
	if(pbdict->type != POBOXDICT_STANDARD)
		return -1;
	dict = findpbdict(pbdict);
	if(dict == NULL) return -1;

	for(i=j=0;i< dict->nentries;i++){
		if(strcmp(dict->entry[i].word,word)){
			if(i != j){
				dict->entry[j] = dict->entry[i];
			}
			j++;
		}
#ifndef USEGC
		else {
			if(i != j){
				entry_free_strings(dict,&(dict->entry[i]));
			}
		}
#endif
	}
	dict->nentries = j;
	dict->generation++;
	return 0;
}

//
//	Delete every entry whose word AND pattern both match (all
//	context variants of the pair), and return how many entries
//	were removed.  pobox_delword() above cannot do this: it
//	matches the word alone, so it would also take out the same
//	word under unrelated readings.  The user-dictionary editor
//	works in (pattern, word) rows - one row stands for the
//	plain entry plus every context variant learning added - so
//	deleting a row must remove exactly those entries, or the
//	word keeps surfacing as a candidate from a variant the
//	user never saw.  The generation is bumped when anything
//	was removed, so the converter index and the save logic
//	notice the change.
//
POBOX_INT pobox_delpair(POBoxDict *pbdict, UCHAR *word, UCHAR *pat)
{
	int i,j,removed;
	Dict *dict;

	if(pbdict->type != POBOXDICT_STANDARD)
		return -1;
	dict = findpbdict(pbdict);
	if(dict == NULL) return -1;
	if(!(word && *word && pat && *pat)) return -1;

	for(i=j=removed=0;i< dict->nentries;i++){
		if(strcmp(dict->entry[i].word,word)==0 &&
		   strcmp(dict->entry[i].pat,pat)==0){
			entry_free_strings(dict,&(dict->entry[i]));
			removed++;
			continue;
		}
		if(i != j){
			dict->entry[j] = dict->entry[i];
		}
		j++;
	}
	dict->nentries = j;
	if(removed) dict->generation++;
	return removed;
}

//
//	Delete every entry that carries a context - the learned
//	(previous word -> word) pairs the converter's next-word
//	candidates come from - and return how many were
//	removed.  The plain learned words stay.  Backs the
//	"clear connection learning" action in the
//	user-dictionary editor.
//
POBOX_INT pobox_clearpairs(POBoxDict *pbdict)
{
	int i,j,removed;
	Dict *dict;

	if(pbdict->type != POBOXDICT_STANDARD)
		return -1;
	dict = findpbdict(pbdict);
	if(dict == NULL) return -1;

	for(i=j=removed=0;i<dict->nentries;i++){
		if(dict->entry[i].context && *dict->entry[i].context){
			entry_free_strings(dict,&(dict->entry[i]));
			removed++;
			continue;
		}
		if(i != j){
			dict->entry[j] = dict->entry[i];
		}
		j++;
	}
	dict->nentries = j;
	if(removed) dict->generation++;
	return removed;
}

//
//	Delete every entry of the dictionary and return how
//	many were removed: the "clear all learning" action.
//	Only ever called on the learning dictionary.
//
POBOX_INT pobox_clearlearn(POBoxDict *pbdict)
{
	int i,removed;
	Dict *dict;

	if(pbdict->type != POBOXDICT_STANDARD)
		return -1;
	dict = findpbdict(pbdict);
	if(dict == NULL) return -1;

	removed = dict->nentries;
	for(i=0;i<dict->nentries;i++){
		entry_free_strings(dict,&(dict->entry[i]));
	}
	dict->nentries = 0;
	if(removed) dict->generation++;
	return removed;
}

//
//	Import a dictionary file into a writable dictionary: the
//	learning dictionary's backup/restore path.  The file uses
//	the dictionary's own line format, and each line is parsed
//	with the same acceptance rules as the loader in
//	pobox_usedict() (TAB-separated pattern / word / optional
//	context, comment and empty lines skipped, an over-long
//	line dropped whole, fields bounded by MAXWORDLEN and
//	required to be valid UTF-8).  Accepted lines are
//	registered with pobox_regword(), so entries already
//	present are not duplicated (plain pair and context
//	variant alike), recency is refreshed and the learning
//	cap drops the oldest entries.  Counts are per input
//	line.  Returns 0, or -1 when the file cannot be opened
//	or the target is not a writable standard dictionary.
//
POBOX_INT pobox_import_learn(POBoxDict *pbdict, const char *path,
        int *added, int *dups, int *bad)
{
	FILE *f;
	Dict *dict;
	char buf[1000];
	int nadded = 0, ndups = 0, nbad = 0;

	if(added) *added = 0;
	if(dups) *dups = 0;
	if(bad) *bad = 0;
	if(pbdict == NULL || pbdict->readonly ||
	   pbdict->type != POBOXDICT_STANDARD) return -1;
	dict = findpbdict(pbdict);
	if(dict == NULL) return -1;
	f = fopen(path,"r");
	if(f == NULL) return -1;
	while(fgets(buf,sizeof(buf),f)){
		char *p, *w, *c, *t;
		size_t len = strlen(buf);
		int i, exists;
		if(len > 0 && buf[len-1] != '\n' && !feof(f)){
			/* Longer than any valid entry: drop the
			 * whole line, not just its first part. */
			int ch;
			while((ch = fgetc(f)) != EOF && ch != '\n');
			nbad++;
			continue;
		}
		while(len > 0 && (buf[len-1] == '\n' || buf[len-1] == '\r'))
			buf[--len] = '\0';
		if(buf[0] == '#' || buf[0] == '\0') continue;
		p = buf;
		w = strchr(p,'\t');
		if(w == NULL){ nbad++; continue; }
		*w++ = '\0';
		c = strchr(w,'\t');
		if(c){
			*c++ = '\0';
			if((t = strchr(c,'\t')) != NULL) *t = '\0';
			if(*c == '\0') c = NULL;
		}
		if(*p == '\0' || *w == '\0'){ nbad++; continue; }
		if(strlen(p) >= MAXWORDLEN || strlen(w) >= MAXWORDLEN ||
		   (c && strlen(c) >= MAXWORDLEN)){ nbad++; continue; }
		if(!utf8_field_ok(p) || !utf8_field_ok(w) ||
		   (c && !utf8_field_ok(c))){ nbad++; continue; }
		/* Already present?  Mirror pobox_regword()'s own
		 * comparisons: a context line matches its exact
		 * triple, a plain line its context-free pair. */
		exists = 0;
		for(i=0;i<dict->nentries;i++){
			DicEntry *e = &(dict->entry[i]);
			if(strcmp(e->pat,p) != 0 || strcmp(e->word,w) != 0)
				continue;
			if(c){
				if(e->context &&
				   strcmp(e->context,c) == 0){ exists = 1; break; }
			}
			else {
				if(e->context == NULL ||
				   *(e->context) == '\0'){ exists = 1; break; }
			}
		}
		if(exists){ ndups++; continue; }
		if(pobox_regword(pbdict,(UCHAR*)w,(UCHAR*)p,
		                 (UCHAR*)(c ? c : "")) == 0)
			nadded++;
		else
			nbad++;
	}
	fclose(f);
	if(added) *added = nadded;
	if(dups) *dups = ndups;
	if(bad) *bad = nbad;
	return 0;
}

/////////////////////////////////////////////////////////////////
//
//	Read-only dictionary access for the sentence converter
//	(pbconv.c).  The converter builds its own kana-keyed index
//	over the entries; "generation" changes whenever a
//	dictionary's entry array is modified (registration,
//	learning, deletion), which tells the converter that its
//	index for that dictionary is stale.  Entry pointers stay
//	valid until the generation changes.
//
/////////////////////////////////////////////////////////////////

int pobox_internal_ndicts(void)
{
	return ndictionaries;
}

int pobox_internal_nentries(int d)
{
	if(d < 0 || d >= ndictionaries) return 0;
	if(dictionaries[d].poboxdict->type != POBOXDICT_STANDARD) return 0;
	return dictionaries[d].nentries;
}

int pobox_internal_generation(int d)
{
	if(d < 0 || d >= ndictionaries) return -1;
	return dictionaries[d].generation;
}

int pobox_internal_entry(int d, int i, const unsigned char **pat,
	const unsigned char **word, const unsigned char **context)
{
	DicEntry *e;
	if(d < 0 || d >= ndictionaries) return -1;
	if(i < 0 || i >= dictionaries[d].nentries) return -1;
	e = &(dictionaries[d].entry[i]);
	*pat = (const unsigned char*)e->pat;
	*word = (const unsigned char*)e->word;
	*context = (const unsigned char*)e->context;
	return 0;
}

/////////////////////////////////////////////////////////////////
//
//		$B8!:w(BAPI
//
/////////////////////////////////////////////////////////////////

#define MAXCANDS 40

/* pblex ranking: internal collection cap.  A search collects
 * up to this many candidates so the pblex-cost ranking (see
 * rank_candidates) has something to rank; the list is then
 * truncated back to MAXCANDS before search_impl returns, so
 * every consumer still sees at most MAXCANDS candidates. */
#define POBOX_COLLECT_MAX 200

//
//	Search context (parallel-search branch, Phase 1).
//	Everything pobox_search() used to keep in file-static variables
//	(the candidate list, the search mode, the context string and
//	the asearch pattern state) now lives in this struct, so that
//	searches no longer share mutable state.  The legacy API runs
//	on default_ctx and behaves exactly as before.
//
struct PoBoxSearchContext {
	UCHAR *cands[POBOX_COLLECT_MAX];
	UCHAR *candspat[POBOX_COLLECT_MAX];
	/* Typo model v0: per-candidate substitution tier
	 * (0 = plausible / not a rescue, 1 = other rescue),
	 * parallel to cands[]; see the typo model section. */
	int candpen[POBOX_COLLECT_MAX];
	const UCHAR *querypat;	/* query of the running search */
	/* Typo model v1: a private copy of the query
	 * pattern for the selection hook.  querypat points
	 * into the caller's buffer, which does not outlive
	 * the search (the JNI frees it), while the hook runs
	 * at selection time; search patterns are at most
	 * 100 bytes (search_impl's guard). */
	char querybuf[128];
	/* The input exactly as typed (lower-cased), before
	 * normalization: "tuki" when querybuf holds "tsuki".
	 * The typed-spelling typo pass and the selection hook
	 * reason about the keys that were actually pressed.
	 * Empty when the caller's input was not plain ASCII. */
	char rawbuf[128];
	/* Typed-spelling typo pass: tier + 1 forced on the
	 * candidates it collects (0 = not running). */
	int collect_fixed;
	/* Typo model v1: index of the first
	 * approximate/fallback-group candidate in the final
	 * (ordered, truncated) list, or -1 when the last
	 * search produced no such group.  Set at the end of
	 * search finalization; the selection hook reads it
	 * to tell a buried rescue from the group's leader. */
	int approx_start;
	int collect_approx;	/* 1 while the mismatch-1 segment runs */
	/* Typo model v2 (research edition): 1 while the
	 * syllable-transposition variant pass runs; candidates
	 * collected then carry the transposition tier. */
	int collect_transpo;
	int ncands;
	int exact;
	int approximate;
	UCHAR context[MAXWORDLEN];
	AsearchState asearch;
};

static struct PoBoxSearchContext default_ctx;

static RomaKana *rktable;

PoBoxSearchContext *pobox_searchctx_new(void)
{
	return (PoBoxSearchContext*)calloc(1,sizeof(PoBoxSearchContext));
}

void pobox_searchctx_free(PoBoxSearchContext *ctx)
{
	int i;
	if(ctx == NULL) return;
#ifndef USEGC
	for(i=0;i<ctx->ncands;i++){
		if(ctx->cands[i]) free(ctx->cands[i]);
		if(ctx->candspat[i]) free(ctx->candspat[i]);
	}
#endif
	free(ctx);
}

void pobox_searchmode(POBOX_INT mode)
{
	pobox_searchctx_searchmode(&default_ctx,mode);
}

void pobox_searchctx_searchmode(PoBoxSearchContext *ctx, POBOX_INT mode)
{
	if(ctx == NULL) return;
	ctx->exact = ((mode & POBOX_EXACT) ? 1 : 0);
	ctx->approximate = ((mode | POBOX_APPROXIMATE) ? 1 : 0);
}

/* fix90: runtime gate for the approximate (1-mismatch) scan
 * pass in search_impl.  Default ON = historical behaviour.
 * Note: the per-context 'approximate' field set above is a
 * legacy wart - it is written here but never read anywhere;
 * the pass gated by this flag is what actually produces
 * approximate candidates. */
static int approx_pass_enabled = 1;

void pobox_set_approx_pass(POBOX_INT on)
{
	approx_pass_enabled = (on ? 1 : 0);
}

/* Whether the pattern holds a letter or a digit.  The
 * approximate pass matches "pattern + space" with one
 * mismatch, the space being a wildcard: for a pure-symbol
 * pattern ("-" for the long-vowel mark) that degenerates
 * into matching nearly every entry, learned words included,
 * and they outranked the exact symbol candidates - so the
 * confirm key committed a learned word instead of the mark.
 * Symbol-only patterns skip the pass; digit patterns keep
 * it (numeric-pad behaviour is unchanged). */
static int
pat_has_alnum(const UCHAR *pat)
{
	for(;*pat;pat++)
		if((*pat >= 'a' && *pat <= 'z') ||
		   (*pat >= 'A' && *pat <= 'Z') ||
		   (*pat >= '0' && *pat <= '9'))
			return 1;
	return 0;
}

/////////////////////////////////////////////////////////////////
//
//	Personal typo model v0 (design:
//	docs/typo-model-v0.md).
//
//	The approximate pass above rescues every word whose
//	reading differs from the typed one by a single character,
//	treating all substitutions as equally likely.  This model
//	scores the substitution itself: a rescue whose single
//	substitution is a plausible finger slip (a seeded
//	confusion pair - QWERTY-adjacent keys, vowel confusions)
//	is ordered ahead of an implausible one inside the
//	approximate/fallback ranking group.  Collection is
//	untouched (same scans, same candidates, no extra pass);
//	the tier is computed once per collected approximate
//	candidate and consulted only by the group-2 ordering.
//
//	Switch: default OFF on the merged line (fix118), lazily
//	read from the POBOX_TYPO_MODEL environment variable
//	("1" = on); pobox_set_typo_model() overrides it (the
//	Android side drives it from the settings switch, whose
//	default is also off).  When off, no tier is recorded
//	or consulted and behaviour is byte-identical to the
//	pre-v0 engine.
//
/////////////////////////////////////////////////////////////////

static int typo_flag = -1;

static int
typo_on(void)
{
	if(typo_flag < 0){
		const char *e = getenv("POBOX_TYPO_MODEL");
		typo_flag = (e != NULL && strcmp(e,"1") == 0) ? 1 : 0;
	}
	return typo_flag;
}

void
pobox_set_typo_model(POBOX_INT on)
{
	typo_flag = (on ? 1 : 0);
}

/////////////////////////////////////////////////////////////////
//
//	Typo model, research edition: seed v2, a
//	MEASURED seed (design:
//	docs/typo-model-v2.md).
//
//	v0's seed was hand-written: any vowel pair or
//	QWERTY-adjacent pair counted as a plausible slip,
//	symmetrically.  The seed is now the measured table
//	in typo_seed.h, generated by tools/gen_typo_seed.py
//	from the Aalto Typing37K confusion matrix (26,113
//	strict 1-for-1 substitutions): an ordered pair is
//	STRONG at a measured count >= 200, WEAK at >= 50,
//	for any vowel pair, or for a QWERTY-adjacent pair
//	measured at least once - and not plausible
//	otherwise.  Direction is kept (the data is
//	asymmetric: i is an attractor, u<->o is 5-7x weaker
//	than the paths through i), the measured holes of
//	the old table (s<->c, g<->d) are in, and the one
//	dead pair of the old seed, j->m (measured zero), is
//	out.  The old adjacency table survives only inside
//	the generator, as one inclusion rule.
//
//	Tier numbering inside the approximate/fallback
//	group (the candpen values; v1's learned tier stays
//	on top, the research edition's transposition tier
//	sits between the weak seed substitutions and the
//	implausible rest):
//
//	  0  learned-promoted (v1)
//	  1  strong seed-plausible; also prefix reach,
//	     non-rescue candidates of the group and
//	     non-ASCII queries (all as in v1)
//	  2  weak seed-plausible
//	  3  syllable-transposition rescue
//	  4  other rescues
//
/////////////////////////////////////////////////////////////////

#define TYPO_TIER_LEARNED	0
#define TYPO_TIER_STRONG	1
#define TYPO_TIER_WEAK		2
#define TYPO_TIER_TRANSPO	3
#define TYPO_TIER_OTHER		4

#include "typo_seed.h"

/* Measured grade of the ordered pair (typed -> intended):
 * 2 strong, 1 weak, 0 not plausible.  Letters only; the
 * digit rule in typo_tier is v0's, kept because the
 * measured matrix covers letters only. */
static int
typo_pair_grade(int typed, int intended)
{
	if(typed < 'a' || typed > 'z' ||
	   intended < 'a' || intended > 'z')
		return 0;
	return typo_seed_grade[typed - 'a'][intended - 'a'] - '0';
}

/* Substitution tier of an approximate-scan candidate (a
 * TYPO_TIER_* value).  query is the (canonical) typed
 * pattern, pat the entry's own pattern.  Non-ASCII
 * queries (kanji/kana patterns, matched on the word side)
 * are exempt: the confusion table is a romaji concept. */
static int
typo_tier(const UCHAR *query, const UCHAR *pat)
{
	int i, qlen, plen;
	const UCHAR *p;
	for(p=query;*p;p++) if(*p & 0x80) return TYPO_TIER_STRONG;
	qlen = strlen((const char*)query);
	plen = strlen((const char*)pat);
	/* The entry pattern extends the query: the mismatch the
	 * automaton spent is not a substituted typed character
	 * (prefix reach) - plausible by construction, graded
	 * with the strong tier as in v1. */
	if(plen >= qlen && strncmp((const char*)pat,(const char*)query,qlen) == 0)
		return TYPO_TIER_STRONG;
	for(i=0;i<qlen && i<plen;i++){
		if(query[i] != pat[i]) break;
	}
	if(i >= qlen || i >= plen) return TYPO_TIER_OTHER;	/* length slip */
	/* A single substitution at i, with the rest of the
	 * query a prefix of the rest of the pattern? */
	if(strncmp((const char*)pat + i + 1,(const char*)query + i + 1,
		   qlen - i - 1) != 0)
		return TYPO_TIER_OTHER;
	if(query[i] >= '0' && query[i] <= '9' &&
	   pat[i] >= '0' && pat[i] <= '9'){
		/* Digit row: horizontal neighbours only (v0's
		 * rule; no measured digit data exists). */
		return (pat[i] == query[i] - 1 || pat[i] == query[i] + 1)
			? TYPO_TIER_STRONG : TYPO_TIER_OTHER;
	}
	switch(typo_pair_grade(query[i],pat[i])){
	case 2: return TYPO_TIER_STRONG;
	case 1: return TYPO_TIER_WEAK;
	}
	return TYPO_TIER_OTHER;
}

/* Stable-sort the approximate segment [exact_end, ncands) by
 * tier, keeping scan order inside a tier.  Used on the
 * no-ranking path of search_impl; the ranking path applies
 * the same tier as the primary key of its group-2 sort (see
 * rank_candidates). */
static void
typo_reorder_tail(PoBoxSearchContext *ctx, int exact_end)
{
	int i, k;
	for(i=exact_end+1;i<ctx->ncands;i++){
		UCHAR *w = ctx->cands[i], *p = ctx->candspat[i];
		int pen = ctx->candpen[i];
		for(k=i-1;k>=exact_end;k--){
			if(ctx->candpen[k] <= pen) break;
			ctx->cands[k+1] = ctx->cands[k];
			ctx->candspat[k+1] = ctx->candspat[k];
			ctx->candpen[k+1] = ctx->candpen[k];
		}
		ctx->cands[k+1] = w;
		ctx->candspat[k+1] = p;
		ctx->candpen[k+1] = pen;
	}
}

/////////////////////////////////////////////////////////////////
//
//	Personal typo model v1: the LEARNED table
//	(BRANCH-ONLY; design: docs/typo-model-v1.md, Amazon
//	Quick consult 2026-12-03 with Anko's binding edits).
//
//	v0's confusion table is a fixed prior: it knows which
//	substitutions people in general make.  v1 learns
//	which substitutions THIS user makes.  The evidence is
//	a selection: when the user picks a candidate that
//	the approximate pass rescued and that was NOT already
//	leading its group (a selection of the group leader -
//	or of a pinned, learning-dictionary-promoted
//	candidate - says nothing: it was already on top),
//	the single substituted character pair (typed ->
//	intended) is extracted here in the engine, which
//	holds the true canonical query pattern and the
//	candidate's own pattern, and one event is recorded
//	for the pair.
//
//	Representation: position/context-independent ordered
//	char pairs, saturating count (cap 31), a count of
//	distinct epochs (an epoch is one IME input session,
//	bumped by the service through pobox_typo_epoch_bump),
//	and the last epoch seen.  A pair is PROMOTED when
//	count >= 3 across >= 2 distinct epochs; a promoted
//	pair's rescues form a learned tier ABOVE the v0 seed
//	tiers inside the approximate group (candpen 0;
//	seed-plausible becomes 1, other 2 - the renumbering
//	partitions identically to v0 while the table is
//	empty, so an empty table is byte-identical to v0).
//
//	Forgetting: lazy idle decay - on an event for a
//	pair, if more than 300 epochs passed since its last
//	event, its count is halved before the new event is
//	applied.  Deliberately NOT implemented in v1
//	(documented deviations from the consult): the undo
//	pending buffer (the threshold + multi-epoch gate is
//	the noise control instead) and active negative
//	evidence for shown-but-not-chosen pairs (idle decay
//	covers drift without suppressing real habits).
//
//	Persistence: a separate fixed-width file next to
//	the learning dictionary ("<learndic>.typo"; the
//	learning dictionary's own format is untouched),
//	magic/version tagged "PTL1"; a tag or size mismatch
//	discards the file's contents.  Hard cap 128 entries;
//	a new pair at the cap evicts the lowest-count, then
//	oldest, entry.  On-device only, like the learning
//	dictionary.  The host harness overrides the path
//	with POBOX_TYPO_TABLE and injects epochs with
//	POBOX_TYPO_EPOCH / pobox_typo_set_epoch().
//
//	Switch: the learned tier and the recording both
//	require the typo model itself (pobox_set_typo_model)
//	and this stage's own flag, default ON, lazily read
//	from POBOX_TYPO_LEARN ("0" = off);
//	pobox_set_typo_learn() overrides it.  With either
//	off, no event is recorded, no tier is consulted and
//	behaviour is v0 (or pre-v0) exactly.
//
/////////////////////////////////////////////////////////////////

#define TYPOLEARN_MAX 128
#define TYPOLEARN_COUNT_CAP 31
#define TYPOLEARN_PROMOTE_COUNT 3
#define TYPOLEARN_PROMOTE_EPOCHS 2
#define TYPOLEARN_DECAY_WINDOW 300

typedef struct {
	unsigned char typed;
	unsigned char intended;
	unsigned char count;		/* saturating, cap 31 */
	unsigned char epochs_seen;	/* distinct epochs, cap 255 */
	unsigned int last_epoch;
} TypoLearnEntry;

static TypoLearnEntry typolearn_table[TYPOLEARN_MAX];
static int typolearn_n = 0;
static int typolearn_loaded = 0;

static int typolearn_flag = -1;

static int
typolearn_on(void)
{
	if(typolearn_flag < 0){
		const char *e = getenv("POBOX_TYPO_LEARN");
		typolearn_flag = (e != NULL && strcmp(e,"0") == 0) ? 0 : 1;
	}
	return typolearn_flag;
}

void
pobox_set_typo_learn(POBOX_INT on)
{
	typolearn_flag = (on ? 1 : 0);
}

/* ---- epoch (IME input-session counter) ---- */

static int typolearn_epoch = -1;
/* 1 once the epoch was given from outside (environment
 * variable or pobox_typo_set_epoch: the host harness); the
 * table load then leaves it alone. */
static int typolearn_epoch_explicit = 0;

static unsigned int
typolearn_epoch_now(void)
{
	if(typolearn_epoch < 0){
		const char *e = getenv("POBOX_TYPO_EPOCH");
		if(e) typolearn_epoch_explicit = 1;
		typolearn_epoch = e ? atoi(e) : 0;
		if(typolearn_epoch < 0) typolearn_epoch = 0;
	}
	return (unsigned int)typolearn_epoch;
}

void
pobox_typo_epoch_bump(void)
{
	typolearn_epoch_now();
	typolearn_epoch++;
}

/* Host harness: set the epoch directly (fake sessions). */
void
pobox_typo_set_epoch(int epoch)
{
	typolearn_epoch = epoch < 0 ? 0 : epoch;
	typolearn_epoch_explicit = 1;
}

/* ---- persistence ---- */

static char typolearn_pathbuf[1024];

static const char *
typolearn_path(void)
{
	const char *e;
	if(typolearn_pathbuf[0]) return typolearn_pathbuf;
	e = getenv("POBOX_TYPO_TABLE");
	if(e != NULL && *e){
		strncpy(typolearn_pathbuf,e,sizeof(typolearn_pathbuf) - 1);
		typolearn_pathbuf[sizeof(typolearn_pathbuf) - 1] = '\0';
		return typolearn_pathbuf;
	}
	if(ndictionaries > 0 && dictionaries[0].poboxdict &&
	   dictionaries[0].poboxdict->name){
		snprintf(typolearn_pathbuf,sizeof(typolearn_pathbuf),
			 "%s.typo",dictionaries[0].poboxdict->name);
		return typolearn_pathbuf;
	}
	return NULL;	/* no writable dictionary: memory only */
}

static void
tl_put_u32le(unsigned char *p, unsigned int v)
{
	p[0] = (unsigned char)(v & 0xff);
	p[1] = (unsigned char)((v >> 8) & 0xff);
	p[2] = (unsigned char)((v >> 16) & 0xff);
	p[3] = (unsigned char)((v >> 24) & 0xff);
}

static unsigned int
tl_get_u32le(const unsigned char *p)
{
	return (unsigned int)p[0] | ((unsigned int)p[1] << 8) |
		((unsigned int)p[2] << 16) | ((unsigned int)p[3] << 24);
}

/* File layout: "PTL1" + u32le entry count, then per
 * entry 8 bytes: typed, intended, count, epochs_seen,
 * u32le last_epoch.  Any inconsistency (magic, count
 * over the cap, file size) discards the whole table:
 * the file is a cache of habits, never worth crashing
 * or misreading over. */
static void
typolearn_load(void)
{
	const char *path;
	FILE *f;
	unsigned char buf[8 + 8 * TYPOLEARN_MAX];
	long sz;
	unsigned int n, i;
	if(typolearn_loaded) return;
	typolearn_loaded = 1;
	typolearn_n = 0;
	if(!typolearn_on()) return;
	path = typolearn_path();
	if(path == NULL) return;
	f = fopen(path,"rb");
	if(f == NULL) return;
	fseek(f,0,SEEK_END);
	sz = ftell(f);
	fseek(f,0,SEEK_SET);
	if(sz < 8 || sz > (long)sizeof(buf) ||
	   fread(buf,1,(size_t)sz,f) != (size_t)sz){
		fclose(f);
		return;
	}
	fclose(f);
	if(memcmp(buf,"PTL1",4) != 0) return;
	n = tl_get_u32le(buf + 4);
	if(n > TYPOLEARN_MAX || sz != (long)(8 + 8 * n)) return;
	for(i=0;i<n;i++){
		const unsigned char *r = buf + 8 + 8 * i;
		TypoLearnEntry *e = &typolearn_table[typolearn_n];
		e->typed = r[0];
		e->intended = r[1];
		e->count = r[2] > TYPOLEARN_COUNT_CAP
			? TYPOLEARN_COUNT_CAP : r[2];
		e->epochs_seen = r[3];
		e->last_epoch = tl_get_u32le(r + 4);
		if(e->typed == e->intended || e->count == 0) continue;
		typolearn_n++;
	}
	/* Epoch numbers used to restart from 0 with every
	 * process, while the table keeps the epochs of earlier
	 * runs: after a restart "now" sat far below every stored
	 * last_epoch, so the idle decay never fired (it needs
	 * now > last_epoch + window) and a pair met again in the
	 * epoch of the same number did not count as a new epoch.
	 * Continue the count behind the newest stored epoch
	 * instead, keeping the bumps this process already made. */
	if(!typolearn_epoch_explicit){
		unsigned int newest = 0;
		int k;
		for(k=0;k<typolearn_n;k++)
			if(typolearn_table[k].last_epoch > newest)
				newest = typolearn_table[k].last_epoch;
		if(typolearn_n > 0 && newest < 0x3fffffffu)
			typolearn_epoch = (int)typolearn_epoch_now() + (int)newest + 1;
	}
}

static void
typolearn_save(void)
{
	const char *path;
	char tmpath[sizeof(typolearn_pathbuf) + 8];
	unsigned char buf[8 + 8 * TYPOLEARN_MAX];
	FILE *f;
	int i;
	path = typolearn_path();
	if(path == NULL) return;
	memcpy(buf,"PTL1",4);
	tl_put_u32le(buf + 4,(unsigned int)typolearn_n);
	for(i=0;i<typolearn_n;i++){
		unsigned char *r = buf + 8 + 8 * i;
		r[0] = typolearn_table[i].typed;
		r[1] = typolearn_table[i].intended;
		r[2] = typolearn_table[i].count;
		r[3] = typolearn_table[i].epochs_seen;
		tl_put_u32le(r + 4,typolearn_table[i].last_epoch);
	}
	snprintf(tmpath,sizeof(tmpath),"%s.tmp",path);
	f = fopen(tmpath,"wb");
	if(f == NULL) return;
	{
		size_t want = 8 + 8 * (size_t)typolearn_n;
		size_t got = fwrite(buf,1,want,f);
		/* A short write (disk full) must not replace the
		 * good table. */
		if(fclose(f) != 0 || got != want){
			unlink(tmpath);
			return;
		}
	}
	rename(tmpath,path);
}

/* ---- table core ---- */

static TypoLearnEntry *
typolearn_find(int typed, int intended)
{
	int i;
	for(i=0;i<typolearn_n;i++){
		if(typolearn_table[i].typed == typed &&
		   typolearn_table[i].intended == intended)
			return &typolearn_table[i];
	}
	return NULL;
}

static int
typolearn_promoted(int typed, int intended)
{
	TypoLearnEntry *e;
	if(typolearn_n == 0) return 0;
	e = typolearn_find(typed,intended);
	return e != NULL && e->count >= TYPOLEARN_PROMOTE_COUNT &&
		e->epochs_seen >= TYPOLEARN_PROMOTE_EPOCHS;
}

/* Evict the lowest-count entry; ties go to the oldest
 * (smallest last_epoch, then earliest in the table,
 * which is insertion order for the survivors). */
static void
typolearn_evict(void)
{
	int i, victim = 0;
	for(i=1;i<typolearn_n;i++){
		TypoLearnEntry *a = &typolearn_table[i];
		TypoLearnEntry *b = &typolearn_table[victim];
		if(a->count < b->count ||
		   (a->count == b->count && a->last_epoch < b->last_epoch))
			victim = i;
	}
	for(i=victim + 1;i<typolearn_n;i++)
		typolearn_table[i - 1] = typolearn_table[i];
	typolearn_n--;
}

/* Record one event for the pair (typed -> intended) in
 * the current epoch.  This is the recording entry point:
 * the selection hook extracts the pair and calls it,
 * and the host harness calls it directly to exercise
 * the table mechanics. */
void
pobox_typo_learn_note(int typed, int intended)
{
	TypoLearnEntry *e;
	unsigned int now;
	if(!typolearn_on()) return;
	if(typed == intended) return;
	if(typed < 1 || intended < 1 || typed > 255 || intended > 255)
		return;
	typolearn_load();
	now = typolearn_epoch_now();
	e = typolearn_find(typed,intended);
	if(e == NULL){
		if(typolearn_n >= TYPOLEARN_MAX) typolearn_evict();
		e = &typolearn_table[typolearn_n++];
		e->typed = (unsigned char)typed;
		e->intended = (unsigned char)intended;
		e->count = 0;
		e->epochs_seen = 0;
		e->last_epoch = now;
	}
	/* Lazy idle decay, on touch: halve before applying
	 * the new event.  (Epoch numbers restart with the
	 * process, so a stored last_epoch ahead of now is
	 * possible after a restart; that reads as "no time
	 * passed", never as a huge gap.) */
	if(e->count > 0 && now > e->last_epoch &&
	   now - e->last_epoch > TYPOLEARN_DECAY_WINDOW)
		e->count /= 2;
	if(e->epochs_seen == 0 || now != e->last_epoch){
		if(e->epochs_seen < 255) e->epochs_seen++;
	}
	e->last_epoch = now;
	if(e->count < TYPOLEARN_COUNT_CAP) e->count++;
	typolearn_save();
}

/* Inspection for the host harness / settings: 1 when
 * the pair is in the table, with its count and distinct
 * epoch count. */
int
pobox_typo_learn_lookup(int typed, int intended, int *count, int *epochs)
{
	TypoLearnEntry *e;
	if(!typolearn_on()) return 0;
	typolearn_load();
	e = typolearn_find(typed,intended);
	if(e == NULL) return 0;
	if(count) *count = e->count;
	if(epochs) *epochs = e->epochs_seen;
	return 1;
}

/* User-facing reset ("タイポ学習をリセット"): forget
 * every learned pair and delete the table file. */
void
pobox_typo_learn_reset(void)
{
	const char *path;
	typolearn_loaded = 1;
	typolearn_n = 0;
	path = typolearn_path();
	if(path != NULL) unlink(path);
}

/* Extract the single substitution between the query and
 * a candidate pattern, following typo_tier's
 * classification.  Returns 1 and sets *typed / *intended
 * when the pattern differs from the query by exactly
 * one substituted character (the rest of the query a
 * prefix of the rest of the pattern); 0 for prefix
 * reach, indels, multi-difference patterns and
 * non-ASCII queries. */
static int
typo_pair_extract(const UCHAR *query, const UCHAR *pat,
		  int *typed, int *intended)
{
	int i, qlen, plen;
	const UCHAR *p;
	for(p=query;*p;p++) if(*p & 0x80) return 0;
	qlen = strlen((const char*)query);
	plen = strlen((const char*)pat);
	if(plen >= qlen &&
	   strncmp((const char*)pat,(const char*)query,qlen) == 0)
		return 0;
	for(i=0;i<qlen && i<plen;i++){
		if(query[i] != pat[i]) break;
	}
	if(i >= qlen || i >= plen) return 0;
	if(strncmp((const char*)pat + i + 1,(const char*)query + i + 1,
		   qlen - i - 1) != 0)
		return 0;
	*typed = query[i];
	*intended = pat[i];
	return 1;
}

/* The v1 tier of an approximate-scan candidate:
 * TYPO_TIER_LEARNED for a rescue whose pair the learned
 * table promotes, else typo_tier's seed-v2 grade.
 * Callers give non-rescue candidates the strong tier
 * directly, so with an empty learned table the partition
 * - and therefore every ordering - is exactly the seed
 * model's (v0's, before the research edition). */
static int
typo_tier_v1(const UCHAR *query, const UCHAR *pat)
{
	int typed, intended;
	if(typolearn_on() &&
	   typo_pair_extract(query,pat,&typed,&intended)){
		typolearn_load();
		if(typolearn_promoted(typed,intended))
			return TYPO_TIER_LEARNED;
	}
	return typo_tier(query,pat);
}

/* The selection hook's evidence test (see the section
 * header): the selected candidate must sit strictly
 * inside the approximate group - past its leader - of
 * the final list, and carry a single extractable
 * substitution.  Pinned candidates (context / learned)
 * sit ahead of the group in the ranking path, so the
 * index test excludes them there; in the no-ranking
 * path the group starts at the exact segment's end,
 * ahead of which the context segment's candidates sit
 * as well. */
static int typed_pair_of(PoBoxSearchContext *ctx, const UCHAR *pat,
	int *typed, int *intended);

static void
typolearn_note_selection(PoBoxSearchContext *ctx, int selindex)
{
	int typed, intended;
	if(!typolearn_on()) return;
	if(ctx->approx_start < 0 || selindex <= ctx->approx_start)
		return;
	if(ctx->candspat[selindex] == NULL) return;
	/* The pair in the typed spelling first (the keys that
	 * were pressed: x -> z for "xikan" / jikan), then the
	 * canonical-spelling substitution. */
	if(!typed_pair_of(ctx,ctx->candspat[selindex],&typed,&intended) &&
	   !typo_pair_extract((const UCHAR*)ctx->querybuf,
			      ctx->candspat[selindex],&typed,&intended))
		return;
	pobox_typo_learn_note(typed,intended);
}

/////////////////////////////////////////////////////////////////
//
//	Context bias v0 (design:
//	docs/context-bias-v0.md).
//
//	The candidate order used to be context-free: the same
//	reading produced the same list in a work chat and in a
//	private chat.  The Kotlin side resolves a category for
//	the current input target (app package, time-band
//	fallback) and hands the engine a small boost set of
//	words typical for that category.  Candidates whose
//	surface word is in the set are lifted forward inside
//	their own ranking group - never across the pinned
//	block, a group boundary, or a typo-tier run, and never
//	past a group's leader (see bias_lift_range).  The
//	lift runs after the MAXCANDS truncation, so it only
//	permutes the visible list: the candidate set is
//	identical with the bias on and off, and collection,
//	the scans and the conversion path are untouched.
//
//	Switch: default ON, lazily read
//	from the POBOX_CONTEXT_BIAS environment variable
//	("0" = off), mirroring POBOX_RANKING;
//	pobox_set_context_bias() overrides it.  The boost
//	set is replaced wholesale by
//	pobox_set_context_boost(); on the host,
//	POBOX_CONTEXT_BOOST (comma-separated UTF-8 words)
//	seeds it when the setter has never been called -
//	that is how regtest exercises the bias.
//
/////////////////////////////////////////////////////////////////

static int bias_flag = -1;

static int
bias_on(void)
{
	if(bias_flag < 0){
		const char *e = getenv("POBOX_CONTEXT_BIAS");
		bias_flag = (e != NULL && strcmp(e,"0") == 0) ? 0 : 1;
	}
	return bias_flag;
}

void
pobox_set_context_bias(POBOX_INT on)
{
	bias_flag = (on ? 1 : 0);
}

/* Boost word set: exact surface-word membership in a
 * small open-addressing hash (FNV-1a). */
#define BIAS_SET_SIZE 512
#define BIAS_MAX_WORDS 256
static char *bias_words[BIAS_SET_SIZE];
static int bias_nwords = 0;
static int bias_set_by_api = 0;
static int bias_env_loaded = 0;

static unsigned int
bias_hash(const char *s)
{
	unsigned int h = 2166136261u;
	while(*s){
		h ^= (unsigned char)*s++;
		h *= 16777619u;
	}
	return h;
}

static void
bias_set_clear(void)
{
	int i;
	for(i=0;i<BIAS_SET_SIZE;i++){
		if(bias_words[i]){ free(bias_words[i]); bias_words[i] = NULL; }
	}
	bias_nwords = 0;
}

static void
bias_set_add(const char *w)
{
	unsigned int h;
	int i;
	if(bias_nwords >= BIAS_MAX_WORDS) return;
	h = bias_hash(w) & (BIAS_SET_SIZE - 1);
	for(i=0;i<BIAS_SET_SIZE;i++){
		int slot = (h + i) & (BIAS_SET_SIZE - 1);
		if(bias_words[slot] == NULL){
			bias_words[slot] = strdup(w);
			bias_nwords++;
			return;
		}
		if(strcmp(bias_words[slot],w) == 0) return;
	}
}

void
pobox_set_context_boost(const char *const *words, POBOX_INT nwords)
{
	int i;
	bias_set_by_api = 1;
	bias_set_clear();
	if(words == NULL) return;
	for(i=0;i<nwords;i++)
		if(words[i] && words[i][0]) bias_set_add(words[i]);
}

static void
bias_env_load(void)
{
	const char *e, *p;
	char tok[128];
	if(bias_env_loaded || bias_set_by_api) return;
	bias_env_loaded = 1;
	e = getenv("POBOX_CONTEXT_BOOST");
	if(e == NULL || *e == '\0') return;
	p = e;
	for(;;){
		const char *comma = strchr(p,',');
		size_t len = comma ? (size_t)(comma - p) : strlen(p);
		if(len > 0 && len < sizeof(tok)){
			memcpy(tok,p,len);
			tok[len] = '\0';
			bias_set_add(tok);
		}
		if(comma == NULL) break;
		p = comma + 1;
	}
}

static int
bias_is_boosted(const char *w)
{
	unsigned int h;
	int i;
	if(bias_nwords == 0) return 0;
	h = bias_hash(w) & (BIAS_SET_SIZE - 1);
	for(i=0;i<BIAS_SET_SIZE;i++){
		int slot = (h + i) & (BIAS_SET_SIZE - 1);
		if(bias_words[slot] == NULL) return 0;
		if(strcmp(bias_words[slot],w) == 0) return 1;
	}
	return 0;
}

static int
bias_active(void)
{
	if(!bias_on()) return 0;
	bias_env_load();
	return bias_nwords > 0;
}

/* Stably lift the boosted candidates of [lo,hi) ahead of
 * the non-boosted ones, keeping the relative order inside
 * each class.  The range leader keeps its slot unless it
 * is itself boosted (then it is the first boosted
 * candidate anyway), so bias can never take a group's
 * head from a non-boosted leader.  cands, candspat and
 * candpen move together. */
static void
bias_lift_range(PoBoxSearchContext *ctx, int lo, int hi)
{
	UCHAR *cands[POBOX_COLLECT_MAX];
	UCHAR *pats[POBOX_COLLECT_MAX];
	int pens[POBOX_COLLECT_MAX];
	int i, out = 0, start;
	if(hi - lo < 2) return;
	start = bias_is_boosted((const char*)ctx->cands[lo]) ? lo : lo + 1;
	for(i=start;i<hi;i++)
		if(bias_is_boosted((const char*)ctx->cands[i])){
			cands[out] = ctx->cands[i];
			pats[out] = ctx->candspat[i];
			pens[out] = ctx->candpen[i];
			out++;
		}
	for(i=start;i<hi;i++)
		if(!bias_is_boosted((const char*)ctx->cands[i])){
			cands[out] = ctx->cands[i];
			pats[out] = ctx->candspat[i];
			pens[out] = ctx->candpen[i];
			out++;
		}
	for(i=0;i<out;i++){
		ctx->cands[start+i] = cands[i];
		ctx->candspat[start+i] = pats[i];
		ctx->candpen[start+i] = pens[i];
	}
}

/* Lift inside the approximate segment [lo,hi) one
 * typo-tier run at a time, so the tier order is preserved
 * exactly. */
static void
bias_lift_tiered(PoBoxSearchContext *ctx, int lo, int hi)
{
	int s = lo;
	while(s < hi){
		int t = s + 1;
		while(t < hi && ctx->candpen[t] == ctx->candpen[s]) t++;
		bias_lift_range(ctx,s,t);
		s = t;
	}
}

/* The no-ranking path has no pin partition, but the
 * context segment's candidates (ctxpin) still keep their
 * exact positions: lift only inside maximal runs of
 * unpinned positions - in the exact segment directly,
 * and in the approximate segment inside each tier run. */
static void
bias_lift_fallback(PoBoxSearchContext *ctx, const int *pinned, int exact_end)
{
	int n = ctx->ncands;
	int ee = exact_end < n ? exact_end : n;
	int s = 0;
	while(s < ee){
		int t;
		if(pinned[s]){ s++; continue; }
		t = s + 1;
		while(t < ee && !pinned[t]) t++;
		bias_lift_range(ctx,s,t);
		s = t;
	}
	s = ee;
	while(s < n){
		int t = s + 1, u;
		while(t < n && ctx->candpen[t] == ctx->candpen[s]) t++;
		u = s;
		while(u < t){
			int v;
			if(pinned[u]){ u++; continue; }
			v = u + 1;
			while(v < t && !pinned[v]) v++;
			bias_lift_range(ctx,u,v);
			u = v;
		}
		s = t;
	}
}

/* Turn the hiragana of an EUC-JP string into katakana, in place
 * (lead byte A4 -> A5).  This used to be an inline loop stepping
 * two bytes at a time over the whole string - but the string
 * also holds single ASCII bytes (the still-unconverted tail of a
 * reading: "ka" + "k"), after which the loop was out of step, ran
 * past the terminator and went on reading, and patching,
 * whatever followed the string in memory. */
static void
euc_hira_to_kata(UCHAR *s)
{
	while(*s){
		if(*s < 0x80){ s++; continue; }
		if(s[1] == '\0') break;
		if(*s == 0xa4) *s = 0xa5;
		s += 2;
	}
}

static int
addcand_ctx(PoBoxSearchContext *ctx, DicEntry *de)
{
	int i;
	for(i=0;i< ctx->ncands;i++){
		if(strcmp(ctx->cands[i],de->word)==0)
		return 0;
	}
	if(ctx->ncands >= POBOX_COLLECT_MAX) return -1;	/* the original wrote past the array here */
	ctx->cands[ctx->ncands] = strdup(de->word);
	ctx->candspat[ctx->ncands] = strdup(de->pat);
	/* Typo model: candidates collected while the mismatch-1
	 * segment runs carry their substitution tier (the
	 * TYPO_TIER_* numbering of the typo section);
	 * candidates collected while the transposition
	 * variant pass runs carry the transposition tier;
	 * everything else takes the strong tier when the
	 * model is on - it is not a rescue - and 0 when the
	 * model is off, when the tier is never consulted. */
	if(typo_on() && ctx->collect_fixed > 0)
		ctx->candpen[ctx->ncands] = ctx->collect_fixed - 1;
	else if(typo_on() && ctx->collect_transpo)
		ctx->candpen[ctx->ncands] = TYPO_TIER_TRANSPO;
	else if(typo_on() && ctx->collect_approx && ctx->querypat)
		ctx->candpen[ctx->ncands] =
			typo_tier_v1(ctx->querypat,(const UCHAR*)de->pat);
	else
		ctx->candpen[ctx->ncands] = typo_on() ? TYPO_TIER_STRONG : 0;
	ctx->ncands++;
	return (ctx->ncands >= POBOX_COLLECT_MAX ? -1 : 0);
}

/* Drop every candidate from index n on, freeing its strings.
 * Used to cut a collected list back to MAXCANDS once ranking
 * (or plain truncation, when ranking is off) is done. */
static void
cand_truncate(PoBoxSearchContext *ctx, int n)
{
	int i;
	if(ctx->ncands <= n) return;
	for(i=n;i<ctx->ncands;i++){
#ifndef USEGC
		free(ctx->cands[i]);
		free(ctx->candspat[i]);
#endif
		ctx->cands[i] = NULL;
		ctx->candspat[i] = NULL;
	}
	ctx->ncands = n;
}

static int
consonant(int c)
{
//	char *consonants = "bcdfghjklmnpqrstvwxyzBCDFGHJKLMNPQRSTVWXYZ";
	char *consonants = "bcdfghjklmpqrstvwxyz";
	char *s;
	for(s=consonants;*s;s++){
		if(*s == c) return 1;
	}
	return 0;
}

//
// $BC18l8!:w(B
//
/////////////////////////////////////////////////////////////////
//
//	Dictionary scan.
//
//	A ScanJob is one pass over a dictionary with one fixed
//	asearch pattern; matches are fed to addcand_ctx() in entry
//	order until MAXCANDS.  (The parallel fan-out was removed:
//	dead code, no callers.)
//
/////////////////////////////////////////////////////////////////

#define SEG_WORD	0	// entries without context, match on pat (or word)
#define SEG_CONTEXT	1	// entries with context + context suffix match
#define SEG_ALL		2	// all entries, match on pat only
#define SEG_OKURIGANA	3	// okurigana predicate (no asearch)

typedef struct {
	Dict *dict;
	int segkind;
	AsearchState astate;
	int kanjipat;
	const UCHAR *context;
	int clen;
	UCHAR *pat;		// query pattern (SEG_OKURIGANA only)
} ScanJob;

/* Whether a UTF-8 surface starts with kana or kanji - the
 * only shapes a real okurigana stem word takes.  A lead-byte
 * range is not enough: U+3012 (postal mark) and the CJK
 * punctuation block share the 0xE3 lead byte with kana, so
 * the first codepoint itself is checked against the ranges. */
static int
word_starts_kana_kanji(const UCHAR *w)
{
	unsigned int cp;
	if((w[0] & 0xE0) == 0xC0)
		cp = ((w[0] & 0x1F) << 6) | (w[1] & 0x3F);
	else if((w[0] & 0xF0) == 0xE0)
		cp = ((w[0] & 0x0F) << 12) | ((w[1] & 0x3F) << 6) |
			(w[2] & 0x3F);
	else
		return 0;
	return (cp >= 0x3041 && cp <= 0x309F) ||	/* hiragana */
		(cp >= 0x30A0 && cp <= 0x30FF) ||	/* katakana, choon */
		(cp >= 0x3400 && cp <= 0x4DBF) ||	/* kanji ext A */
		(cp >= 0x4E00 && cp <= 0x9FFF) ||	/* kanji */
		cp == 0x3005 ||				/* iteration mark */
		cp == 0x3006;				/* shime */
}

static int
okurigana_matches(UCHAR *pat, DicEntry *e, int kanjipat)
{
	UCHAR *s = e->pat;
	int len = strlen(s);
	/* A one-letter reading is never a stem: the dictionary's
	 * single-consonant entries are shape symbols (t -> the
	 * T-junction box chars and the postal mark), and letting
	 * them compose flooded the candidate list with
	 * symbol + whole-reading composites (torinaoshi).  The
	 * surface check keeps two-letter symbol readings and
	 * Latin-initial entries out the same way. */
	if(len < 2) return 0;
	return strncmp(pat,s,len)==0 &&
		consonant(s[len-1]) &&
		(!kanjipat) &&
		word_starts_kana_kanji(e->word);
}

static int
entry_matches(ScanJob *job, DicEntry *e)
{
	switch(job->segkind){
	case SEG_CONTEXT: {
		int plen;
		if(e->context == NULL) return 0;
		plen = strlen(e->context);
		if(plen > job->clen) return 0;
		if(strcmp(job->context + job->clen - plen, e->context) != 0) return 0;
		return asearch_match_st(&job->astate,
			job->kanjipat ? e->word : e->pat);
	}
	case SEG_ALL:
		return asearch_match_st(&job->astate, e->pat);
	case SEG_OKURIGANA:
		return okurigana_matches(job->pat, e, job->kanjipat);
	default:	// SEG_WORD
		if(e->context) return 0;
		return asearch_match_st(&job->astate,
			job->kanjipat ? e->word : e->pat);
	}
}


/////////////////////////////////////////////////////////////////
//
//	Scan acceleration (performance).
//
//	A search is a handful of passes over every entry of every
//	dictionary; nearly all entries fail on their first one or
//	two characters, yet each of them used to cost a call into
//	the matcher and a visit to its strings.  Two small side
//	tables per dictionary remove most of that work without
//	changing which entries match or their order:
//
//	head[]     the first two bytes of every entry's pattern, in
//	           one compact array.  Before a pass, the matcher's
//	           automaton is run over every possible pair of
//	           leading bytes; an entry whose pair leaves the
//	           automaton with no live state cannot match however
//	           its pattern continues, and is skipped from this
//	           array alone.  Entries that survive go through
//	           the unchanged entry_matches().
//	ctxlist[]  the numbers of the entries that carry a context,
//	           so the context pass visits those instead of every
//	           entry (the bundled dictionary has ~100 of them
//	           among ~235,000).
//
//	Both are rebuilt lazily whenever the dictionary's generation
//	has moved (learning, deletion); if they cannot be built the
//	passes run the original loops.
//
/////////////////////////////////////////////////////////////////

/////////////////////////////////////////////////////////////////
//
//	Duplicate marking and leading-pair index (performance,
//	read-only dictionaries).
//
//	Normalization folds spelling variants together, so many
//	entries of the bundled dictionary become exact (pattern,
//	word, context) duplicates of an earlier entry (~67,000 of
//	~291,000).  A later duplicate can never add a candidate:
//	the earlier one is visited first and addcand_ctx() dedups
//	by word.  The scans skip them; entry[] itself is left
//	untouched (pbconv.c indexes it by number).
//
//	pairent[] lists the remaining entries grouped by the first
//	two bytes of their pattern, ascending inside each group.
//	A scan then visits only the groups the head filter keeps
//	alive, merged back into entry order, instead of walking
//	the whole dictionary.
//
/////////////////////////////////////////////////////////////////

static unsigned int
dedup_hash(const DicEntry *e)
{
	unsigned int h = 2166136261u;
	const unsigned char *p;
	for(p=(const unsigned char*)e->pat;*p;p++){ h ^= *p; h *= 16777619u; }
	h ^= 0xff; h *= 16777619u;
	for(p=(const unsigned char*)e->word;*p;p++){ h ^= *p; h *= 16777619u; }
	if(e->context){
		h ^= 0xfe; h *= 16777619u;
		for(p=(const unsigned char*)e->context;*p;p++){ h ^= *p; h *= 16777619u; }
	}
	return h;
}

static int
dedup_same(const DicEntry *a, const DicEntry *b)
{
	if(strcmp(a->pat,b->pat) || strcmp(a->word,b->word)) return 0;
	if((a->context == NULL) != (b->context == NULL)) return 0;
	return a->context == NULL || strcmp(a->context,b->context) == 0;
}

static void
dict_pairs_free(Dict *dict)
{
	free(dict->dup); dict->dup = NULL;
	free(dict->pairkey); dict->pairkey = NULL;
	free(dict->pairbeg); dict->pairbeg = NULL;
	free(dict->pairent); dict->pairent = NULL;
	dict->npairs = 0;
}

static void
dict_pairs_build(Dict *dict)
{
	int n = dict->nentries, i, np = 0, k;
	unsigned int nb, mask;
	int *bucket = NULL, *count = NULL, *slot = NULL;
	dict_pairs_free(dict);
	if(n <= 0) return;
	dict->dup = (UCHAR*)calloc(n,1);
	for(nb=1024; nb < (unsigned int)n * 2; nb <<= 1);
	mask = nb - 1;
	bucket = (int*)malloc(sizeof(int) * nb);
	count = (int*)calloc(65536,sizeof(int));
	if(dict->dup == NULL || bucket == NULL || count == NULL) goto fail;
	for(i=0;i<(int)nb;i++) bucket[i] = -1;
	for(i=0;i<n;i++){
		DicEntry *e = &(dict->entry[i]);
		unsigned int h;
		if(e->pat == NULL || e->word == NULL) continue;
		h = dedup_hash(e) & mask;
		while(bucket[h] >= 0){
			if(dedup_same(&(dict->entry[bucket[h]]),e)){
				dict->dup[i] = 1;
				break;
			}
			h = (h + 1) & mask;
		}
		if(!dict->dup[i]) bucket[h] = i;
	}
	free(bucket); bucket = NULL;
	for(i=0;i<n;i++){
		if(dict->dup[i]) continue;
		count[(dict->head[2*i] << 8) | dict->head[2*i+1]]++;
	}
	for(k=0;k<65536;k++) if(count[k]) np++;
	dict->pairkey = (unsigned short*)malloc(sizeof(unsigned short) * (np ? np : 1));
	dict->pairbeg = (int*)malloc(sizeof(int) * (np + 1));
	slot = (int*)malloc(sizeof(int) * 65536);
	if(dict->pairkey == NULL || dict->pairbeg == NULL || slot == NULL) goto fail;
	{
		int off = 0, j = 0;
		for(k=0;k<65536;k++){
			if(!count[k]){ slot[k] = -1; continue; }
			dict->pairkey[j] = (unsigned short)k;
			dict->pairbeg[j] = off;
			slot[k] = off;
			off += count[k];
			j++;
		}
		dict->pairbeg[np] = off;
		dict->pairent = (int*)malloc(sizeof(int) * (off ? off : 1));
		if(dict->pairent == NULL) goto fail;
	}
	for(i=0;i<n;i++){
		if(dict->dup[i]) continue;
		dict->pairent[slot[(dict->head[2*i] << 8) | dict->head[2*i+1]]++] = i;
	}
	dict->npairs = np;
	free(slot); free(count);
	return;
fail:
	free(bucket); free(count); free(slot);
	dict_pairs_free(dict);
}

static void
dict_head_refresh(Dict *dict)
{
	int i, n = dict->nentries, nctx = 0;
	if(dict->head_valid && dict->head_generation == dict->generation)
		return;
	dict->head_valid = 0;
	if(n <= 0) return;
	if(n > dict->headcap){
		/* Some room to grow: the learning dictionary gains
		 * an entry or two per commit. */
		int cap = (dict->arena ? n : n + 1024);
		UCHAR *h = (UCHAR*)realloc(dict->head, 2 * (size_t)cap);
		if(h == NULL) return;
		dict->head = h;
		dict->headcap = cap;
	}
	for(i=0;i<n;i++){
		const UCHAR *p = (const UCHAR*)dict->entry[i].pat;
		dict->head[2*i] = (p ? p[0] : 0);
		dict->head[2*i+1] = (p && p[0] ? p[1] : 0);
		if(dict->entry[i].context) nctx++;
	}
	if(nctx > dict->ctxcap){
		int cap = (dict->arena ? nctx : nctx + 1024);
		int *c = (int*)realloc(dict->ctxlist, sizeof(int) * (size_t)cap);
		if(c == NULL) return;
		dict->ctxlist = c;
		dict->ctxcap = cap;
	}
	dict->nctx = 0;
	for(i=0;i<n && nctx > 0;i++){
		if(dict->entry[i].context) dict->ctxlist[dict->nctx++] = i;
	}
	dict->head_generation = dict->generation;
	dict->head_valid = 1;
	if(dict->arena) dict_pairs_build(dict);
}

// Byte classes of one asearch pattern: bytes with the same
// shiftpat mask behave identically, so the leading-pair test
// only needs one automaton run per pair of classes.
#define MAXHEADCLS 96

typedef struct {
	int usable;
	int ncls;
	UCHAR cls[ASEARCH_MAXCHAR];
	UCHAR alive1[MAXHEADCLS];		// live after one byte
	UCHAR alive2[MAXHEADCLS * MAXHEADCLS];	// live after two bytes
} HeadFilter;

// One step of the automaton of asearch_match_st() - the same
// recurrences, all rows.
static void
head_step(AsearchBits *r, AsearchBits mask, AsearchBits e)
{
	AsearchBits i0 = r[0], i1 = r[1], i2 = r[2], i3 = r[3];
	i3 = (i3 & e) | ((i3 & mask) >> 1) | (i2 >> 1) | i2;
	i2 = (i2 & e) | ((i2 & mask) >> 1) | (i1 >> 1) | i1;
	i1 = (i1 & e) | ((i1 & mask) >> 1) | (i0 >> 1) | i0;
	i0 = (i0 & e) | ((i0 & mask) >> 1);
	i1 |= (i0 >> 1);
	i2 |= (i1 >> 1);
	i3 |= (i2 >> 1);
	r[0] = i0; r[1] = i1; r[2] = i2; r[3] = i3;
}

// Rows 0..m are all a search for m mismatches ever reads, and
// once they are all zero they stay zero: no match is possible.
static int
head_live(const AsearchBits *r, int m)
{
	AsearchBits x = r[0];
	if(m >= 1) x |= r[1];
	if(m >= 2) x |= r[2];
	if(m >= 3) x |= r[3];
	return x != 0;
}

static void
head_filter_make(HeadFilter *hf, AsearchState *st)
{
	AsearchBits clsmask[MAXHEADCLS];
	int c, a, b, m = st->mismatch;
	hf->usable = 0;
	hf->ncls = 0;
	if(m < 0 || m > 3) return;
	for(c=0;c<ASEARCH_MAXCHAR;c++){
		for(a=0;a<hf->ncls;a++){
			if(clsmask[a] == st->shiftpat[c]) break;
		}
		if(a == hf->ncls){
			if(hf->ncls >= MAXHEADCLS) return;	// too many: no filter
			clsmask[hf->ncls++] = st->shiftpat[c];
		}
		hf->cls[c] = (UCHAR)a;
	}
	for(a=0;a<hf->ncls;a++){
		AsearchBits r1[4];
		r1[0] = (AsearchBits)1 << 63; r1[1] = r1[2] = r1[3] = 0;
		head_step(r1,clsmask[a],st->epsilon);
		hf->alive1[a] = (UCHAR)head_live(r1,m);
		for(b=0;b<hf->ncls;b++){
			AsearchBits r2[4];
			r2[0] = r1[0]; r2[1] = r1[1]; r2[2] = r1[2]; r2[3] = r1[3];
			head_step(r2,clsmask[b],st->epsilon);
			hf->alive2[a * hf->ncls + b] = (UCHAR)head_live(r2,m);
		}
	}
	hf->usable = 1;
}

// perf: visit only the leading-pair groups the head filter
// keeps alive, merged back into entry order with a small
// min-heap (each group is ascending).  The entries visited,
// and their order, are exactly those the linear head[] loop
// would pass to entry_matches(), minus exact duplicates.
// Returns 0 (caller scans linearly) when most of the
// dictionary is alive anyway or memory is short.
typedef struct { int ent; int pos; int end; } PairCur;

static void
pairheap_down(PairCur *hp, int n, int i)
{
	for(;;){
		int l = 2*i + 1, m = i;
		PairCur t;
		if(l < n && hp[l].ent < hp[m].ent) m = l;
		if(l + 1 < n && hp[l+1].ent < hp[m].ent) m = l + 1;
		if(m == i) return;
		t = hp[i]; hp[i] = hp[m]; hp[m] = t;
		i = m;
	}
}

static int
scan_pairs(PoBoxSearchContext *ctx, Dict *dict, ScanJob *job,
	int segkind, HeadFilter *hf)
{
	int j, nh = 0, total = 0;
	PairCur *hp;
	hp = (PairCur*)malloc(sizeof(PairCur) * (dict->npairs ? dict->npairs : 1));
	if(hp == NULL) return 0;
	for(j=0;j<dict->npairs;j++){
		int h0 = dict->pairkey[j] >> 8, h1 = dict->pairkey[j] & 0xff;
		if(h0 != 0){
			if(h1 != 0){
				if(!hf->alive2[hf->cls[h0] * hf->ncls + hf->cls[h1]]) continue;
			}
			else if(!hf->alive1[hf->cls[h0]]) continue;
		}
		hp[nh].pos = dict->pairbeg[j];
		hp[nh].end = dict->pairbeg[j+1];
		hp[nh].ent = dict->pairent[hp[nh].pos];
		total += hp[nh].end - hp[nh].pos;
		nh++;
	}
	if(total > dict->nentries / 2){
		free(hp);
		return 0;
	}
	for(j=nh/2-1;j>=0;j--) pairheap_down(hp,nh,j);
	while(nh > 0){
		int i = hp[0].ent;
		if(segkind != SEG_ALL && ctx->ncands >= POBOX_COLLECT_MAX) break;
		if(entry_matches(job,&(dict->entry[i])))
			addcand_ctx(ctx,&(dict->entry[i]));
		if(++hp[0].pos < hp[0].end){
			hp[0].ent = dict->pairent[hp[0].pos];
		}
		else {
			hp[0] = hp[--nh];
		}
		pairheap_down(hp,nh,0);
	}
	free(hp);
	return 1;
}

// The sequential scan of one segment.  The candidate list it
// produces is exactly that of the plain loop at its end: the
// side tables only skip entries entry_matches() would reject.
static void
scan_sequential(PoBoxSearchContext *ctx, Dict *dict, ScanJob *job,
	int segkind, int kanjipat)
{
	int i, k;
	HeadFilter hf;

	dict_head_refresh(dict);
	if(dict->head_valid && segkind == SEG_CONTEXT){
		for(k=0;k< dict->nctx;k++){
			if(ctx->ncands >= POBOX_COLLECT_MAX) break;
			i = dict->ctxlist[k];
			if(dict->dup && dict->dup[i]) continue;
			if(entry_matches(job,&(dict->entry[i])))
				addcand_ctx(ctx,&(dict->entry[i]));
		}
		return;
	}
	// The leading-byte test is about the entry's pattern: it
	// applies when the pass matches on the pattern (SEG_ALL
	// always does; SEG_WORD unless the query is a kanji one,
	// which matches on the word instead).
	if(dict->head_valid && (segkind == SEG_ALL ||
	   (segkind == SEG_WORD && !kanjipat))){
		head_filter_make(&hf,&job->astate);
		if(hf.usable && dict->pairent != NULL &&
		   scan_pairs(ctx,dict,job,segkind,&hf))
			return;
		if(hf.usable){
			const UCHAR *h = dict->head;
			const UCHAR *dup = dict->dup;
			int n = dict->nentries, ncls = hf.ncls;
			for(i=0;i<n;i++,h+=2){
				if(segkind != SEG_ALL && ctx->ncands >= POBOX_COLLECT_MAX) break;
				if(dup && dup[i]) continue;
				if(h[0] != 0){
					if(h[1] != 0){
						if(!hf.alive2[hf.cls[h[0]] * ncls + hf.cls[h[1]]])
							continue;
					}
					else if(!hf.alive1[hf.cls[h[0]]]) continue;
				}
				if(entry_matches(job,&(dict->entry[i])))
					addcand_ctx(ctx,&(dict->entry[i]));
			}
			return;
		}
	}
	for(i=0;i< dict->nentries;i++){
		if(segkind != SEG_ALL && ctx->ncands >= POBOX_COLLECT_MAX) break;
		if(entry_matches(job,&(dict->entry[i])))
			addcand_ctx(ctx,&(dict->entry[i]));
	}
}

// Run one asearch scan segment over dict: the sequential scan,
// which stops as soon as MAXCANDS candidates are collected.
static void
scan_segment(PoBoxSearchContext *ctx, Dict *dict, UCHAR *searchpat,
	int mismatch, int segkind, int kanjipat)
{
	ScanJob job;
	asearch_makepat_st(&ctx->asearch,searchpat,mismatch);
	job.dict = dict; job.segkind = segkind; job.astate = ctx->asearch;
	job.kanjipat = kanjipat;
	job.context = ctx->context; job.clen = strlen(ctx->context);
	job.pat = NULL;
	scan_sequential(ctx,dict,&job,segkind,kanjipat);
}

static void
okurigana_add(PoBoxSearchContext *ctx, Dict *dict, int idx, UCHAR *pat, UCHAR *kana)
{
	DicEntry *e = &(dict->entry[idx]);
	UCHAR wordbuf[MAXWORDLEN];
	UCHAR kana_utf8[3 * MAXWORDLEN];
	DicEntry de;
	if(strlen(e->word) >= sizeof(wordbuf))
		return;
	strcpy(wordbuf,e->word);
	Roma2Kana(pat + strlen(e->pat) - 1, kana, rktable);
	/* The dictionary word is UTF-8 (bundled dictionary format)
	 * while Roma2Kana emits EUC-JP: convert the tail so the
	 * composite candidate is a single UTF-8 string. */
	pobox_euc_to_utf8(kana, kana_utf8, sizeof(kana_utf8));
	if(strlen(wordbuf) + strlen(kana_utf8) >= sizeof(wordbuf))
		return;
	strcat(wordbuf,kana_utf8);
	de.word = wordbuf;
	de.pat = pat;
	de.context = NULL;
	addcand_ctx(ctx,&de);
}

/////////////////////////////////////////////////////////////////
//
//	Typo model, research edition: syllable-
//	transposition fallback (design:
//	docs/typo-model-v2.md).
//
//	Baba & Suzuki (ACL 2012, keystroke-logged Japanese
//	and English spelling correction) found that the
//	dominant romaji error class is not the single-
//	character substitution the mismatch-1 pass rescues
//	but the transposition of whole syllables (kotoro
//	for tokoro): typists handle CV kana as a unit, so
//	whole morae swap.  When the normal search comes up
//	nearly empty, this pass splits the query into
//	morae, swaps each adjacent pair in turn and
//	searches each variant exactly; the rescued
//	candidates join the approximate/fallback group at
//	the transposition tier, below the seed
//	substitutions and above the implausible rest.
//
//	The splitter mirrors norm_roma_to_kana's consumption
//	exactly (the same rktable, longest match, the same
//	hand-written n rules and doubled-consonant sokuon),
//	so the boundaries are the morae the engine itself
//	reads.  Any position that fails to parse aborts the
//	pass: an ambiguous split yields no variants rather
//	than wrong ones.  Small-kana x/l forms and long
//	vowels need no special cases here: the table gives
//	x/l morae their own entries, and a long vowel is
//	simply a vowel mora following another mora (kou =
//	ko + u), which is also how the parser reads it.
//
//	Switch: default ON (with the typo model itself),
//	lazily read from the POBOX_TYPO_TRANSPO environment
//	variable ("0" = off); pobox_set_typo_transpo()
//	overrides it.
//
//	v2.1 (the kotoro extension; design:
//	docs/typo-model-v2.md): the pass fires under TWO
//	triggers, decided by the caller in search_impl:
//	(a) the normal search collected fewer than
//	TYPO_TRANSPO_TRIGGER candidates (the v2 long-tail
//	rescue), or (b) the approximate/fallback group
//	alone collected >= MAXCANDS candidates - it
//	saturated the visible window, so without the pass
//	a transposition target never even enters the
//	pool (kotoro: 71 collected, 67 of them implausible
//	substitutions, ところ nowhere).  Under (b) the
//	rescues take the window slots of the implausible
//	tail: the finalization sorts the group by tier
//	before truncating to MAXCANDS, so tier-3 rescues
//	sit ahead of every tier-4 entry they displace.
//	When the collection pool itself is full
//	(POBOX_COLLECT_MAX), the scan loops stop at the
//	cap and cannot collect the rescues at all; the
//	pass then collects into a scratch context and
//	merges, evicting exactly one implausible-tail
//	candidate per NEW rescue (transpo_evict_one), so
//	a saturated search whose variants rescue nothing
//	stays byte-identical.  When neither trigger
//	holds, the pass is a no-op and the common path
//	costs two integer comparisons.
//
/////////////////////////////////////////////////////////////////

/* Trigger (a): run the variant pass when the normal
 * search collected fewer than this many candidates.
 * Trigger (b) needs no constant: the approximate group
 * saturated the window when it alone collected
 * MAXCANDS or more (see search_impl). */
#define TYPO_TRANSPO_TRIGGER	10
/* At most this many swapped variants per search. */
#define TYPO_TRANSPO_MAXVAR	8
/* At most this many morae in a splittable query. */
#define TYPO_TRANSPO_MAXMORA	32
/* Entries in rktable (romakana_he.c); mirrors NORM_RKN
 * in the normalization section below. */
#define TYPO_RKN		240

/* The normalizer's first-byte index of rktable (defined in
 * the normalization section below). */
static short norm_rk_row[TYPO_RKN];
static short norm_rk_first[257];
static unsigned char norm_rk_len[TYPO_RKN];
static void norm_rk_index(void);

static int transpo_flag = -1;

static int
transpo_on(void)
{
	if(transpo_flag < 0){
		const char *e = getenv("POBOX_TYPO_TRANSPO");
		transpo_flag = (e != NULL && strcmp(e,"0") == 0) ? 0 : 1;
	}
	return transpo_flag;
}

void
pobox_set_typo_transpo(POBOX_INT on)
{
	transpo_flag = (on ? 1 : 0);
}

static int
transpo_is_vowel(int c)
{
	return c == 'a' || c == 'i' || c == 'u' || c == 'e' || c == 'o';
}

/* Split in[0..inlen) into morae, recording each mora's
 * start offset in bounds[] (bounds[n] = inlen on
 * success).  Returns the mora count, or -1 when any
 * position fails to parse.  Only the consumed lengths
 * matter; the consumption rules mirror
 * norm_roma_to_kana's, including its n rules:
 *   "n'"        -> one mora (n), both bytes
 *   "nn" + vowel/y -> one mora (n), ONE byte; the
 *                  second n starts a na-row mora
 *   "nn" other  -> one mora (n), both bytes
 *   "n" at end or before a consonant -> one mora
 *   "n" + vowel/y -> table (na/ni/nya/...)
 *   otherwise the longest rktable match, else a doubled
 *   consonant is one sokuon mora (one byte). */
static int
typo_split_morae(const UCHAR *in, int inlen, int *bounds, int maxmorae)
{
	int i = 0, n = 0;
	while(i < inlen){
		int c = in[i], c1 = (i + 1 < inlen ? in[i+1] : 0);
		int adv = 0;
		if(n >= maxmorae) return -1;
		bounds[n] = i;
		if(c == 'n'){
			if(c1 == '\'')
				adv = 2;
			else if(c1 == 'n'){
				int c2 = (i + 2 < inlen ? in[i+2] : 0);
				adv = (transpo_is_vowel(c2) || c2 == 'y') ? 1 : 2;
			}
			else if(c1 == 0 ||
				(!transpo_is_vowel(c1) && c1 != 'y'))
				adv = 1;
			/* else: na-row, the table below decides */
		}
		if(adv == 0){
			int k, j, bestlen = 0;
			/* perf: only the rows starting with c (the
			 * normalizer's own index). */
			norm_rk_index();
			for(j=norm_rk_first[c & 0xff];j<norm_rk_first[(c & 0xff)+1];j++){
				int L;
				k = norm_rk_row[j];
				L = norm_rk_len[k];
				if(L > bestlen && L <= inlen - i &&
				   memcmp((char*)in + i,(char*)rktable[k].roma,L) == 0)
					bestlen = L;
			}
			if(bestlen > 0) adv = bestlen;
		}
		if(adv == 0 && c1 == c &&
		   strchr("bcdfghjklmpqrstvwxyz",c) != NULL)
			adv = 1;	/* doubled consonant: sokuon */
		if(adv == 0) return -1;
		i += adv;
		bounds[++n] = i;
	}
	return n;
}

/* Evict one candidate to free a pool slot for a
 * transposition rescue: the victim is the LAST
 * implausible-tier (TYPO_TIER_OTHER) candidate of the
 * approximate segment.  The segment leader (index
 * exact_end itself), the whole exact segment before
 * it, and learning-dictionary candidates (rank-pinned
 * at finalization, see rank_is_learned) are never
 * victims; rescues carry the transposition tier, so
 * they are never victims either.  Called only from
 * the merge below, exactly once per NEW rescue that
 * needs a slot, so a pass that rescues nothing frees
 * nothing.  Returns 1 when a slot was freed. */
static int
transpo_evict_one(PoBoxSearchContext *ctx, int exact_end)
{
	int i, v = -1;
	for(i=ctx->ncands-1;i>exact_end;i--){
		if(ctx->candpen[i] != TYPO_TIER_OTHER) continue;
		if(rank_is_learned(ctx,i)) continue;
		v = i;
		break;
	}
	if(v < 0) return 0;
#ifndef USEGC
	free(ctx->cands[v]);
	free(ctx->candspat[v]);
#endif
	for(i=v+1;i<ctx->ncands;i++){
		ctx->cands[i-1] = ctx->cands[i];
		ctx->candspat[i-1] = ctx->candspat[i];
		ctx->candpen[i-1] = ctx->candpen[i];
	}
	ctx->ncands--;
	ctx->cands[ctx->ncands] = NULL;
	ctx->candspat[ctx->ncands] = NULL;
	return 1;
}

/* The variant scans: for each adjacent mora pair,
 * build the swapped pattern and run an exact word scan
 * over every standard dictionary into dst (the search
 * context itself, or a scratch context when the pool
 * is full).  Candidates join dst at the transposition
 * tier (addcand_ctx reads collect_transpo); words
 * already collected keep their original tier, as
 * addcand_ctx dedups by word.  Word segment only: no
 * context segment, no spaced retry - the pass is a
 * bounded fallback, not a second search. */
static void
transpo_scan_variants(PoBoxSearchContext *dst, UCHAR *pat,
	const int *bounds, int nmora, int exact)
{
	int nvar = 0, plen, dicno, s;
	UCHAR variant[128];
	UCHAR searchpat[192];

	plen = strlen((const char*)pat);
	dst->collect_transpo = 1;
	for(s=0;s+1<nmora && nvar < TYPO_TRANSPO_MAXVAR &&
	    dst->ncands < POBOX_COLLECT_MAX;s++){
		int a = bounds[s], b = bounds[s+1], e = bounds[s+2];
		/* variant = pat[0..a) + mora s+1 + mora s
		 * + pat[e..plen) */
		memcpy(variant,pat,a);
		memcpy(variant + a,pat + b,e - b);
		memcpy(variant + a + (e - b),pat + a,b - a);
		memcpy(variant + a + (e - b) + (b - a),pat + e,plen - e);
		variant[plen] = '\0';
		if(strcmp((const char*)variant,(const char*)pat) == 0)
			continue;	/* identical morae */
		nvar++;
		sprintf((char*)searchpat,"%s%s",
			variant,exact ? "" : " ");
		for(dicno=0;dicno<ndictionaries &&
		    dst->ncands < POBOX_COLLECT_MAX;dicno++){
			Dict *dict = &(dictionaries[dicno]);
			if(dict->poboxdict->type != POBOXDICT_STANDARD)
				continue;
			scan_segment(dst,dict,searchpat,0,SEG_WORD,0);
		}
	}
	dst->collect_transpo = 0;
}

/* The variant pass itself.  Normally the variants
 * collect straight into the search context.  When the
 * collection pool is already full (POBOX_COLLECT_MAX -
 * the saturation case of a very productive approximate
 * scan), the scan loops stop at the cap before any
 * rescue can be added, so the variants collect into a
 * scratch context and merge: each NEW rescue takes
 * the slot of one evicted implausible-tail candidate
 * (transpo_evict_one); a word already collected keeps
 * its tier and costs no slot. */
static void
transpo_segment(PoBoxSearchContext *ctx, UCHAR *pat, int exact_end)
{
	int bounds[TYPO_TRANSPO_MAXMORA + 1];
	int nmora, plen;

	if(!typo_on() || !transpo_on()) return;
	plen = strlen((const char*)pat);
	if(plen <= 0 || plen >= 128) return;
	nmora = typo_split_morae(pat,plen,bounds,TYPO_TRANSPO_MAXMORA);
	if(nmora < 2) return;
	if(ctx->ncands >= POBOX_COLLECT_MAX){
		PoBoxSearchContext *scratch = pobox_searchctx_new();
		int i;
		if(scratch == NULL) return;
		transpo_scan_variants(scratch,pat,bounds,nmora,
			ctx->exact);
		ctx->collect_transpo = 1;
		for(i=0;i<scratch->ncands;i++){
			DicEntry de;
			int j;
			for(j=0;j<ctx->ncands;j++)
				if(strcmp(ctx->cands[j],
				    scratch->cands[i]) == 0)
					break;
			if(j < ctx->ncands)
				continue;	/* already collected */
			if(ctx->ncands >= POBOX_COLLECT_MAX &&
			   !transpo_evict_one(ctx,exact_end))
				continue;	/* no room, no victim */
			de.pat = scratch->candspat[i];
			de.word = scratch->cands[i];
			de.context = NULL;
			addcand_ctx(ctx,&de);
		}
		ctx->collect_transpo = 0;
		pobox_searchctx_free(scratch);
		return;
	}
	transpo_scan_variants(ctx,pat,bounds,nmora,ctx->exact);
}

/////////////////////////////////////////////////////////////////
//
//	Typo model: substitutions in the typed spelling.
//
//	The approximate scan and typo_tier work on the canonical
//	(hepburn) query.  For someone who types kunrei-style
//	("tu" for tsu, "si" for shi) one wrong key is then no
//	longer one substitution: "tuki" for "suki" compares
//	"tsuki" with "suki", "hune" for "yune" compares "fune"
//	with "yune".  Such rescues were either missing or graded
//	implausible, and their pair was never learned.
//
//	This pass substitutes in the spelling that was typed:
//	for each position and each plausible intended letter
//	(learned pair, strong, weak) it canonicalizes the
//	corrected input; when the result is NOT what the ordinary
//	approximate scan already covers (the same canonical
//	string, or one substitution away from it), it looks the
//	corrected reading up exactly as the main search would and
//	grades what it finds by the pair's tier.  A candidate the
//	approximate scan had already collected at a worse tier is
//	upgraded.
//
//	It runs only for a kunrei-style typist: once an input
//	with a kunrei spelling has been seen in this process
//	(sticky), or always / never with POBOX_TYPO_KUNREI=1 / 0
//	(pobox_set_typo_kunrei).  A hepburn typist's lists are
//	untouched.  Skipped when the exact group alone fills the
//	visible window - nothing approximate would show.
//
/////////////////////////////////////////////////////////////////

#define TYPO_TYPED_MAXVAR	6	/* corrected readings looked up */
#define TYPO_TYPED_MAXLEN	24	/* longest input considered */
#define TYPO_TYPED_MERGE	MAXCANDS	/* candidates taken per reading */

static int typed_flag = -1;		/* 0 off, 1 always, 2 auto */
static int typed_kunrei_seen = 0;

static int
typed_mode(void)
{
	if(typed_flag < 0){
		const char *e = getenv("POBOX_TYPO_KUNREI");
		typed_flag = (e == NULL) ? 2 : (strcmp(e,"0") == 0 ? 0 :
			(strcmp(e,"1") == 0 ? 1 : 2));
	}
	return typed_flag;
}

void
pobox_set_typo_kunrei(POBOX_INT mode)
{
	typed_flag = (mode == 0 ? 0 : (mode == 1 ? 1 : 2));
}

/* 1 when raw (lower-case) holds a spelling only a
 * kunrei-style typist produces. */
static int
typed_has_kunrei(const char *raw)
{
	static const char *const dig[] = {
		"si","ti","tu","hu","zi","sy","ty","zy", NULL
	};
	int i;
	for(i=0;dig[i];i++) if(strstr(raw,dig[i]) != NULL) return 1;
	return 0;
}

/* Record the input as typed for the search about to run
 * (see rawbuf), and notice a kunrei-style typist. */
static void
typed_note_raw(struct PoBoxSearchContext *ctx, const UCHAR *pat,
	const UCHAR *canon)
{
	int i, len;
	ctx->rawbuf[0] = '\0';
	if(pat == NULL) return;
	len = strlen((const char*)pat);
	if(len < 1 || len >= (int)sizeof(ctx->rawbuf)) return;
	for(i=0;i<len;i++){
		int c = pat[i];
		if(c & 0x80) return;
		ctx->rawbuf[i] = (c >= 'A' && c <= 'Z') ? c - 'A' + 'a' : c;
	}
	ctx->rawbuf[len] = '\0';
	if(canon != NULL && strcmp(ctx->rawbuf,(const char*)canon) != 0 &&
	   typed_has_kunrei(ctx->rawbuf))
		typed_kunrei_seen = 1;
}

/* The canonical form a corrected input would be searched
 * with (complete or cut inside a mora); 0 when it does not
 * parse at all. */
static int
typed_canon(const UCHAR *in, UCHAR *out, int outcap)
{
	int L;
	if(norm_normalize_uncached(in,out,outcap)) return 1;
	if(norm_normalize_partial(in,out,outcap)) return 1;
	/* A partial reading that is its own canonical form. */
	L = strlen((const char*)in);
	if(L >= outcap) return 0;
	{
		UCHAR probe[TYPO_TYPED_MAXLEN + 4], tmp[256];
		int c = in[L-1];
		if(L > TYPO_TYPED_MAXLEN || strchr("aiueo",c) != NULL) return 0;
		/* Accept it only when some vowel completes it. */
		memcpy(probe,in,L);
		probe[L+1] = '\0';
		for(c=0;c<5;c++){
			probe[L] = "aiueo"[c];
			if(norm_normalize_uncached(probe,tmp,sizeof(tmp))) break;
		}
		if(c == 5) return 0;
	}
	memcpy(out,in,L + 1);
	return 1;
}

/* 1 when the ordinary approximate scan already covers
 * the corrected reading and grades it by the same pair:
 * the same string as the query, or one substitution away
 * from it with the very letters that were exchanged (for
 * "xikan" corrected to "zikan" the canonical strings
 * "xikan" / "jikan" are one substitution apart, but that
 * substitution reads x -> j, not the typed pair x -> z). */
static int
typed_covered(const char *canon, const char *query, int typed, int intended)
{
	int i, d = 0, at = -1;
	if(strlen(canon) != strlen(query)) return 0;
	for(i=0;canon[i];i++) if(canon[i] != query[i]){ d++; at = i; }
	if(d == 0) return 1;
	return d == 1 && query[at] == typed && canon[at] == intended;
}

typedef struct {
	int tier;		/* TYPO_TIER_* of the pair */
	int typed, intended;
	UCHAR canon[2 * TYPO_TYPED_MAXLEN + 32];
} TypedVar;

/* The corrected readings of the typed input, best tier
 * first, at most max of them; returns their number. */
static int
typed_variants(const char *raw, const char *query, TypedVar *v, int max)
{
	int len = strlen(raw), i, c, n = 0, tier;
	UCHAR buf[TYPO_TYPED_MAXLEN + 2];
	UCHAR canon[2 * TYPO_TYPED_MAXLEN + 32];

	if(len < 2 || len > TYPO_TYPED_MAXLEN) return 0;
	if(typolearn_on()) typolearn_load();
	for(tier=TYPO_TIER_LEARNED;tier<=TYPO_TIER_WEAK && n < max;tier++){
		for(i=0;i<len && n < max;i++){
			int t = (unsigned char)raw[i];
			if(t < 'a' || t > 'z') continue;
			for(c='a';c<='z' && n < max;c++){
				int g, k, pt;
				if(c == t) continue;
				g = typo_pair_grade(t,c);
				if(typolearn_on() && typolearn_promoted(t,c))
					pt = TYPO_TIER_LEARNED;
				else if(g == 2) pt = TYPO_TIER_STRONG;
				else if(g == 1) pt = TYPO_TIER_WEAK;
				else continue;
				if(pt != tier) continue;
				memcpy(buf,raw,len + 1);
				buf[i] = c;
				if(!typed_canon(buf,canon,sizeof(canon))) continue;
				if(typed_covered((const char*)canon,query,t,c)) continue;
				for(k=0;k<n;k++)
					if(strcmp((const char*)v[k].canon,
					    (const char*)canon) == 0) break;
				if(k < n) continue;
				v[n].tier = pt;
				v[n].typed = t;
				v[n].intended = c;
				strcpy((char*)v[n].canon,(const char*)canon);
				n++;
			}
		}
	}
	return n;
}

static void
typed_sub_segment(PoBoxSearchContext *ctx, int exact_end)
{
	TypedVar var[TYPO_TYPED_MAXVAR];
	int nvar, vi, dicno;
	UCHAR searchpat[2 * TYPO_TYPED_MAXLEN + 40];

	if(!typo_on() || ctx->rawbuf[0] == '\0') return;
	if(typed_mode() == 0) return;
	if(typed_mode() == 2 && !typed_kunrei_seen) return;
	if(exact_end >= MAXCANDS) return;	/* nothing would show */
	nvar = typed_variants(ctx->rawbuf,ctx->querybuf,var,TYPO_TYPED_MAXVAR);
	for(vi=0;vi<nvar;vi++){
		PoBoxSearchContext *scratch = pobox_searchctx_new();
		int i, taken = 0;
		if(scratch == NULL) return;
		sprintf((char*)searchpat,"%s%s",var[vi].canon,ctx->exact ? "" : " ");
		for(dicno=0;dicno<ndictionaries &&
		    scratch->ncands < POBOX_COLLECT_MAX;dicno++){
			Dict *dict = &(dictionaries[dicno]);
			if(dict->poboxdict->type != POBOXDICT_STANDARD) continue;
			scan_segment(scratch,dict,searchpat,0,SEG_WORD,0);
		}
		for(i=0;i<scratch->ncands && taken < TYPO_TYPED_MERGE;i++){
			DicEntry de;
			int j;
			for(j=0;j<ctx->ncands;j++)
				if(strcmp((const char*)ctx->cands[j],
				    (const char*)scratch->cands[i]) == 0)
					break;
			if(j < ctx->ncands){
				/* Already collected: a rescue the
				 * approximate scan graded worse takes
				 * the pair's tier. */
				if(j >= exact_end && ctx->candpen[j] > var[vi].tier){
					UCHAR *np = (UCHAR*)strdup((const char*)scratch->candspat[i]);
					ctx->candpen[j] = var[vi].tier;
					/* ... and the reading it was
					 * rescued under (the word is
					 * learned under its pattern). */
					if(np != NULL){
#ifndef USEGC
						free(ctx->candspat[j]);
#endif
						ctx->candspat[j] = np;
					}
				}
				continue;
			}
			if(ctx->ncands >= POBOX_COLLECT_MAX &&
			   !transpo_evict_one(ctx,exact_end))
				break;	/* no room, no victim */
			de.pat = (char*)scratch->candspat[i];
			de.word = (char*)scratch->cands[i];
			de.context = NULL;
			ctx->collect_fixed = var[vi].tier + 1;
			addcand_ctx(ctx,&de);
			ctx->collect_fixed = 0;
			taken++;
		}
		pobox_searchctx_free(scratch);
	}
}

/* 1 when the typed-spelling pass applies to this search. */
static int
typed_active(PoBoxSearchContext *ctx)
{
	if(ctx->rawbuf[0] == '\0' || typed_mode() == 0) return 0;
	return typed_mode() == 1 || typed_kunrei_seen;
}

/* 1 when the pattern pat is an answer to the corrected
 * reading v (what the pass looked up for it). */
static int
typed_answers(PoBoxSearchContext *ctx, const UCHAR *pat, const TypedVar *v)
{
	int L = strlen((const char*)v->canon);
	return ctx->exact
		? strcmp((const char*)pat,(const char*)v->canon) == 0
		: strncmp((const char*)pat,(const char*)v->canon,L) == 0;
}

/* Selection hook support: the pair (typed -> intended) of
 * a candidate this pass rescued, i.e. the first corrected
 * reading its pattern answers.  0 when there is none. */
static int
typed_pair_of(PoBoxSearchContext *ctx, const UCHAR *pat,
	int *typed, int *intended)
{
	TypedVar var[TYPO_TYPED_MAXVAR];
	int nvar, vi;
	if(!typed_active(ctx)) return 0;
	nvar = typed_variants(ctx->rawbuf,ctx->querybuf,var,TYPO_TYPED_MAXVAR);
	for(vi=0;vi<nvar;vi++){
		if(typed_answers(ctx,pat,&var[vi])){
			*typed = var[vi].typed;
			*intended = var[vi].intended;
			return 1;
		}
	}
	return 0;
}

// The okurigana scan segment (no asearch; see search_impl).
static void
okurigana_segment(PoBoxSearchContext *ctx, Dict *dict, UCHAR *pat,
	int kanjipat, UCHAR *kana)
{
	int i;
	/* An entry's pattern must be a prefix of pat to match
	 * (okurigana_matches), so its first byte must be pat's:
	 * test that on the compact head[] array first (see
	 * "Scan acceleration"). */
	dict_head_refresh(dict);
	for(i=0;i< dict->nentries;i++){
		if(dict->head_valid && dict->head[2*i] != pat[0]) continue;
		if(dict->dup && dict->dup[i]) continue;
		if(okurigana_matches(pat,&(dict->entry[i]),kanjipat))
			okurigana_add(ctx,dict,i,pat,kana);
	}
}

static POBOX_INT
search_impl(PoBoxSearchContext *ctx, UCHAR *pat)
{
	int i,j;
	int m;
	UCHAR *s,*p;
	int clen,plen;
	int kanjipat;
	int dicno;

	UCHAR searchpat[1000];
	/* A pattern of up to 100 characters converts to up to 200
	 * bytes of EUC-JP kana plus the NUL: MAXWORDLEN (200) was
	 * one byte short for the longest input. */
	UCHAR kana[2 * MAXWORDLEN];
	UCHAR kana_utf8[3 * MAXWORDLEN];

	Dict *dict;
	DicEntry de;
	int ctxpin[POBOX_COLLECT_MAX];
	int exact_end = 0;


	if(pat == NULL || strlen(pat) > 100)
		return 0;

#ifndef USEGC
	for(i=0;i<ctx->ncands;i++){
		if(ctx->cands[i]) free(ctx->cands[i]);
		if(ctx->candspat[i]) free(ctx->candspat[i]);
	}
#endif
	ctx->ncands = 0;
	ctx->querypat = pat;
	/* Typo model v1: the selection hook's private copy
	 * of the query (see the context struct) and its
	 * group boundary, reset until finalization sets it. */
	strcpy(ctx->querybuf,(const char*)pat);
	ctx->approx_start = -1;
	ctx->collect_approx = 0;
	ctx->collect_transpo = 0;
	ctx->collect_fixed = 0;

	/* pblex ranking: indices of candidates the context
	 * (tsunagari) segment adds; rank_candidates pins them. */
	{
		int k;
		for(k=0;k<POBOX_COLLECT_MAX;k++) ctxpin[k] = 0;
	}

	kanjipat = (*pat & 0x80 ? 1 : 0);

	// If exact match is specified, the pattern itself in
	// hiragana/katakana/ASCII form becomes a candidate.
	if(ctx->exact){
		Roma2Kana(pat,kana,rktable);
		de.pat = pat;
		de.context = NULL;
		pobox_euc_to_utf8(kana,kana_utf8,sizeof(kana_utf8));
		de.word = kana_utf8;
		addcand_ctx(ctx,&de);
		euc_hira_to_kata(kana);
		pobox_euc_to_utf8(kana,kana_utf8,sizeof(kana_utf8));
		de.word = kana_utf8;
		addcand_ctx(ctx,&de);
		de.word = pat;
		addcand_ctx(ctx,&de);
	}

	// First, search every dictionary without ambiguity
	for(dicno=0;dicno<ndictionaries && ctx->ncands < POBOX_COLLECT_MAX; dicno++){
		dict = &(dictionaries[dicno]);
		if(dict->poboxdict->type == POBOXDICT_STANDARD){
			// Build the search pattern for asearch
			sprintf(searchpat,"%s%s",pat,ctx->exact ? "" : " ");
			// Example-sentence (context) search
			if(clen = strlen(ctx->context)){
				int before = ctx->ncands;
				scan_segment(ctx,dict,searchpat,0,SEG_CONTEXT,kanjipat);
				for(i=before;i<ctx->ncands;i++) ctxpin[i] = 1;
			}
			// Word search
			if(ctx->ncands < POBOX_COLLECT_MAX){
				scan_segment(ctx,dict,searchpat,0,SEG_WORD,kanjipat);
			}
		}
#ifdef USESARY
		else if(dict->poboxdict->type == POBOXDICT_SARY){
			sprintf(searchpat,"%s%s",pat,ctx->exact ? "\t" : "");
			if(saryer_search(dict->saryer,searchpat)) {
				gchar *line, *s;
				saryer_sort_occurrences(dict->saryer);
				for(;(line = saryer_get_next_line(dict->saryer)) && ctx->ncands < POBOX_COLLECT_MAX;){
					de.pat = line;
					for(s = line;*s && *s != '\t';s++);
					*s++ = '\0';
					de.word = s;
					for(;*s && *s != '\n' && *s != '\r';s++);
					*s = '\0';
					de.context = NULL;
					addcand_ctx(ctx,&de);
					g_free(line);
				}
			}
		}
#endif
#ifdef USELOOKUP
		else if(dict->poboxdict->type == POBOXDICT_LOOKUP){
			sprintf(searchpat,"%s%s",pat,ctx->exact ? "\t" : "");
			if(lookup_search(dict->lookup,searchpat)){
				char *line, *s;
				for(;(line = lookup_get_next_line(dict->lookup)) && ctx->ncands < POBOX_COLLECT_MAX;){
					de.pat = line;
					for(s = line;*s && *s != '\t';s++);
					*s++ = '\0';
					de.word = s;
					for(;*s && *s != '\t' && *s != '\n' && *s != '\r';s++);
					*s = '\0';
					de.context = NULL;
					addcand_ctx(ctx,&de);
					free(line);
				}
			}
		}
#endif
	}

	/* pblex ranking: everything collected up to here came
	 * from the exact (mismatch-0) segments; the approximate
	 * segment, the okurigana segment and the kana fallback
	 * below form the second ranking group. */
	exact_end = ctx->ncands;

	// Approximate search
	for(dicno=0;dicno<ndictionaries && ctx->ncands < POBOX_COLLECT_MAX; dicno++){
		dict = &(dictionaries[dicno]);
		if(dict->poboxdict->type == POBOXDICT_STANDARD){
			/* Rebuild the search pattern per dictionary: the
			 * spaced-pattern retry below rewrites searchpat
			 * in place, and that rewrite must not leak into
			 * the next dictionary's approximate search (the
			 * spaced form acts as a subsequence query whose
			 * hits then suppress the okurigana search). */
			sprintf(searchpat,"%s%s",pat,ctx->exact ? "" : " ");
			if(approx_pass_enabled && (kanjipat || pat_has_alnum(pat))){
				ctx->collect_approx = 1;
				for(m=1;ctx->ncands< POBOX_COLLECT_MAX && m< 2;m++){
					scan_segment(ctx,dict,searchpat,m,SEG_WORD,kanjipat);
				}
				ctx->collect_approx = 0;
			}
			// If no candidate was found, change the pattern and retry
			if(ctx->ncands == 0 && !kanjipat){
				for(p=searchpat,s=pat;*s;s++){ // 'dsg' => 'd s g ', etc.
					*p++ = *s;
					*p++ = ' ';
				}
				*p = '\0';
				scan_segment(ctx,dict,searchpat,0,SEG_ALL,kanjipat);
			}
			// Simple okurigana search
			if(ctx->ncands == 0 && !ctx->exact && Roma2Kana(pat,kana,rktable)){
				okurigana_segment(ctx,dict,pat,kanjipat,kana);
			}
		}
	}

	/* Typo model, research edition: the syllable-
	 * transposition fallback.  Try the adjacent-mora
	 * swaps of the query itself before falling back to
	 * its kana forms, under either of two triggers: the
	 * normal search (exact + approximate + the retries
	 * above) came up nearly empty, or its approximate/
	 * fallback group alone saturated the candidate
	 * window (collected >= MAXCANDS in that group), in
	 * which case the rescues displace the group's
	 * implausible tail at finalization (see the typo
	 * section).  The pass checks its own switches; when
	 * neither trigger holds, a healthy result list
	 * costs two comparisons. */
	/* Typo model: substitutions that only show in the
	 * spelling that was typed (tuki for suki: "tsuki" and
	 * "suki" are not one substitution apart).  Before the
	 * transposition fallback, whose trigger counts what the
	 * search has collected. */
	if(!kanjipat) typed_sub_segment(ctx,exact_end);

	if(!kanjipat && (ctx->ncands < TYPO_TRANSPO_TRIGGER ||
	    ctx->ncands - exact_end >= MAXCANDS))
		transpo_segment(ctx,pat,exact_end);

	/* Deliberately still MAXCANDS, not the collect cap: the
	 * kana fallback trio is only offered when the result list
	 * is short, exactly as before step 8. */
	if(ctx->ncands+3 < MAXCANDS){
		Roma2Kana(pat,kana,rktable);
		de.pat = pat;
		de.context = NULL;
		pobox_euc_to_utf8(kana,kana_utf8,sizeof(kana_utf8));
		de.word = kana_utf8;
		addcand_ctx(ctx,&de);
		euc_hira_to_kata(kana);
		pobox_euc_to_utf8(kana,kana_utf8,sizeof(kana_utf8));
		de.word = kana_utf8;
		addcand_ctx(ctx,&de);
		de.word = pat;
		addcand_ctx(ctx,&de);
	}

	/* pblex ranking: rank the collected candidates by pblex
	 * unigram cost (rank_candidates truncates to MAXCANDS).
	 * When ranking is off or the lexicon is not loaded, plain
	 * truncation reproduces the historical first-MAXCANDS
	 * list exactly.  rank_on()/pblex_ready() are resolved in
	 * the ranking section below. */
	if(rank_on() && pblex_ready())
		rank_candidates(ctx,ctxpin,exact_end);
	else {
		/* No cost ranking: the typo tier still orders
		 * the approximate segment (stable, scan order
		 * inside a tier) before truncation. */
		if(typo_on()) typo_reorder_tail(ctx,exact_end);
		cand_truncate(ctx,MAXCANDS);
		/* Context bias v0: the same lift as the
		 * ranking path, over the truncated scan-order
		 * list; context-pinned positions keep their
		 * places (see bias_lift_fallback). */
		if(bias_active()) bias_lift_fallback(ctx,ctxpin,exact_end);
		/* Typo model v1: the approximate segment's
		 * start in the final list (the fallback lift
		 * preserves positions across this boundary:
		 * it lifts inside unpinned runs of each
		 * segment separately). */
		ctx->approx_start = (exact_end < ctx->ncands)
			? exact_end : -1;
	}

	return ctx->ncands;
}

/////////////////////////////////////////////////////////////////
//
//	Reading normalization.
//
//	The dictionary stores many spelling-variant (reading,
//	word) pairs for the same word, and some words are
//	registered under only one spelling: 病院 exists only as
//	"byouin", so typing "bixyouin" or "bilyouin" reaches
//	nothing.  Normalization canonicalizes a reading as
//	romaji -> kana (EUC-JP) -> canonical romaji, using the
//	rktable roma/kana pairs as the ground truth for which
//	spellings exist.  Read-only dictionary patterns are
//	rewritten once at load (see pobox_usedict) and search
//	inputs are canonicalized in the pobox_search /
//	pobox_search_ctx wrappers below, so any spelling
//	variant reaches the word.
//
//	The 'n' rules are implemented by hand in the parser and
//	are deliberately NOT Roma2Kana()'s: Roma2Kana treats
//	"nn" as always a single ん with both n's consumed,
//	which destroys konna / konnyaku (the second n must
//	start a na-row mora there: ko + ん + na, ko + ん +
//	nya + ku).  See the comment in romakana_he.c.
//
//	Documented limitation of v1: a search input that does
//	not parse COMPLETELY as romaji (in particular partial
//	input still being typed) is searched in its original
//	form, keeping the historical behaviour for it.
//
/////////////////////////////////////////////////////////////////

/* Switch: default ON, lazily initialized from the
 * POBOX_NORMALIZE environment variable ("0" = off) on first
 * use; pobox_set_normalize() overrides it directly. */
static int norm_flag = -1;

static int
norm_on(void)
{
	if(norm_flag < 0){
		const char *e = getenv("POBOX_NORMALIZE");
		norm_flag = (e != NULL && strcmp(e,"0") == 0) ? 0 : 1;
	}
	return norm_flag;
}

void
pobox_set_normalize(int on)
{
	norm_flag = (on ? 1 : 0);
}

#define NORM_MAXIN	512	/* longest input normalized */
#define NORM_RKN	240	/* entries in rktable (romakana_he.c) */

static int
norm_is_vowel(int c)
{
	return c == 'a' || c == 'i' || c == 'u' || c == 'e' || c == 'o';
}

/* ---- parser: romaji -> EUC-JP kana ---- */

/* perf: rktable rows grouped by first romaji byte (table order
 * kept inside each group), and each row's romaji length. */
static short norm_rk_row[NORM_RKN];
static short norm_rk_first[257];
static unsigned char norm_rk_len[NORM_RKN];
static int norm_rk_ready = 0;

static void
norm_rk_index(void)
{
	int c, k, n = 0;
	if(norm_rk_ready) return;
	for(c=0;c<256;c++){
		norm_rk_first[c] = n;
		for(k=0;k<NORM_RKN;k++){
			if(rktable[k].roma[0] == c){
				norm_rk_row[n++] = k;
				norm_rk_len[k] = strlen((char*)rktable[k].roma);
			}
		}
	}
	norm_rk_first[256] = n;
	norm_rk_ready = 1;
}

static int
norm_kana_put(UCHAR *kana, int *o, int cap, const UCHAR *k, int klen)
{
	if(*o + klen >= cap) return -1;
	memcpy(kana + *o, k, klen);
	*o += klen;
	kana[*o] = '\0';
	return 0;
}

/* Parse in[0..inlen) (already lower-cased) into kana.
 * Returns the kana length, or -1 when any position matches
 * nothing (the caller then keeps the original string). */
static int
norm_roma_to_kana(const UCHAR *in, int inlen, UCHAR *kana, int kanacap)
{
	int i = 0, o = 0;
	kana[0] = '\0';
	while(i < inlen){
		int c = in[i], c1 = (i + 1 < inlen ? in[i+1] : 0);
		if(c == 'n'){
			if(c1 == '\''){
				/* "n'": a single ん. */
				if(norm_kana_put(kana,&o,kanacap,
					(UCHAR*)"\244\363",2) < 0) return -1;
				i += 2;
				continue;
			}
			if(c1 == 'n'){
				int c2 = (i + 2 < inlen ? in[i+2] : 0);
				if(norm_is_vowel(c2) || c2 == 'y'){
					/* "nn" before a vowel or y: ん,
					 * consuming ONE n - the second
					 * n starts a na-row mora via
					 * the table (konna -> ko + ん
					 * + na, konnyaku -> ko + ん +
					 * nya + ku). */
					if(norm_kana_put(kana,&o,kanacap,
						(UCHAR*)"\244\363",2) < 0) return -1;
					i += 1;
					continue;
				}
				/* "nn" not before a vowel/y (or at
				 * the end): ん, both n's consumed. */
				if(norm_kana_put(kana,&o,kanacap,
					(UCHAR*)"\244\363",2) < 0) return -1;
				i += 2;
				continue;
			}
			if(c1 == 0 || (!norm_is_vowel(c1) && c1 != 'y')){
				/* Single 'n' at the end, or before a
				 * consonant other than 'n': ん. */
				if(norm_kana_put(kana,&o,kanacap,
					(UCHAR*)"\244\363",2) < 0) return -1;
				i += 1;
				continue;
			}
			/* 'n' + vowel/y: fall through to the table
			 * (na/ni/nya/...). */
		}
		{
			int k, j, best = -1, bestlen = 0;
			/* perf: only the table rows starting with c,
			 * in table order (same longest-first-wins rule). */
			norm_rk_index();
			for(j=norm_rk_first[c];j<norm_rk_first[c+1];j++){
				int L;
				k = norm_rk_row[j];
				L = norm_rk_len[k];
				if(L > bestlen && L <= inlen - i &&
				   memcmp((char*)in + i,(char*)rktable[k].roma,L) == 0){
					best = k;
					bestlen = L;
				}
			}
			if(best >= 0){
				if(norm_kana_put(kana,&o,kanacap,rktable[best].kana,
					strlen((char*)rktable[best].kana)) < 0) return -1;
				i += bestlen;
				continue;
			}
		}
		if(c1 == c && c != 0 &&
		   strchr("bcdfghjklmpqrstvwxyz",c) != NULL){
			/* Doubled consonant with no table entry
			 * at this position: っ, one consumed. */
			if(norm_kana_put(kana,&o,kanacap,
				(UCHAR*)"\244\303",2) < 0) return -1;
			i += 1;
			continue;
		}
		return -1;
	}
	return o;
}

/////////////////////////////////////////////////////////////////
//
//	pblex ranking: pblex-cost ranking of predictive candidates
//	(BRANCH-ONLY).
//
//	search_impl used to return candidates in raw dictionary
//	scan order, which is a 2001-era priority list: for "deta"
//	the verb form 出た and its inflections fill the top and
//	データ sits at #27.  The conversion lexicon (pblex) knows
//	how common each word actually is, so once collection (up
//	to POBOX_COLLECT_MAX candidates) finishes, the list is
//	reordered by unigram cost before being truncated back
//	to MAXCANDS:
//
//	  1. pinned candidates, in their original relative
//	     order: the ones the context (tsunagari) segment
//	     added (pinned[] from search_impl) and the ones
//	     whose (pattern, word) pair is in the learning
//	     dictionary (dictionaries[0]) - what the user was
//	     taught must not be demoted by a frequency table;
//	  2. the rest, stable-sorted by pblex unigram cost
//	     ascending (lower cost = more frequent = earlier),
//	     but separately within the exact-segment group and
//	     the approximate/fallback group (exact_end from
//	     search_impl): candidates with no lexicon entry
//	     keep their scan order and go after every costed
//	     candidate of their group.
//
//	The group split in (2) preserves a precedence the
//	original MAXCANDS cap enforced implicitly: approximate
//	(1-mismatch) candidates only ever surfaced when the
//	exact segment had not filled the list, and never ahead
//	of an exact candidate.  A flat cost sort inverts that:
//	1-mismatch guesses are ordinary frequent words (彼ら,
//	reading karera, costs 1557 against カメラ's 3484;
//	なん/かな from the "pan" approximate scan cost less
//	than パン), so they displace the word actually typed -
//	measured on the step-7 baseline, 11 of the 15 katakana
//	control queries lose their #1 and パン falls out of
//	the top 40 entirely.  Within each group the cost sort
//	still does its work (データ, whose dictionary reading
//	"de-ta" only reaches the query "deta" through the
//	approximate segment, rises from #27 to the front of
//	that group).
//
//	The cost of a candidate is looked up under its own
//	pattern: pattern (canonical romaji) -> kana via the
//	step-7 parser (norm_roma_to_kana, EUC-JP) -> UTF-8 ->
//	pblex kana codes -> the exact key's entry whose surface
//	equals the candidate word - the same key-building
//	approach pbconv.c uses for its lattice nodes.
//
//	Switch: default ON, lazily initialized from the
//	POBOX_RANKING environment variable ("0" = off) on first
//	use, mirroring POBOX_NORMALIZE; pobox_set_ranking()
//	overrides it directly.  When the switch is off or
//	pblex_ready() is false, ranking is a complete no-op
//	(search_impl only truncates, as before step 8).
//
/////////////////////////////////////////////////////////////////

static int rank_flag = -1;

static int
rank_on(void)
{
	if(rank_flag < 0){
		const char *e = getenv("POBOX_RANKING");
		rank_flag = (e != NULL && strcmp(e,"0") == 0) ? 0 : 1;
	}
	return rank_flag;
}

void
pobox_set_ranking(int on)
{
	rank_flag = (on ? 1 : 0);
}

/* pblex unigram cost of candidate idx, or -1 when the
 * lexicon has no entry for it (pattern unparseable, reading
 * not a key, or no entry of the key surfaces as the word). */
static int
rank_lex_cost(PoBoxSearchContext *ctx, int idx)
{
	const UCHAR *pat = ctx->candspat[idx];
	const UCHAR *word = ctx->cands[idx];
	UCHAR buf[NORM_MAXIN + 1];
	UCHAR kana[2 * NORM_MAXIN + 2];
	UCHAR kana_utf8[3 * 2 * NORM_MAXIN + 2];
	unsigned char codes[PBLEX_MAXKEY + 1];
	PbLexRange range;
	unsigned int first, count;
	int inlen, klen, nc, i;
	const UCHAR *p;

	if(pat == NULL || word == NULL) return -1;
	inlen = strlen((char*)pat);
	if(inlen == 0 || inlen > NORM_MAXIN) return -1;
	/* norm_roma_to_kana expects lower-cased input (the
	 * normalize path lower-cases before parsing, too). */
	for(i=0;i<inlen;i++){
		UCHAR c = pat[i];
		buf[i] = (c >= 'A' && c <= 'Z') ? c - 'A' + 'a' : c;
	}
	buf[inlen] = '\0';
	klen = norm_roma_to_kana(buf,inlen,kana,sizeof(kana));
	if(klen < 0) return -1;
	pobox_euc_to_utf8(kana,kana_utf8,sizeof(kana_utf8));
	/* Kana codes of the UTF-8 kana, as in pbconv.c: every
	 * kana the converter emits is a 3-byte UTF-8 character;
	 * anything else (ASCII tail of a partial reading, ...)
	 * has no lexicon key. */
	nc = 0;
	for(p=kana_utf8;*p;p+=3){
		int c;
		if(*p < 0x80) return -1;
		c = pblex_kana_code(p);
		if(c == 0) return -1;
		if(nc >= PBLEX_MAXKEY) return -1;
		codes[nc++] = (unsigned char)c;
	}
	if(nc == 0) return -1;
	pblex_range_all(&range);
	for(i=0;i<nc;i++){
		if(!pblex_range_step(&range,codes[i])) return -1;
	}
	if(!pblex_range_exact(&range,&first,&count)) return -1;
	/* Entries of one key are sorted by cost (pblex.h), so
	 * the first surface match is the cheapest for it. */
	for(i=0;(unsigned int)i<count;i++){
		UCHAR wbuf[512];
		if(pblex_ent_word(first + i,codes,nc,wbuf,sizeof(wbuf)) <= 0)
			continue;
		if(strcmp((char*)wbuf,(char*)word) == 0)
			return pblex_ent_cost(first + i);
	}
	return -1;
}

/* 1 when candidate idx's (pattern, word) pair is an entry of
 * the learning dictionary (dictionaries[0]).  Linear scan,
 * skipped when that dictionary is implausibly large (the
 * learning cap MAXLEARNENTRIES makes >20000 unreachable in
 * practice; the bound keeps a foreign dictionary 0 cheap). */
/* perf: (pattern, word) hash set of the learning dictionary,
 * rebuilt when its generation moves.  The old linear scan
 * cost up to 20,000 x 2 strcmp per candidate, i.e. millions
 * per keystroke for a well-trained dictionary. */
static int *learnset_bucket = NULL;
static unsigned int learnset_mask = 0;
static int learnset_generation = -1;
static int learnset_n = -1;

static unsigned int
learnset_hash(const char *pat, const char *word)
{
	unsigned int h = 2166136261u;
	const unsigned char *p;
	for(p=(const unsigned char*)pat;*p;p++){ h ^= *p; h *= 16777619u; }
	h ^= 0xff; h *= 16777619u;
	for(p=(const unsigned char*)word;*p;p++){ h ^= *p; h *= 16777619u; }
	return h;
}

static int
learnset_refresh(Dict *d0)
{
	unsigned int nb, i;
	int k;
	if(learnset_bucket && learnset_generation == d0->generation &&
	   learnset_n == d0->nentries)
		return 1;
	for(nb=256; nb < (unsigned int)d0->nentries * 2 + 2; nb <<= 1);
	free(learnset_bucket);
	learnset_bucket = (int*)malloc(sizeof(int) * nb);
	if(learnset_bucket == NULL) return 0;
	learnset_mask = nb - 1;
	for(i=0;i<nb;i++) learnset_bucket[i] = -1;
	for(k=0;k<d0->nentries;k++){
		DicEntry *e = &(d0->entry[k]);
		unsigned int h;
		if(e->pat == NULL || e->word == NULL) continue;
		h = learnset_hash(e->pat,e->word) & learnset_mask;
		while(learnset_bucket[h] >= 0) h = (h + 1) & learnset_mask;
		learnset_bucket[h] = k;
	}
	learnset_generation = d0->generation;
	learnset_n = d0->nentries;
	return 1;
}

/* 1 when candidate idx's (pattern, word) pair is an entry of
 * the learning dictionary (dictionaries[0]).  (The >20000
 * bound of the linear version is kept so the answer is the
 * same for a foreign, oversized dictionary 0.) */
static int
rank_is_learned(PoBoxSearchContext *ctx, int idx)
{
	Dict *d0;
	unsigned int h;
	const char *pat = (const char*)ctx->candspat[idx];
	const char *word = (const char*)ctx->cands[idx];
	if(ndictionaries < 1) return 0;
	d0 = &(dictionaries[0]);
	if(d0->nentries > 20000) return 0;
	if(pat == NULL || word == NULL) return 0;
	if(!learnset_refresh(d0)){
		int i;
		for(i=0;i<d0->nentries;i++){
			DicEntry *e = &(d0->entry[i]);
			if(e->pat && e->word &&
			   strcmp(e->pat,pat) == 0 && strcmp(e->word,word) == 0)
				return 1;
		}
		return 0;
	}
	h = learnset_hash(pat,word) & learnset_mask;
	while(learnset_bucket[h] >= 0){
		DicEntry *e = &(d0->entry[learnset_bucket[h]]);
		if(strcmp(e->pat,pat) == 0 && strcmp(e->word,word) == 0)
			return 1;
		h = (h + 1) & learnset_mask;
	}
	return 0;
}

typedef struct {
	int idx;
	int pinned;
	int cost;	/* -1 = no lexicon entry */
	int tier;	/* typo model: substitution tier (0/1) */
} RankItem;

/* Strict ordering for the non-pinned tail: costed before
 * uncosted, then cost ascending.  Ties (and the whole
 * uncosted tail) keep the original order - the insertion
 * sort below is stable and only moves an item past a
 * strictly greater one. */
static int
rank_item_greater(const RankItem *a, const RankItem *b)
{
	if((a->cost < 0) != (b->cost < 0)) return a->cost < 0;
	if(a->cost < 0) return 0;
	return a->cost > b->cost;
}

/* Typo model ordering for the approximate/fallback group:
 * the substitution tier is the primary key (plausible slips
 * first); the cost rule above decides inside a tier. */
static int
rank_item_greater_typo(const RankItem *a, const RankItem *b)
{
	if(a->tier != b->tier) return a->tier > b->tier;
	return rank_item_greater(a,b);
}

static void
rank_candidates(PoBoxSearchContext *ctx, const int *pinned, int exact_end)
{
	RankItem items[POBOX_COLLECT_MAX];
	RankItem sorted[POBOX_COLLECT_MAX];
	UCHAR *cands[POBOX_COLLECT_MAX];
	UCHAR *candspat[POBOX_COLLECT_MAX];
	int candpen[POBOX_COLLECT_MAX];
	int n = ctx->ncands, i, j, out, split, g;

	if(n <= 0) return;
	for(i=0;i<n;i++){
		items[i].idx = i;
		items[i].pinned = (pinned[i] || rank_is_learned(ctx,i)) ? 1 : 0;
		items[i].cost = items[i].pinned ? -1 : rank_lex_cost(ctx,i);
		items[i].tier = ctx->candpen[i];
	}
	/* Stable partition into sorted[]: pinned candidates
	 * first, in their original relative order; the tail
	 * keeps scan order. */
	out = 0;
	for(i=0;i<n;i++) if(items[i].pinned) sorted[out++] = items[i];
	j = out;	/* tail starts here */
	for(i=0;i<n;i++) if(!items[i].pinned) sorted[out++] = items[i];
	/* The tail is in scan order, so its exact-segment part
	 * (original index < exact_end) precedes its approximate
	 * part; find the split and stable-sort each part by
	 * cost separately (insertion sort; n <=
	 * POBOX_COLLECT_MAX keeps this trivially cheap). */
	split = j;
	while(split < n && sorted[split].idx < exact_end) split++;
	for(g=0;g<2;g++){
		int lo = (g == 0 ? j : split), hi = (g == 0 ? split : n);
		/* Typo model: the tier key applies to the
		 * approximate/fallback group (g == 1) only;
		 * the exact group keeps the plain cost rule. */
		int typo_key = (g == 1 && typo_on());
		for(i=lo+1;i<hi;i++){
			RankItem it = sorted[i];
			int k;
			for(k=i-1;k>=lo;k--){
				int greater = typo_key
					? rank_item_greater_typo(&sorted[k],&it)
					: rank_item_greater(&sorted[k],&it);
				if(!greater) break;
				sorted[k+1] = sorted[k];
			}
			sorted[k+1] = it;
		}
	}
	for(i=0;i<n;i++){
		cands[i] = ctx->cands[sorted[i].idx];
		candspat[i] = ctx->candspat[sorted[i].idx];
		candpen[i] = ctx->candpen[sorted[i].idx];
	}
	for(i=0;i<n;i++){
		ctx->cands[i] = cands[i];
		ctx->candspat[i] = candspat[i];
		ctx->candpen[i] = candpen[i];
	}
	cand_truncate(ctx,MAXCANDS);
	{
		int n2 = ctx->ncands;
		int ex_end = split < n2 ? split : n2;
		/* Typo model v1: the approximate group's start
		 * in the final list - the selection hook's
		 * evidence boundary (see
		 * typolearn_note_selection).  The context
		 * bias lift below never moves a candidate
		 * across this boundary or past the group's
		 * leader, so setting it before the lift is
		 * safe. */
		ctx->approx_start = (ex_end < n2) ? ex_end : -1;
		/* Context bias v0: with the visible list
		 * fixed, lift boosted candidates inside the
		 * exact group and inside each tier run of the
		 * approximate group.  The pinned block [0,j)
		 * is never touched, and each group's leader
		 * is protected by the lift's own rule. */
		if(bias_active()){
			int pin_end = j < n2 ? j : n2;
			if(ex_end > pin_end) bias_lift_range(ctx,pin_end,ex_end);
			if(n2 > ex_end) bias_lift_tiered(ctx,ex_end,n2);
		}
	}
}

/* ---- emitter: EUC-JP kana -> canonical romaji ---- */

/* Explicit canonical spellings (preference (a)); keys are
 * EUC-JP kana byte strings. */
static const struct { const char *kana; const char *roma; } norm_pref[] = {
	{"\244\267","shi"}, {"\244\301","chi"}, {"\244\304","tsu"},
	{"\244\325","fu"}, {"\244\270","ji"},
	{"\244\267\244\343","sha"}, {"\244\267\244\345","shu"},
	{"\244\267\244\347","sho"},
	{"\244\301\244\343","cha"}, {"\244\301\244\345","chu"},
	{"\244\301\244\347","cho"},
	{"\244\270\244\343","ja"}, {"\244\270\244\345","ju"},
	{"\244\270\244\347","jo"},
	{"\244\241","xa"}, {"\244\243","xi"}, {"\244\245","xu"},
	{"\244\247","xe"}, {"\244\251","xo"},
	{"\244\343","xya"}, {"\244\345","xyu"}, {"\244\347","xyo"},
	{"\244\253","ka"},
	{"\244\255","ki"},
	{"\244\257","ku"},
	{"\244\261","ke"},
	{"\244\263","ko"},
	{"\244\265","sa"},
	{"\244\271","su"},
	{"\244\273","se"},
	{"\244\275","so"},
	{"\244\277","ta"},
	{"\244\306","te"},
	{"\244\310","to"},
	{"\244\312","na"},
	{"\244\313","ni"},
	{"\244\314","nu"},
	{"\244\315","ne"},
	{"\244\316","no"},
	{"\244\317","ha"},
	{"\244\322","hi"},
	{"\244\330","he"},
	{"\244\333","ho"},
	{"\244\336","ma"},
	{"\244\337","mi"},
	{"\244\340","mu"},
	{"\244\341","me"},
	{"\244\342","mo"},
	{"\244\344","ya"},
	{"\244\346","yu"},
	{"\244\350","yo"},
	{"\244\351","ra"},
	{"\244\352","ri"},
	{"\244\353","ru"},
	{"\244\354","re"},
	{"\244\355","ro"},
	{"\244\357","wa"},
	{"\244\362","wo"},
	{"\244\254","ga"},
	{"\244\256","gi"},
	{"\244\260","gu"},
	{"\244\262","ge"},
	{"\244\264","go"},
	{"\244\266","za"},
	{"\244\274","ze"},
	{"\244\276","zo"},
	{"\244\300","da"},
	{"\244\307","de"},
	{"\244\311","do"},
	{"\244\320","ba"},
	{"\244\323","bi"},
	{"\244\326","bu"},
	{"\244\331","be"},
	{"\244\334","bo"},
	{"\244\321","pa"},
	{"\244\324","pi"},
	{"\244\327","pu"},
	{"\244\332","pe"},
	{"\244\335","po"},
	{"\244\255\244\343","kya"},
	{"\244\255\244\345","kyu"},
	{"\244\255\244\347","kyo"},
	{"\244\256\244\343","gya"},
	{"\244\256\244\345","gyu"},
	{"\244\256\244\347","gyo"},
	{"\244\313\244\343","nya"},
	{"\244\313\244\345","nyu"},
	{"\244\313\244\347","nyo"},
	{"\244\322\244\343","hya"},
	{"\244\322\244\345","hyu"},
	{"\244\322\244\347","hyo"},
	{"\244\323\244\343","bya"},
	{"\244\323\244\345","byu"},
	{"\244\323\244\347","byo"},
	{"\244\324\244\343","pya"},
	{"\244\324\244\345","pyu"},
	{"\244\324\244\347","pyo"},
	{"\244\337\244\343","mya"},
	{"\244\337\244\345","myu"},
	{"\244\337\244\347","myo"},
	{"\244\352\244\343","rya"},
	{"\244\352\244\345","ryu"},
	{"\244\352\244\347","ryo"},
	{"\244\246\244\243","wi"},
	{"\244\246\244\247","we"},
	{"\244\267\244\247","she"},
	{"\244\301\244\247","che"},
	{"\244\270\244\247","je"},
	{"\244\325\244\241","fa"},
	{"\244\325\244\243","fi"},
	{"\244\325\244\247","fe"},
	{"\244\325\244\251","fo"},
	{"\244\244\244\247","ye"},
};

/* A spelling is a known variant (preference (b) skips it)
 * when its mora onset is si/ti/tu/hu/zi/di/du, when it is a
 * sya/tya/zya/jya-style y-spelling (a 'y' after an onset
 * other than the canonical contracted onsets ky/gy/ny/hy/
 * by/py/my/ry/xy), or when it starts with 'l'. */
static int
norm_is_variant(const char *r)
{
	static const char *onsets[] = {
		"si","ti","tu","hu","zi","di","du",NULL
	};
	int i;
	if(r[0] == 'l') return 1;
	for(i=0;onsets[i];i++){
		if(strncmp(r,onsets[i],2) == 0) return 1;
	}
	if(r[0] && r[1] == 'y'){
		static const char *yon[] = {
			"ky","gy","ny","hy","by","py","my","ry","xy",NULL
		};
		for(i=0;yon[i];i++){
			if(strncmp(r,yon[i],2) == 0) return 0;
		}
		return 1;
	}
	return 0;
}

/* Reverse map: distinct kana byte-string -> canonical romaji.
 * Built lazily, once.  ん, っ and ー are NOT in the map;
 * the emitter handles them specially. */
typedef struct { UCHAR kana[5]; int klen; const char *roma; } NormRev;
static NormRev norm_rev[NORM_RKN];
static int norm_nrev = 0;
static int norm_rev_ready = 0;

static int
norm_kana_is_special(const UCHAR *k, int klen)
{
	if(klen != 2) return 0;
	return (k[0] == 0xa4 && k[1] == 0xf3) ||	/* ん */
	       (k[0] == 0xa4 && k[1] == 0xc3) ||	/* っ */
	       (k[0] == 0xa1 && k[1] == 0xbc);		/* ー */
}

static void
norm_build_rev(void)
{
	int i, j;
	if(norm_rev_ready) return;
	norm_rev_ready = 1;
	if(rktable == NULL) rktable = InitRomaTable();
	if(rktable == NULL) return;
	for(i=0;i<NORM_RKN;i++){
		const UCHAR *k = rktable[i].kana;
		int klen = strlen((char*)k);
		const char *choice = NULL;
		if(klen != 2 && klen != 4) continue;
		if(norm_kana_is_special(k,klen)) continue;
		for(j=0;j<norm_nrev;j++){
			if(norm_rev[j].klen == klen &&
			   memcmp(norm_rev[j].kana,k,klen) == 0) break;
		}
		if(j < norm_nrev) continue;	/* already chosen */
		/* (a) the explicit preference list wins. */
		for(j=0;j<(int)(sizeof(norm_pref)/sizeof(norm_pref[0]));j++){
			if((int)strlen(norm_pref[j].kana) == klen &&
			   memcmp(norm_pref[j].kana,k,klen) == 0){
				choice = norm_pref[j].roma;
				break;
			}
		}
		/* (b) otherwise the first spelling in table order
		 * that is not a known variant spelling ... */
		if(choice == NULL){
			for(j=0;j<NORM_RKN;j++){
				if((int)strlen((char*)rktable[j].kana) == klen &&
				   memcmp(rktable[j].kana,k,klen) == 0 &&
				   !norm_is_variant((char*)rktable[j].roma)){
					choice = (char*)rktable[j].roma;
					break;
				}
			}
		}
		/* (c) ... otherwise the first in table order. */
		if(choice == NULL){
			for(j=0;j<NORM_RKN;j++){
				if((int)strlen((char*)rktable[j].kana) == klen &&
				   memcmp(rktable[j].kana,k,klen) == 0){
					choice = (char*)rktable[j].roma;
					break;
				}
			}
		}
		if(choice == NULL) continue;
		memcpy(norm_rev[norm_nrev].kana,k,klen);
		norm_rev[norm_nrev].kana[klen] = '\0';
		norm_rev[norm_nrev].klen = klen;
		norm_rev[norm_nrev].roma = choice;
		norm_nrev++;
	}
}

/* perf: reverse-map index by the first kana (2 bytes). */
static short norm_rev2[128][128];
static short norm_rev4[128][128];
static short norm_rev4next[NORM_RKN];
static int norm_revidx_ready = 0;

static void
norm_rev_index(void)
{
	int a, b, j;
	if(norm_revidx_ready) return;
	norm_build_rev();
	for(a=0;a<128;a++) for(b=0;b<128;b++){
		norm_rev2[a][b] = -1; norm_rev4[a][b] = -1;
	}
	/* Back to front so each 4-byte chain runs in map order. */
	for(j=norm_nrev-1;j>=0;j--){
		const UCHAR *k = norm_rev[j].kana;
		if(k[0] < 0x80 || k[1] < 0x80) continue;
		a = k[0] - 0x80; b = k[1] - 0x80;
		if(norm_rev[j].klen == 2) norm_rev2[a][b] = j;
		else if(norm_rev[j].klen == 4){
			norm_rev4next[j] = norm_rev4[a][b];
			norm_rev4[a][b] = j;
		}
	}
	norm_revidx_ready = 1;
}

typedef struct { int kind; const char *roma; } NormToken;
/* token kinds: 0 = ordinary mora (roma set), 1 = ん, 2 = っ, 3 = ー */

static int
norm_normalize_uncached(const unsigned char *in, unsigned char *out, int outcap)
{
	UCHAR buf[NORM_MAXIN + 1];
	UCHAR kana[2 * NORM_MAXIN + 2];
	NormToken tok[NORM_MAXIN + 1];
	int inlen, klen, i, nt = 0, o = 0;

	if(in == NULL || out == NULL || outcap <= 0) return 0;
	inlen = strlen((char*)in);
	if(inlen == 0 || inlen > NORM_MAXIN) return 0;
	if(rktable == NULL) rktable = InitRomaTable();
	if(rktable == NULL) return 0;
	for(i=0;i<inlen;i++){
		UCHAR c = in[i];
		buf[i] = (c >= 'A' && c <= 'Z') ? c - 'A' + 'a' : c;
	}
	buf[inlen] = '\0';

	klen = norm_roma_to_kana(buf,inlen,kana,sizeof(kana));
	if(klen < 0) return 0;

	/* Segment the kana by longest match over the reverse
	 * map (2-byte kana, 4-byte contracted morae); the
	 * special kana are recognized before the map lookup. */
	norm_build_rev();
	for(i=0;i<klen;){
		if(kana[i] == 0xa4 && kana[i+1] == 0xf3){
			tok[nt].kind = 1; tok[nt].roma = NULL; nt++; i += 2;
			continue;
		}
		if(kana[i] == 0xa4 && kana[i+1] == 0xc3){
			tok[nt].kind = 2; tok[nt].roma = NULL; nt++; i += 2;
			continue;
		}
		if(kana[i] == 0xa1 && kana[i+1] == 0xbc){
			tok[nt].kind = 3; tok[nt].roma = NULL; nt++; i += 2;
			continue;
		}
		{
			int j, best = -1, bestlen = 0;
			/* perf: direct lookup instead of a linear
			 * memcmp scan over the whole reverse map.
			 * Same answer: the longest kana (4 bytes
			 * before 2) present in the map wins; map
			 * keys are distinct. */
			norm_rev_index();
			if(klen - i >= 2 && kana[i] >= 0x80 && kana[i+1] >= 0x80){
				int b0 = kana[i] - 0x80, b1 = kana[i+1] - 0x80;
				if(klen - i >= 4){
					for(j=norm_rev4[b0][b1];j>=0;j=norm_rev4next[j]){
						if(memcmp(kana + i + 2,norm_rev[j].kana + 2,2) == 0){
							best = j; bestlen = 4;
							break;
						}
					}
				}
				if(best < 0 && norm_rev2[b0][b1] >= 0){
					best = norm_rev2[b0][b1]; bestlen = 2;
				}
			}
			if(best < 0) return 0;
			tok[nt].kind = 0; tok[nt].roma = norm_rev[best].roma; nt++;
			i += bestlen;
		}
		if(nt > NORM_MAXIN) return 0;
	}

	/* Emit, with the ん / っ lookahead rules. */
	out[0] = '\0';
	for(i=0;i<nt;i++){
		const char *s;
		char one[2];
		int L;
		one[0] = '\0'; one[1] = '\0';
		if(tok[i].kind == 0){
			s = tok[i].roma;
		}
		else if(tok[i].kind == 3){
			s = "-";	/* ー */
		}
		else if(tok[i].kind == 1){
			/* ん: "n'" when the next mora is
			 * vowel-initial (its canonical romaji
			 * starts with a vowel or 'y'), else "n"
			 * ("n" also at the end). */
			s = "n";
			if(i + 1 < nt && tok[i+1].kind == 0 &&
			   (norm_is_vowel(tok[i+1].roma[0]) ||
			    tok[i+1].roma[0] == 'y'))
				s = "n'";
		}
		else {
			/* っ: the first character of the next
			 * mora's canonical romaji; "xtu" when
			 * there is no next mora or it is ん /
			 * vowel-initial. */
			s = "xtu";
			if(i + 1 < nt && tok[i+1].kind == 0 &&
			   !norm_is_vowel(tok[i+1].roma[0])){
				one[0] = tok[i+1].roma[0];
				s = one;
			}
		}
		L = strlen(s);
		if(o + L >= outcap) return 0;
		memcpy(out + o,s,L);
		o += L;
		out[o] = '\0';
	}
	return 1;
}

/* ---- memoization cache for pobox_normalize_reading() ----
 *
 * Canonicalizing every dictionary pattern at load repeated
 * the full romaji->kana->romaji parse for each of the many
 * duplicate patterns (~291k entries, ~2.1 s).  This cache
 * maps a (lower-cased) pattern string to its canonical
 * string, or to a failure marker (canon == NULL with a key
 * present) for unparseable patterns.  It is shared by the
 * dict-load rewrite in pobox_usedict() and the search-side
 * canonicalization in pobox_search()/pobox_search_ctx().
 *
 * Open addressing (linear probing) over a generous fixed
 * table of 1<<19 buckets (the bundled dictionary alone has
 * ~218k distinct patterns, so 1<<16 would saturate and turn
 * every lookup into a full-table scan).  Probing is capped
 * at NORM_CACHE_MAXPROBE buckets: on saturation (cap hit or
 * no empty bucket found) callers bypass the cache and
 * compute directly rather than failing.  All cache allocations (the bucket
 * array and the strdup'd keys/values) are process-lifetime
 * statics: they are intentionally never freed, so the cache
 * adds no leaks beyond those bounded process-lifetime
 * allocations (at most one key plus one value per bucket).
 */
#define NORM_CACHE_BITS	19
#define NORM_CACHE_SIZE	(1 << NORM_CACHE_BITS)
#define NORM_CACHE_MASK	(NORM_CACHE_SIZE - 1)
#define NORM_CACHE_MAXPROBE	512	/* probe cap: past this, bypass */
typedef struct { char *key; char *canon; } NormCacheEnt;
static NormCacheEnt norm_cache[NORM_CACHE_SIZE];
static int norm_cache_count = 0;

static unsigned int
norm_cache_hash(const char *s)
{
	/* FNV-1a */
	unsigned int h = 2166136261u;
	while(*s){
		h ^= (unsigned char)*s++;
		h *= 16777619u;
	}
	return h;
}

/* Returns 1 on a cache hit (*canon_out set, NULL for a cached
 * failure), 0 on a miss. */
static int
norm_cache_lookup(const char *key, const char **canon_out)
{
	unsigned int idx = norm_cache_hash(key) & NORM_CACHE_MASK;
	int probe;
	for(probe=0;probe<NORM_CACHE_MAXPROBE;probe++){
		NormCacheEnt *e = &norm_cache[(idx + probe) & NORM_CACHE_MASK];
		if(e->key == NULL) return 0;
		if(strcmp(e->key,key) == 0){
			*canon_out = e->canon;
			return 1;
		}
	}
	return 0;	/* saturated: treat as a miss (bypass) */
}

static void
norm_cache_store(const char *key, const char *canon)
{
	unsigned int idx;
	int probe;
	if(norm_cache_count >= NORM_CACHE_SIZE) return;	/* bypass */
	idx = norm_cache_hash(key) & NORM_CACHE_MASK;
	for(probe=0;probe<NORM_CACHE_MAXPROBE;probe++){
		NormCacheEnt *e = &norm_cache[(idx + probe) & NORM_CACHE_MASK];
		if(e->key != NULL){
			if(strcmp(e->key,key) == 0) return;	/* already stored */
			continue;
		}
		{
			char *k = strdup(key);
			char *v = (canon != NULL) ? strdup(canon) : NULL;
			if(k == NULL || (canon != NULL && v == NULL)){
				free(k);
				free(v);
				return;	/* bypass on allocation failure */
			}
			e->key = k;
			e->canon = v;
			norm_cache_count++;
		}
		return;
	}
	/* No empty bucket: saturated, bypass (nothing stored). */
}

int
pobox_normalize_reading(const unsigned char *in, unsigned char *out, int outcap)
{
	UCHAR key[NORM_MAXIN + 1];
	UCHAR tmp[2048];
	const char *cached = NULL;
	int inlen, i;

	if(in == NULL || out == NULL || outcap <= 0) return 0;
	inlen = strlen((char*)in);
	if(inlen == 0 || inlen > NORM_MAXIN)
		return norm_normalize_uncached(in,out,outcap);
	/* The parser lower-cases its input, so the cache key is
	 * the lower-cased form: case variants share one entry. */
	for(i=0;i<inlen;i++){
		UCHAR c = in[i];
		key[i] = (c >= 'A' && c <= 'Z') ? c - 'A' + 'a' : c;
	}
	key[inlen] = '\0';
	if(norm_cache_lookup((char*)key,&cached)){
		int L;
		if(cached == NULL) return 0;	/* cached failure */
		L = strlen(cached);
		if(L >= outcap) return 0;
		memcpy(out,cached,L + 1);
		return 1;
	}
	if(!norm_normalize_uncached(in,tmp,sizeof(tmp))){
		norm_cache_store((char*)key,NULL);
		return 0;
	}
	norm_cache_store((char*)key,(char*)tmp);
	{
		int L = strlen((char*)tmp);
		if(L >= outcap) return 0;
		memcpy(out,tmp,L + 1);
	}
	return 1;
}

/* Canonical form of a reading that ends in the middle of a
 * mora ("sinb", "syas", "zyouh").  Such input does not parse,
 * so it used to be searched as typed - and found nothing,
 * because the dictionary patterns are canonical ("shinb..."):
 * a kunrei-style typist lost the whole candidate list on
 * every consonant keystroke and got it back on the vowel.
 *
 * The normalizer itself is the oracle: complete the input
 * with each vowel, normalize, drop the vowel again, and keep
 * what all completions agree on ("sya/syu/syo" -> "sh").
 * When they disagree about the tail ("ta/chi/tsu"), the tail
 * stays as typed behind the canonical head ("sit" -> "shit").
 * Returns 0 - search as typed, the historical behaviour -
 * when nothing parses or the result is the input itself. */
static int
norm_normalize_partial(const UCHAR *in, UCHAR *out, int outcap)
{
	static const char vowels[] = "aiueo";
	UCHAR probe[NORM_MAXIN + 2];
	UCHAR res[2 * NORM_MAXIN + 64];
	UCHAR lcp[2 * NORM_MAXIN + 64];
	UCHAR head[2 * NORM_MAXIN + 64];
	int inlen, i, k, v, nok = 0, hl = -1, tail = 0, L;

	if(in == NULL) return 0;
	inlen = strlen((const char*)in);
	if(inlen < 1 || inlen + 1 > NORM_MAXIN) return 0;
	for(i=0;i<inlen;i++){
		int c = in[i];
		if(c & 0x80) return 0;
	}
	{
		int c = in[inlen-1];
		if(c >= 'A' && c <= 'Z') c += 'a' - 'A';
		if(c < 'a' || c > 'z' || strchr(vowels,c) != NULL) return 0;
	}
	/* The longest head that parses, at most three trailing
	 * consonants cut off. */
	for(k=1;k<=3 && k<=inlen;k++){
		int c = in[inlen-k];
		if(c >= 'A' && c <= 'Z') c += 'a' - 'A';
		if(c < 'a' || c > 'z' || strchr(vowels,c) != NULL) break;
		if(k == inlen){
			head[0] = '\0'; hl = 0; tail = k;
			break;
		}
		memcpy(probe,in,inlen - k);
		probe[inlen - k] = '\0';
		if(norm_normalize_uncached(probe,head,sizeof(head))){
			hl = strlen((const char*)head); tail = k;
			break;
		}
	}
	if(hl < 0) return 0;
	/* x / l open a small kana ("la" is "xa"), but they also
	 * start plain alphabetic readings (linux): leave a tail
	 * that holds one as typed. */
	for(i=inlen-tail;i<inlen;i++){
		int c = in[i];
		if(c == 'l' || c == 'x' || c == 'L' || c == 'X') return 0;
	}
	/* What every vowel completion agrees on. */
	memcpy(probe,in,inlen);
	probe[inlen+1] = '\0';
	lcp[0] = '\0';
	for(v=0;vowels[v];v++){
		int n;
		/* A completion in which the last consonant itself
		 * vanishes ("wu" reads as "u") says nothing about the
		 * tail and would erase a typed character from the
		 * agreement ("nikkw" -> "nikk"): skip it. */
		{
			UCHAR mora[3], mc[16];
			mora[0] = in[inlen-1]; mora[1] = vowels[v]; mora[2] = '\0';
			if(norm_normalize_uncached(mora,mc,sizeof(mc)) &&
			   strchr(vowels,mc[0]) != NULL)
				continue;
		}
		probe[inlen] = vowels[v];
		if(!norm_normalize_uncached(probe,res,sizeof(res))) continue;
		n = strlen((const char*)res);
		if(n < 1 || res[n-1] != (UCHAR)vowels[v]) continue;
		res[n-1] = '\0';
		if(nok++ == 0) strcpy((char*)lcp,(const char*)res);
		else {
			for(i=0;lcp[i] && lcp[i] == res[i];i++);
			lcp[i] = '\0';
		}
	}
	if(nok > 0 && (int)strlen((const char*)lcp) > hl){
		L = strlen((const char*)lcp);
		if(L >= outcap) return 0;
		memcpy(out,lcp,L + 1);
	}
	else {
		if(hl + tail >= outcap) return 0;
		memcpy(out,head,hl);
		for(i=0;i<tail;i++){
			int c = in[inlen - tail + i];
			if(c >= 'A' && c <= 'Z') c += 'a' - 'A';
			out[hl + i] = c;
		}
		out[hl + tail] = '\0';
	}
	return strcmp((const char*)out,(const char*)in) != 0;
}

//
//	Word search (legacy entry point: default context, sequential)
//
POBOX_INT pobox_search(UCHAR *pat)
{
	/* Normalization: search with the canonical form
	 * when the input parses completely; an input that ends
	 * inside a mora takes the canonical form of what it has
	 * (norm_normalize_partial); otherwise keep the original. */
	UCHAR canon[1024];
	if(pat != NULL && norm_on() &&
	   (pobox_normalize_reading(pat,canon,sizeof(canon)) ||
	    norm_normalize_partial(pat,canon,sizeof(canon)))){
		typed_note_raw(&default_ctx,pat,canon);
		return search_impl(&default_ctx,canon);
	}
	typed_note_raw(&default_ctx,pat,NULL);
	return search_impl(&default_ctx,pat);
}

POBOX_INT pobox_search_ctx(PoBoxSearchContext *ctx, UCHAR *pat)
{
	UCHAR canon[1024];
	if(ctx == NULL) return 0;
	if(pat != NULL && norm_on() &&
	   (pobox_normalize_reading(pat,canon,sizeof(canon)) ||
	    norm_normalize_partial(pat,canon,sizeof(canon)))){
		typed_note_raw(ctx,pat,canon);
		return search_impl(ctx,canon);
	}
	typed_note_raw(ctx,pat,NULL);
	return search_impl(ctx,pat);
}

//
// $B%$%s%G%/%9$r;XDj$7$F8!:w7k2L$NC18l$rF@$k(B
//
POBOX_INT pobox_getcands(UCHAR **candidates,
        UCHAR **patterns, POBOX_INT first, POBOX_INT n)
{
	return pobox_searchctx_getcands(&default_ctx,candidates,patterns,first,n);
}

POBOX_INT pobox_searchctx_getcands(PoBoxSearchContext *ctx,
	UCHAR **candidates, UCHAR **patterns, POBOX_INT first, POBOX_INT n)
{
	int i;
	if(ctx == NULL || first < 0) return 0;
	for(i=0;i< n && first+i < ctx->ncands;i++){
		candidates[i] = ctx->cands[first+i];
		patterns[i] = ctx->candspat[first+i];
	}
	return i;
}

//
// $B%3%s%F%/%9%H$N;XDj(B
//
void pobox_context(UCHAR *c, POBOX_INT contextlen)
{
	pobox_searchctx_context(&default_ctx,c,contextlen);
}

void pobox_searchctx_context(PoBoxSearchContext *ctx, UCHAR *c, POBOX_INT contextlen)
{
	if(ctx == NULL) return;
	if(c == NULL || contextlen < 0) contextlen = 0;
	if(contextlen > MAXWORDLEN - 1) contextlen = MAXWORDLEN - 1;
	strncpy(ctx->context,c,contextlen);
	ctx->context[contextlen] = '\0';
}

//
// $B8uJd3X=,$r;XNa(B
//
void pobox_select(POBOX_INT selindex)
{
	pobox_searchctx_select(&default_ctx,selindex);
}

/* The pattern the last search actually ran with: the
 * canonical form of the caller's input when normalization
 * applied.  Candidate patterns are in this spelling, so a
 * caller comparing them with what was typed ("sinbun" against
 * "shinbun") must compare with this instead. */
const UCHAR *pobox_lastquery(void)
{
	return (const UCHAR*)default_ctx.querybuf;
}

/* Assist keyboards: which letter keys can come next after
 * the input typed (as typed, e.g. "s" or "ty"), judged from
 * the candidates of the last search - which must be the
 * search for that very input.  Bit (c - 'a') is set when key
 * c is possible; bit 30 is set when at least one key was
 * confirmed by a candidate (without it the list says
 * nothing and the caller should not restrict the keys).
 *
 * The candidates' readings are canonical, so each key is
 * judged by the canonical form of typed + key: after "s" the
 * key y leads to "sh", after "t" the key u to "tsu".  When
 * that form leaves the searched prefix altogether (t + i =
 * "chi", h + u = "fu", z + y = "j") the list cannot know, and
 * the key stays possible. */
unsigned int pobox_nextkeys(const UCHAR *typed)
{
	PoBoxSearchContext *ctx = &default_ctx;
	UCHAR buf[128], canon[1024];
	const char *q = ctx->querybuf;
	unsigned int mask = 0;
	int len, ql, c, i, evidence = 0;

	if(typed == NULL) return 0;
	len = strlen((const char*)typed);
	if(len < 1 || len > 100) return 0;
	for(i=0;i<len;i++){
		int t = typed[i];
		if(t & 0x80) return 0;
		buf[i] = (t >= 'A' && t <= 'Z') ? t - 'A' + 'a' : t;
	}
	buf[len+1] = '\0';
	ql = strlen(q);
	for(c='a';c<='z';c++){
		const char *k;
		int kl;
		buf[len] = c;
		if(norm_on() &&
		   (norm_normalize_uncached(buf,canon,sizeof(canon)) ||
		    norm_normalize_partial(buf,canon,sizeof(canon))))
			k = (const char*)canon;
		else {
			/* Does not parse: the searched (canonical)
			 * prefix plus the key, as it would be
			 * searched. */
			int n = ql < 100 ? ql : 100;
			memcpy(canon,q,n);
			canon[n] = c;
			canon[n+1] = '\0';
			k = (const char*)canon;
		}
		kl = strlen(k);
		if(kl < ql || strncmp(k,q,ql) != 0){
			mask |= 1u << (c - 'a');
			continue;
		}
		for(i=0;i<ctx->ncands;i++){
			const char *p = (const char*)ctx->candspat[i];
			if(p != NULL && strncmp(p,k,kl) == 0){
				mask |= 1u << (c - 'a');
				evidence = 1;
				break;
			}
		}
	}
	if(evidence) mask |= 1u << 30;
	return mask;
}

/* Typo tier (TYPO_TIER_* numbering: 0 learned, 1 strong /
 * not a rescue, 2 weak, 3 transposition, 4 implausible) of
 * the candidates [first, first+n) of the last search, in the
 * low four bits; 0 for every candidate while the typo model
 * is off.  POBOX_TIER_RESCUE (0x10) is added for a candidate
 * of the approximate group that is a plausible typo rescue:
 * a learned / weak / transposition tier, or a strong tier
 * backed by a single substitution in the canonical or in
 * the typed spelling.  (The strong tier alone does not tell:
 * every non-rescue carries it too.)  A caller that ranks by
 * how much of the input a reading covers must exempt these.
 * Returns the number written. */
POBOX_INT pobox_getcandtiers(unsigned char *tiers, POBOX_INT first, POBOX_INT n)
{
	PoBoxSearchContext *ctx = &default_ctx;
	TypedVar var[TYPO_TYPED_MAXVAR];
	int i, nvar = -1;
	if(tiers == NULL || first < 0) return 0;
	for(i=0;i<n && first+i < ctx->ncands;i++){
		int idx = first + i;
		int tier = ctx->candpen[idx], rescue = 0;
		const UCHAR *pat = ctx->candspat[idx];
		if(typo_on() && ctx->approx_start >= 0 &&
		   idx >= ctx->approx_start && pat != NULL){
			int t, c;
			if(tier == TYPO_TIER_LEARNED || tier == TYPO_TIER_WEAK ||
			   tier == TYPO_TIER_TRANSPO)
				rescue = 1;
			else if(tier == TYPO_TIER_STRONG){
				if(typo_pair_extract((const UCHAR*)ctx->querybuf,pat,&t,&c))
					rescue = 1;
				else {
					int vi;
					if(nvar < 0)
						nvar = typed_active(ctx) ? typed_variants(
							ctx->rawbuf,ctx->querybuf,var,
							TYPO_TYPED_MAXVAR) : 0;
					for(vi=0;vi<nvar && !rescue;vi++)
						rescue = typed_answers(ctx,pat,&var[vi]);
				}
			}
		}
		tiers[i] = (unsigned char)((tier & 0x0f) | (rescue ? 0x10 : 0));
	}
	return i;
}

// Specify the selected word / learning processing.
// (This API does not name a dictionary; the first dictionary is used.)
void pobox_searchctx_select(PoBoxSearchContext *ctx, POBOX_INT selindex)
{
	UCHAR *p,*w;
	int i;
	Dict *dict;

	if(ctx == NULL) return;
	if(selindex < 0 || selindex >= ctx->ncands) return;

	/* Typo model v1: record the rescue evidence
	 * (see typolearn_note_selection) before the learning
	 * dictionary below absorbs the selection. */
	if(typo_on()) typolearn_note_selection(ctx,selindex);

	w = ctx->cands[selindex];
	p = ctx->candspat[selindex];

	for(i=0;i<ndictionaries;i++){
		dict = &(dictionaries[i]);
		if(dict->poboxdict->type == POBOXDICT_STANDARD){
			pobox_regword(dict->poboxdict,w,p,NULL);
			pobox_regword(dict->poboxdict,w,p,ctx->context);
		}
		return;
	}
}

/////////////////////////////////////////////////////////////////
//
//		$B=i4|2=(B/$B=*N;(BAPI
//
/////////////////////////////////////////////////////////////////

//
// $B=i4|2=(B
//
POBOX_INT pobox_init(void)
{
	pobox_usedict((POBoxDict*)NULL);
	rktable = InitRomaTable();
	return 0;
}

//
// $B=*N;(B
//
void pobox_finish(void)
{
}

//////////////////////////////////////////////////////////////////
#ifdef TEST
main()
{
	UCHAR *cands[100];
	UCHAR *patterns[100];
	int i,n;

	for(i=0;i<100;i++){
		cands[i] = (UCHAR*)malloc(100);
		patterns[i] = (UCHAR*)malloc(100);
	}

	pobox_usedict(NULL);
	pobox_searchmode(0);

	n = pobox_search("\221\235");
	n = pobox_getcands(cands,patterns,0,n);
	for(i=0;i < n;i++){
		printf("cand[%d] = [%s]\n",i,cands[i]);
	}

	n = pobox_search("masu");
	n = pobox_getcands(cands,patterns,0,n);
	for(i=0;i < n;i++){
		printf("cand[%d] = [%s]\n",i,cands[i]);
	}
}
#endif

