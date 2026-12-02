/* regtest_main.c - regression baseline harness for the PoBox engine.
 *
 * Links the engine sources directly (no JNI, no Android) and runs a
 * fixed query set (queries.tsv) against the bundled dictionary,
 * recording ordered candidate lists and timings as a JSON snapshot.
 * Design: Amazon Quick deep-job consult 2026-12-02 (stage 1:
 * driver skeleton + snapshot writing; diffing arrives in stage 3).
 *
 * Exit codes: 0 ok / 1 candidate diff (stage 3) / 2 timing
 * regression (stage 3) / 3 infrastructure failure / 64 usage error.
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

int main(int argc, char **argv) {
    const char *dict_path = NULL, *lex_path = NULL, *queries_path = NULL, *out_path = NULL;
    const char *mode = "run";
    int repeat = 7;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--dict") == 0 && i + 1 < argc) dict_path = argv[++i];
        else if (strcmp(argv[i], "--lexicon") == 0 && i + 1 < argc) lex_path = argv[++i];
        else if (strcmp(argv[i], "--queries") == 0 && i + 1 < argc) queries_path = argv[++i];
        else if (strcmp(argv[i], "--out") == 0 && i + 1 < argc) out_path = argv[++i];
        else if (strcmp(argv[i], "--mode") == 0 && i + 1 < argc) mode = argv[++i];
        else if (strcmp(argv[i], "--repeat") == 0 && i + 1 < argc) repeat = atoi(argv[++i]);
        else { fprintf(stderr, "regtest: bad argument %s\n", argv[i]); return 64; }
    }
    if (!dict_path || !queries_path || !out_path) {
        fprintf(stderr, "usage: regtest_bin --dict PATH [--lexicon PATH] --queries PATH --mode run|snapshot --out PATH [--repeat N]\n");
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
        /* Stage 1 run mode: print results (diffing arrives in stage 3). */
        printf("regtest: %d queries, dict entries=%d, load=%.1fms, lexicon entries=%d\n",
               nqueries, entries, load_ms, lex_entries);
        for (int i = 0; i < nqueries; i++) {
            Query *q = &queries[i];
            printf("[%s] %s (%s) input=%s -> %d cands, median %.3fms\n",
                   q->category, q->id, q->kind, q->input, q->ncands,
                   median_of(q->samples, q->nsamples));
            for (int j = 0; j < q->ncands && j < 8; j++) printf("    %d: %s\n", j, q->cands[j]);
        }
    }
    unlink(learnpath);
    if (malformed > 0 || failed > 0) {
        fprintf(stderr, "regtest: %d malformed rows, %d failed queries\n", malformed, failed);
        return 3;
    }
    return 0;
}
