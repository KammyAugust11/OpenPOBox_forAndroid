package net.pitecan.poboxime

import android.content.Context
import android.content.SharedPreferences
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

    /**
     * fix90 A/B setting: whether the engine's approximate
     * (1-mismatch) candidate pass runs. Remembered here so a
     * value set before [init] is applied right after it.
     */
    private var approxPass: Boolean = true
        private set

    /**
     * Personal typo model (merged from the 9080X line in
     * fix118; design: docs/typo-model-v0.md, -v1.md,
     * -v2.md): whether approximate-pass rescues are
     * weighted by substitution plausibility (seeded +
     * learned confusion pairs) with the syllable-
     * transposition fallback. Remembered here so a value
     * set before [init] is applied right after it. The
     * default on the merged line is OFF; on the 9080X line
     * it was on. Off reproduces the pre-model ordering
     * exactly.
     */
    private var typoModel: Boolean = false
        private set

    /**
     * Context bias: whether candidates in the active
     * context's boost set are lifted inside their ranking
     * group (see [setContextBoost]). Remembered here so a
     * value set before [init] is applied right after it.
     * The default is on; off reproduces the pre-bias
     * candidate order exactly.
     */
    private var contextBias: Boolean = true

    /** The last boost set handed to [setContextBoost]. */
    private var contextBoostWords: Array<String>? = null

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

    /** Files the readings index is built from (set by [init]);
     * the build starts on the first [mayHaveReading] call. */
    private var indexLearnFile: File? = null
    private var indexMainFile: File? = null
    @Volatile
    private var indexBuildStarted = false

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

    // The IME's SharedPreferences file (the settings screens use
    // the same name) and the bundled-asset version markers the
    // dictionary preparation records in it. The key strings are
    // the ones the IME service used before the preparation moved
    // here, so existing markers carry over.
    private const val PREFS_NAME = "pobox_ime"
    private const val MAIN_DICT_ASSET = "fugodic-utf8.txt"
    private const val LEXICON_ASSET = "pblex.bin"
    private const val PREF_DICT_ASSET_SIZE = "bundled_dict_asset_size"
    private const val PREF_DICT_ASSET_HASH = "bundled_dict_asset_hash"
    private const val PREF_DICT_APK_TIME = "bundled_dict_apk_time"
    private const val PREF_LEX_ASSET_SIZE = "lexicon_asset_size"
    private const val PREF_LEX_ASSET_HASH = "lexicon_asset_hash"
    private const val PREF_LEX_APK_TIME = "lexicon_apk_time"

    /** Typo model v1's learned-pair table, written by the
     * engine next to the learning dictionary (its own
     * path is "<learndic path>.typo"). */
    private const val TYPO_LEARN_FILE = "learndic.typo"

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
        // The readings index is built on first use (see
        // mayHaveReading), not here: building it reads both
        // dictionary files in full (~7 MB) and holds a large
        // transient hash set, which every IME start paid for
        // even though nothing on the typing path consults it.
        if (isInitialized) {
            indexLearnFile = learnDictFile
            indexMainFile = mainDictFile
            nativeSetApproxPass(approxPass)
            nativeSetTypoModel(typoModel)
            nativeSetContextBias(contextBias)
            contextBoostWords?.let { nativeSetContextBoost(it) }
        }
        return isInitialized
    }

    /** The dictionary files [init] loads, prepared by [prepareDictFiles]. */
    data class DictFiles(val learn: File, val main: File?, val lexicon: File?)

    /**
     * Prepare the dictionary files [init] needs, in [Context]'s
     * filesDir: the learning dictionary (seeded from assets on
     * first run, created empty when no seed is bundled - an
     * empty file loads as a zero-entry dictionary), plus the
     * bundled dictionary and the conversion lexicon extracted
     * from assets with the versioned refresh of
     * [refreshBundledAsset].
     *
     * This used to live in the IME service's onCreate; the
     * settings' user-dictionary editor also initialises the
     * engine (the service and the settings share one process,
     * hence one engine), and both entry points must agree on
     * exactly the same files, so the preparation lives here.
     * Idempotent and cheap on the every-start path (the refresh
     * fast path never opens the assets).
     */
    fun prepareDictFiles(context: Context): DictFiles {
        val filesDir = context.filesDir
        val prefs = context.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
        // The learning dictionary must live in writable app-private
        // storage. First run: seed it from assets (assets/learndic,
        // UTF-8 conversion is NOT applied yet - see README
        // "Remaining issues"; the seed is expected in the engine's
        // native SJIS text-dict format).
        val learnDict = File(filesDir, "learndic")
        if (!learnDict.exists()) {
            runCatching {
                context.assets.open("learndic").use { input ->
                    learnDict.outputStream().use { input.copyTo(it) }
                }
            }
        }
        // No seed is currently bundled (assets/learndic is absent),
        // so the copy above leaves no file. The engine requires the
        // file to exist before init - pobox_usedict() fopen's it and
        // fails on a missing file - but an empty file is valid: it
        // loads as a zero-entry dictionary and learning accumulates
        // from there. Create it so the engine initialises on first
        // run instead of never.
        if (!learnDict.exists()) {
            runCatching { learnDict.createNewFile() }
        }
        // The bundled dictionary (fugodic + postal + modern) ships
        // as an asset; the engine reads dictionaries from real
        // files, so it is extracted to filesDir. The extraction is
        // versioned (see refreshBundledAsset): the original
        // copy-if-absent logic froze the dictionary at whatever
        // version the first install carried, and later dictionary
        // improvements shipped in the APK never reached the device.
        // The learning dictionary above is a separate file and is
        // never touched by the refresh.
        val mainDict = File(filesDir, "fugodic-utf8.txt")
        refreshBundledAsset(
            context, MAIN_DICT_ASSET, mainDict, prefs,
            PREF_DICT_ASSET_SIZE, PREF_DICT_ASSET_HASH, PREF_DICT_APK_TIME
        )
        // The conversion lexicon (word and connection costs for
        // sentence conversion and next-word candidates) is
        // extracted the same way; the engine maps the file.
        val lexicon = File(filesDir, LEXICON_ASSET)
        refreshBundledAsset(
            context, LEXICON_ASSET, lexicon, prefs,
            PREF_LEX_ASSET_SIZE, PREF_LEX_ASSET_HASH, PREF_LEX_APK_TIME
        )
        return DictFiles(
            learnDict,
            if (mainDict.exists()) mainDict else null,
            if (lexicon.exists()) lexicon else null
        )
    }

    /**
     * Make sure the file extracted from a bundled asset ([target]
     * in filesDir: the bundled dictionary, the conversion
     * lexicon) matches the asset in this APK. The asset's version
     * is identified by a content marker (byte size + FNV-1a hash)
     * recorded in preferences whenever a copy is made.
     *
     * Fast path: the marker is recorded and the APK's update
     * time has not moved since, so the copy is current and the
     * asset is never opened (this is the every-start path and
     * costs nothing, as the old copy-if-absent check did).
     * Otherwise the asset is streamed once into a temporary
     * file while its marker is computed, and the temporary file
     * replaces the extracted one only if the marker actually
     * differs (or the extracted file is missing/truncated) - a
     * mere APK reinstall with the same dictionary costs one
     * streaming pass and no replacement. The learning dictionary
     * is a different file and is never touched here.
     */
    private fun refreshBundledAsset(
        context: Context, asset: String, target: File,
        prefs: SharedPreferences,
        keySize: String, keyHash: String, keyApkTime: String
    ) {
        val apkTime = runCatching {
            context.packageManager.getPackageInfo(context.packageName, 0).lastUpdateTime
        }.getOrDefault(-1L)
        val knownSize = prefs.getLong(keySize, -1L)
        val knownHash = prefs.getLong(keyHash, 0L)
        val knownApkTime = prefs.getLong(keyApkTime, -1L)
        if (target.exists() && knownSize >= 0 && apkTime > 0 &&
            apkTime == knownApkTime && target.length() == knownSize
        ) {
            return
        }
        val tmp = File(context.filesDir, target.name + ".tmp")
        var size = 0L
        var hash = -3750763034362895579L // FNV-1a 64 offset basis
        val copied = runCatching {
            context.assets.open(asset).use { input ->
                tmp.outputStream().use { output ->
                    val buf = ByteArray(64 * 1024)
                    while (true) {
                        val n = input.read(buf)
                        if (n < 0) break
                        for (i in 0 until n) {
                            hash = (hash xor (buf[i].toLong() and 0xFF)) * 1099511628211L
                        }
                        output.write(buf, 0, n)
                        size += n
                    }
                }
            }
            true
        }.getOrDefault(false)
        if (!copied) {
            tmp.delete()
            return
        }
        val extractedOk = target.exists() && target.length() == size
        if (knownSize == size && knownHash == hash && extractedOk) {
            // Same dictionary content; only the APK timestamp moved.
            tmp.delete()
        } else {
            val replaced = runCatching {
                if (!tmp.renameTo(target)) {
                    tmp.inputStream().use { input ->
                        target.outputStream().use { output -> input.copyTo(output) }
                    }
                    tmp.delete()
                }
                true
            }.getOrDefault(false)
            if (!replaced) return
        }
        prefs.edit()
            .putLong(keySize, size)
            .putLong(keyHash, hash)
            .putLong(keyApkTime, apkTime)
            .apply()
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
                // A growable primitive array instead of a
                // HashSet<Int>: ~200k boxed entries cost several
                // MB of transient heap; the sort + dedup below
                // gives the same sorted set.
                var hashes = IntArray(1 shl 16)
                var count = 0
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
                                if (count == hashes.size) {
                                    hashes = hashes.copyOf(hashes.size * 2)
                                }
                                hashes[count++] = h
                            }
                            lineStart = i + 1
                        }
                        i++
                    }
                }
                hashes.sort(0, count)
                var unique = 0
                for (k in 0 until count) {
                    if (unique == 0 || hashes[k] != hashes[unique - 1]) {
                        hashes[unique++] = hashes[k]
                    }
                }
                val sorted = hashes.copyOf(unique)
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
        val index = readingsIndex
        if (index == null) {
            // Lazy start of the background build; until it is
            // ready the answer stays permissive, as before.
            val learn = indexLearnFile
            if (!indexBuildStarted && learn != null) {
                indexBuildStarted = true
                buildReadingsIndexAsync(learn, indexMainFile)
            }
            return true
        }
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
        // Commit targets: the final conversion, so a
        // trailing "n" resolves to ん in these candidates
        // even though the composing display keeps it
        // pending.
        val hiragana = roma2KanaFinal(pattern)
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
    /**
     * fix90 A/B: switch the engine's approximate (1-mismatch)
     * candidate pass on or off. On (the default) is the
     * historical POBox behaviour; off leaves exact and prefix
     * matches only. Takes effect from the next search.
     */
    fun setApproxPass(on: Boolean) {
        approxPass = on
        if (isInitialized) nativeSetApproxPass(on)
    }

    /**
     * Personal typo model: weight the approximate pass's
     * rescues by substitution plausibility (QWERTY
     * neighbours and vowel slips first), learn the user's
     * own substitution pairs on-device (v1), and rescue
     * syllable transpositions (v2). Off is the merged
     * line's default; off reproduces the pre-model
     * candidate order exactly. Takes effect from the next
     * search.
     */
    fun setTypoModel(on: Boolean) {
        typoModel = on
        if (isInitialized) nativeSetTypoModel(on)
    }

    /**
     * Typo model v1: advance the learning epoch (one
     * epoch = one input session). The service calls this
     * at every input start; pair evidence is only trusted
     * once it spans at least two epochs, and idle pairs
     * decay over epoch time.
     */
    fun bumpTypoEpoch() {
        if (isInitialized) nativeTypoEpochBump()
    }

    /**
     * Typo model v1: forget every learned substitution
     * pair. The native side clears its in-memory table
     * and deletes the table file (filesDir/learndic.typo,
     * next to the learning dictionary); when the engine
     * is not running in this process there is no in-memory
     * table, so deleting the file here is the whole reset
     * (and a no-op duplicate when it is running).
     */
    fun resetTypoLearning(context: Context) {
        if (isInitialized) nativeResetTypoLearning()
        runCatching { File(context.filesDir, TYPO_LEARN_FILE).delete() }
    }

    /**
     * Context bias: master switch for the context boost
     * below. On is the default; off makes the engine skip
     * every lift, reproducing the pre-bias order exactly.
     * Takes effect from the next search.
     */
    fun setContextBias(on: Boolean) {
        contextBias = on
        if (isInitialized) nativeSetContextBias(on)
    }

    /**
     * Context bias: replace the boost set with [words]
     * (the active genre's vocabulary, see ContextBias).
     * Candidates whose word is in the set are stably
     * lifted inside their own ranking group — never
     * across the pinned block, a group boundary or a
     * group leader. An empty array clears the set (the
     * bias becomes a no-op). Takes effect from the next
     * search.
     */
    fun setContextBoost(words: Array<String>) {
        contextBoostWords = words
        if (isInitialized) nativeSetContextBoost(words)
    }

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
     * "ky" -> "ky". One deliberate difference from the raw table: a
     * trailing SINGLE "n" stays "n" ("kan" -> "かn"), because it is
     * not decided yet - the next keystroke may turn it into a na-row
     * syllable. "nn" is settled as ん by the nn rule and stays ん,
     * and an "n" before a consonant or an apostrophe resolves to ん
     * as usual. Works before/without init: the table is independent
     * of the dictionaries.
     */
    fun roma2Kana(pattern: String): String {
        if (pattern.isEmpty()) return ""
        // One keystroke converts the same composition several
        // times (display, form variants, split computation),
        // each a JNI round trip. The conversion is a pure
        // function of the pattern, so the last few results are
        // remembered. Main thread only in practice; synchronized
        // so a stray caller cannot corrupt the map.
        synchronized(kanaCache) { kanaCache[pattern]?.let { return it } }
        val raw = nativeRoma2Kana(pattern.toByteArray(EUC_JP)) ?: return pattern
        // The apostrophe is a pure separator (n'a, and the
        // mid-composition separator of fix69): it never shows.
        val kana = decodeCandidate(raw).replace("'", "")
        // A trailing n is undecided when the run of n's it
        // ends with has odd length (fix69): kan -> かn,
        // kann -> かん, kannn -> かんn. The old test (ends in
        // n but not nn) resolved the third n of kannn to ん.
        val adjusted = if (isPendingN(pattern) && kana.endsWith('ん'))
            kana.dropLast(1) + "n" else kana
        synchronized(kanaCache) { kanaCache[pattern] = adjusted }
        return adjusted
    }

    /**
     * The raw Roma2Kana conversion with no progressive
     * adjustment: a trailing single "n" resolves to ん
     * ("kan" -> "かん"). This is the FINAL form, used where
     * the converted text is about to be committed - the
     * form variants (strip candidates and the 英数カナ
     * override) and the kana commit - where a pending "n"
     * must not survive into the editor.
     */
    fun roma2KanaFinal(pattern: String): String {
        if (pattern.isEmpty()) return ""
        synchronized(kanaFinalCache) { kanaFinalCache[pattern]?.let { return it } }
        val raw = nativeRoma2Kana(pattern.toByteArray(EUC_JP)) ?: return pattern
        // Separators never reach the editor (fix69).
        val kana = decodeCandidate(raw).replace("'", "")
        synchronized(kanaFinalCache) { kanaFinalCache[pattern] = kana }
        return kana
    }

    /** Whether the last n of [pattern] is still undecided:
     * the run of n's at its end has odd length (n, kan,
     * kannn), so the next keystroke may still make it a
     * na-row syllable. */
    fun isPendingN(pattern: String): Boolean =
        (pattern.length - pattern.trimEnd('n').length) % 2 == 1

    private val kanaFinalCache =
        object : LinkedHashMap<String, String>(64, 0.75f, true) {
            override fun removeEldestEntry(
                eldest: MutableMap.MutableEntry<String, String>
            ): Boolean = size > KANA_CACHE_MAX
        }

    private val kanaCache =
        object : LinkedHashMap<String, String>(64, 0.75f, true) {
            override fun removeEldestEntry(
                eldest: MutableMap.MutableEntry<String, String>
            ): Boolean = size > KANA_CACHE_MAX
        }
    private const val KANA_CACHE_MAX = 128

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
     * One raw entry of the learning dictionary, for the
     * user-dictionary editor: [pattern] (romaji) and [word] as
     * decoded for display, plus the raw stored bytes of both.
     * Deletion goes through the raw bytes ([deleteLearned]) so
     * it matches the stored entry byte for byte - an entry
     * written by an old build in EUC-JP would otherwise decode
     * to a string whose UTF-8 re-encoding names a different,
     * nonexistent entry.
     */
    class LearnEntry(
        val pattern: String,
        val word: String,
        val patternBytes: ByteArray,
        val wordBytes: ByteArray
    )

    /**
     * Every entry of the learning dictionary, in engine order
     * (most recently learned first). Learning stores context
     * variants of a (pattern, word) pair as separate entries;
     * the editor aggregates them into one row per pair.
     */
    fun learnEntries(): List<LearnEntry> {
        if (!isInitialized) return emptyList()
        val raw = nativeLearnEntries() ?: return emptyList()
        val result = ArrayList<LearnEntry>(raw.size / 2)
        var i = 0
        while (i + 1 < raw.size) {
            val patBytes = raw[i]
            val wordBytes = raw[i + 1]
            val pat = String(patBytes, EUC_JP)
            val word = decodeCandidate(wordBytes)
            if (pat.isNotEmpty() && word.isNotEmpty()) {
                result.add(LearnEntry(pat, word, patBytes, wordBytes))
            }
            i += 2
        }
        return result
    }

    /**
     * Delete a learned pair: the entry [entry] stands for, plus
     * every context variant of the same (pattern, word) - a row
     * the editor shows as one word must not leave a variant
     * behind to keep offering it. Returns how many raw entries
     * were removed (0 when the pair was already gone, -1 when
     * the engine is not initialised). The removal happens in
     * the one in-memory dictionary the IME searches, and the
     * caller persists it with [saveLearning]; a later save by
     * the IME service writes the same in-memory state, so a
     * deleted pair cannot resurrect.
     */
    fun deleteLearned(entry: LearnEntry): Int {
        if (!isInitialized) return -1
        val removed = nativeDeleteLearnPair(entry.wordBytes, entry.patternBytes)
        if (removed > 0) clearExactCache()
        return removed
    }

    /**
     * Delete a learned pair by its display strings (the
     * candidate long-press path): the word plus every context
     * variant learned under [pattern]. The bundled dictionary
     * is untouched, so the word can still appear - just
     * without the learned priority. Returns how many raw
     * entries were removed.
     */
    fun deleteLearnedPair(word: String, pattern: String): Int {
        if (!isInitialized) return -1
        val removed = nativeDeleteLearnPair(
            word.toByteArray(EUC_JP), pattern.toByteArray(EUC_JP)
        )
        if (removed > 0) clearExactCache()
        return removed
    }

    /**
     * Remove every learned (previous word -> word) pair,
     * keeping the plain learned words. Returns how many raw
     * entries were removed.
     */
    fun clearPairLearning(): Int {
        if (!isInitialized) return -1
        val removed = nativeClearPairs()
        if (removed > 0) clearExactCache()
        return removed
    }

    /**
     * Remove every entry of the learning dictionary. Returns
     * how many raw entries were removed.
     */
    fun clearAllLearning(): Int {
        if (!isInitialized) return -1
        val removed = nativeClearLearning()
        if (removed > 0) clearExactCache()
        return removed
    }

    /**
     * Import a learning-dictionary backup file (the format
     * the dictionary itself is stored in: reading TAB word
     * [TAB context] per line) into the learning dictionary.
     * Entries already present are not duplicated. Returns
     * intArrayOf(added, duplicates, skipped), or null when
     * the file cannot be read. The caller persists with
     * [saveLearning].
     */
    fun importLearning(path: String): IntArray? {
        if (!isInitialized) return null
        val counts = nativeImportLearning(path)
        if (counts != null && counts[0] > 0) clearExactCache()
        return counts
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
    private external fun nativeLearnEntries(): Array<ByteArray>?
    private external fun nativeDeleteLearnPair(word: ByteArray, pattern: ByteArray): Int
    private external fun nativeClearPairs(): Int
    private external fun nativeClearLearning(): Int
    private external fun nativeImportLearning(path: String): IntArray?
    private external fun nativeRoma2Kana(romaji: ByteArray): ByteArray?
    private external fun nativeSetContext(word: ByteArray)
    private external fun nativeSetApproxPass(on: Boolean)
    private external fun nativeSetTypoModel(on: Boolean)
    private external fun nativeTypoEpochBump()
    private external fun nativeResetTypoLearning()
    private external fun nativeSetContextBias(on: Boolean)
    private external fun nativeSetContextBoost(words: Array<String>)
    private external fun nativeClearContext()
    private external fun nativeConvert(pattern: ByteArray): Array<ByteArray>?
    private external fun nativeConvertSelect(index: Int)
    private external fun nativeSaveLearning(): Boolean
    private external fun nativeClose()
}
