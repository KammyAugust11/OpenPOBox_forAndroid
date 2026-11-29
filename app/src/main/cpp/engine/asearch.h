//
//	$Date: 2001/02/12 18:10:50 $
//	$Revision: 1.2 $
//
//	parallel-search branch, Phase 1: the pattern state that used to
//	live in file-static variables now lives in an AsearchState, so
//	independent searches can proceed in parallel.  The legacy
//	asearch_makepat()/asearch_match() entry points keep using one
//	shared state and are NOT thread-safe, exactly as before.
//
#ifndef _ASEARCH_H_
#define _ASEARCH_H_

#define MAXMISMATCH 3

#define ASEARCH_MAXCHAR 0x100

typedef struct {
	int mismatch;
	unsigned int epsilon;
	unsigned int acceptpat;
	unsigned int shiftpat[ASEARCH_MAXCHAR];
} AsearchState;

void asearch_makepat_st(AsearchState *st, unsigned char *pattern, int ambig);
int asearch_match_st(AsearchState *st, unsigned char *text);

void asearch_makepat(unsigned char *pattern, int ambig);
int asearch_match(unsigned char *text);
#endif
