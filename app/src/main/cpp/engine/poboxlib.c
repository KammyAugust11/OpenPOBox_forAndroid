//
//	$Date: 2002/02/16 09:15:50 $
//	$Revision: 1.24 $
//
//	POBox APIのUNIX上での実装例
//

#include <stdio.h>
#include <strings.h>
#include <stdlib.h>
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
	int maxentries;		// 辞書サイズ。足りなくなるとmalloc()	で増やす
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
	dict->entry[nth].word = strdup(word);
	dict->entry[nth].pat = strdup(pat);
	dict->entry[nth].context = (context ? strdup(context) : NULL);

	if(nth >= dict->nentries){
		dict->nentries = nth + 1;
	}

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

	if(nth >= dict->nentries) return -1;

#ifndef USEGC
	if(dict->entry[nth].word) free(dict->entry[nth].word);
	if(dict->entry[nth].pat) free(dict->entry[nth].pat);
	if(dict->entry[nth].context) free(dict->entry[nth].context);
#endif
	for(i=nth;i<dict->nentries-1;i++){
		dict->entry[i] = dict->entry[i+1];
	}
	dict->nentries--;

	return 0;
}

//
// 使用する辞書の指定
//
POBOX_INT pobox_usedict(POBoxDict *pbdict)
{
	FILE *f;
	char p[MAXWORDLEN],w[MAXWORDLEN],c[MAXWORDLEN];
	char buf[1000];
	int i,n;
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
			dict->poboxdict = pbdict;
			f = fopen(pbdict->name,"r");
			if(f == NULL) return -1;
			ndictionaries++;
			nwords = 0;
			while(fgets(buf,1000,f)){
				if(buf[0] == '#') continue;
				n = sscanf(buf,"%s\t%s\t%s",p,w,c);
				if(n == 3){
					pobox_regent(pbdict,nwords,w,p,c);
					nwords++;
					continue;
				}
				n = sscanf(buf,"%s\t%s",p,w);
				if(n == 2){
					pobox_regent(pbdict,nwords,w,p,NULL);
					nwords++;
					continue;
				}
			}
			fclose(f);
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
	int i;
	UCHAR *c,*w,*p;
	Dict *dict;

	for(i=0;i<ndictionaries;i++){
		dict = &(dictionaries[i]);
		if(dict->poboxdict == pbdict){
			if(pbdict->type == POBOXDICT_STANDARD){
				f = fopen(pbdict->name,"w");
				if(f == NULL) return -1;
				for(i=0;i< dict->nentries;i++){
					w = dict->entry[i].word;
					p = dict->entry[i].pat;
					c = dict->entry[i].context;
					if(w && *w && p && *p && c && *c){
						fprintf(f,"%s\t%s\t%s\n",p,w,c);
					}
					else if(w && *w && p && *p){
						fprintf(f,"%s\t%s\n",p,w);
					}
				}
				fclose(f);
			}

#ifdef USESARY
		 	else if(dict->poboxdict->type == POBOXDICT_SARY){
				saryer_destroy(dict->saryer);
			}
#endif
		}
	}
	return 0;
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
}

//
// 辞書に単語を登録
//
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

	// 単語学習
	for(i=0;i< dict->nentries;i++){
		if(strcmp(dict->entry[i].word,word)==0 && strcmp(dict->entry[i].pat,pat)==0 &&
		   (dict->entry[i].context == NULL || *(dict->entry[i].context) == '\0'))
			break;
	}
	if(i == dict->nentries){ // 新たに登録
		pobox_regent(pbdict,i,word,pat,NULL);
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
			pobox_regent(pbdict,i,word,pat,context);
		}
		de = dict->entry[i];
		for(j=i-1;j>=0;j--) dict->entry[j+1] = dict->entry[j];
		dict->entry[0] = de;
	}
	return 0;
}

//
// 辞書から単語を削除
//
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
				if(dict->entry[i].word) free(dict->entry[i].word);
				if(dict->entry[i].pat) free(dict->entry[i].pat);
				if(dict->entry[i].context) free(dict->entry[i].context);
			}
		}
#endif
	}
	dict->nentries = j;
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

// Run one asearch scan segment over dict.  With nthreads <= 1 (or
// a small dictionary) this is the original sequential loop, which
// stops as soon as MAXCANDS candidates are collected.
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
		for(i=0;i< dict->nentries;i++){
			if(segkind != SEG_ALL && ctx->ncands >= MAXCANDS) break;
			if(entry_matches(&job,&(dict->entry[i])))
				addcand_ctx(ctx,&(dict->entry[i]));
		}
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
	UCHAR wordbuf[100];
	DicEntry de;
	strcpy(wordbuf,e->word);
	Roma2Kana(pat + strlen(e->pat) - 1, kana, rktable);
	strcat(wordbuf,kana);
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
		for(i=0;i< dict->nentries;i++){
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
	UCHAR kana[MAXWORDLEN];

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
		de.word = kana;
		de.context = NULL;
		addcand_ctx(ctx,&de);
		for(s=kana;*s;s+=2){
			if(*s == 0xa4) *s = 0xa5;
		}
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
printf("dictno = %d\n",dicno);
		dict = &(dictionaries[dicno]);
		if(dict->poboxdict->type == POBOXDICT_STANDARD){
			for(m=1;ctx->ncands< MAXCANDS && m< 2;m++){
				scan_segment(ctx,dict,searchpat,m,SEG_WORD,kanjipat,nthreads);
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
printf("okurigana == pat=[%s]\n",pat);
			if(ctx->ncands == 0 && !ctx->exact && Roma2Kana(pat,kana,rktable)){
				okurigana_segment(ctx,dict,pat,kanjipat,kana,nthreads);
			}
		}
	}

	if(ctx->ncands+3 < MAXCANDS){
		Roma2Kana(pat,kana,rktable);
		de.pat = pat;
		de.word = kana;
		de.context = NULL;
		addcand_ctx(ctx,&de);
		for(s=kana;*s;s+=2){
			if(*s == 0xa4) *s = 0xa5;
		}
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
	if(ctx == NULL) return 0;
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
	if(selindex >= ctx->ncands) return;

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

