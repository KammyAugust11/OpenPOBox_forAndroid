//
//	$Date: 2001/02/12 18:10:50 $
//	$Revision: 1.2 $
//
//	parallel-search branch, Phase 1: pattern state moved into
//	AsearchState (see asearch.h).  The matching algorithm itself
//	is unchanged, byte for byte.
//
#include "asearch.h"

#define INITPAT 0x4000
#define MAXCHAR ASEARCH_MAXCHAR

#define isupper(c) ((c) >= 'A' && (c) <= 'Z')
#define islower(c) ((c) >= 'a' && (c) <= 'z')
#define toupper(c) ((c) - 'a' + 'A')
#define tolower(c) ((c) - 'A' + 'a')

void asearch_makepat_st(AsearchState *st, unsigned char *pat, int m)
{
	int i;
	unsigned int mask = INITPAT;

	st->mismatch = m;
	st->epsilon = 0;

	for(i=0;i<MAXCHAR;i++) st->shiftpat[i] = 0;
	for(;*pat;pat++){
		if(*pat == ' '){ // wildcard character
			st->epsilon |= mask;
		}
		else if (*pat == '\003'){
			for(pat++;*pat != '\004';pat++){
				st->shiftpat[*pat] |= mask;
				if(isupper(*pat)) st->shiftpat[tolower(*pat)] |= mask;
				if(islower(*pat)) st->shiftpat[toupper(*pat)] |= mask;
			}
			mask >>= 1;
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

int asearch_match_st(AsearchState *st, register unsigned char *text)
{
	register unsigned int i0 = INITPAT;
#if MAXMISMATCH > 0
	register unsigned int i1=0;
#endif
#if MAXMISMATCH > 1
	register unsigned int i2=0;
#endif
#if MAXMISMATCH > 2
	register unsigned int i3=0;
#endif
	register unsigned int mask;
	register unsigned int e = st->epsilon;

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
		case 0: return (i0 & st->acceptpat);
		case 1: return (i1 & st->acceptpat);
		case 2: return (i2 & st->acceptpat);
		case 3: return (i3 & st->acceptpat);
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
