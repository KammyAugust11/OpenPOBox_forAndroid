/* regtest_main.c - regression baseline harness for the PoBox engine.
 *
 * Links the engine sources directly (no JNI, no Android) and runs a
 * fixed query set (queries.tsv) against the bundled dictionary,
 * recording ordered candidate lists and timings as a JSON snapshot.
 * Design: Amazon Quick deep-job consult 2026-12-02 (stage 1:
 * driver skeleton + snapshot writing; stage 3: diff tool).
 *
 * Stage 3 (--mode run): after running all queries, load the
 * baseline snapshot (--baseline, default
 * regtest/snapshot/main_dict.json) and compare. Dictionary /
 * lexicon identity (sha256) is checked first: a mismatch is an
 * infrastructure failure, never a diff result. Per query, a
 * differing candidate set is a SET change, the same set in a
 * different order is an ORDER change, and a query present on
 * only one side counts as a SET change. Timing is compared
 * median-to-median (median_of convention: first sample is
 * warm-up): per-query soft budget x1.5 (warning only), hard
 * budget x3 (failure); load timing soft x1.5, hard x2.5.
 * Timing failures are never retried away.
 *
 * --timing enforce|warn (default enforce): timing budgets are
 * a same-machine before/after instrument (the baseline timings
 * are recorded on one machine). warn mode — used by CI, where
 * the runner is a different machine class — still prints every
 * timing comparison as a warning but never fails on timing;
 * candidate set/order and identity checks keep their exits.
 *
 * Exit codes (run mode): 0 green (warnings allowed) / 1 any
 * candidate SET or ORDER change / 2 hard timing regression
 * (only when there is no SET/ORDER change; exit 1 takes
 * precedence when both occur) / 3 infrastructure failure
 * (identity mismatch, unreadable or malformed baseline,
 * malformed query rows, failed queries) / 64 usage error.
 * Snapshot mode: 0 ok / 3 infrastructure failure / 64 usage.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "poboxlib.h"
#include "pbconv.h"

/* ---------- small utilities ---------- */

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

static char *xstrdup(const char *s) {
    size_t n = strlen(s) + 1;
    char *p = malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

/* ---------- SHA-256 (for dictionary identity in the snapshot) --- */
/* Straight implementation of FIPS 180-4 SHA-256. */
typedef struct { unsigned int h[8]; unsigned long long len; unsigned char buf[64]; size_t buflen; } sha256_ctx;
static const unsigned int K256[64] = {
 0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
 0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
 0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
 0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
 0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
 0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
 0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
 0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};
#define ROR(x,n) (((x)>>(n))|((x)<<(32-(n))))
static void sha256_block(sha256_ctx *c, const unsigned char *p) {
    unsigned int w[64], s0, s1, S0, S1, ch, mj, t1, t2;
    int i;
    for (i = 0; i < 16; i++) w[i] = (p[4*i]<<24)|(p[4*i+1]<<16)|(p[4*i+2]<<8)|p[4*i+3];
    for (i = 16; i < 64; i++) {
        s0 = ROR(w[i-15],7)^ROR(w[i-15],18)^(w[i-15]>>3);
        s1 = ROR(w[i-2],17)^ROR(w[i-2],19)^(w[i-2]>>10);
        w[i] = w[i-16]+s0+w[i-7]+s1;
    }
    unsigned int a=c->h[0],b=c->h[1],d=c->h[3],e=c->h[4],f=c->h[5],g=c->h[6],h=c->h[7],cc=c->h[2];
    for (i = 0; i < 64; i++) {
        S1 = ROR(e,6)^ROR(e,11)^ROR(e,25); ch = (e&f)^(~e&g);
        t1 = h+S1+ch+K256[i]+w[i];
        S0 = ROR(a,2)^ROR(a,13)^ROR(a,22); mj = (a&b)^(a&cc)^(b&cc);
        t2 = S0+mj; h=g; g=f; f=e; e=d+t1; d=cc; cc=b; b=a; a=t1+t2;
    }
    c->h[0]+=a;c->h[1]+=b;c->h[2]+=cc;c->h[3]+=d;c->h[4]+=e;c->h[5]+=f;c->h[6]+=g;c->h[7]+=h;
}
static void sha256_init(sha256_ctx *c) {
    static const unsigned int H0[8] = {0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
    memcpy(c->h, H0, sizeof(H0)); c->len = 0; c->buflen = 0;
}
static void sha256_update(sha256_ctx *c, const unsigned char *p, size_t n) {
    c->len += n;
    while (n) {
        size_t take = 64 - c->buflen; if (take > n) take = n;
        memcpy(c->buf + c->buflen, p, take); c->buflen += take; p += take; n -= take;
        if (c->buflen == 64) { sha256_block(c, c->buf); c->buflen = 0; }
    }
}
static void sha256_final(sha256_ctx *c, unsigned char out[32]) {
    unsigned long long bits = c->len * 8;
    unsigned char pad = 0x80; sha256_update(c, &pad, 1);
    unsigned char zero = 0; while (c->buflen != 56) sha256_update(c, &zero, 1);
    unsigned char lb[8]; for (int i = 0; i < 8; i++) lb[i] = (bits >> (56 - 8*i)) & 0xff;
    /* write length directly (buflen is 56; one more block) */
    memcpy(c->buf + 56, lb, 8); sha256_block(c, c->buf);
    for (int i = 0; i < 8; i++) {
        out[4*i] = (c->h[i] >> 24) & 0xff; out[4*i+1] = (c->h[i] >> 16) & 0xff;
        out[4*i+2] = (c->h[i] >> 8) & 0xff; out[4*i+3] = c->h[i] & 0xff;
    }
}
static int sha256_file(const char *path, char hex[65]) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    sha256_ctx c; sha256_init(&c);
    unsigned char buf[65536]; size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) sha256_update(&c, buf, n);
    fclose(f);
    unsigned char dig[32]; sha256_final(&c, dig);
    static const char *H = "0123456789abcdef";
    for (int i = 0; i < 32; i++) { hex[2*i] = H[dig[i] >> 4]; hex[2*i+1] = H[dig[i] & 15]; }
    hex[64] = 0;
    return 0;
}

/* ---------- query set ---------- */

#define MAXQUERIES 4096
#define MAXCANDS_REC 512

typedef struct {
    char *id, *category, *kind, *input, *pre_steps, *note;
    char **cands; int ncands;
    double *samples; int nsamples;
} Query;

static Query queries[MAXQUERIES];
static int nqueries = 0;
static int malformed = 0;

static int parse_queries(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    char line[8192];
    int lineno = 0;
    while (fgets(line, sizeof(line), f)) {
        lineno++;
        char *nl = strchr(line, '\n'); if (nl) *nl = 0;
        if (line[0] == '#' || line[0] == 0) continue;
        /* split into 6 TAB-separated fields */
        char *fields[6]; int nf = 0;
        char *p = line;
        while (nf < 6) {
            fields[nf++] = p;
            char *tab = strchr(p, '\t');
            if (!tab) break;
            *tab = 0; p = tab + 1;
        }
        if (nf < 6 || fields[0][0] == 0 || fields[3][0] == 0 || fields[5][0] == 0) {
            fprintf(stderr, "regtest: malformed query row at %s:%d\n", path, lineno);
            malformed++;
            continue;
        }
        if (nqueries >= MAXQUERIES) { fclose(f); return -2; }
        Query *q = &queries[nqueries++];
        q->id = xstrdup(fields[0]); q->category = xstrdup(fields[1]);
        q->kind = xstrdup(fields[2]); q->input = xstrdup(fields[3]);
        q->pre_steps = xstrdup(fields[4]); q->note = xstrdup(fields[5]);
        q->cands = NULL; q->ncands = 0; q->samples = NULL; q->nsamples = 0;
    }
    fclose(f);
    return 0;
}

static Query *find_query(const char *id) {
    for (int i = 0; i < nqueries; i++)
        if (strcmp(queries[i].id, id) == 0) return &queries[i];
    return NULL;
}

/* Run one search; returns candidate count, fills static buffers. */
static unsigned char *cand_words[MAXCANDS_REC];
static unsigned char *cand_pats[MAXCANDS_REC];
static int run_search(const char *input) {
    int n = pobox_search((unsigned char *)input);
    if (n < 0) n = 0;
    if (n > MAXCANDS_REC) n = MAXCANDS_REC;
    if (n > 0) pobox_getcands(cand_words, cand_pats, 0, n);
    return n;
}

static int run_convert(const char *input) {
    int n = pbconv_convert((const unsigned char *)input, NULL, -1);
    if (n < 0) n = 0;
    if (n > MAXCANDS_REC) n = MAXCANDS_REC;
    for (int i = 0; i < n; i++)
        cand_words[i] = (unsigned char *)pbconv_cand_word(i);
    return n;
}

/* Execute pre_steps; returns 0 ok, -1 on a bad reference. */
static int do_pre_steps(Query *q) {
    if (!q->pre_steps || q->pre_steps[0] == 0) return 0;
    char *copy = xstrdup(q->pre_steps);
    int rc = 0;
    for (char *tok = strtok(copy, ";"); tok; tok = strtok(NULL, ";")) {
        if (strncmp(tok, "approx:", 7) == 0) {
            pobox_set_approx_pass(strcmp(tok + 7, "on") == 0 ? 1 : 0);
        } else if (strncmp(tok, "select:", 7) == 0) {
            char *colon = strrchr(tok, ':');
            if (!colon) { rc = -1; break; }
            *colon = 0;
            Query *src = find_query(tok + 7);
            if (!src || src == q) { rc = -1; break; }
            run_search(src->input);
            pobox_select(atoi(colon + 1));
        } else if (strncmp(tok, "context:", 8) == 0) {
            pobox_context((unsigned char *)(tok + 8), (POBOX_INT)strlen(tok + 8));
        } else if (strncmp(tok, "epoch:", 6) == 0) {
            /* typo model v1: inject a fake input-session epoch */
            pobox_typo_set_epoch(atoi(tok + 6));
        } else if (strncmp(tok, "tnote:", 6) == 0) {
            /* typo model v1: record one pair event directly
             * (tnote:<typed><intended>), bypassing extraction
             * so table mechanics can be scripted. */
            if (tok[6] == 0 || tok[7] == 0 || tok[8] != 0) { rc = -1; break; }
            pobox_typo_learn_note((unsigned char)tok[6], (unsigned char)tok[7]);
        } else if (strncmp(tok, "tlcheck:", 8) == 0 ||
                   strncmp(tok, "tlcheckx:", 9) == 0) {
            /* typo model v1: assert a learned pair's state.
             * tlcheck:<typed><intended>:<count>:<epochs>
             *   count/epochs are minimums;
             * tlcheckx: same, but the count must match
             *   exactly (decay scripts, where every event is
             *   scripted).  A failed assertion fails the
             *   query (exit 3), like a bad reference. */
            int exact = (tok[7] == 'x');
            const char *p = tok + (exact ? 9 : 8);
            int cnt = -1, epo = -1, found;
            char *c1, *c2;
            if (p[0] == 0 || p[1] == 0 || p[2] != ':') { rc = -1; break; }
            c1 = (char *)p + 3;
            c2 = strchr(c1, ':');
            if (!c2) { rc = -1; break; }
            found = pobox_typo_learn_lookup((unsigned char)p[0],
                                            (unsigned char)p[1], &cnt, &epo);
            if (!found || epo < atoi(c2 + 1) ||
                (exact ? cnt != atoi(c1) : cnt < atoi(c1))) {
                fprintf(stderr,
                        "regtest: %s failed for pair (%c,%c): found=%d count=%d epochs=%d, wanted count %s %d, epochs >= %d\n",
                        exact ? "tlcheckx" : "tlcheck", p[0], p[1],
                        found, cnt, epo, exact ? "==" : ">=", atoi(c1),
                        atoi(c2 + 1));
                rc = -1; break;
            }
        } else if (strncmp(tok, "tlgone:", 7) == 0) {
            /* typo model v1: assert a pair is NOT in the
             * learned table (eviction scripts). */
            int cnt = -1, epo = -1;
            if (tok[7] == 0 || tok[8] == 0 || tok[9] != 0) { rc = -1; break; }
            if (pobox_typo_learn_lookup((unsigned char)tok[7],
                                        (unsigned char)tok[8], &cnt, &epo)) {
                fprintf(stderr,
                        "regtest: tlgone failed for pair (%c,%c): still present (count=%d epochs=%d)\n",
                        tok[7], tok[8], cnt, epo);
                rc = -1; break;
            }
        } else { rc = -1; break; }
    }
    free(copy);
    return rc;
}

static void run_query(Query *q, int repeat) {
    q->samples = malloc(sizeof(double) * (repeat > 0 ? repeat : 1));
    q->nsamples = 0;
    q->ncands = 0;
    for (int r = 0; r < repeat; r++) {
        pobox_set_approx_pass(1); /* file-level default */
        if (do_pre_steps(q) < 0) { q->ncands = -1; return; }
        double t0 = now_ms();
        int n;
        if (strcmp(q->kind, "convert") == 0) n = run_convert(q->input);
        else n = run_search(q->input);
        double t1 = now_ms();
        q->samples[q->nsamples++] = t1 - t0;
        if (r == 0) {
            q->ncands = n;
            q->cands = malloc(sizeof(char *) * (n > 0 ? n : 1));
            for (int i = 0; i < n; i++) q->cands[i] = xstrdup((const char *)cand_words[i]);
        }
    }
    pobox_set_approx_pass(1);
}

/* ---------- JSON snapshot ---------- */

static void json_escape(FILE *f, const char *s) {
    fputc('"', f);
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p == '"' || *p == '\\') { fputc('\\', f); fputc(*p, f); }
        else if (*p < 0x20) fprintf(f, "\\u%04x", *p);
        else fputc(*p, f);
    }
    fputc('"', f);
}

static int cmp_double(const void *a, const void *b) {
    double d = *(const double *)a - *(const double *)b;
    return d < 0 ? -1 : d > 0 ? 1 : 0;
}
static double median_of(double *v, int n) {
    if (n <= 0) return 0;
    double *tmp = malloc(sizeof(double) * n);
    memcpy(tmp, v, sizeof(double) * n);
    qsort(tmp, n, sizeof(double), cmp_double);
    /* drop the first sample (warm-up) when there are at least 3 */
    double m;
    if (n >= 3) m = tmp[1 + (n - 1) / 2 - ((n - 1) % 2 == 0 ? 0 : 0)];
    else m = tmp[n / 2];
    if (n >= 3) { /* median of samples[1..n-1] */
        int m2 = n - 1;
        m = (m2 % 2 == 1) ? tmp[1 + m2 / 2] : (tmp[1 + m2 / 2 - 1] + tmp[1 + m2 / 2]) / 2.0;
    }
    free(tmp);
    return m;
}

/* ---------- baseline snapshot parsing (stage 3 diff) ---------- */
/* Purpose-built parser for this program's own snapshot JSON.
 * Strings are unescaped into plain UTF-8 (the writer emits \",
 * \\ and \uXXXX for control characters) before comparison. */

typedef struct {
    char *id;
    char **cands; int ncands;
    double timing_median; int has_timing;
} BaseQuery;

#define MAXBASEQUERIES 4096
static BaseQuery base_queries[MAXBASEQUERIES];
static int nbase_queries = 0;
static char base_dict_hash[65] = "", base_lex_hash[65] = "";
static double base_load_median = 0; static int has_base_load = 0;

static void jp_skip_ws(const char **p) {
    while (**p == ' ' || **p == '\t' || **p == '\n' || **p == '\r') (*p)++;
}
static int jp_hex4(const char *p, unsigned int *out) {
    unsigned int v = 0;
    for (int i = 0; i < 4; i++) {
        char c = p[i]; v <<= 4;
        if (c >= '0' && c <= '9') v |= (unsigned int)(c - '0');
        else if (c >= 'a' && c <= 'f') v |= (unsigned int)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v |= (unsigned int)(c - 'A' + 10);
        else return -1;
    }
    *out = v; return 0;
}
static int utf8_encode(char *dst, unsigned int cp) {
    if (cp < 0x80) { dst[0] = (char)cp; return 1; }
    if (cp < 0x800) { dst[0] = (char)(0xc0 | (cp >> 6)); dst[1] = (char)(0x80 | (cp & 0x3f)); return 2; }
    if (cp < 0x10000) { dst[0] = (char)(0xe0 | (cp >> 12)); dst[1] = (char)(0x80 | ((cp >> 6) & 0x3f)); dst[2] = (char)(0x80 | (cp & 0x3f)); return 3; }
    dst[0] = (char)(0xf0 | (cp >> 18)); dst[1] = (char)(0x80 | ((cp >> 12) & 0x3f));
    dst[2] = (char)(0x80 | ((cp >> 6) & 0x3f)); dst[3] = (char)(0x80 | (cp & 0x3f)); return 4;
}
/* Parse a JSON string at *p (must point at '"'); returns a malloc'd
 * unescaped UTF-8 string and advances *p past the closing quote,
 * or NULL on malformed input. */
static char *jp_parse_string(const char **p) {
    if (**p != '"') return NULL;
    (*p)++;
    size_t cap = 64, len = 0;
    char *out = malloc(cap);
    if (!out) return NULL;
    while (**p && **p != '"') {
        char tmp[4]; int tn = 0;
        if (**p == '\\') {
            (*p)++;
            switch (**p) {
                case '"': tmp[tn++] = '"'; break;
                case '\\': tmp[tn++] = '\\'; break;
                case '/': tmp[tn++] = '/'; break;
                case 'b': tmp[tn++] = '\b'; break;
                case 'f': tmp[tn++] = '\f'; break;
                case 'n': tmp[tn++] = '\n'; break;
                case 'r': tmp[tn++] = '\r'; break;
                case 't': tmp[tn++] = '\t'; break;
                case 'u': {
                    unsigned int cp;
                    if (jp_hex4(*p + 1, &cp) < 0) { free(out); return NULL; }
                    *p += 4;
                    if (cp >= 0xd800 && cp <= 0xdbff && (*p)[1] == '\\' && (*p)[2] == 'u') {
                        unsigned int lo;
                        if (jp_hex4(*p + 3, &lo) == 0 && lo >= 0xdc00 && lo <= 0xdfff) {
                            cp = 0x10000 + ((cp - 0xd800) << 10) + (lo - 0xdc00);
                            *p += 6;
                        }
                    }
                    tn = utf8_encode(tmp, cp);
                    break;
                }
                default: free(out); return NULL;
            }
            (*p)++;
        } else {
            tmp[tn++] = **p; (*p)++;
        }
        if (len + (size_t)tn + 1 > cap) { cap = (cap + (size_t)tn) * 2; out = realloc(out, cap); if (!out) return NULL; }
        memcpy(out + len, tmp, (size_t)tn); len += (size_t)tn;
    }
    if (**p != '"') { free(out); return NULL; }
    (*p)++;
    out[len] = 0;
    return out;
}
/* Skip one JSON value (string, number, literal, object, array). */
static int jp_skip_value(const char **p) {
    jp_skip_ws(p);
    if (**p == '"') { char *s = jp_parse_string(p); if (!s) return -1; free(s); return 0; }
    if (**p == '{' || **p == '[') {
        char open = **p, close = (open == '{') ? '}' : ']';
        int depth = 0;
        while (**p) {
            if (**p == '"') { char *s = jp_parse_string(p); if (!s) return -1; free(s); continue; }
            if (**p == open) depth++;
            else if (**p == close) { depth--; (*p)++; if (depth == 0) return 0; continue; }
            (*p)++;
        }
        return -1;
    }
    while (**p && strchr(",}] \t\r\n", **p) == NULL) (*p)++;
    return 0;
}
/* Find "key" after `from`, then parse the string value following
 * its ':'. Returns 0 on success. */
static int jp_find_string_after(const char *from, const char *key, char *out, size_t outsz) {
    const char *k = strstr(from, key);
    if (!k) return -1;
    const char *p = strchr(k + strlen(key), ':');
    if (!p) return -1;
    p++; jp_skip_ws(&p);
    char *s = jp_parse_string(&p);
    if (!s) return -1;
    snprintf(out, outsz, "%s", s);
    free(s);
    return 0;
}
static int jp_find_number_after(const char *from, const char *key, double *out) {
    const char *k = strstr(from, key);
    if (!k) return -1;
    const char *p = strchr(k + strlen(key), ':');
    if (!p) return -1;
    p++;
    char *end = NULL;
    *out = strtod(p, &end);
    return end == p ? -1 : 0;
}

/* Load and parse the baseline snapshot. Returns 0 ok, -1 on any
 * unreadable/malformed content (an infrastructure failure). */
static int load_baseline(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0) { fclose(f); return -1; }
    char *buf = malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return -1; }
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) { free(buf); fclose(f); return -1; }
    fclose(f);
    buf[sz] = 0;

    /* Identity blocks: the first "sha256" after each block key. */
    {
        const char *blk = strstr(buf, "\"dict_identity\"");
        if (!blk || jp_find_string_after(blk, "\"sha256\"", base_dict_hash, sizeof(base_dict_hash)) < 0) { free(buf); return -1; }
        blk = strstr(buf, "\"lexicon_identity\"");
        if (!blk || jp_find_string_after(blk, "\"sha256\"", base_lex_hash, sizeof(base_lex_hash)) < 0) { free(buf); return -1; }
        blk = strstr(buf, "\"load_timing\"");
        if (blk && jp_find_number_after(blk, "\"median_ms\"", &base_load_median) == 0) has_base_load = 1;
    }

    const char *p = strstr(buf, "\"queries\"");
    if (!p) { free(buf); return -1; }
    p = strchr(p, '{');
    if (!p) { free(buf); return -1; }
    p++; /* queries object open */
    jp_skip_ws(&p);
    if (*p == '}') { free(buf); return 0; }
    for (;;) {
        jp_skip_ws(&p);
        char *id = jp_parse_string(&p);
        if (!id) { free(buf); return -1; }
        jp_skip_ws(&p);
        if (*p != ':') { free(id); free(buf); return -1; }
        p++; jp_skip_ws(&p);
        if (*p != '{') { free(id); free(buf); return -1; }
        p++;
        if (nbase_queries >= MAXBASEQUERIES) { free(id); free(buf); return -1; }
        BaseQuery *bq = &base_queries[nbase_queries];
        memset(bq, 0, sizeof(*bq));
        bq->id = id;
        for (;;) {
            jp_skip_ws(&p);
            if (*p == '}') { p++; break; }
            char *key = jp_parse_string(&p);
            if (!key) { free(buf); return -1; }
            jp_skip_ws(&p);
            if (*p != ':') { free(key); free(buf); return -1; }
            p++; jp_skip_ws(&p);
            if (strcmp(key, "candidates") == 0) {
                if (*p != '[') { free(key); free(buf); return -1; }
                p++;
                int cap = 0;
                jp_skip_ws(&p);
                if (*p == ']') { p++; }
                else for (;;) {
                    jp_skip_ws(&p);
                    char *cand = jp_parse_string(&p);
                    if (!cand) { free(key); free(buf); return -1; }
                    if (bq->ncands >= cap) { cap = cap ? cap * 2 : 16; bq->cands = realloc(bq->cands, sizeof(char *) * cap); }
                    bq->cands[bq->ncands++] = cand;
                    jp_skip_ws(&p);
                    if (*p == ',') { p++; continue; }
                    if (*p == ']') { p++; break; }
                    free(key); free(buf); return -1;
                }
            } else if (strcmp(key, "timing_median_ms") == 0) {
                char *end = NULL;
                bq->timing_median = strtod(p, &end);
                if (end == p) { free(key); free(buf); return -1; }
                bq->has_timing = 1;
                p = end;
            } else {
                if (jp_skip_value(&p) < 0) { free(key); free(buf); return -1; }
            }
            free(key);
            jp_skip_ws(&p);
            if (*p == ',') { p++; continue; }
            if (*p == '}') { p++; break; }
            free(buf); return -1;
        }
        nbase_queries++;
        jp_skip_ws(&p);
        if (*p == ',') { p++; continue; }
        if (*p == '}') break;
        free(buf); return -1;
    }
    free(buf);
    return 0;
}

static BaseQuery *find_base_query(const char *id) {
    for (int i = 0; i < nbase_queries; i++)
        if (strcmp(base_queries[i].id, id) == 0) return &base_queries[i];
    return NULL;
}

static int cmp_strp(const void *a, const void *b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}
/* 1 if the two candidate lists hold the same multiset of strings. */
static int same_candidate_set(char **a, int na, char **b, int nb) {
    if (na != nb) return 0;
    if (na == 0) return 1;
    char **sa = malloc(sizeof(char *) * na), **sb = malloc(sizeof(char *) * nb);
    memcpy(sa, a, sizeof(char *) * na); memcpy(sb, b, sizeof(char *) * nb);
    qsort(sa, na, sizeof(char *), cmp_strp);
    qsort(sb, nb, sizeof(char *), cmp_strp);
    int eq = 1;
    for (int i = 0; i < na; i++) if (strcmp(sa[i], sb[i]) != 0) { eq = 0; break; }
    free(sa); free(sb);
    return eq;
}

int main(int argc, char **argv) {
    const char *dict_path = NULL, *lex_path = NULL, *queries_path = NULL, *out_path = NULL;
    const char *baseline_path = "regtest/snapshot/main_dict.json";
    const char *mode = "run";
    int repeat = 7;
    int timing_enforce = 1;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--dict") == 0 && i + 1 < argc) dict_path = argv[++i];
        else if (strcmp(argv[i], "--lexicon") == 0 && i + 1 < argc) lex_path = argv[++i];
        else if (strcmp(argv[i], "--queries") == 0 && i + 1 < argc) queries_path = argv[++i];
        else if (strcmp(argv[i], "--out") == 0 && i + 1 < argc) out_path = argv[++i];
        else if (strcmp(argv[i], "--baseline") == 0 && i + 1 < argc) baseline_path = argv[++i];
        else if (strcmp(argv[i], "--mode") == 0 && i + 1 < argc) mode = argv[++i];
        else if (strcmp(argv[i], "--repeat") == 0 && i + 1 < argc) repeat = atoi(argv[++i]);
        else if (strcmp(argv[i], "--timing") == 0 && i + 1 < argc) {
            const char *v = argv[++i];
            if (strcmp(v, "enforce") == 0) timing_enforce = 1;
            else if (strcmp(v, "warn") == 0) timing_enforce = 0;
            else { fprintf(stderr, "regtest: --timing must be enforce|warn\n"); return 64; }
        }
        else { fprintf(stderr, "regtest: bad argument %s\n", argv[i]); return 64; }
    }
    if (!dict_path || !queries_path || !out_path) {
        fprintf(stderr, "usage: regtest_bin --dict PATH [--lexicon PATH] --queries PATH --mode run|snapshot --out PATH [--baseline PATH] [--repeat N] [--timing enforce|warn]\n");
        return 64;
    }
    if (parse_queries(queries_path) < 0) {
        fprintf(stderr, "regtest: cannot read queries file %s\n", queries_path);
        return 3;
    }

    /* Engine init, mirroring pobox_jni.c nativeInit: the learning
     * dictionary is dictionary 0, the bundled dictionary second. */
    char learnpath[] = "/tmp/regtest_learn_XXXXXX";
    int fd = mkstemp(learnpath);
    if (fd < 0) { perror("mkstemp"); return 3; }
    close(fd);
    if (pobox_init() < 0) { fprintf(stderr, "regtest: pobox_init failed\n"); return 3; }
    POBoxDict learn, main_dict;
    memset(&learn, 0, sizeof(learn));
    learn.name = learnpath; learn.kind = POBOXDICT_STANDARD;
    learn.type = POBOXDICT_TEXT; learn.readonly = 0;
    if (pobox_usedict(&learn) < 0) { fprintf(stderr, "regtest: learn dict failed\n"); return 3; }
    memset(&main_dict, 0, sizeof(main_dict));
    main_dict.name = (char *)dict_path; main_dict.kind = POBOXDICT_STANDARD;
    main_dict.type = POBOXDICT_TEXT; main_dict.readonly = 1;
    double lt0 = now_ms();
    if (pobox_usedict(&main_dict) < 0) { fprintf(stderr, "regtest: main dict load failed\n"); return 3; }
    double load_ms = now_ms() - lt0;
    int entries = pobox_entries(&main_dict);
    int lex_entries = -1;
    if (lex_path) {
        if (pbconv_open_lexicon(lex_path) == 0) lex_entries = pbconv_lexicon_entries();
        else fprintf(stderr, "regtest: lexicon load failed, continuing without it\n");
    }
    pbconv_prepare();

    char dict_hash[65] = "", lex_hash[65] = "";
    sha256_file(dict_path, dict_hash);
    if (lex_path) sha256_file(lex_path, lex_hash);

    int failed = 0;
    for (int i = 0; i < nqueries; i++) {
        run_query(&queries[i], repeat);
        if (queries[i].ncands < 0) { failed++; }
    }

    int run_exit = 0;
    if (strcmp(mode, "snapshot") == 0) {
        FILE *f = fopen(out_path, "w");
        if (!f) { perror("snapshot out"); return 3; }
        fprintf(f, "{\n \"schema_version\": 1,\n");
        fprintf(f, " \"dict_identity\": {\"path_basename\": ");
        const char *base = strrchr(dict_path, '/'); base = base ? base + 1 : dict_path;
        json_escape(f, base);
        fprintf(f, ", \"sha256\": \"%s\", \"entry_count\": %d},\n", dict_hash, entries);
        fprintf(f, " \"lexicon_identity\": {\"sha256\": \"%s\", \"entries\": %d},\n", lex_hash, lex_entries);
        fprintf(f, " \"load_timing\": {\"median_ms\": %.3f, \"samples_ms\": [%.3f]},\n", load_ms, load_ms);
        fprintf(f, " \"queries\": {\n");
        for (int i = 0; i < nqueries; i++) {
            Query *q = &queries[i];
            fprintf(f, "  ");
            json_escape(f, q->id);
            fprintf(f, ": {\"category\": ");
            json_escape(f, q->category);
            fprintf(f, ", \"kind\": ");
            json_escape(f, q->kind);
            fprintf(f, ", \"input\": ");
            json_escape(f, q->input);
            fprintf(f, ", \"candidates\": [");
            for (int j = 0; j < q->ncands; j++) {
                if (j) fprintf(f, ", ");
                json_escape(f, q->cands[j]);
            }
            fprintf(f, "], \"timing_median_ms\": %.4f, \"timing_samples_ms\": [", median_of(q->samples, q->nsamples));
            for (int j = 0; j < q->nsamples; j++) fprintf(f, "%s%.4f", j ? ", " : "", q->samples[j]);
            fprintf(f, "]}%s\n", i + 1 < nqueries ? "," : "");
        }
        fprintf(f, " }\n}\n");
        fclose(f);
        printf("regtest: snapshot written: %d queries, dict entries=%d, load=%.1fms\n",
               nqueries, entries, load_ms);
    } else {
        /* Stage 3 run mode: print results, then diff vs baseline. */
        printf("regtest: %d queries, dict entries=%d, load=%.1fms, lexicon entries=%d\n",
               nqueries, entries, load_ms, lex_entries);
        for (int i = 0; i < nqueries; i++) {
            Query *q = &queries[i];
            printf("[%s] %s (%s) input=%s -> %d cands, median %.3fms\n",
                   q->category, q->id, q->kind, q->input, q->ncands,
                   median_of(q->samples, q->nsamples));
            for (int j = 0; j < q->ncands && j < 8; j++) printf("    %d: %s\n", j, q->cands[j]);
        }

        if (load_baseline(baseline_path) < 0) {
            fprintf(stderr, "INFRASTRUCTURE: cannot read or parse baseline snapshot %s\n", baseline_path);
            unlink(learnpath);
            return 3;
        }
        /* Identity first: a different dictionary or lexicon is an
         * infrastructure failure, not a diff result. */
        if (strcmp(base_dict_hash, dict_hash) != 0 || strcmp(base_lex_hash, lex_hash) != 0) {
            fprintf(stderr, "INFRASTRUCTURE: dictionary identity mismatch (baseline dict sha256=%s lexicon sha256=%s; current dict sha256=%s lexicon sha256=%s)\n",
                    base_dict_hash, base_lex_hash, dict_hash, lex_hash);
            unlink(learnpath);
            return 3;
        }
        if (malformed > 0 || failed > 0) {
            fprintf(stderr, "regtest: %d malformed rows, %d failed queries\n", malformed, failed);
            unlink(learnpath);
            return 3;
        }

        int n_set = 0, n_order = 0, n_twarn = 0, n_thard = 0, n_tskip = 0;
        printf("regtest diff vs baseline %s:\n", baseline_path);

        /* Load timing: soft x1.5 warning, hard x2.5 failure.
         * Cross-machine validity (fix107): the fresh load is a
         * single sample and fixed OS/page-cache overheads differ
         * between machines by tens of ms, so a hard failure also
         * requires an absolute excess of > 100 ms over baseline.
         * Real load regressions (lost index, quadratic creep) are
         * hundreds of ms on a ~100-200 ms load and still trip it. */
        if (has_base_load && base_load_median > 0) {
            double ratio = load_ms / base_load_median;
            if (ratio > 2.5 && load_ms - base_load_median > 100.0 && timing_enforce) {
                printf("TIMING HARD FAILURE [load]: load median %.3fms vs baseline %.3fms (x%.2f > x2.5 hard budget)\n",
                       load_ms, base_load_median, ratio);
                n_thard++;
            } else if (ratio > 1.5) {
                printf("TIMING WARNING [load]: load median %.3fms vs baseline %.3fms (x%.2f > x1.5 soft budget)\n",
                       load_ms, base_load_median, ratio);
                n_twarn++;
            }
        }

        for (int i = 0; i < nqueries; i++) {
            Query *q = &queries[i];
            BaseQuery *bq = find_base_query(q->id);
            if (!bq) {
                printf("SET CHANGE [%s]: query missing from baseline (%d candidates now)\n", q->id, q->ncands);
                n_set++;
                continue;
            }
            int same_order = (q->ncands == bq->ncands);
            if (same_order)
                for (int j = 0; j < q->ncands; j++)
                    if (strcmp(q->cands[j], bq->cands[j]) != 0) { same_order = 0; break; }
            if (!same_order) {
                if (same_candidate_set(q->cands, q->ncands, bq->cands, bq->ncands)) {
                    int first = 0;
                    while (first < q->ncands && strcmp(q->cands[first], bq->cands[first]) == 0) first++;
                    printf("ORDER CHANGE [%s]: same %d candidates, different order (first difference at index %d: baseline \"%s\" vs current \"%s\")\n",
                           q->id, q->ncands, first, bq->cands[first], q->cands[first]);
                    n_order++;
                } else {
                    printf("SET CHANGE [%s]: candidate set differs (baseline %d candidates, current %d candidates)\n",
                           q->id, bq->ncands, q->ncands);
                    int shown = 0;
                    for (int j = 0; j < bq->ncands && shown < 4; j++) {
                        int found = 0;
                        for (int k = 0; k < q->ncands; k++) if (strcmp(bq->cands[j], q->cands[k]) == 0) { found = 1; break; }
                        if (!found) { printf("    removed: \"%s\"\n", bq->cands[j]); shown++; }
                    }
                    shown = 0;
                    for (int j = 0; j < q->ncands && shown < 4; j++) {
                        int found = 0;
                        for (int k = 0; k < bq->ncands; k++) if (strcmp(q->cands[j], bq->cands[k]) == 0) { found = 1; break; }
                        if (!found) { printf("    added: \"%s\"\n", q->cands[j]); shown++; }
                    }
                    n_set++;
                }
            }
            /* Timing: median-to-median, soft x1.5, hard x3.
             * Cross-machine validity floor (fix107): a baseline
             * median below 0.1 ms is scheduler/timer noise on any
             * other machine, so the ratio is not evaluated there
             * (counted as skipped). Budgets are unchanged wherever
             * the measurement is meaningful. */
            if (bq->has_timing && bq->timing_median >= 0.1) {
                double fresh = median_of(q->samples, q->nsamples);
                double ratio = fresh / bq->timing_median;
                if (ratio > 3.0 && timing_enforce) {
                    printf("TIMING HARD FAILURE [%s]: median %.4fms vs baseline %.4fms (x%.2f > x3 hard budget)\n",
                           q->id, fresh, bq->timing_median, ratio);
                    n_thard++;
                } else if (ratio > 1.5) {
                    printf("TIMING WARNING [%s]: median %.4fms vs baseline %.4fms (x%.2f > x1.5 soft budget)\n",
                           q->id, fresh, bq->timing_median, ratio);
                    n_twarn++;
                }
            } else if (bq->has_timing && bq->timing_median > 0) {
                n_tskip++; /* below the 0.1 ms validity floor */
            }
        }
        for (int i = 0; i < nbase_queries; i++) {
            if (!find_query(base_queries[i].id)) {
                printf("SET CHANGE [%s]: query in baseline but missing from current query set (%d candidates in baseline)\n",
                       base_queries[i].id, base_queries[i].ncands);
                n_set++;
            }
        }

        printf("regtest diff summary: set changes=%d, order changes=%d, timing warnings=%d, timing hard failures=%d, timing skipped (below 0.1ms floor)=%d\n",
               n_set, n_order, n_twarn, n_thard, n_tskip);
        /* Exit 1 (candidate changes) takes precedence over exit 2
         * (hard timing regression) when both occur. */
        if (n_set > 0 || n_order > 0) run_exit = 1;
        else if (n_thard > 0) run_exit = 2;
        else printf("regtest diff: GREEN\n");
    }
    unlink(learnpath);
    if (strcmp(mode, "snapshot") == 0 && (malformed > 0 || failed > 0)) {
        fprintf(stderr, "regtest: %d malformed rows, %d failed queries\n", malformed, failed);
        return 3;
    }
    return run_exit;
}
