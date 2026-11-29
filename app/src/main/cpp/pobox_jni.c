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
 * The engine predates UTF-8: patterns are ASCII romaji, internally
 * generated kana candidates are EUC-JP, and words loaded from the
 * bundled fugodic dictionary are Shift_JIS (see BUILD-NOTES.md in
 * openpobox-check). To keep this bridge byte-transparent, all string
 * parameters/results are byte arrays; charset handling (EUC-JP /
 * Shift_JIS <-> UTF-8) is done on the Kotlin side with java.nio.charset.
 * Long-term fix: normalize the dictionary to UTF-8 and teach the
 * engine UTF-8 (tracked in README.md "Remaining issues").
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

#define MAXCANDS 100

static POBoxDict learndic;      /* writable learning dictionary */
static int initialized = 0;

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
                                                 jstring learnDictPath) {
    const char *path = (*env)->GetStringUTFChars(env, learnDictPath, NULL);
    if (!path) return JNI_FALSE;
    memset(&learndic, 0, sizeof(learndic));
    learndic.name = strdup(path);           /* engine keeps the pointer */
    learndic.kind = POBOXDICT_STANDARD;
    learndic.type = POBOXDICT_TEXT;
    learndic.readonly = 0;
    (*env)->ReleaseStringUTFChars(env, learnDictPath, path);

    if (pobox_init() < 0) return JNI_FALSE;
    if (pobox_usedict(&learndic) < 0) return JNI_FALSE;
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

    /* Mirror pbserver.c: trailing-space style prefix search is expressed
     * by the caller via prefixMode; exact match otherwise. */
    pobox_searchmode(prefixMode ? 0 : POBOX_EXACT);
    int n = pobox_search(pat);
    free(pat);
    if (n <= 0) n = 0;
    if (n > MAXCANDS) n = MAXCANDS;

    unsigned char *cands[MAXCANDS];
    unsigned char *candpats[MAXCANDS];
    pobox_getcands(cands, candpats, 0, n);

    jclass byteArrayClass = (*env)->FindClass(env, "[B");
    jobjectArray result = (*env)->NewObjectArray(env, n, byteArrayClass, NULL);
    for (int i = 0; i < n; i++) {
        jbyteArray b = to_bytes(env, cands[i] ? cands[i] : (unsigned char *)"");
        (*env)->SetObjectArrayElement(env, result, i, b);
        (*env)->DeleteLocalRef(env, b);
    }
    return result;
}

JNIEXPORT void JNICALL
Java_net_pitecan_poboxime_PoBoxEngine_nativeSelect(JNIEnv *env, jobject thiz,
                                                   jint index) {
    if (initialized) pobox_select(index);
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

JNIEXPORT void JNICALL
Java_net_pitecan_poboxime_PoBoxEngine_nativeClose(JNIEnv *env, jobject thiz) {
    if (!initialized) return;
    pobox_usedict(NULL);    /* saves the learning dictionary, as "0" does */
    pobox_finish();
    initialized = 0;
}
