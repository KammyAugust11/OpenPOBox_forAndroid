//
//	$Date: 2001/02/12 18:10:50 $
//	$Revision: 1.2 $
//
//	parallel-search branch, Phase 1: pattern state moved into
//	AsearchState (see asearch.h).  The matching algorithm itself
//	is unchanged, byte for byte.
//
#include "asearch.h"

#define INITPAT ((AsearchBits)1 << 63)
#define MAXCHAR ASEARCH_MAXCHAR

#define isupper(c) ((c) >= 'A' && (c) <= 'Z')
#define islower(c) ((c) >= 'a' && (c) <= 'z')
#define toupper(c) ((c) - 'a' + 'A')
#define tolower(c) ((c) - 'A' + 'a')

void asearch_makepat_st(AsearchState *st, unsigned char *pat, int m)
{
	int i;
	AsearchBits mask = INITPAT;

	st->mismatch = m;
	st->epsilon = 0;

	for(i=0;i<MAXCHAR;i++) st->shiftpat[i] = 0;
	for(;*pat;pat++){
		if(*pat == ' '){ // wildcard character
			st->epsilon |= mask;
		}
		else if (*pat == '\003'){
			// A character class runs up to its closing \004.
			// An unclosed one ends with the pattern (the loop
			// used to run past the terminator looking for it).
			for(pat++;*pat && *pat != '\004';pat++){
				st->shiftpat[*pat] |= mask;
				if(isupper(*pat)) st->shiftpat[tolower(*pat)] |= mask;
				if(islower(*pat)) st->shiftpat[toupper(*pat)] |= mask;
			}
			mask >>= 1;
			if(!*pat) break;
		}
		else {
			st->shiftpat[*pat] |= mask;
			if(isupper(*pat)) st->shiftpat[tolower(*pat)] |= mask;
			if(islower(*pat)) st->shiftpat[toupper(*pat)] |= mask;
			mask >>= 1;
		}
	}
	st->acceptpat = mask;
}

//
//	Fast paths (performance).  The general loop below always
//	carries all MAXMISMATCH+1 state rows over the whole text,
//	whatever mismatch count the pattern was made for.  But row k
//	only ever reads rows 0..k, so a search for m mismatches needs
//	rows 0..m alone - and once all of those rows are zero they
//	stay zero for the rest of the text, so the scan can stop.
//	Almost every dictionary entry dies within its first two or
//	three characters this way.  The rows that are computed use
//	exactly the recurrences of the general loop, so the result
//	is identical for every pattern and text.
//
static int asearch_match0(AsearchState *st, register unsigned char *text)
{
	register AsearchBits i0 = INITPAT;
	register AsearchBits e = st->epsilon;
	register AsearchBits mask;

	for(;*text;text++){
		mask = st->shiftpat[*text];
		i0 = (i0 & e) | ((i0 & mask) >> 1);
		if(i0 == 0) return 0;
	}
	return (i0 & st->acceptpat) != 0;
}

static int asearch_match1(AsearchState *st, register unsigned char *text)
{
	register AsearchBits i0 = INITPAT;
	register AsearchBits i1 = 0;
	register AsearchBits e = st->epsilon;
	register AsearchBits mask;

	for(;*text;text++){
		mask = st->shiftpat[*text];
		i1 = (i1 & e) | ((i1 & mask) >> 1) | (i0 >> 1) | i0;
		i0 = (i0 & e) | ((i0 & mask) >> 1);
		i1 |= (i0 >> 1);
		if((i0 | i1) == 0) return 0;
	}
	return (i1 & st->acceptpat) != 0;
}

int asearch_match_st(AsearchState *st, register unsigned char *text)
{
	register AsearchBits i0 = INITPAT;
#if MAXMISMATCH > 0
	register AsearchBits i1=0;
#endif
#if MAXMISMATCH > 1
	register AsearchBits i2=0;
#endif
#if MAXMISMATCH > 2
	register AsearchBits i3=0;
#endif
	register AsearchBits mask;
	register AsearchBits e = st->epsilon;

	if(st->mismatch == 0) return asearch_match0(st,text);
#if MAXMISMATCH > 0
	if(st->mismatch == 1) return asearch_match1(st,text);
#endif

	for(;*text;text++){
		mask = st->shiftpat[*text];
#if MAXMISMATCH > 2
		i3 = (i3 & e) | ((i3 & mask) >> 1) | (i2 >> 1) | i2;
#endif
#if MAXMISMATCH > 1
		i2 = (i2 & e) | ((i2 & mask) >> 1) | (i1 >> 1) | i1;
#endif
#if MAXMISMATCH > 0
		i1 = (i1 & e) | ((i1 & mask) >> 1) | (i0 >> 1) | i0;
#endif
		i0 = (i0 & e) | ((i0 & mask) >> 1);
#if MAXMISMATCH > 0
		i1 |= (i0 >> 1);
#endif
#if MAXMISMATCH > 1
		i2 |= (i1 >> 1);
#endif
#if MAXMISMATCH > 2
		i3 |= (i2 >> 1);
#endif
	}
	switch(st->mismatch){
		/* != 0: the result is an int, and the accepting bit of a
		 * 64-bit state can lie above bit 31. */
		case 0: return (i0 & st->acceptpat) != 0;
		case 1: return (i1 & st->acceptpat) != 0;
		case 2: return (i2 & st->acceptpat) != 0;
		case 3: return (i3 & st->acceptpat) != 0;
		default: return 0;
	}
}

//
//	Legacy entry points on one shared state (not thread-safe).
//
static AsearchState legacy_state;

void asearch_makepat(unsigned char *pattern, int ambig)
{
	asearch_makepat_st(&legacy_state, pattern, ambig);
}

int asearch_match(unsigned char *text)
{
	return asearch_match_st(&legacy_state, text);
}
