//
//	pbconv - sentence (multi-word) conversion on top of the
//	POBox dictionaries.
//
//	POBox itself is a predictive engine: it looks one reading up
//	in the dictionary and offers the words that start with it.
//	It has no notion of a sentence, so a reading made of several
//	words ("kyouhaiitenkidesune") finds nothing.  pbconv adds
//	that missing piece: it splits the reading into dictionary
//	words with a minimum-cost path search (Viterbi) and returns
//	the best whole-sentence conversions plus the candidates for
//	the first segment.  See pbconv.c for the model.
//
#ifndef _PBCONV_H_
#define _PBCONV_H_

// Candidate kinds
#define PBCONV_WHOLE	0	// converts the whole reading
#define PBCONV_PARTIAL	1	// converts everything before an unfinished tail
#define PBCONV_HEAD	2	// converts the first segment only

// Longest reading (romaji characters) the converter accepts.
#define PBCONV_MAXROMA 400

// Build (or refresh) the kana index of every loaded dictionary.
// Call once after the dictionaries are loaded; conversion also
// refreshes stale indexes by itself.
void pbconv_prepare(void);

// Romaji -> hiragana (UTF-8), same rules as Roma2Kana() but
// without its length limit.  Returns the output length.
int pbconv_roma2kana_utf8(const unsigned char *roma,
	unsigned char *out, int outcap);

// Convert a romaji reading.  context is the last committed text
// (UTF-8, may be NULL/empty).  Returns the number of candidates,
// valid until the next pbconv_convert() call.
int pbconv_convert(const unsigned char *roma, const unsigned char *context);

// 1 when the best whole conversion should be shown ahead of the
// engine's predictive candidates (see pbconv.c).
int pbconv_leads(void);

const unsigned char *pbconv_cand_word(int i);
int pbconv_cand_kind(int i);
// Number of romaji characters (of the reading as passed in) the
// candidate consumes.
int pbconv_cand_consumed(int i);

// The candidate's segments, for learning.
int pbconv_cand_nsegs(int i);
const unsigned char *pbconv_seg_word(int i, int s);
// Reading of the segment in the dictionary's romaji convention.
const unsigned char *pbconv_seg_reading(int i, int s);
// 0 for segments that came from no dictionary (left as typed).
int pbconv_seg_learnable(int i, int s);

#endif
