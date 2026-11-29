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

    // ---- exact-search pruning (performance) -------------------------
    //
    // An engine search costs a full linear scan of both
    // dictionaries (~35-45 ms on a mid-range phone), and the
    // auxiliary passes (partial candidates)
    // issue many exact searches per keystroke. The readings
    // index lets those passes skip searches that provably
    // return nothing but the engine's generated forms: in an
    // exact search, every candidate whose pattern equals the
    // queried pattern is either one of the three generated
    // forms (hiragana / katakana / raw, always added by
    // search_impl) or a dictionary entry whose reading IS the
    // pattern (word and context segments both match on the
    // entry's own pattern; the okurigana segment never runs
    // in exact mode). So if the pattern is not a reading in
    // either dictionary, the exact result is exactly the
    // generated forms, which the caller can synthesise locally
    // for free. The index therefore only needs the SET of
    // readings, stored as a sorted array of their Java string
    // hashes (~195k readings -> ~0.8 MB): a hash collision can
    // only cause a false positive (an unnecessary real search),
    // never a false negative.
    //
    // Learned entries are covered two ways: the index is built
    // from the dictionary FILES (the learning dictionary file
    // included), and readings learned at runtime (register(),
    // and select(), which learns under the selected candidate's
    // own pattern) are added to a session set as they happen.

    /** Sorted hashes of every reading in both dictionary files. */
    @Volatile
    private var readingsIndex: IntArray? = null

    /** Hashes of readings learned since the index was built. */
    private val learnedReadingHashes = HashSet<Int>()

    /**
     * Results of recent exact searches, keyed by pattern. An
     * exact search's result depends on the dictionaries and on
     * the engine context, so the cache is dropped whenever
     * either can change: select(), register(), setContext()
     * and clearContext() all clear it.
     */
    private val exactCache =
        object : LinkedHashMap<String, List<Pair<String, String>>>(
            64, 0.75f, true
        ) {
            override fun removeEldestEntry(
                eldest: MutableMap.MutableEntry<
                    String, List<Pair<String, String>>>
            ): Boolean = size > EXACT_CACHE_MAX
        }

    /** Result pairs of the most recent [searchWithPatterns]
     * call; select() learns under the selected pair's pattern,
     * mirroring the engine's candspat[selindex]. */
    private var lastSearchResults: List<Pair<String, String>> = emptyList()

    private const val EXACT_CACHE_MAX = 256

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
     * [lexiconFile] is the conversion lexicon (pblex.bin: word
     * and connection costs for [convert] and [nextWords]); pass
     * null to convert with the simple model.
     */
    fun init(
        learnDictFile: File,
        mainDictFile: File?,
        lexiconFile: File? = null
    ): Boolean {
        if (isInitialized) return true
        isInitialized = nativeInit(
            learnDictFile.absolutePath,
            mainDictFile?.absolutePath,
            lexiconFile?.absolutePath
        )
        if (isInitialized) buildReadingsIndexAsync(learnDictFile, mainDictFile)
        return isInitialized
    }

    /**
     * Entries loaded into the bundled (main) dictionary at
     * init: >= 0 is the loaded count, -1 means the load was
     * attempted but failed (the IME is running on the learning
     * dictionary alone), -2 means no bundled dictionary was
     * supplied or the engine is not initialised. Surfaced on
     * the settings screen so a silent load failure is visible.
     */
    fun mainDictEntries(): Int =
        if (isInitialized) nativeMainDictEntries() else -2

    /**
     * Entries of the conversion lexicon loaded at init, with the
     * same encoding as [mainDictEntries]: >= 0 loaded, -1 load
     * failed (conversion runs on the simple model), -2 none.
     */
    fun lexiconEntries(): Int =
        if (isInitialized) nativeLexiconEntries() else -2

    /**
     * Build the readings index from the dictionary files on a
     * background thread. Until it is ready, [mayHaveReading]
     * answers true for everything, so behaviour is unchanged.
     * The scan works on raw bytes: a reading is the field
     * before the first TAB of each line, and for the ASCII
     * bytes readings consist of, the Java string hash can be
     * accumulated byte by byte without materialising strings.
     * Any failure leaves the index unbuilt (never prune).
     */
    private fun buildReadingsIndexAsync(learnFile: File, mainFile: File?) {
        val thread = Thread {
            try {
                val hashes = HashSet<Int>()
                for (file in listOfNotNull(mainFile, learnFile)) {
                    val bytes = file.readBytes()
                    var lineStart = 0
                    var i = 0
                    while (i <= bytes.size) {
                        if (i == bytes.size || bytes[i] == '\n'.code.toByte()) {
                            var fieldEnd = lineStart
                            while (fieldEnd < i &&
                                bytes[fieldEnd] != '\t'.code.toByte()
                            ) {
                                fieldEnd++
                            }
                            if (fieldEnd > lineStart) {
                                var h = 0
                                for (j in lineStart until fieldEnd) {
                                    h = 31 * h + (bytes[j].toInt() and 0xFF)
                                }
                                hashes.add(h)
                            }
                            lineStart = i + 1
                        }
                        i++
                    }
                }
                val sorted = hashes.toIntArray()
                sorted.sort()
                synchronized(learnedReadingHashes) {
                    learnedReadingHashes.clear()
                }
                readingsIndex = sorted
            } catch (t: Throwable) {
                // No index: mayHaveReading stays permissive.
            }
        }
        thread.isDaemon = true
        thread.name = "pobox-readings-index"
        thread.start()
    }

    /**
     * True when an exact search for [pattern] could return a
     * dictionary candidate (i.e. [pattern] is, or may be, a
     * reading in either dictionary). False is a proof that the
     * exact result is only the generated forms.
     */
    fun mayHaveReading(pattern: String): Boolean {
        val index = readingsIndex ?: return true
        val h = pattern.hashCode()
        synchronized(learnedReadingHashes) {
            if (learnedReadingHashes.contains(h)) return true
        }
        return index.binarySearch(h) >= 0
    }

    /**
     * Canonicalise a typed romaji pattern to the dictionary's
     * reading convention. Dictionary readings write ん with a
     * single "n" (e.g. 変換 is "henkan"), but users coming from
     * other IMEs habitually type ん as "nn" ("hennkann"); the
     * engine matches readings literally, so an "nn" pattern
     * finds no dictionary entry at all and only the generated
     * kana fallbacks remain. Collapse "nn" to "n" wherever the
     * pair stands for ん: when the following character is not
     * a vowel or "y" (there "nn" is ん + a な行/にゃ行 onset
     * and the readings genuinely contain it - "konna",
     * "kanni", "konnyaku" - so it is kept), or at the end of
     * the pattern. Applied at every search entry point below
     * so the searched pattern, the readings-index test and the
     * exact-search cache all see the same canonical form.
     */
    fun normalizePattern(pattern: String): String {
        if (!pattern.contains("nn")) return pattern
        var cur = pattern
        while (true) {
            val sb = StringBuilder(cur.length)
            var changed = false
            var i = 0
            while (i < cur.length) {
                if (cur[i] == 'n' && i + 1 < cur.length &&
                    cur[i + 1] == 'n'
                ) {
                    val next = if (i + 2 < cur.length) cur[i + 2] else null
                    if (next == null || next !in "aiueoy") {
                        sb.append('n')
                        i += 2
                        changed = true
                        continue
                    }
                }
                sb.append(cur[i])
                i++
            }
            cur = sb.toString()
            if (!changed) return cur
        }
    }

    /**
     * Exact search (prefixMode = false) with pruning: when the
     * readings index proves [pattern] is not a dictionary
     * reading, the engine's answer is synthesised locally (the
     * three generated forms, in engine order, deduplicated by
     * word as the engine dedupes them) instead of paying for a
     * full dictionary scan. Results are cached per pattern;
     * see [exactCache] for the invalidation rule.
     */
    fun searchExactWithPatterns(
        pattern: String
    ): List<Pair<String, String>> {
        val canonical = normalizePattern(pattern)
        synchronized(exactCache) {
            exactCache[canonical]?.let { return it }
        }
        val result = if (mayHaveReading(canonical)) {
            searchWithPatterns(canonical, prefixMode = false)
        } else {
            generatedForms(canonical)
        }
        synchronized(exactCache) { exactCache[canonical] = result }
        return result
    }

    /**
     * The candidates an exact search always starts with, in
     * engine order: the pattern's hiragana form, its katakana
     * form (hiragana shifted by +0x60, the A4->A5 lead flip in
     * the engine), and the raw pattern - each tagged with the
     * pattern itself, deduplicated by word.
     */
    private fun generatedForms(
        pattern: String
    ): List<Pair<String, String>> {
        val hiragana = roma2Kana(pattern)
        val katakana = StringBuilder(hiragana.length)
        for (ch in hiragana) {
            katakana.append(
                if (ch in 'ぁ'..'ゖ') (ch.code + 0x60).toChar() else ch
            )
        }
        val out = ArrayList<Pair<String, String>>(3)
        for (word in listOf(hiragana, katakana.toString(), pattern)) {
            if (out.none { it.first == word }) out.add(word to pattern)
        }
        return out
    }

    private fun noteLearnedReading(pattern: String?) {
        if (pattern.isNullOrEmpty()) return
        synchronized(learnedReadingHashes) {
            learnedReadingHashes.add(pattern.hashCode())
        }
    }

    private fun clearExactCache() {
        synchronized(exactCache) { exactCache.clear() }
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
        val raw = nativeSearch(
            normalizePattern(pattern).toByteArray(EUC_JP), prefixMode
        ) ?: return emptyList()
        val result = ArrayList<Pair<String, String>>(raw.size / 2)
        var i = 0
        while (i + 1 < raw.size) {
            val word = decodeCandidate(raw[i])
            val pat = String(raw[i + 1], EUC_JP)
            result.add(word to pat)
            i += 2
        }
        lastSearchResults = result
        return result
    }

    /**
     * One result of [convert]: [word] is the converted text and
     * [consumed] the number of characters of the romaji passed
     * to [convert] that it stands for. [whole] is true when it
     * converts the whole reading, false when it converts only
     * the first segment (the rest stays in the composition).
     * [readings] are the readings of its dictionary segments,
     * i.e. what [convertSelect] will learn.
     */
    data class Conversion(
        val word: String,
        val whole: Boolean,
        val consumed: Int,
        val readings: List<String>
    )

    /**
     * Result of [convert]. [leads] is true when the whole
     * conversions should be shown ahead of the predictive
     * candidates (the engine judged the conversion a better
     * answer than any word that merely starts with the input).
     */
    data class ConversionResult(
        val leads: Boolean,
        val candidates: List<Conversion>
    )

    private val NO_CONVERSION = ConversionResult(false, emptyList())

    /**
     * Sentence conversion of the romaji [pattern] (the raw
     * composition, NOT normalised: the converter works on the
     * kana the composition displays, and [Conversion.consumed]
     * counts characters of this very string).
     *
     * This is the part POBox itself does not have: the engine
     * search looks one reading up and offers the words that
     * start with it, so a reading made of several words
     * ("kyouhaiitenkidesune") finds nothing. convert() splits
     * such a reading into dictionary words (engine/pbconv.c)
     * and returns the best whole conversions, plus every word
     * that can start the reading so the sentence can also be
     * committed piece by piece.
     *
     * Independent of [searchWithPatterns]: neither invalidates
     * the other's result, so the two can be called in any
     * order. A [convertSelect] index refers to the most recent
     * convert() result.
     */
    fun convert(pattern: String): ConversionResult {
        if (!isInitialized || pattern.isEmpty()) return NO_CONVERSION
        val raw = nativeConvert(pattern.toByteArray(EUC_JP))
            ?: return NO_CONVERSION
        if (raw.isEmpty()) return NO_CONVERSION
        val leads = String(raw[0], Charsets.US_ASCII) == "1"
        val list = ArrayList<Conversion>((raw.size - 1) / 4)
        var i = 1
        while (i + 3 < raw.size) {
            val word = String(raw[i], Charsets.UTF_8)
            val kind = String(raw[i + 1], Charsets.US_ASCII)
            val consumed =
                String(raw[i + 2], Charsets.US_ASCII).toIntOrNull() ?: 0
            val readings = String(raw[i + 3], EUC_JP)
                .split('\t').filter { it.isNotEmpty() }
            list.add(Conversion(word, kind == "0", consumed, readings))
            i += 4
        }
        return ConversionResult(leads, list)
    }

    /**
     * Notify the engine that candidate [index] of the most
     * recent [convert] was chosen: its dictionary segments are
     * learned (each word under its reading, plus the pair
     * "previous word -> word"), and the next-word context moves
     * to its last segment. Call it BEFORE the next [convert].
     * [readings] is the candidate's [Conversion.readings]; the
     * exact-search pruning index must know every reading the
     * learning dictionary gains.
     */
    fun convertSelect(index: Int, readings: List<String>) {
        if (!isInitialized) return
        for (reading in readings) noteLearnedReading(reading)
        nativeConvertSelect(index)
        clearExactCache()
    }

    /**
     * Candidates to offer right after a commit, before anything
     * is typed: words chosen after the committed word before,
     * set continuations of the committed text (ありがとう ->
     * ございます), and the particles and endings likely to
     * follow a word of its kind. Empty when there is nothing
     * worth offering. This replaces the engine's empty-pattern
     * search for that purpose, which padded the learned pairs
     * with the head of the dictionary - the same unrelated
     * words after every commit.
     */
    fun nextWords(): List<String> {
        if (!isInitialized) return emptyList()
        val raw = nativeNextWords() ?: return emptyList()
        return raw.map { String(it, Charsets.UTF_8) }
    }

    /**
     * Candidate [index] of the most recent [nextWords] was
     * committed: it becomes the context, and a learned pair is
     * learned again unless [learn] is false. Call it BEFORE the
     * next [nextWords].
     */
    fun nextSelect(index: Int, learn: Boolean = true) {
        if (!isInitialized) return
        nativeNextSelect(index, learn)
        clearExactCache()
    }

    /**
     * The candidates the engine generates for [pattern] without
     * consulting a dictionary (hiragana, katakana, the raw
     * pattern), as (word, pattern) pairs. Used in place of a
     * real search where a search cannot find anything.
     */
    fun generatedCandidates(pattern: String): List<Pair<String, String>> =
        generatedForms(normalizePattern(pattern))

    /**
     * Set the next-word prediction context to [text] (used after
     * committing text that did not come from the engine's own
     * candidate list; engine candidates set it automatically in
     * nativeSelect). Encoded as UTF-8, matching the bundled
     * dictionary's context fields.
     */
    fun setContext(text: String) {
        if (isInitialized) nativeSetContext(text.toByteArray(Charsets.UTF_8))
        clearExactCache()
    }

    fun clearContext() {
        if (isInitialized) nativeClearContext()
        clearExactCache()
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
        if (!isInitialized) return
        // The engine learns the selected word under the
        // candidate's own pattern (candspat[selindex]); record
        // that reading so the pruning index stays a superset,
        // and drop the exact cache: learning also moves the
        // entry to the front of the dictionary.
        noteLearnedReading(lastSearchResults.getOrNull(index)?.second)
        nativeSelect(index)
        clearExactCache()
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
        noteLearnedReading(pattern)
        clearExactCache()
    }

    /**
     * Write the learning dictionary to disk if anything was
     * learned since the last save. The engine used to save it
     * only in [close], i.e. from the service's onDestroy, which
     * Android often never calls (the process is just killed) -
     * so what had been learned was regularly lost. The IME
     * calls this whenever the keyboard is hidden. Cheap when
     * nothing changed; the write is atomic (temporary file,
     * then rename).
     */
    fun saveLearning(): Boolean =
        if (isInitialized) nativeSaveLearning() else false

    fun close() {
        if (!isInitialized) return
        nativeClose()
        isInitialized = false
        lastSearchResults = emptyList()
        clearExactCache()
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

    private external fun nativeInit(
        learnDictPath: String,
        mainDictPath: String?,
        lexiconPath: String?
    ): Boolean
    private external fun nativeMainDictEntries(): Int
    private external fun nativeLexiconEntries(): Int
    private external fun nativeNextWords(): Array<ByteArray>?
    private external fun nativeNextSelect(index: Int, learn: Boolean)
    private external fun nativeSearch(pattern: ByteArray, prefixMode: Boolean): Array<ByteArray>?
    private external fun nativeSelect(index: Int)
    private external fun nativeRegister(word: ByteArray, pattern: ByteArray)
    private external fun nativeRoma2Kana(romaji: ByteArray): ByteArray?
    private external fun nativeSetContext(word: ByteArray)
    private external fun nativeClearContext()
    private external fun nativeConvert(pattern: ByteArray): Array<ByteArray>?
    private external fun nativeConvertSelect(index: Int)
    private external fun nativeSaveLearning(): Boolean
    private external fun nativeClose()
}
