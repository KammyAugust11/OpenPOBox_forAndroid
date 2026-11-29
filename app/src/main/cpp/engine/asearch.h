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

//
//	The pattern state is a bit vector with one bit per pattern
//	character.  It used to be an unsigned int seeded at 0x4000
//	(15 usable bits), so any pattern of 15+ characters produced
//	acceptpat == 0 and could never match: long readings silently
//	returned no dictionary candidate at all.  The state is now 64
//	bits wide, seeded at the top bit: patterns of up to
//	ASEARCH_MAXPATLEN characters match; the algorithm is unchanged.
//
typedef unsigned long long AsearchBits;
#define ASEARCH_MAXPATLEN 63

typedef struct {
	int mismatch;
	AsearchBits epsilon;
	AsearchBits acceptpat;
	AsearchBits shiftpat[ASEARCH_MAXCHAR];
} AsearchState;

void asearch_makepat_st(AsearchState *st, unsigned char *pattern, int ambig);
int asearch_match_st(AsearchState *st, unsigned char *text);

void asearch_makepat(unsigned char *pattern, int ambig);
int asearch_match(unsigned char *text);
#endif
