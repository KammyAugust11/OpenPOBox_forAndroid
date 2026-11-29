//
//	pblex.c - the conversion lexicon.  See pblex.h for the purpose
//	and the file format.
//
//	The file is mapped read-only and used in place: nothing is
//	parsed or copied at startup.  Because every lookup follows
//	offsets stored in the file, pblex_open() checks all of them
//	once, so a truncated or damaged file is refused as a whole
//	instead of being read out of bounds later.
//
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include "pblex.h"

typedef unsigned char UC;

#define HEADER_WORDS	24
#define HEADER_SIZE	(8 + 4 * HEADER_WORDS)
#define NSECTIONS	14

static const char magic[8] = { 'P','B','L','X','0','0','0','2' };

static struct {
	int ready;
	void *map;
	size_t maplen;
	uint32_t nkeys, nent, dim, scale;
	uint32_t keypool_len, strpool_len, nnext, nzq, nzqc;
	const uint32_t *key_off, *key_first;
	const UC *keypool;
	const uint32_t *e_surf;
	const uint16_t *e_lid, *e_rid, *e_cost;
	const UC *strpool;
	const UC *matrix;
	const uint32_t *next_off, *next_items;
	const uint32_t *zq_rules, *zq_cands;
	const UC *id_flags;
} lx;

// The file is little-endian and is used in place, which is only
// right on a little-endian machine (every Android ABI is one).
static int host_little_endian(void)
{
	const uint32_t one = 1;
	return *(const UC*)&one == 1;
}

static int str_ok(uint32_t off)
{
	// The pool ends in a NUL (checked at open), so any offset
	// inside it starts a terminated string.
	return off < lx.strpool_len;
}

static int validate(const UC *base, size_t size)
{
	uint32_t h[HEADER_WORDS], need[NSECTIONS], i;
	const uint32_t *off;
	uint64_t dim2;

	if(size < HEADER_SIZE || memcmp(base, magic, 8) != 0) return -1;
	memcpy(h, base + 8, sizeof(h));
	if(h[0] != size) return -1;
	lx.nkeys = h[1]; lx.nent = h[2]; lx.dim = h[3]; lx.scale = h[4];
	lx.keypool_len = h[5]; lx.strpool_len = h[6];
	lx.nnext = h[7]; lx.nzq = h[8]; lx.nzqc = h[9];
	off = h + 10;

	// Counts are bounded well below what could overflow the size
	// arithmetic that follows.
	if(lx.nkeys == 0 || lx.nkeys > 50000000u) return -1;
	if(lx.nent == 0 || lx.nent > 50000000u) return -1;
	if(lx.dim == 0 || lx.dim > 16384u) return -1;
	if(lx.scale == 0 || lx.scale > 1000u) return -1;
	if(lx.nnext > 50000000u || lx.nzq > 1000000u || lx.nzqc > 50000000u) return -1;
	if(lx.strpool_len == 0 || lx.strpool_len > size) return -1;
	if(lx.keypool_len > size) return -1;
	dim2 = (uint64_t)lx.dim * lx.dim;
	if(dim2 > size) return -1;
	if(PBLEX_ID_NOUN >= lx.dim) return -1;

	need[0] = 4 * (lx.nkeys + 1);
	need[1] = 4 * (lx.nkeys + 1);
	need[2] = lx.keypool_len;
	need[3] = 4 * lx.nent;
	need[4] = 2 * lx.nent;
	need[5] = 2 * lx.nent;
	need[6] = 2 * lx.nent;
	need[7] = lx.strpool_len;
	need[8] = (uint32_t)dim2;
	need[9] = 4 * (lx.dim + 1);
	need[10] = 8 * lx.nnext;
	need[11] = 12 * lx.nzq;
	need[12] = 4 * lx.nzqc;
	need[13] = lx.dim;
	for(i=0;i<NSECTIONS;i++){
		if(off[i] % 4 != 0 || off[i] < HEADER_SIZE || off[i] > size) return -1;
		if(need[i] > size - off[i]) return -1;
	}
	lx.key_off = (const uint32_t*)(base + off[0]);
	lx.key_first = (const uint32_t*)(base + off[1]);
	lx.keypool = base + off[2];
	lx.e_surf = (const uint32_t*)(base + off[3]);
	lx.e_lid = (const uint16_t*)(base + off[4]);
	lx.e_rid = (const uint16_t*)(base + off[5]);
	lx.e_cost = (const uint16_t*)(base + off[6]);
	lx.strpool = base + off[7];
	lx.matrix = base + off[8];
	lx.next_off = (const uint32_t*)(base + off[9]);
	lx.next_items = (const uint32_t*)(base + off[10]);
	lx.zq_rules = (const uint32_t*)(base + off[11]);
	lx.zq_cands = (const uint32_t*)(base + off[12]);
	lx.id_flags = base + off[13];

	if(lx.strpool[lx.strpool_len - 1] != '\0') return -1;

	// Keys: offsets and first-entry numbers rise, every key is
	// 1..PBLEX_MAXKEY known kana codes, keys are strictly sorted.
	if(lx.key_off[0] != 0 || lx.key_first[0] != 0) return -1;
	if(lx.key_off[lx.nkeys] != lx.keypool_len) return -1;
	if(lx.key_first[lx.nkeys] != lx.nent) return -1;
	for(i=0;i<lx.nkeys;i++){
		uint32_t a = lx.key_off[i], b = lx.key_off[i+1], j;
		if(b <= a || b > lx.keypool_len || b - a > PBLEX_MAXKEY) return -1;
		if(lx.key_first[i+1] <= lx.key_first[i]) return -1;
		if(lx.key_first[i+1] > lx.nent) return -1;
		for(j=a;j<b;j++)
			if(lx.keypool[j] == 0 || lx.keypool[j] > PBLEX_KANA_MAX) return -1;
		if(i > 0){
			uint32_t pa = lx.key_off[i-1], pl = a - pa, l = b - a;
			int c = memcmp(lx.keypool + pa, lx.keypool + a, pl < l ? pl : l);
			if(c > 0 || (c == 0 && pl >= l)) return -1;
		}
	}
	for(i=0;i<lx.nent;i++){
		uint32_t s = lx.e_surf[i];
		if(s != PBLEX_SURF_SAME && s != PBLEX_SURF_KATA && !str_ok(s)) return -1;
		if(lx.e_lid[i] >= lx.dim || lx.e_rid[i] >= lx.dim) return -1;
	}
	if(lx.next_off[0] != 0 || lx.next_off[lx.dim] != lx.nnext) return -1;
	for(i=0;i<lx.dim;i++)
		if(lx.next_off[i+1] < lx.next_off[i] || lx.next_off[i+1] > lx.nnext) return -1;
	for(i=0;i<lx.nnext;i++)
		if(!str_ok(lx.next_items[2*i]) || lx.next_items[2*i+1] >= lx.dim) return -1;
	for(i=0;i<lx.nzq;i++){
		uint32_t first = lx.zq_rules[3*i+1], n = lx.zq_rules[3*i+2];
		if(!str_ok(lx.zq_rules[3*i])) return -1;
		if(first > lx.nzqc || n > lx.nzqc - first) return -1;
	}
	for(i=0;i<lx.nzqc;i++)
		if(!str_ok(lx.zq_cands[i])) return -1;
	return 0;
}

int pblex_open(const char *path)
{
	struct stat st;
	void *map;
	int fd;

	pblex_close();
	if(path == NULL || !host_little_endian()) return -1;
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if(fd < 0) return -1;
	if(fstat(fd, &st) != 0 || st.st_size < HEADER_SIZE ||
	   (uint64_t)st.st_size > 0x7FFFFFFFu){
		close(fd);
		return -1;
	}
	map = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
	close(fd);
	if(map == MAP_FAILED) return -1;
	lx.map = map;
	lx.maplen = (size_t)st.st_size;
	if(validate((const UC*)map, lx.maplen) != 0){
		pblex_close();
		return -1;
	}
	lx.ready = 1;
	return 0;
}

void pblex_close(void)
{
	if(lx.map) munmap(lx.map, lx.maplen);
	memset(&lx, 0, sizeof(lx));
}

int pblex_ready(void)
{
	return lx.ready;
}

unsigned int pblex_nentries(void)
{
	return lx.ready ? lx.nent : 0;
}

int pblex_dim(void)
{
	return lx.ready ? (int)lx.dim : 0;
}

int pblex_kana_code(const UC *s)
{
	unsigned int cp;
	if(s[0] != 0xE3 || (s[1] & 0xC0) != 0x80 || (s[2] & 0xC0) != 0x80) return 0;
	cp = ((s[0] & 0x0F) << 12) | ((s[1] & 0x3F) << 6) | (s[2] & 0x3F);
	if(cp >= 0x3041 && cp <= 0x3096) return (int)(cp - 0x3040);
	if(cp == 0x30FC) return PBLEX_KANA_MAX;
	return 0;
}

int pblex_conn(int rid, int lid)
{
	if(!lx.ready || rid < 0 || lid < 0 ||
	   (uint32_t)rid >= lx.dim || (uint32_t)lid >= lx.dim) return 0;
	return (int)lx.matrix[(size_t)rid * lx.dim + lid] * (int)lx.scale;
}

int pblex_id_flags(int id)
{
	if(!lx.ready || id < 0 || (uint32_t)id >= lx.dim) return 0;
	return lx.id_flags[id];
}

/////////////////////////////////////////////////////////////////
//
//	Key ranges
//
/////////////////////////////////////////////////////////////////

// Kana code of key k at position depth, -1 when the key ends
// there (a shorter key sorts before every longer one).
static int key_at(uint32_t k, int depth)
{
	uint32_t a = lx.key_off[k], b = lx.key_off[k+1];
	return (uint32_t)depth < b - a ? lx.keypool[a + depth] : -1;
}

void pblex_range_all(PbLexRange *r)
{
	r->lo = 0;
	r->hi = lx.ready ? lx.nkeys : 0;
	r->depth = 0;
}

int pblex_range_step(PbLexRange *r, int code)
{
	uint32_t lo, hi, a, b;
	if(!lx.ready || r->lo >= r->hi || code <= 0 || code > PBLEX_KANA_MAX ||
	   r->depth >= PBLEX_MAXKEY){
		r->hi = r->lo;
		return 0;
	}
	// First key whose kana at depth is >= code ...
	lo = r->lo; hi = r->hi;
	while(lo < hi){
		uint32_t mid = lo + (hi - lo) / 2;
		if(key_at(mid, r->depth) < code) lo = mid + 1; else hi = mid;
	}
	a = lo;
	// ... and the first one where it is > code.
	hi = r->hi;
	while(lo < hi){
		uint32_t mid = lo + (hi - lo) / 2;
		if(key_at(mid, r->depth) <= code) lo = mid + 1; else hi = mid;
	}
	b = lo;
	r->lo = a; r->hi = b; r->depth++;
	return a < b;
}

int pblex_range_exact(const PbLexRange *r, unsigned int *first,
	unsigned int *count)
{
	*first = 0; *count = 0;
	if(!lx.ready || r->lo >= r->hi || r->depth == 0) return 0;
	// The key equal to the prefix, if present, is the first of
	// its range.
	if(lx.key_off[r->lo+1] - lx.key_off[r->lo] != (uint32_t)r->depth) return 0;
	*first = lx.key_first[r->lo];
	*count = lx.key_first[r->lo+1] - lx.key_first[r->lo];
	return 1;
}

int pblex_range_longer_cost(const PbLexRange *r, int maxkeys)
{
	uint32_t k;
	int best = -1, n = 0;
	if(!lx.ready) return -1;
	for(k=r->lo; k<r->hi && n<maxkeys; k++){
		int c;
		if(lx.key_off[k+1] - lx.key_off[k] <= (uint32_t)r->depth) continue;
		n++;
		c = lx.e_cost[lx.key_first[k]];	// entries are sorted by cost
		if(best < 0 || c < best) best = c;
	}
	return best;
}

/////////////////////////////////////////////////////////////////
//
//	Entries
//
/////////////////////////////////////////////////////////////////

int pblex_ent_lid(unsigned int e)
{
	return (lx.ready && e < lx.nent) ? lx.e_lid[e] : 0;
}

int pblex_ent_rid(unsigned int e)
{
	return (lx.ready && e < lx.nent) ? lx.e_rid[e] : 0;
}

int pblex_ent_cost(unsigned int e)
{
	return (lx.ready && e < lx.nent) ? lx.e_cost[e] : 0;
}

int pblex_ent_word(unsigned int e, const UC *key, int klen, UC *buf, int cap)
{
	uint32_t s;
	if(!lx.ready || e >= lx.nent || cap <= 0) return -1;
	s = lx.e_surf[e];
	if(s == PBLEX_SURF_SAME || s == PBLEX_SURF_KATA){
		int i, o = 0;
		if(3 * klen + 1 > cap) return -1;
		for(i=0;i<klen;i++){
			// Code -> code point; katakana is 0x60 above
			// hiragana, the long-vowel mark is itself.
			unsigned int cp = key[i] == PBLEX_KANA_MAX ? 0x30FC :
				0x3040u + key[i] + (s == PBLEX_SURF_KATA ? 0x60 : 0);
			buf[o++] = 0xE0 | (cp >> 12);
			buf[o++] = 0x80 | ((cp >> 6) & 0x3F);
			buf[o++] = 0x80 | (cp & 0x3F);
		}
		buf[o] = '\0';
		return o;
	} else {
		size_t len = strlen((const char*)lx.strpool + s);
		if(len + 1 > (size_t)cap) return -1;
		memcpy(buf, lx.strpool + s, len + 1);
		return (int)len;
	}
}

/////////////////////////////////////////////////////////////////
//
//	Next-word suggestions and zero-query rules
//
/////////////////////////////////////////////////////////////////

int pblex_next_count(int rid)
{
	if(!lx.ready || rid < 0 || (uint32_t)rid >= lx.dim) return 0;
	return (int)(lx.next_off[rid+1] - lx.next_off[rid]);
}

const UC *pblex_next_word(int rid, int i, int *wordrid)
{
	uint32_t item;
	if(i < 0 || i >= pblex_next_count(rid)) return (const UC*)"";
	item = lx.next_off[rid] + (uint32_t)i;
	if(wordrid) *wordrid = (int)lx.next_items[2*item+1];
	return lx.strpool + lx.next_items[2*item];
}

int pblex_zq_find(const UC *text, int len)
{
	uint32_t i;
	int best = -1, bestlen = 0;
	if(!lx.ready || text == NULL || len <= 0) return -1;
	for(i=0;i<lx.nzq;i++){
		const UC *t = lx.strpool + lx.zq_rules[3*i];
		int tl = (int)strlen((const char*)t);
		if(tl == 0 || tl > len || tl <= bestlen) continue;
		if(memcmp(text + len - tl, t, tl) != 0) continue;
		best = (int)i; bestlen = tl;
	}
	return best;
}

int pblex_zq_count(int rule)
{
	if(!lx.ready || rule < 0 || (uint32_t)rule >= lx.nzq) return 0;
	return (int)lx.zq_rules[3*rule+2];
}

const UC *pblex_zq_word(int rule, int i)
{
	if(i < 0 || i >= pblex_zq_count(rule)) return (const UC*)"";
	return lx.strpool + lx.zq_cands[lx.zq_rules[3*rule+1] + (uint32_t)i];
}
