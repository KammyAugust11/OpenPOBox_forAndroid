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
//	With the conversion lexicon (pblex.bin, see pblex.h) loaded,
//	the conversion uses the lexicon's word and connection costs;
//	without it, it falls back to the simple model built on the
//	POBox dictionary alone.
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

// Load the conversion lexicon.  Returns 0 on success; on failure
// conversion keeps working on the simple model.
int pbconv_open_lexicon(const char *path);
// Entries of the loaded lexicon, -1 when none is loaded.
int pbconv_lexicon_entries(void);

// Convert a romaji reading.  context is the last committed word
// (UTF-8, may be NULL/empty) and context_rid its class id as
// reported by pbconv_cand_rid() / pbconv_word_rid() (<= 0 when
// unknown).  Returns the number of candidates, valid until the
// next pbconv_convert() call.
int pbconv_convert(const unsigned char *roma, const unsigned char *context,
	int context_rid);

// 1 when the best whole conversion should be shown ahead of the
// engine's predictive candidates (see pbconv.c).
int pbconv_leads(void);

const unsigned char *pbconv_cand_word(int i);
int pbconv_cand_kind(int i);
// Number of romaji characters (of the reading as passed in) the
// candidate consumes.
int pbconv_cand_consumed(int i);

// Class id of the candidate's last word (-1 = unknown): pass it
// as context_rid once the candidate has been committed.
int pbconv_cand_rid(int i);
// Class id of a word given its romaji reading (roma NULL/empty:
// a kana word read as written); -1 when it cannot be told.
int pbconv_word_rid(const unsigned char *word, const unsigned char *roma);

// Next-word candidates to offer right after a commit: context
// is the last committed word, committed the text committed so
// far (its end is what set phrases are matched against),
// context_rid the last word's class id.  Returns the number of
// candidates, valid until the next pbconv_next() call.
int pbconv_next(const unsigned char *context, const unsigned char *committed,
	int context_rid);
const unsigned char *pbconv_next_word(int i);
// Romaji reading the word was learned under ("" unless the
// candidate is a learned pair).
const unsigned char *pbconv_next_reading(int i);
int pbconv_next_rid(int i);

// The candidate's segments, for learning.
int pbconv_cand_nsegs(int i);
const unsigned char *pbconv_seg_word(int i, int s);
// Reading of the segment in the dictionary's romaji convention.
const unsigned char *pbconv_seg_reading(int i, int s);
// 0 for segments not worth learning: text that came from no
// dictionary (left as typed), particles and endings in kana.
int pbconv_seg_learnable(int i, int s);

#endif
