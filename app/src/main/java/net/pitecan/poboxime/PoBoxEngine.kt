package net.pitecan.poboxime

import java.io.File
import java.nio.charset.Charset

/**
 * Kotlin facade over the OpenPOBox engine (libpobox.so, see cpp/pobox_jni.c).
 *
 * Charset strategy (prototype stopgap): the engine is byte-oriented and
 * predates UTF-8. Patterns are romaji (ASCII, so EUC-JP bytes == ASCII).
 * Returned candidates are a mix of EUC-JP (engine-generated kana) and
 * Shift_JIS (dictionary words, because fugodic is SJIS). Each candidate
 * is decoded by trying EUC-JP first, then Shift_JIS — the same approach
 * used in the desktop verification (BUILD-NOTES.md). Once the engine and
 * dictionary are normalized to UTF-8 this layer becomes a plain decode.
 */
object PoBoxEngine {
    private val EUC_JP: Charset = Charset.forName("EUC-JP")
    private val SHIFT_JIS: Charset = Charset.forName("Shift_JIS")

    @Volatile
    var isInitialized: Boolean = false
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
        // Words are stored in the dictionary in Shift_JIS (fugodic format).
        nativeRegister(word.toByteArray(SHIFT_JIS), pattern.toByteArray(EUC_JP))
    }

    fun close() {
        if (!isInitialized) return
        nativeClose()
        isInitialized = false
    }

    /**
     * Candidate words arrive in mixed encodings: engine-generated
     * kana and the original fugodic entries are EUC-JP, while the
     * merged postal/modern entries are UTF-8. Decode order:
     * strict EUC-JP, then strict UTF-8, then Shift_JIS. This is
     * unambiguous in practice: every non-ASCII UTF-8 character
     * contains a continuation byte (0x80-0xBF) where EUC-JP
     * requires 0xA1-0xFE, so UTF-8 text always fails strict
     * EUC-JP decoding at its first Japanese character, and EUC-JP
     * kana lead bytes (0xA4/0xA5) are never valid UTF-8. Only
     * okurigana candidates (UTF-8 word + EUC-JP kana suffix) can
     * lose their suffix - a known, pre-existing limitation.
     */
    private fun decodeCandidate(bytes: ByteArray): String {
        return try {
            EUC_JP.newDecoder().decode(java.nio.ByteBuffer.wrap(bytes)).toString()
        } catch (e: Exception) {
            try {
                Charsets.UTF_8.newDecoder()
                    .decode(java.nio.ByteBuffer.wrap(bytes)).toString()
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
