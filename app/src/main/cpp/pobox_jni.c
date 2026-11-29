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
#include <stdlib.h>
#include <string.h>
#include "engine/poboxlib.h"
#include "engine/romakana.h"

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
                                                 jstring mainDictPath) {
    const char *path = (*env)->GetStringUTFChars(env, learnDictPath, NULL);
    if (!path) return JNI_FALSE;
    memset(&learndic, 0, sizeof(learndic));
    learndic.name = strdup(path);           /* engine keeps the pointer */
    learndic.kind = POBOXDICT_STANDARD;
    learndic.type = POBOXDICT_TEXT;
    learndic.readonly = 0;
    (*env)->ReleaseStringUTFChars(env, learnDictPath, path);

    if (pobox_init() < 0) return JNI_FALSE;
    /* The learning dictionary MUST stay dictionaries[0]:
     * pobox_searchctx_select() learns into the first STANDARD
     * dictionary. */
    if (pobox_usedict(&learndic) < 0) return JNI_FALSE;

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
            if (pobox_usedict(&maindic) < 0) {
                main_dict_entries = -1;
            } else {
                main_dict_entries = (int)pobox_entries(&maindic);
            }
        }
    }
    contextbuf[0] = '\0';
    contextlen = 0;
    initialized = 1;
    return JNI_TRUE;
}

JNIEXPORT jobjectArray JNICALL
Java_net_pitecan_poboxime_PoBoxEngine_nativeSearch(JNIEnv *env, jobject thiz,
                                                   jbyteArray pattern,
                                                   jboolean prefixMode) {
    if (!initialized) return NULL;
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
    jobjectArray result = (*env)->NewObjectArray(env, 2 * n, byteArrayClass, NULL);
    for (int i = 0; i < n; i++) {
        jbyteArray w = to_bytes(env, cands[i] ? cands[i] : (unsigned char *)"");
        (*env)->SetObjectArrayElement(env, result, 2 * i, w);
        (*env)->DeleteLocalRef(env, w);
        jbyteArray p = to_bytes(env, candpats[i] ? candpats[i] : (unsigned char *)"");
        (*env)->SetObjectArrayElement(env, result, 2 * i + 1, p);
        (*env)->DeleteLocalRef(env, p);
    }
    return result;
}

JNIEXPORT void JNICALL
Java_net_pitecan_poboxime_PoBoxEngine_nativeSelect(JNIEnv *env, jobject thiz,
                                                   jint index) {
    if (!initialized) return;
    /* Capture the selected word (raw bytes) before selecting:
     * pobox_select() learns (current context -> word); afterwards
     * the word becomes the context for the next search. */
    unsigned char *cands[MAXCANDS];
    unsigned char *candpats[MAXCANDS];
    int n = pobox_getcands(cands, candpats, 0, MAXCANDS);
    unsigned char sel[CONTEXT_MAX + 1];
    int have = 0;
    if (index >= 0 && index < n && cands[index]) {
        strncpy((char *)sel, (char *)cands[index], CONTEXT_MAX);
        sel[CONTEXT_MAX] = '\0';
        have = 1;
    }
    pobox_select(index);
    if (have) {
        strcpy((char *)contextbuf, (char *)sel);
        contextlen = (int)strlen((char *)contextbuf);
    }
}

JNIEXPORT void JNICALL
Java_net_pitecan_poboxime_PoBoxEngine_nativeSetContext(JNIEnv *env, jobject thiz,
                                                       jbyteArray word) {
    unsigned char *w = dup_bytes(env, word);
    if (!w) return;
    strncpy((char *)contextbuf, (char *)w, CONTEXT_MAX);
    contextbuf[CONTEXT_MAX] = '\0';
    contextlen = (int)strlen((char *)contextbuf);
    free(w);
}

JNIEXPORT void JNICALL
Java_net_pitecan_poboxime_PoBoxEngine_nativeClearContext(JNIEnv *env, jobject thiz) {
    contextbuf[0] = '\0';
    contextlen = 0;
}

JNIEXPORT void JNICALL
Java_net_pitecan_poboxime_PoBoxEngine_nativeRegister(JNIEnv *env, jobject thiz,
                                                     jbyteArray word,
                                                     jbyteArray pattern) {
    if (!initialized) return;
    unsigned char *w = dup_bytes(env, word);
    unsigned char *p = dup_bytes(env, pattern);
    if (w && p) pobox_regword(&learndic, w, p, (unsigned char *)"");
    free(w);
    free(p);
}

/*
 * Progressive romaji -> kana conversion for the composing display,
 * using the engine's own Roma2Kana table (romakana_he.c) so the
 * composing text always matches the kana the engine itself would
 * offer as candidates.  Unconvertible tail characters are left as
 * romaji by Roma2Kana, which is exactly the progressive look.
 *
 * Roma2Kana copies its input into a fixed 50-byte buffer, so long
 * inputs are returned unchanged instead of being converted.
 */
JNIEXPORT jbyteArray JNICALL
Java_net_pitecan_poboxime_PoBoxEngine_nativeRoma2Kana(JNIEnv *env, jobject thiz,
                                                      jbyteArray romaji) {
    static RomaKana *table = NULL;
    if (!table) table = InitRomaTable();
    unsigned char *roma = dup_bytes(env, romaji);
    if (!roma) return NULL;
    jsize len = (*env)->GetArrayLength(env, romaji);
    if (len <= 0 || len > 45 || !table) {
        jbyteArray out = to_bytes(env, roma);
        free(roma);
        return out;
    }
    unsigned char kana[256];
    unsigned char kana_utf8[3 * 256];
    Roma2Kana(roma, kana, table);
    free(roma);
    /* Roma2Kana emits EUC-JP; convert so the Kotlin side only
     * ever receives UTF-8 from the engine. */
    pobox_euc_to_utf8(kana, kana_utf8, sizeof(kana_utf8));
    return to_bytes(env, kana_utf8);
}

/* The bundled dictionary's loaded entry count, recorded by
 * nativeInit (see main_dict_entries for the value encoding). */
JNIEXPORT jint JNICALL
Java_net_pitecan_poboxime_PoBoxEngine_nativeMainDictEntries(JNIEnv *env, jobject thiz) {
    return (jint)main_dict_entries;
}

JNIEXPORT void JNICALL
Java_net_pitecan_poboxime_PoBoxEngine_nativeClose(JNIEnv *env, jobject thiz) {
    if (!initialized) return;
    pobox_usedict(NULL);    /* saves the learning dictionary, as "0" does */
    pobox_finish();
    initialized = 0;
    main_dict_entries = -2;
}
