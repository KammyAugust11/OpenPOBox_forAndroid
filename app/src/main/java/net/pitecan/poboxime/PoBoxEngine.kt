package net.pitecan.poboxime

import java.io.File
import java.nio.charset.Charset

/**
 * Kotlin facade over the OpenPOBox engine (libpobox.so, see cpp/pobox_jni.c).
 *
 * Charset strategy: the bundled dictionary is UTF-8, and the engine
 * converts the kana it generates itself (kana fallbacks, okurigana
 * tails, Roma2Kana results) to UTF-8 before returning it
 * (pobox_euc_to_utf8 in poboxlib.c), so candidates arriving here
 * are UTF-8. decodeCandidate still tries EUC-JP and Shift_JIS after
 * UTF-8, but only as a legacy fallback for learning-dictionary
 * entries written by older builds, whose bytes were stored raw.
 * Patterns are romaji (ASCII, so EUC-JP bytes == ASCII).
 */
object PoBoxEngine {
    private val EUC_JP: Charset = Charset.forName("EUC-JP")
    private val SHIFT_JIS: Charset = Charset.forName("Shift_JIS")

    @Volatile
    var isInitialized: Boolean = false
        private set

    /**
     * Total native searches issued since process start
     * (instrumentation only - see PerfStats). The IME diffs this
     * around its auxiliary searches to count how many engine
     * searches the partial / segmentation passes performed.
     * Incremented on the IME's main thread; exactness under
     * concurrency is not required for statistics.
     */
    @Volatile
    var searchCount: Long = 0
        private set

    init {
        System.loadLibrary("pobox")
    }

    /** [learnDictFile] must be a writable file in POBox text-dict format. */
    /**
     * [learnDictFile] is the writable learning dictionary (it must
     * stay the engine's first dictionary: select() learns into it).
     * [mainDictFile] is the bundled read-only dictionary
     * (fugodic + postal + modern words); pass null to run with the
     * learning dictionary alone.
     */
    fun init(learnDictFile: File, mainDictFile: File?): Boolean {
        if (isInitialized) return true
        isInitialized = nativeInit(
            learnDictFile.absolutePath,
            mainDictFile?.absolutePath
        )
        return isInitialized
    }

    /**
     * Predictive search for a romaji [pattern].
     * [prefixMode] = true requests prefix/fuzzy search (the trailing-space
     * mode of the desktop protocol; engine searchmode 0); false is
     * exact-pattern search. Note: the engine's approximate (fuzzy)
     * matching is active in both modes - pobox_searchmode() computes it
     * as (mode | POBOX_APPROXIMATE), an upstream quirk we deliberately
     * keep. Partial readings and consonant-only patterns therefore
     * still return candidates, which the POBox Touch-style UI relies on.
     */
    fun search(pattern: String, prefixMode: Boolean): List<String> =
        searchWithPatterns(pattern, prefixMode).map { it.first }

    /**
     * Like [search] but also returns each candidate's reading
     * pattern (romaji, as stored in the dictionary). An empty
     * [pattern] is allowed here (unlike [search]): with a context
     * set it produces the next-word (tsunagari) candidates.
     */
    fun searchWithPatterns(pattern: String, prefixMode: Boolean): List<Pair<String, String>> {
        if (!isInitialized) return emptyList()
        searchCount++
        val raw = nativeSearch(pattern.toByteArray(EUC_JP), prefixMode)
            ?: return emptyList()
        val result = ArrayList<Pair<String, String>>(raw.size / 2)
        var i = 0
        while (i + 1 < raw.size) {
            val word = decodeCandidate(raw[i])
            val pat = String(raw[i + 1], EUC_JP)
            result.add(word to pat)
            i += 2
        }
        return result
    }

    /**
     * Set the next-word prediction context to [text] (used after
     * committing text that did not come from the engine's own
     * candidate list; engine candidates set it automatically in
     * nativeSelect). Encoded as UTF-8, matching the bundled
     * dictionary's context fields.
     */
    fun setContext(text: String) {
        if (isInitialized) nativeSetContext(text.toByteArray(Charsets.UTF_8))
    }

    fun clearContext() {
        if (isInitialized) nativeClearContext()
    }

    /**
     * Notify the engine that candidate [index] was chosen. This is the
     * learning path: pobox_select() registers the chosen word - with
     * the reading pattern that produced it, plus a context variant -
     * into the learning dictionary and moves the entry to the front of
     * the dictionary (pobox_regword), so it leads the candidate list
     * the next time the same reading is typed. (Verified against
     * poboxlib.c; the desktop protocol's "5"/"8" commands do the same.)
     *
     * Ordering constraint: [index] refers to the engine's current
     * candidate list, so call this BEFORE the next [search].
     */
    fun select(index: Int) {
        if (isInitialized) nativeSelect(index)
    }

    /**
     * Progressive romaji -> hiragana conversion via the engine's own
     * Roma2Kana table (the same conversion the engine applies to its
     * kana candidates). Unconvertible tail characters stay romaji, so
     * "kan" -> "かん" and "ky" -> "ky". Works before/without init:
     * the table is independent of the dictionaries.
     */
    fun roma2Kana(pattern: String): String {
        if (pattern.isEmpty()) return ""
        val raw = nativeRoma2Kana(pattern.toByteArray(EUC_JP)) ?: return pattern
        return decodeCandidate(raw)
    }

    /** Register [word] with reading [pattern] (romaji) in the learning dict. */
    fun register(word: String, pattern: String) {
        if (!isInitialized) return
        // Words are stored in the dictionary in UTF-8 (bundled
        // dictionary format), so learned entries decode the same
        // way as bundled ones.
        nativeRegister(word.toByteArray(Charsets.UTF_8), pattern.toByteArray(EUC_JP))
    }

    fun close() {
        if (!isInitialized) return
        nativeClose()
        isInitialized = false
    }

    /**
     * Candidate words arrive in UTF-8: the bundled dictionary is
     * UTF-8 and the engine converts its own kana output to UTF-8
     * (pobox_euc_to_utf8), including okurigana composites, which
     * are single UTF-8 strings now. UTF-8 is therefore tried
     * FIRST - the previous EUC-JP-first order mis-decoded UTF-8
     * words whose bytes also parse as valid EUC-JP (e.g. 絶好）
     * into unrelated kanji. The EUC-JP / Shift_JIS fallbacks only
     * serve learning-dictionary entries stored by older builds.
     */
    private fun decodeCandidate(bytes: ByteArray): String {
        return try {
            Charsets.UTF_8.newDecoder()
                .decode(java.nio.ByteBuffer.wrap(bytes)).toString()
        } catch (e: Exception) {
            try {
                EUC_JP.newDecoder().decode(java.nio.ByteBuffer.wrap(bytes)).toString()
            } catch (e2: Exception) {
                String(bytes, SHIFT_JIS)
            }
        }
    }

    private external fun nativeInit(learnDictPath: String, mainDictPath: String?): Boolean
    private external fun nativeSearch(pattern: ByteArray, prefixMode: Boolean): Array<ByteArray>?
    private external fun nativeSelect(index: Int)
    private external fun nativeRegister(word: ByteArray, pattern: ByteArray)
    private external fun nativeRoma2Kana(romaji: ByteArray): ByteArray?
    private external fun nativeSetContext(word: ByteArray)
    private external fun nativeClearContext()
    private external fun nativeClose()
}
