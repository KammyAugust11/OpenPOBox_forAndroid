/*
 * pobox_jni.c - JNI bridge between the Kotlin IME and the OpenPOBox engine.
 *
 * Design notes
 * ------------
 * The desktop pbserver talks to clients over a TCP socket (port 1178,
 * SKK skkserv-derived protocol). For Android we do NOT use the socket:
 * this bridge links the engine core (poboxlib.c + asearch.c +
 * romakana_he.c) directly into libpobox.so and calls the pobox_* API
 * in-process. server.c / pbserver.c (main() + socket loop) are excluded.
 *
 * Character encoding
 * ------------------
 * The engine predates UTF-8: patterns are ASCII romaji and
 * Roma2Kana() generates kana as EUC-JP, while the bundled
 * dictionary is UTF-8. The encoding boundary is this bridge plus
 * the candidate-generation points in poboxlib.c: kana the engine
 * itself produces (kana fallbacks, okurigana tails, Roma2Kana
 * results) is converted to UTF-8 with pobox_euc_to_utf8() before
 * it crosses, so the Kotlin side receives UTF-8 only. (Legacy
 * entries in a learning dictionary written by older builds can
 * still hold EUC-JP / Shift_JIS bytes; the Kotlin decoder keeps
 * those as fallbacks.)
 *
 * glib: the default (non-SARY) engine build uses no glib API at all
 * (verified on desktop: the binary links libc only), so nothing is
 * stubbed here. Do NOT enable USESARY/USELOOKUP/USEGC for Android
 * without revisiting this.
 */
#include <jni.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "engine/poboxlib.h"
#include "engine/romakana.h"
#include "engine/pbconv.h"

/* Defined in engine/poboxlib.c: converts the engine's own
 * EUC-JP kana output to UTF-8, so strings crossing this bridge
 * are UTF-8 (the bundled dictionary's encoding) throughout. */
extern int pobox_euc_to_utf8(unsigned char *in, unsigned char *out, int outcap);

#define MAXCANDS 100

static POBoxDict learndic;      /* writable learning dictionary */
static POBoxDict maindic;       /* bundled read-only dictionary */
static int initialized = 0;

/* Entry count of the bundled dictionary as loaded by
 * nativeInit, exposed so a silent load failure is visible on
 * the settings screen instead of the IME quietly running on
 * the learning dictionary alone: >= 0 = entries loaded,
 * -1 = load attempted but failed, -2 = no bundled dictionary
 * supplied / not initialised. */
static int main_dict_entries = -2;

/* Entry count of the conversion lexicon (assets/pblex.bin, see
 * engine/pblex.h): >= 0 = loaded, -1 = load attempted but failed
 * (conversion runs on the simple model), -2 = none supplied. */
static int lexicon_entries = -2;

/* The engine keeps its dictionaries in static storage for the
 * life of the process and has no way to unload them, so they are
 * loaded once.  A second nativeInit (the IME service restarted
 * inside a live process) used to run pobox_init() again, which
 * rewrote the learning dictionary in place - not through the
 * temporary file - and leaked the romaji table. */
static int engine_loaded = 0;

/*
 * Context for next-word prediction (the engine's pobox_context).
 * Mirrors pbserver.c: the context is the last committed word; it
 * is applied before every search, and nativeSelect updates it to
 * the selected candidate (after pobox_select has run, so the pair
 * (old context -> word) is what gets learned).  Kept as raw bytes:
 * dictionary context fields are byte strings in the dictionary's
 * own encoding.  Capped at 199 bytes (the engine's context buffer
 * is MAXWORDLEN=200 including the NUL).
 */
#define CONTEXT_MAX 199
static unsigned char contextbuf[CONTEXT_MAX + 1];
static int contextlen = 0;

/*
 * Two more facts about what was just committed, for the sentence
 * converter and the next-word candidates (engine/pbconv.c):
 * the class id of the last committed word in the conversion
 * lexicon (-1 = unknown), and the text committed since the
 * context was last reset, whose end is matched against set
 * phrases ("arigatou" -> "gozaimasu").  Both follow contextbuf.
 */
#define COMMITTED_MAX 255
static int context_rid = -1;
static unsigned char committedbuf[COMMITTED_MAX + 1];

/* Copy at most cap bytes of src without cutting a UTF-8
 * character in half (a cut one would leave an invalid sequence
 * at the end of the context). */
static void copy_utf8(unsigned char *dst, const unsigned char *src, size_t cap) {
    size_t len = strlen((const char *)src);
    if (len > cap) {
        len = cap;
        while (len > 0 && (src[len] & 0xC0) == 0x80) len--;
    }
    memcpy(dst, src, len);
    dst[len] = '\0';
}

static void set_context(const unsigned char *word, int rid) {
    copy_utf8(contextbuf, word, CONTEXT_MAX);
    contextlen = (int)strlen((char *)contextbuf);
    context_rid = rid;
}

static void clear_context(void) {
    contextbuf[0] = '\0';
    contextlen = 0;
    context_rid = -1;
    committedbuf[0] = '\0';
}

/* Append to the committed text, keeping its end when it is full. */
static void committed_append(const unsigned char *text) {
    size_t have = strlen((char *)committedbuf);
    size_t add = strlen((const char *)text);
    if (add >= COMMITTED_MAX) {
        const unsigned char *tail = text + add - COMMITTED_MAX;
        while ((*tail & 0xC0) == 0x80) tail++;
        strcpy((char *)committedbuf, (const char *)tail);
        return;
    }
    if (have + add > COMMITTED_MAX) {
        size_t drop = have + add - COMMITTED_MAX;
        while (drop < have && (committedbuf[drop] & 0xC0) == 0x80) drop++;
        memmove(committedbuf, committedbuf + drop, have - drop + 1);
        have -= drop;
    }
    memcpy(committedbuf + have, text, add + 1);
}

/*
 * Saving the learning dictionary.
 *
 * It used to be written only by nativeClose, i.e. from the IME
 * service's onDestroy - which Android does not reliably call (the
 * process is simply killed when memory is needed, on reboot, on
 * an app update).  Everything learned since the process started
 * was lost each time, so learning rarely survived.  It is now
 * also saved whenever the keyboard is hidden (nativeSaveLearning).
 *
 * The save is skipped when nothing was learned since the last one
 * (the dictionary's generation is unchanged), and it is atomic:
 * written to a temporary file that then replaces the real one, so
 * a kill in mid-write cannot leave a truncated dictionary behind.
 * The learning dictionary is dictionary 0 (see nativeInit).
 */
static int learn_saved_generation = -1;

static int save_learning(void) {
    if (!engine_loaded) return -1;
    int gen = pobox_internal_generation(0);
    if (gen == learn_saved_generation) return 0;
    char *real = learndic.name;
    if (!real) return -1;
    size_t len = strlen(real);
    char *tmp = (char *)malloc(len + 8);
    if (!tmp) return -1;
    memcpy(tmp, real, len);
    memcpy(tmp + len, ".tmp", 5);
    /* pobox_save writes to the dictionary's own file name. */
    learndic.name = tmp;
    int r = pobox_save(&learndic);
    learndic.name = real;
    if (r == 0 && rename(tmp, real) != 0) r = -1;
    if (r != 0) remove(tmp);
    free(tmp);
    if (r == 0) learn_saved_generation = gen;
    return r;
}

/* Copy a jbyteArray into a NUL-terminated malloc'd buffer. */
static unsigned char *dup_bytes(JNIEnv *env, jbyteArray arr) {
    jsize len = (*env)->GetArrayLength(env, arr);
    unsigned char *buf = (unsigned char *)malloc(len + 1);
    if (!buf) return NULL;
    (*env)->GetByteArrayRegion(env, arr, 0, len, (jbyte *)buf);
    buf[len] = '\0';
    return buf;
}

static jbyteArray to_bytes(JNIEnv *env, const unsigned char *s) {
    jsize len = (jsize)strlen((const char *)s);
    jbyteArray arr = (*env)->NewByteArray(env, len);
    if (arr) (*env)->SetByteArrayRegion(env, arr, 0, len, (const jbyte *)s);
    return arr;
}

JNIEXPORT jboolean JNICALL
Java_net_pitecan_poboxime_PoBoxEngine_nativeInit(JNIEnv *env, jobject thiz,
                                                 jstring learnDictPath,
                                                 jstring mainDictPath,
                                                 jstring lexiconPath) {
    if (engine_loaded) {
        /* Already loaded in this process (see engine_loaded). */
        clear_context();
        initialized = 1;
        return JNI_TRUE;
    }
    if (!learnDictPath) return JNI_FALSE;
    const char *path = (*env)->GetStringUTFChars(env, learnDictPath, NULL);
    if (!path) return JNI_FALSE;
    memset(&learndic, 0, sizeof(learndic));
    learndic.name = strdup(path);           /* engine keeps the pointer */
    learndic.kind = POBOXDICT_STANDARD;
    learndic.type = POBOXDICT_TEXT;
    learndic.readonly = 0;
    (*env)->ReleaseStringUTFChars(env, learnDictPath, path);
    if (!learndic.name) return JNI_FALSE;

    if (pobox_init() < 0) return JNI_FALSE;
    /* The learning dictionary MUST stay dictionaries[0]:
     * pobox_searchctx_select() learns into the first STANDARD
     * dictionary. */
    if (pobox_usedict(&learndic) < 0) {
        free(learndic.name);
        learndic.name = NULL;
        return JNI_FALSE;
    }

    /* The bundled dictionary (fugodic + postal + modern) is
     * registered second, read-only. A load failure here is not
     * fatal: the IME keeps working with the learning dictionary
     * alone rather than not working at all - but the outcome is
     * recorded in main_dict_entries so the failure is visible
     * (previously the result was silently discarded). */
    main_dict_entries = -2;
    if (mainDictPath) {
        const char *mpath = (*env)->GetStringUTFChars(env, mainDictPath, NULL);
        if (mpath) {
            memset(&maindic, 0, sizeof(maindic));
            maindic.name = strdup(mpath);
            maindic.kind = POBOXDICT_STANDARD;
            maindic.type = POBOXDICT_TEXT;
            maindic.readonly = 1;
            (*env)->ReleaseStringUTFChars(env, mainDictPath, mpath);
            if (!maindic.name || pobox_usedict(&maindic) < 0) {
                main_dict_entries = -1;
            } else {
                main_dict_entries = (int)pobox_entries(&maindic);
            }
        }
    }
    /* The conversion lexicon.  Not fatal either: without it the
     * sentence converter falls back to its simple model. */
    lexicon_entries = -2;
    if (lexiconPath) {
        const char *lpath = (*env)->GetStringUTFChars(env, lexiconPath, NULL);
        if (lpath) {
            lexicon_entries = pbconv_open_lexicon(lpath) == 0
                ? pbconv_lexicon_entries() : -1;
            (*env)->ReleaseStringUTFChars(env, lexiconPath, lpath);
        }
    }
    /* Build the sentence converter's kana index over the
     * dictionaries just loaded (see engine/pbconv.c). */
    pbconv_prepare();
    /* What is in memory now is what is on disk. */
    learn_saved_generation = pobox_internal_generation(0);
    clear_context();
    engine_loaded = 1;
    initialized = 1;
    return JNI_TRUE;
}

JNIEXPORT jobjectArray JNICALL
Java_net_pitecan_poboxime_PoBoxEngine_nativeSearch(JNIEnv *env, jobject thiz,
                                                   jbyteArray pattern,
                                                   jboolean prefixMode) {
    if (!initialized || !pattern) return NULL;
    unsigned char *pat = dup_bytes(env, pattern);
    if (!pat) return NULL;

    /* Mirror pbserver.c: the context is applied before every
     * search, and trailing-space style prefix search is expressed
     * by the caller via prefixMode; exact match otherwise. */
    pobox_context(contextbuf, contextlen);
    pobox_searchmode(prefixMode ? 0 : POBOX_EXACT);
    int n = pobox_search(pat);
    free(pat);
    if (n <= 0) n = 0;
    if (n > MAXCANDS) n = MAXCANDS;

    unsigned char *cands[MAXCANDS];
    unsigned char *candpats[MAXCANDS];
    pobox_getcands(cands, candpats, 0, n);

    /* Interleaved pairs: word0, pattern0, word1, pattern1, ...
     * The patterns let the UI compute partial candidates and
     * next-key possibilities (assist keyboards). */
    jclass byteArrayClass = (*env)->FindClass(env, "[B");
    if (!byteArrayClass) return NULL;
    /* Two trailing elements after the pairs: the pattern the
     * engine actually searched with (canonical spelling - the
     * one the candidate patterns are in), and one typo-tier
     * byte per candidate.  The UI ranks by how much of the
     * typed reading a candidate's pattern covers; it must
     * compare in the engine's spelling, and it must not bury
     * the typo model's rescues. */
    jobjectArray result = (*env)->NewObjectArray(env, 2 * n + 2, byteArrayClass, NULL);
    if (!result) return NULL;
    for (int i = 0; i < n; i++) {
        jbyteArray w = to_bytes(env, cands[i] ? cands[i] : (unsigned char *)"");
        (*env)->SetObjectArrayElement(env, result, 2 * i, w);
        (*env)->DeleteLocalRef(env, w);
        jbyteArray p = to_bytes(env, candpats[i] ? candpats[i] : (unsigned char *)"");
        (*env)->SetObjectArrayElement(env, result, 2 * i + 1, p);
        (*env)->DeleteLocalRef(env, p);
    }
    {
        unsigned char tiers[MAXCANDS];
        int nt = pobox_getcandtiers(tiers, 0, n);
        jbyteArray q = to_bytes(env, (unsigned char *)pobox_lastquery());
        (*env)->SetObjectArrayElement(env, result, 2 * n, q);
        (*env)->DeleteLocalRef(env, q);
        jbyteArray t = (*env)->NewByteArray(env, nt);
        if (t) {
            if (nt > 0)
                (*env)->SetByteArrayRegion(env, t, 0, nt, (const jbyte *)tiers);
            (*env)->SetObjectArrayElement(env, result, 2 * n + 1, t);
            (*env)->DeleteLocalRef(env, t);
        }
    }
    return result;
}

JNIEXPORT void JNICALL
Java_net_pitecan_poboxime_PoBoxEngine_nativeSelect(JNIEnv *env, jobject thiz,
                                                   jint index) {
    if (!initialized) return;
    /* Capture the selected word and its reading (raw bytes)
     * before selecting: pobox_select() learns (current context ->
     * word); afterwards the word becomes the context for the next
     * search. */
    unsigned char *cands[MAXCANDS];
    unsigned char *candpats[MAXCANDS];
    int n = pobox_getcands(cands, candpats, 0, MAXCANDS);
    if (index < 0 || index >= n || !cands[index]) return;
    unsigned char *sel = (unsigned char *)strdup((char *)cands[index]);
    unsigned char *pat = candpats[index]
        ? (unsigned char *)strdup((char *)candpats[index]) : NULL;
    pobox_select(index);
    if (sel) {
        set_context(sel, pbconv_word_rid(sel, pat));
        committed_append(sel);
    }
    free(sel);
    free(pat);
}

JNIEXPORT void JNICALL
Java_net_pitecan_poboxime_PoBoxEngine_nativeSetContext(JNIEnv *env, jobject thiz,
                                                       jbyteArray word) {
    if (!word) return;
    unsigned char *w = dup_bytes(env, word);
    if (!w) return;
    /* Text that did not come from a candidate: its class is known
     * only when it is a kana word the lexicon lists. */
    set_context(w, initialized ? pbconv_word_rid(w, NULL) : -1);
    committed_append(w);
    free(w);
}

JNIEXPORT void JNICALL
Java_net_pitecan_poboxime_PoBoxEngine_nativeClearContext(JNIEnv *env, jobject thiz) {
    clear_context();
}

JNIEXPORT void JNICALL
Java_net_pitecan_poboxime_PoBoxEngine_nativeSetApproxPass(JNIEnv *env, jobject thiz,
                                                          jboolean on) {
    pobox_set_approx_pass(on ? 1 : 0);
}

JNIEXPORT void JNICALL
Java_net_pitecan_poboxime_PoBoxEngine_nativeSetTypoModel(JNIEnv *env, jobject thiz,
                                                         jboolean on) {
    pobox_set_typo_model(on ? 1 : 0);
    /* fix127: while the personal typo model is on, run the
     * typed-spelling substitution pass ALWAYS (kunrei mode 1),
     * not in automatic mode (2).  Automatic gates the pass on a
     * kunrei-style spelling having been typed earlier in this
     * process (the sticky typed_kunrei_seen flag); a hepburn
     * typist never produces one, so typed rescues never fired
     * on device at all (e.g. rigau -> chigau: the typed pair
     * r->t reaches "tigau", which canonicalizes to "chigau").
     * fix121's ktypo probes passed only because the harness
     * runs every row in one process and ktypo001 (tukue)
     * primes the flag for the rows below it.  The settings
     * switch is the user's opt-in, so it doubles as the
     * opt-in for the pass; off restores automatic (the pass
     * is inert while the model itself is off anyway).  The
     * solo-process proof lives in regtest/typo_solo_gates.sh. */
    pobox_set_typo_kunrei(on ? 1 : 2);
}

JNIEXPORT void JNICALL
Java_net_pitecan_poboxime_PoBoxEngine_nativeTypoEpochBump(JNIEnv *env, jobject thiz) {
    /* Typo model v1: one epoch = one input session; the
     * service bumps it at every input start. */
    pobox_typo_epoch_bump();
}

JNIEXPORT jint JNICALL
Java_net_pitecan_poboxime_PoBoxEngine_nativeNextKeys(JNIEnv *env, jobject thiz,
                                                     jbyteArray typed) {
    /* Assist keyboards: letter keys that can follow the typed
     * input, judged from the last search (pobox_nextkeys). */
    if (!initialized || !typed) return 0;
    unsigned char *t = dup_bytes(env, typed);
    if (!t) return 0;
    jint mask = (jint)pobox_nextkeys(t);
    free(t);
    return mask;
}

JNIEXPORT void JNICALL
Java_net_pitecan_poboxime_PoBoxEngine_nativeResetTypoLearning(JNIEnv *env, jobject thiz) {
    /* Typo model v1: forget every learned pair and
     * delete the table file ("<learndic>.typo"). */
    pobox_typo_learn_reset();
}

JNIEXPORT void JNICALL
Java_net_pitecan_poboxime_PoBoxEngine_nativeSetContextBias(JNIEnv *env, jobject thiz,
                                                           jboolean on) {
    pobox_set_context_bias(on ? 1 : 0);
}

JNIEXPORT void JNICALL
Java_net_pitecan_poboxime_PoBoxEngine_nativeSetContextBoost(JNIEnv *env, jobject thiz,
                                                             jobjectArray words) {
    jsize n = words ? (*env)->GetArrayLength(env, words) : 0;
    const char **list = NULL;
    jstring *elems = NULL;
    if (n > 0) {
        list = (const char **)calloc(n, sizeof(const char *));
        elems = (jstring *)calloc(n, sizeof(jstring));
        if (!list || !elems) {
            free(list); free(elems);
            return;
        }
        for (jsize i = 0; i < n; i++) {
            elems[i] = (jstring)(*env)->GetObjectArrayElement(env, words, i);
            list[i] = elems[i]
                ? (*env)->GetStringUTFChars(env, elems[i], NULL) : NULL;
        }
    }
    /* The engine copies the words; the UTF chars can be
     * released as soon as the call returns. */
    pobox_set_context_boost(list, n);
    if (elems) {
        for (jsize i = 0; i < n; i++) {
            if (elems[i] && list[i])
                (*env)->ReleaseStringUTFChars(env, elems[i], list[i]);
            if (elems[i])
                (*env)->DeleteLocalRef(env, elems[i]);
        }
    }
    free(list);
    free(elems);
}

JNIEXPORT void JNICALL
Java_net_pitecan_poboxime_PoBoxEngine_nativeRegister(JNIEnv *env, jobject thiz,
                                                     jbyteArray word,
                                                     jbyteArray pattern) {
    if (!initialized || !word || !pattern) return;
    unsigned char *w = dup_bytes(env, word);
    unsigned char *p = dup_bytes(env, pattern);
    if (w && p) pobox_regword(&learndic, w, p, (unsigned char *)"");
    free(w);
    free(p);
}

/*
 * Every entry of the learning dictionary (dictionary 0), as
 * interleaved pattern / word byte pairs in engine order (most
 * recently learned first), for the user-dictionary editor in
 * the settings.  The editor aggregates the raw entries into
 * (pattern, word) rows: learning also stores context variants
 * of a pair, which are separate entries here.  Entry strings
 * are read through the read-only internal accessors and copied
 * out at once, so the pointers' validity window (until the
 * next dictionary change) is not an issue.
 */
JNIEXPORT jobjectArray JNICALL
Java_net_pitecan_poboxime_PoBoxEngine_nativeLearnEntries(JNIEnv *env, jobject thiz) {
    if (!initialized) return NULL;
    int n = pobox_internal_nentries(0);
    if (n < 0) n = 0;
    jclass byteArrayClass = (*env)->FindClass(env, "[B");
    if (!byteArrayClass) return NULL;
    jobjectArray result = (*env)->NewObjectArray(env, 2 * n, byteArrayClass, NULL);
    if (!result) return NULL;
    for (int i = 0; i < n; i++) {
        const unsigned char *pat = NULL, *word = NULL, *ctx = NULL;
        if (pobox_internal_entry(0, i, &pat, &word, &ctx) != 0) {
            pat = NULL;
            word = NULL;
        }
        jbyteArray p = to_bytes(env, pat ? pat : (unsigned char *)"");
        (*env)->SetObjectArrayElement(env, result, 2 * i, p);
        (*env)->DeleteLocalRef(env, p);
        jbyteArray w = to_bytes(env, word ? word : (unsigned char *)"");
        (*env)->SetObjectArrayElement(env, result, 2 * i + 1, w);
        (*env)->DeleteLocalRef(env, w);
    }
    return result;
}

/*
 * Remove a (pattern, word) pair from the learning dictionary:
 * the plain entry and every context variant of it (see
 * pobox_delpair).  Returns how many entries were removed.
 * The caller persists with nativeSaveLearning; because the
 * removal happens in the one in-memory dictionary, the save
 * that follows cannot resurrect the pair.
 */
JNIEXPORT jint JNICALL
Java_net_pitecan_poboxime_PoBoxEngine_nativeDeleteLearnPair(JNIEnv *env, jobject thiz,
                                                            jbyteArray word,
                                                            jbyteArray pattern) {
    if (!initialized || !word || !pattern) return -1;
    unsigned char *w = dup_bytes(env, word);
    unsigned char *p = dup_bytes(env, pattern);
    int removed = -1;
    if (w && p) removed = pobox_delpair(&learndic, w, p);
    free(w);
    free(p);
    return (jint)removed;
}

/*
 * Remove every learned (previous word -> word) pair from the
 * learning dictionary - the entries that carry a context -
 * keeping the plain learned words.  Returns how many entries
 * were removed.  Persist with nativeSaveLearning.
 */
JNIEXPORT jint JNICALL
Java_net_pitecan_poboxime_PoBoxEngine_nativeClearPairs(JNIEnv *env, jobject thiz) {
    if (!initialized) return -1;
    return (jint)pobox_clearpairs(&learndic);
}

/*
 * Remove every entry of the learning dictionary.  Returns
 * how many entries were removed.  Persist with
 * nativeSaveLearning.
 */
JNIEXPORT jint JNICALL
Java_net_pitecan_poboxime_PoBoxEngine_nativeClearLearning(JNIEnv *env, jobject thiz) {
    if (!initialized) return -1;
    return (jint)pobox_clearlearn(&learndic);
}

/*
 * Import a learning-dictionary backup file (the format
 * pobox_save writes: pattern TAB word [TAB context] per line)
 * into the learning dictionary: the restore half of the
 * settings backup feature.  Entries already present are not
 * duplicated (see pobox_import_learn).  Returns an int array
 * {added, duplicates, skipped}, or NULL when the file cannot
 * be read.  Persist with nativeSaveLearning.
 */
JNIEXPORT jintArray JNICALL
Java_net_pitecan_poboxime_PoBoxEngine_nativeImportLearning(JNIEnv *env, jobject thiz,
                                                           jstring path) {
    if (!initialized || !path) return NULL;
    const char *p = (*env)->GetStringUTFChars(env, path, NULL);
    if (!p) return NULL;
    int added = 0, dups = 0, bad = 0;
    int rc = pobox_import_learn(&learndic, p, &added, &dups, &bad);
    (*env)->ReleaseStringUTFChars(env, path, p);
    if (rc != 0) return NULL;
    jintArray result = (*env)->NewIntArray(env, 3);
    if (!result) return NULL;
    jint vals[3] = { (jint)added, (jint)dups, (jint)bad };
    (*env)->SetIntArrayRegion(env, result, 0, 3, vals);
    return result;
}

/*
 * Progressive romaji -> kana conversion for the composing display,
 * using the engine's own Roma2Kana table and rules so the
 * composing text always matches the kana the engine itself would
 * offer as candidates.  Unconvertible tail characters are left as
 * romaji, which is exactly the progressive look.
 *
 * This used to call Roma2Kana() directly and gave up beyond 45
 * characters (Roma2Kana worked in a fixed 50-byte buffer), so a
 * long composition suddenly turned back into romaji.  It now goes
 * through pbconv_roma2kana_utf8(): the same table and rules
 * (checked against Roma2Kana over the whole dictionary) without
 * the length limit, up to PBCONV_MAXROMA characters.
 */
JNIEXPORT jbyteArray JNICALL
Java_net_pitecan_poboxime_PoBoxEngine_nativeRoma2Kana(JNIEnv *env, jobject thiz,
                                                      jbyteArray romaji) {
    if (!romaji) return NULL;
    unsigned char *roma = dup_bytes(env, romaji);
    if (!roma) return NULL;
    jsize len = (*env)->GetArrayLength(env, romaji);
    if (len <= 0 || len > PBCONV_MAXROMA) {
        jbyteArray out = to_bytes(env, roma);
        free(roma);
        return out;
    }
    /* Up to two kana (6 bytes of UTF-8) per romaji character. */
    unsigned char *kana_utf8 = (unsigned char *)malloc(6 * (size_t)len + 16);
    if (!kana_utf8) {
        jbyteArray out = to_bytes(env, roma);
        free(roma);
        return out;
    }
    pbconv_roma2kana_utf8(roma, kana_utf8, 6 * (int)len + 16);
    free(roma);
    jbyteArray out = to_bytes(env, kana_utf8);
    free(kana_utf8);
    return out;
}

/*
 * Sentence conversion (engine/pbconv.c): splits a reading made of
 * several words into dictionary words and returns the best whole
 * conversions plus the candidates for the first segment.
 *
 * Result layout: element 0 is "1" when the conversions should be
 * shown ahead of the predictive candidates, "0" otherwise; then
 * four elements per candidate:
 *   word (UTF-8),
 *   kind ("0" whole reading, "2" first segment only),
 *   number of romaji characters of the input it consumes,
 *   its segments' readings joined by TAB (what select will learn).
 */
JNIEXPORT jobjectArray JNICALL
Java_net_pitecan_poboxime_PoBoxEngine_nativeConvert(JNIEnv *env, jobject thiz,
                                                    jbyteArray pattern) {
    if (!initialized || !pattern) return NULL;
    unsigned char *pat = dup_bytes(env, pattern);
    if (!pat) return NULL;
    int n = pbconv_convert(pat, contextbuf, context_rid);
    free(pat);
    if (n < 0) n = 0;

    jclass byteArrayClass = (*env)->FindClass(env, "[B");
    if (!byteArrayClass) return NULL;
    jobjectArray result = (*env)->NewObjectArray(env, 1 + 4 * n, byteArrayClass, NULL);
    if (!result) return NULL;
    jbyteArray lead = to_bytes(env, (const unsigned char *)(pbconv_leads() ? "1" : "0"));
    (*env)->SetObjectArrayElement(env, result, 0, lead);
    (*env)->DeleteLocalRef(env, lead);
    for (int i = 0; i < n; i++) {
        char num[32];
        jbyteArray a;

        a = to_bytes(env, pbconv_cand_word(i));
        (*env)->SetObjectArrayElement(env, result, 1 + 4 * i, a);
        (*env)->DeleteLocalRef(env, a);

        snprintf(num, sizeof(num), "%d", pbconv_cand_kind(i));
        a = to_bytes(env, (const unsigned char *)num);
        (*env)->SetObjectArrayElement(env, result, 2 + 4 * i, a);
        (*env)->DeleteLocalRef(env, a);

        snprintf(num, sizeof(num), "%d", pbconv_cand_consumed(i));
        a = to_bytes(env, (const unsigned char *)num);
        (*env)->SetObjectArrayElement(env, result, 3 + 4 * i, a);
        (*env)->DeleteLocalRef(env, a);

        /* Readings of the learnable segments, TAB-separated. */
        int nseg = pbconv_cand_nsegs(i);
        size_t cap = 1;
        for (int s = 0; s < nseg; s++)
            cap += strlen((const char *)pbconv_seg_reading(i, s)) + 1;
        char *joined = (char *)malloc(cap);
        if (joined) {
            joined[0] = '\0';
            for (int s = 0; s < nseg; s++) {
                if (!pbconv_seg_learnable(i, s)) continue;
                if (joined[0]) strcat(joined, "\t");
                strcat(joined, (const char *)pbconv_seg_reading(i, s));
            }
        }
        a = to_bytes(env, (const unsigned char *)(joined ? joined : ""));
        free(joined);
        (*env)->SetObjectArrayElement(env, result, 4 + 4 * i, a);
        (*env)->DeleteLocalRef(env, a);
    }
    return result;
}

/*
 * Learning for a candidate of the most recent nativeConvert:
 * every dictionary segment is registered in the learning
 * dictionary the way pobox_select() registers a selected
 * candidate - the word under its reading, plus the pair
 * (previous word -> word) as a context entry - so both the
 * predictive search and the next conversion prefer it.  The
 * context then moves on to the last segment, as nativeSelect
 * does for a single word.  Must be called before the next
 * nativeConvert (the index refers to that result).
 */
JNIEXPORT void JNICALL
Java_net_pitecan_poboxime_PoBoxEngine_nativeConvertSelect(JNIEnv *env, jobject thiz,
                                                          jint index) {
    if (!initialized) return;
    int nseg = pbconv_cand_nsegs(index);
    if (nseg <= 0) return;
    for (int s = 0; s < nseg; s++) {
        const unsigned char *w = pbconv_seg_word(index, s);
        const unsigned char *r = pbconv_seg_reading(index, s);
        if (!*w) continue;
        /* Copies: pobox_regword reorders the learning dictionary,
         * which invalidates nothing here, but the context buffer
         * must not alias the string being registered. */
        unsigned char ctx[CONTEXT_MAX + 1];
        strcpy((char *)ctx, (char *)contextbuf);
        if (pbconv_seg_learnable(index, s) && *r)
            pobox_regword(&learndic, (unsigned char *)w, (unsigned char *)r, ctx);
        set_context(w, -1);
    }
    /* The class of the candidate's last word is what the next
     * reading (or the next-word candidates) connects from. */
    context_rid = pbconv_cand_rid(index);
    committed_append(pbconv_cand_word(index));
}

/*
 * Next-word candidates for the strip right after a commit
 * (engine/pbconv.c, "Next-word candidates"): words chosen after
 * the committed word before, set continuations of the committed
 * text, and the particles/endings likely to follow a word of
 * its class.  Returns the words (UTF-8); empty when there is
 * nothing worth offering.
 */
JNIEXPORT jobjectArray JNICALL
Java_net_pitecan_poboxime_PoBoxEngine_nativeNextWords(JNIEnv *env, jobject thiz) {
    if (!initialized) return NULL;
    int n = pbconv_next(contextbuf, committedbuf, context_rid);
    if (n < 0) n = 0;
    jclass byteArrayClass = (*env)->FindClass(env, "[B");
    if (!byteArrayClass) return NULL;
    jobjectArray result = (*env)->NewObjectArray(env, n, byteArrayClass, NULL);
    if (!result) return NULL;
    for (int i = 0; i < n; i++) {
        jbyteArray a = to_bytes(env, pbconv_next_word(i));
        (*env)->SetObjectArrayElement(env, result, i, a);
        (*env)->DeleteLocalRef(env, a);
    }
    return result;
}

/*
 * Candidate index of the most recent nativeNextWords was
 * committed.  A learned pair is learned again (so it stays at
 * the front); the word then becomes the context, exactly as
 * after any other commit.  With learn == false nothing is
 * written to the learning dictionary.
 */
JNIEXPORT void JNICALL
Java_net_pitecan_poboxime_PoBoxEngine_nativeNextSelect(JNIEnv *env, jobject thiz,
                                                       jint index, jboolean learn) {
    if (!initialized) return;
    const unsigned char *w0 = pbconv_next_word(index);
    if (!*w0) return;
    /* Copies: the list is rebuilt by the next pbconv_next(). */
    unsigned char *w = (unsigned char *)strdup((const char *)w0);
    unsigned char *r = (unsigned char *)strdup((const char *)pbconv_next_reading(index));
    int rid = pbconv_next_rid(index);
    if (w && r) {
        if (learn && *r) {
            unsigned char ctx[CONTEXT_MAX + 1];
            strcpy((char *)ctx, (char *)contextbuf);
            pobox_regword(&learndic, w, r, ctx);
        }
        set_context(w, rid);
        committed_append(w);
    }
    free(w);
    free(r);
}

/* Write the learning dictionary to disk if it changed since the
 * last save (see save_learning). */
JNIEXPORT jboolean JNICALL
Java_net_pitecan_poboxime_PoBoxEngine_nativeSaveLearning(JNIEnv *env, jobject thiz) {
    if (!initialized) return JNI_FALSE;
    return save_learning() == 0 ? JNI_TRUE : JNI_FALSE;
}

/* The bundled dictionary's loaded entry count, recorded by
 * nativeInit (see main_dict_entries for the value encoding). */
JNIEXPORT jint JNICALL
Java_net_pitecan_poboxime_PoBoxEngine_nativeMainDictEntries(JNIEnv *env, jobject thiz) {
    return (jint)main_dict_entries;
}

/* The conversion lexicon's entry count, recorded by nativeInit
 * (see lexicon_entries for the value encoding). */
JNIEXPORT jint JNICALL
Java_net_pitecan_poboxime_PoBoxEngine_nativeLexiconEntries(JNIEnv *env, jobject thiz) {
    return (jint)lexicon_entries;
}

/* The dictionaries stay loaded (see engine_loaded): closing only
 * saves what was learned and stops serving calls until the next
 * nativeInit. */
JNIEXPORT void JNICALL
Java_net_pitecan_poboxime_PoBoxEngine_nativeClose(JNIEnv *env, jobject thiz) {
    if (!initialized) return;
    save_learning();
    pobox_finish();
    clear_context();
    initialized = 0;
}
