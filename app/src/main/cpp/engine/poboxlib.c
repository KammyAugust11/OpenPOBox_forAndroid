//
//	$Date: 2002/02/16 09:15:50 $
//	$Revision: 1.24 $
//
//	POBox APIのUNIX上での実装例
//

#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <unistd.h>
#include "asearch.h"
#include "romakana.h"
#include "poboxlib.h"

#ifndef POBOX_NO_PARALLEL
#include <pthread.h>
#define POBOX_PARALLEL 1
#endif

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
//	簡単のためBoehm GCを使用している。
//	Boehm GCライブラリを使用すると、割り当てた領域は
//	自動的にFreeされるので、
//	free()の必要が無いmalloc()やstrdup()を使うことができる。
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
//		辞書操作API
//
/////////////////////////////////////////////////////////////////

typedef struct { // 辞書エントリ
	char *pat;
	char *word;
	char *context;
} DicEntry;

typedef struct Dict Dict;
struct Dict {
	POBoxDict *poboxdict;
	//
	// 学習辞書のためのエントリ
	// 
	DicEntry *entry;	// 辞書データ
	int nentries;		// 辞書のエントリ数
	int generation;		// bumped on every change to entry[] (see pbconv.c)
	int maxentries;		// 辞書サイズ。足りなくなるとmalloc()	で増やす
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
#ifdef USESARY
	//
	// Saryのためのエントリ
	//
	Saryer *saryer;
#endif
#ifdef USELOOKUP
	//
	// Trie検索のためのエントリ
	//
	Lookup *lookup;
#endif
};

#define MAXDICTIONARIES 10
static Dict dictionaries[MAXDICTIONARIES];
static int ndictionaries = 0;	// 辞書数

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
// 登録単語数の取得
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
// n番目のエントリに単語を登録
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

	// 新しいエントリを登録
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
// n番目のエントリ単語を取得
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
// n番目の登録単語の削除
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
// 使用する辞書の指定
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
			// 優先度を変えるべきかも ***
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
// 辞書セーブ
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
// 使用可能な辞書リストの取得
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
// 辞書の属性を設定
//
POBOX_INT pobox_setattr(POBoxDict *dict, POBoxDict *newdict)
{
	return 0;	/* not implemented (the original returned nothing) */
}

//
// 辞書に単語を登録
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

	// 単語学習
	for(i=0;i< dict->nentries;i++){
		if(strcmp(dict->entry[i].word,word)==0 && strcmp(dict->entry[i].pat,pat)==0 &&
		   (dict->entry[i].context == NULL || *(dict->entry[i].context) == '\0'))
			break;
	}
	if(i == dict->nentries){ // 新たに登録
		if(pobox_regent(pbdict,i,word,pat,NULL) < 0) return -1;
	}
//printf("i=%d\n",i);
	de = dict->entry[i];
	for(j=i-1;j>=0;j--) dict->entry[j+1] = dict->entry[j];
	dict->entry[0] = de;

	// 例文学習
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
// 辞書から単語を削除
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
//		検索API
//
/////////////////////////////////////////////////////////////////

#define MAXCANDS 40

//
//	Search context (parallel-search branch, Phase 1).
//	Everything pobox_search() used to keep in file-static variables
//	(the candidate list, the search mode, the context string and
//	the asearch pattern state) now lives in this struct, so that
//	searches no longer share mutable state.  The legacy API runs
//	on default_ctx and behaves exactly as before.
//
struct PoBoxSearchContext {
	UCHAR *cands[MAXCANDS];
	UCHAR *candspat[MAXCANDS];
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
	if(ctx->ncands >= MAXCANDS) return -1;	/* the original wrote past the array here */
	ctx->cands[ctx->ncands] = strdup(de->word);
	ctx->candspat[ctx->ncands] = strdup(de->pat);
	ctx->ncands++;
	return (ctx->ncands >= MAXCANDS ? -1 : 0);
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
// 単語検索
//
/////////////////////////////////////////////////////////////////
//
//	Parallel dictionary scan (parallel-search branch, Phase 2).
//
//	A scan segment is one pass over a dictionary's entries with
//	one fixed asearch pattern.  Sequentially, matches are fed to
//	addcand_ctx() in entry order until MAXCANDS is reached.  In
//	parallel, each worker collects the matching entry indices of
//	its own entry range with a private AsearchState, and the
//	caller replays them to addcand_ctx() in dictionary order.
//	Either way the resulting candidate list is identical:
//	dictionary order (= priority) and the "first MAXCANDS
//	candidates win" rule are preserved.  Only the search is
//	parallelised; registration and learning stay serial.
//
/////////////////////////////////////////////////////////////////

#define SEG_WORD	0	// entries without context, match on pat (or word)
#define SEG_CONTEXT	1	// entries with context + context suffix match
#define SEG_ALL		2	// all entries, match on pat only
#define SEG_OKURIGANA	3	// okurigana predicate (no asearch)

#define MAXSCANTHREADS 64

typedef struct {
	Dict *dict;
	int segkind;
	AsearchState astate;
	int kanjipat;
	const UCHAR *context;
	int clen;
	UCHAR *pat;		// query pattern (SEG_OKURIGANA only)
	int start, end;
	int *hits;
	int nhits;
} ScanJob;

static int
okurigana_matches(UCHAR *pat, DicEntry *e, int kanjipat)
{
	UCHAR *s = e->pat;
	int len = strlen(s);
	if(len == 0) return 0;	/* the original read s[-1] here */
	return strncmp(pat,s,len)==0 &&
		consonant(s[len-1]) &&
		(!kanjipat) &&
		(e->word[0] & 0x80);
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

#ifdef POBOX_PARALLEL
static void *
scan_worker(void *arg)
{
	ScanJob *job = (ScanJob*)arg;
	int i;
	job->nhits = 0;
	for(i=job->start;i<job->end;i++){
		if(entry_matches(job, &(job->dict->entry[i])))
			job->hits[job->nhits++] = i;
	}
	return NULL;
}

// Split tmpl's entry range across nthreads workers and run them.
// On return, jobs[0..n-1] hold per-range hit lists (caller frees
// each jobs[t].hits).  Returns the effective worker count.
static int
parallel_collect(ScanJob *tmpl, int nthreads, ScanJob *jobs)
{
	pthread_t th[MAXSCANTHREADS];
	int started[MAXSCANTHREADS];
	int t, n = tmpl->dict->nentries;
	if(nthreads > MAXSCANTHREADS) nthreads = MAXSCANTHREADS;
	for(t=0;t<nthreads;t++){
		int len;
		jobs[t] = *tmpl;
		jobs[t].start = (int)((long)n * t / nthreads);
		jobs[t].end = (int)((long)n * (t+1) / nthreads);
		len = jobs[t].end - jobs[t].start;
		jobs[t].hits = (int*)malloc(sizeof(int) * (len > 0 ? len : 1));
		jobs[t].nhits = 0;
		started[t] = 0;
		if(jobs[t].hits == NULL){ jobs[t].end = jobs[t].start; continue; }
		if(pthread_create(&th[t],NULL,scan_worker,&jobs[t]) == 0)
			started[t] = 1;
		else
			scan_worker(&jobs[t]);	// fall back to inline work
	}
	for(t=0;t<nthreads;t++)
		if(started[t]) pthread_join(th[t],NULL);
	return nthreads;
}
#endif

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
			if(ctx->ncands >= MAXCANDS) break;
			i = dict->ctxlist[k];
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
		if(hf.usable){
			const UCHAR *h = dict->head;
			int n = dict->nentries, ncls = hf.ncls;
			for(i=0;i<n;i++,h+=2){
				if(segkind != SEG_ALL && ctx->ncands >= MAXCANDS) break;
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
		if(segkind != SEG_ALL && ctx->ncands >= MAXCANDS) break;
		if(entry_matches(job,&(dict->entry[i])))
			addcand_ctx(ctx,&(dict->entry[i]));
	}
}

// Run one asearch scan segment over dict.  With nthreads <= 1 (or
// a small dictionary) this is the sequential scan, which stops as
// soon as MAXCANDS candidates are collected.
static void
scan_segment(PoBoxSearchContext *ctx, Dict *dict, UCHAR *searchpat,
	int mismatch, int segkind, int kanjipat, int nthreads)
{
	int i;
	ScanJob job;
	asearch_makepat_st(&ctx->asearch,searchpat,mismatch);
	job.dict = dict; job.segkind = segkind; job.astate = ctx->asearch;
	job.kanjipat = kanjipat;
	job.context = ctx->context; job.clen = strlen(ctx->context);
	job.pat = NULL;
	if(nthreads <= 1 || dict->nentries < 8192){
		scan_sequential(ctx,dict,&job,segkind,kanjipat);
		return;
	}
#ifdef POBOX_PARALLEL
	{
		ScanJob jobs[MAXSCANTHREADS];
		int t, nworkers;
		nworkers = parallel_collect(&job,nthreads,jobs);
		for(t=0;t<nworkers;t++){
			for(i=0;i<jobs[t].nhits && ctx->ncands < MAXCANDS;i++)
				addcand_ctx(ctx,&(dict->entry[jobs[t].hits[i]]));
			free(jobs[t].hits);
		}
	}
#endif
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

// The okurigana scan segment (no asearch; see search_impl).
static void
okurigana_segment(PoBoxSearchContext *ctx, Dict *dict, UCHAR *pat,
	int kanjipat, UCHAR *kana, int nthreads)
{
	int i;
	if(nthreads <= 1 || dict->nentries < 8192){
		/* An entry's pattern must be a prefix of pat to match
		 * (okurigana_matches), so its first byte must be pat's:
		 * test that on the compact head[] array first (see
		 * "Scan acceleration"). */
		dict_head_refresh(dict);
		for(i=0;i< dict->nentries;i++){
			if(dict->head_valid && dict->head[2*i] != pat[0]) continue;
			if(okurigana_matches(pat,&(dict->entry[i]),kanjipat))
				okurigana_add(ctx,dict,i,pat,kana);
		}
		return;
	}
#ifdef POBOX_PARALLEL
	{
		ScanJob tmpl, jobs[MAXSCANTHREADS];
		int t, nworkers;
		memset(&tmpl,0,sizeof(tmpl));
		tmpl.dict = dict; tmpl.segkind = SEG_OKURIGANA;
		tmpl.kanjipat = kanjipat; tmpl.pat = pat;
		nworkers = parallel_collect(&tmpl,nthreads,jobs);
		for(t=0;t<nworkers;t++){
			for(i=0;i<jobs[t].nhits && ctx->ncands < MAXCANDS;i++)
				okurigana_add(ctx,dict,jobs[t].hits[i],pat,kana);
			free(jobs[t].hits);
		}
	}
#endif
}

static POBOX_INT
search_impl(PoBoxSearchContext *ctx, UCHAR *pat, int nthreads)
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


	if(pat == NULL || strlen(pat) > 100)
		return 0;

#ifndef USEGC
	for(i=0;i<ctx->ncands;i++){
		if(ctx->cands[i]) free(ctx->cands[i]);
		if(ctx->candspat[i]) free(ctx->candspat[i]);
	}
#endif
	ctx->ncands = 0;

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
	for(dicno=0;dicno<ndictionaries && ctx->ncands < MAXCANDS; dicno++){
		dict = &(dictionaries[dicno]);
		if(dict->poboxdict->type == POBOXDICT_STANDARD){
			// Build the search pattern for asearch
			sprintf(searchpat,"%s%s",pat,ctx->exact ? "" : " ");
			// Example-sentence (context) search
			if(clen = strlen(ctx->context)){
				scan_segment(ctx,dict,searchpat,0,SEG_CONTEXT,kanjipat,nthreads);
			}
			// Word search
			if(ctx->ncands < MAXCANDS){
				scan_segment(ctx,dict,searchpat,0,SEG_WORD,kanjipat,nthreads);
			}
		}
#ifdef USESARY
		else if(dict->poboxdict->type == POBOXDICT_SARY){
			sprintf(searchpat,"%s%s",pat,ctx->exact ? "\t" : "");
			if(saryer_search(dict->saryer,searchpat)) {
				gchar *line, *s;
				saryer_sort_occurrences(dict->saryer);
				for(;(line = saryer_get_next_line(dict->saryer)) && ctx->ncands < MAXCANDS;){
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
				for(;(line = lookup_get_next_line(dict->lookup)) && ctx->ncands < MAXCANDS;){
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

	// Approximate search
	for(dicno=0;dicno<ndictionaries && ctx->ncands < MAXCANDS; dicno++){
		dict = &(dictionaries[dicno]);
		if(dict->poboxdict->type == POBOXDICT_STANDARD){
			/* Rebuild the search pattern per dictionary: the
			 * spaced-pattern retry below rewrites searchpat
			 * in place, and that rewrite must not leak into
			 * the next dictionary's approximate search (the
			 * spaced form acts as a subsequence query whose
			 * hits then suppress the okurigana search). */
			sprintf(searchpat,"%s%s",pat,ctx->exact ? "" : " ");
			if(approx_pass_enabled){
				for(m=1;ctx->ncands< MAXCANDS && m< 2;m++){
					scan_segment(ctx,dict,searchpat,m,SEG_WORD,kanjipat,nthreads);
				}
			}
			// If no candidate was found, change the pattern and retry
			if(ctx->ncands == 0 && !kanjipat){
				for(p=searchpat,s=pat;*s;s++){ // 'dsg' => 'd s g ', etc.
					*p++ = *s;
					*p++ = ' ';
				}
				*p = '\0';
				scan_segment(ctx,dict,searchpat,0,SEG_ALL,kanjipat,nthreads);
			}
			// Simple okurigana search
			if(ctx->ncands == 0 && !ctx->exact && Roma2Kana(pat,kana,rktable)){
				okurigana_segment(ctx,dict,pat,kanjipat,kana,nthreads);
			}
		}
	}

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

	return ctx->ncands;
}

//
//	Word search (legacy entry point: default context, sequential)
//
POBOX_INT pobox_search(UCHAR *pat)
{
	return search_impl(&default_ctx,pat,1);
}

POBOX_INT pobox_search_ctx(PoBoxSearchContext *ctx, UCHAR *pat)
{
	if(ctx == NULL) return 0;
	return search_impl(ctx,pat,1);
}

POBOX_INT pobox_search_par(UCHAR *pat, int nthreads)
{
	return search_impl(&default_ctx,pat,nthreads);
}

POBOX_INT pobox_search_ctx_par(PoBoxSearchContext *ctx, UCHAR *pat, int nthreads)
{
	if(ctx == NULL) return 0;
	return search_impl(ctx,pat,nthreads);
}

//
// インデクスを指定して検索結果の単語を得る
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
// コンテクストの指定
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
// 候補学習を指令
//
void pobox_select(POBOX_INT selindex)
{
	pobox_searchctx_select(&default_ctx,selindex);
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
//		初期化/終了API
//
/////////////////////////////////////////////////////////////////

//
// 初期化
//
POBOX_INT pobox_init(void)
{
	pobox_usedict((POBoxDict*)NULL);
	rktable = InitRomaTable();
	return 0;
}

//
// 終了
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

