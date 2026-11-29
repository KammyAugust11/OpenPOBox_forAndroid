package net.pitecan.poboxime

import android.content.SharedPreferences
import java.util.ArrayDeque
import java.util.Locale

/**
 * Performance instrumentation for the IME (added to investigate
 * input stalls reported on-device: typing gets visibly jerky
 * once the reading reaches about 8 kana, i.e. a romaji pattern
 * of 10+ characters, where the per-keystroke auxiliary searches
 * - partial candidates and above all segmentation - pile up).
 *
 * What is measured:
 * - Candidate refresh: the whole keystroke -> candidate-strip
 *   update (PoBoxImeService.refreshCandidates), with a breakdown
 *   of the main engine search vs. the partial-candidate search
 *   vs. the segmentation search (time and engine-search count
 *   for each - segmentation is the prime suspect, so it is
 *   always broken out separately). The romaji pattern length
 *   is recorded with every aggregate and every slow event: it
 *   is the dimension the stall is suspected to scale with.
 *   Aggregates are also kept per pattern-length band
 *   ([BAND_LABELS]). Post-commit context (tsunagari) candidate
 *   updates are recorded the same way, tagged kind = "context".
 * - Startup: dictionary-file preparation (asset copies) and the
 *   engine initialisation call (which loads the dictionaries
 *   natively) of the most recent IME start, plus the bundled
 *   dictionary's loaded entry count - so a silent dictionary
 *   load failure shows up here instead of going unnoticed.
 *
 * Normal refreshes only update in-memory aggregates (count,
 * max, recent average, slow count, per-band stats) - no I/O. A
 * refresh slower than [SLOW_THRESHOLD_MS] additionally appends
 * a detail record to a persistent ring buffer (newest
 * [MAX_SLOW_EVENTS]) in SharedPreferences, so it survives IME
 * restarts and can be read back on the settings screen.
 *
 * Every entry point is defensive: a failure inside the
 * instrumentation is swallowed and never reaches the input path.
 */
object PerfStats {

    /** Refreshes slower than this (ms) are recorded in detail. */
    const val SLOW_THRESHOLD_MS = 50.0

    /** Pattern-length bands for the per-band aggregates. */
    val BAND_LABELS = listOf("〜6文字", "7〜12文字", "13文字〜")

    private const val MAX_SLOW_EVENTS = 20
    private const val RECENT_WINDOW = 20

    private const val KEY_SLOW_EVENTS = "perf_slow_events"
    private const val KEY_AGG_COUNT = "perf_agg_count"
    private const val KEY_AGG_MAX_MS = "perf_agg_max_ms"
    private const val KEY_AGG_AVG_MS = "perf_agg_recent_avg_ms"
    private const val KEY_AGG_SLOW = "perf_agg_slow_count"
    private const val KEY_BAND_PREFIX = "perf_band_"
    private const val KEY_LOAD_WHEN = "perf_load_when"
    private const val KEY_LOAD_PREP_MS = "perf_load_prep_ms"
    private const val KEY_LOAD_INIT_MS = "perf_load_init_ms"
    private const val KEY_MAIN_DICT_ENTRIES = "perf_main_dict_entries"

    @Volatile
    private var prefs: SharedPreferences? = null

    // In-memory aggregates for this process (the IME and the
    // settings activity share one process, so the settings
    // screen reads these directly; the persisted snapshot below
    // is the fallback after a process restart).
    private var refreshCount = 0L
    private var maxMs = 0.0
    private var slowCount = 0L
    private val recentTotals = ArrayDeque<Double>()

    // Per-band aggregates (index into BAND_LABELS).
    private val bandCounts = LongArray(BAND_LABELS.size)
    private val bandSumMs = DoubleArray(BAND_LABELS.size)
    private val bandMaxMs = DoubleArray(BAND_LABELS.size)

    data class SlowEvent(
        val whenMs: Long,
        /** "refresh" (typing) or "context" (post-commit). */
        val kind: String,
        val totalMs: Double,
        /** Romaji pattern length - the headline number. */
        val patternLength: Int,
        val mainMs: Double,
        val partMs: Double,
        /** Engine searches issued by the partial candidates. */
        val partSearches: Int,
        /** Segmentation time; -1 for events recorded by the
         * previous build, which only had the combined figure. */
        val segMs: Double,
        /** Engine searches issued by segmentation. */
        val segSearches: Int,
        val firstSinceStart: Boolean
    )

    data class BandStats(
        val label: String,
        val count: Long,
        val maxMs: Double,
        val avgMs: Double
    )

    data class Aggregates(
        val count: Long,
        val maxMs: Double,
        val recentAvgMs: Double,
        val slowCount: Long,
        val bands: List<BandStats>
    )

    data class LoadTiming(
        val whenMs: Long,
        /** Dictionary files prepared (asset -> filesDir copies). */
        val prepMs: Double,
        /** PoBoxEngine.init() (native init + dictionary load). */
        val initMs: Double
    )

    /** Band index for a romaji pattern length; -1 = no band
     * (empty pattern / context updates). */
    fun bandIndex(patternLength: Int): Int = when {
        patternLength <= 0 -> -1
        patternLength <= 6 -> 0
        patternLength <= 12 -> 1
        else -> 2
    }

    /** Hand over the IME's SharedPreferences (idempotent). */
    fun attach(sharedPrefs: SharedPreferences) {
        prefs = sharedPrefs
    }

    /**
     * Record one candidate refresh. [mainMs] is the main engine
     * search; [partMs] / [partSearches] the partial candidates;
     * [segMs] / [segSearches] the segmentation pass.
     */
    @Synchronized
    fun recordRefresh(
        totalMs: Double,
        patternLength: Int,
        mainMs: Double,
        partMs: Double,
        partSearches: Int,
        segMs: Double,
        segSearches: Int,
        firstSinceStart: Boolean
    ) {
        try {
            noteTotal(totalMs)
            val band = bandIndex(patternLength)
            if (band >= 0) {
                bandCounts[band]++
                bandSumMs[band] += totalMs
                if (totalMs > bandMaxMs[band]) bandMaxMs[band] = totalMs
            }
            if (totalMs > SLOW_THRESHOLD_MS) {
                appendSlowEvent(
                    SlowEvent(
                        System.currentTimeMillis(), "refresh",
                        totalMs, patternLength, mainMs,
                        partMs, partSearches, segMs, segSearches,
                        firstSinceStart
                    )
                )
            }
        } catch (t: Throwable) {
            // Instrumentation must never disturb input.
        }
    }

    /** Record one post-commit context-candidate update. */
    @Synchronized
    fun recordContext(totalMs: Double, searchMs: Double) {
        try {
            noteTotal(totalMs)
            if (totalMs > SLOW_THRESHOLD_MS) {
                appendSlowEvent(
                    SlowEvent(
                        System.currentTimeMillis(), "context",
                        totalMs, 0, searchMs, 0.0, 0, 0.0, 0, false
                    )
                )
            }
        } catch (t: Throwable) {
            // Instrumentation must never disturb input.
        }
    }

    /** Persist the most recent startup's load timings. */
    @Synchronized
    fun recordLoad(prepMs: Double, initMs: Double) {
        try {
            val p = prefs ?: return
            p.edit()
                .putLong(KEY_LOAD_WHEN, System.currentTimeMillis())
                .putFloat(KEY_LOAD_PREP_MS, prepMs.toFloat())
                .putFloat(KEY_LOAD_INIT_MS, initMs.toFloat())
                .apply()
        } catch (t: Throwable) {
            // Instrumentation must never disturb input.
        }
    }

    /** Aggregates: live values when this process measured any,
     * otherwise the last persisted snapshot. */
    @Synchronized
    fun aggregates(): Aggregates {
        if (refreshCount > 0) {
            val avg = if (recentTotals.isEmpty()) 0.0
                else recentTotals.sum() / recentTotals.size
            return Aggregates(
                refreshCount, maxMs, avg, slowCount, liveBands()
            )
        }
        return try {
            val p = prefs ?: return Aggregates(
                0, 0.0, 0.0, 0, emptyBands()
            )
            Aggregates(
                p.getLong(KEY_AGG_COUNT, 0),
                p.getFloat(KEY_AGG_MAX_MS, 0f).toDouble(),
                p.getFloat(KEY_AGG_AVG_MS, 0f).toDouble(),
                p.getLong(KEY_AGG_SLOW, 0),
                persistedBands(p)
            )
        } catch (t: Throwable) {
            Aggregates(0, 0.0, 0.0, 0, emptyBands())
        }
    }

    /** The persisted slow events, newest first. */
    fun slowEvents(): List<SlowEvent> {
        return try {
            val raw = prefs?.getString(KEY_SLOW_EVENTS, null)
                ?: return emptyList()
            raw.split('\n').mapNotNull { parseEvent(it) }
        } catch (t: Throwable) {
            emptyList()
        }
    }

    /**
     * Persist the bundled dictionary's loaded entry count
     * (see PoBoxEngine.mainDictEntries) from the most recent
     * startup, so the settings screen can show it even when
     * opened in a process where the engine never initialised.
     */
    @Synchronized
    fun recordDictInfo(mainEntries: Int) {
        try {
            val p = prefs ?: return
            p.edit().putInt(KEY_MAIN_DICT_ENTRIES, mainEntries).apply()
        } catch (t: Throwable) {
            // Instrumentation must never disturb input.
        }
    }

    /** The persisted bundled-dictionary entry count, or null
     * when no startup has recorded one yet. */
    fun mainDictEntries(): Int? {
        return try {
            val p = prefs ?: return null
            if (p.contains(KEY_MAIN_DICT_ENTRIES)) {
                p.getInt(KEY_MAIN_DICT_ENTRIES, -2)
            } else {
                null
            }
        } catch (t: Throwable) {
            null
        }
    }

    /** The most recent startup's load timing, if recorded. */
    fun loadTiming(): LoadTiming? {
        return try {
            val p = prefs ?: return null
            val whenMs = p.getLong(KEY_LOAD_WHEN, 0L)
            if (whenMs == 0L) null
            else LoadTiming(
                whenMs,
                p.getFloat(KEY_LOAD_PREP_MS, 0f).toDouble(),
                p.getFloat(KEY_LOAD_INIT_MS, 0f).toDouble()
            )
        } catch (t: Throwable) {
            null
        }
    }

    /** Forget everything (aggregates, slow events, load timing). */
    @Synchronized
    fun clear() {
        try {
            refreshCount = 0
            maxMs = 0.0
            slowCount = 0
            recentTotals.clear()
            bandCounts.fill(0)
            bandSumMs.fill(0.0)
            bandMaxMs.fill(0.0)
            val editor = prefs?.edit() ?: return
            editor.remove(KEY_SLOW_EVENTS)
                .remove(KEY_AGG_COUNT)
                .remove(KEY_AGG_MAX_MS)
                .remove(KEY_AGG_AVG_MS)
                .remove(KEY_AGG_SLOW)
                .remove(KEY_LOAD_WHEN)
                .remove(KEY_LOAD_PREP_MS)
                .remove(KEY_LOAD_INIT_MS)
                .remove(KEY_MAIN_DICT_ENTRIES)
            for (i in BAND_LABELS.indices) {
                editor.remove(KEY_BAND_PREFIX + i)
            }
            editor.apply()
        } catch (t: Throwable) {
            // Instrumentation must never disturb input.
        }
    }

    private fun noteTotal(totalMs: Double) {
        refreshCount++
        if (totalMs > maxMs) maxMs = totalMs
        if (totalMs > SLOW_THRESHOLD_MS) slowCount++
        recentTotals.addLast(totalMs)
        while (recentTotals.size > RECENT_WINDOW) recentTotals.removeFirst()
    }

    private fun liveBands(): List<BandStats> =
        BAND_LABELS.indices.map { i ->
            BandStats(
                BAND_LABELS[i],
                bandCounts[i],
                bandMaxMs[i],
                if (bandCounts[i] == 0L) 0.0
                else bandSumMs[i] / bandCounts[i]
            )
        }

    private fun emptyBands(): List<BandStats> =
        BAND_LABELS.map { BandStats(it, 0, 0.0, 0.0) }

    private fun persistedBands(p: SharedPreferences): List<BandStats> =
        BAND_LABELS.indices.map { i ->
            val raw = p.getString(KEY_BAND_PREFIX + i, null)
            val parts = raw?.split(';')
            if (parts == null || parts.size != 3) {
                BandStats(BAND_LABELS[i], 0, 0.0, 0.0)
            } else {
                val count = parts[0].toLongOrNull() ?: 0L
                val sum = parts[1].toDoubleOrNull() ?: 0.0
                val max = parts[2].toDoubleOrNull() ?: 0.0
                BandStats(
                    BAND_LABELS[i], count, max,
                    if (count == 0L) 0.0 else sum / count
                )
            }
        }

    private fun appendSlowEvent(event: SlowEvent) {
        val p = prefs ?: return
        val lines = mutableListOf(serialize(event))
        val old = p.getString(KEY_SLOW_EVENTS, null)
        if (!old.isNullOrEmpty()) {
            lines.addAll(old.split('\n').filter { it.isNotEmpty() })
        }
        val editor = p.edit()
            .putString(
                KEY_SLOW_EVENTS,
                lines.take(MAX_SLOW_EVENTS).joinToString("\n")
            )
        // Keep a snapshot of the aggregates alongside, so the
        // settings screen still shows them after a process
        // restart (when the in-memory values are gone).
        val avg = if (recentTotals.isEmpty()) 0.0
            else recentTotals.sum() / recentTotals.size
        editor.putLong(KEY_AGG_COUNT, refreshCount)
            .putFloat(KEY_AGG_MAX_MS, maxMs.toFloat())
            .putFloat(KEY_AGG_AVG_MS, avg.toFloat())
            .putLong(KEY_AGG_SLOW, slowCount)
        for (i in BAND_LABELS.indices) {
            editor.putString(
                KEY_BAND_PREFIX + i,
                "${bandCounts[i]};${fmt(bandSumMs[i])};${fmt(bandMaxMs[i])}"
            )
        }
        editor.apply()
    }

    private fun serialize(e: SlowEvent): String = listOf(
        e.whenMs.toString(),
        e.kind,
        fmt(e.totalMs),
        e.patternLength.toString(),
        fmt(e.mainMs),
        fmt(e.partMs),
        e.partSearches.toString(),
        fmt(e.segMs),
        e.segSearches.toString(),
        if (e.firstSinceStart) "1" else "0"
    ).joinToString("|")

    private fun parseEvent(line: String): SlowEvent? {
        val parts = line.split('|')
        return try {
            when (parts.size) {
                // Current format.
                10 -> SlowEvent(
                    parts[0].toLong(),
                    parts[1],
                    parts[2].toDouble(),
                    parts[3].toInt(),
                    parts[4].toDouble(),
                    parts[5].toDouble(),
                    parts[6].toInt(),
                    parts[7].toDouble(),
                    parts[8].toInt(),
                    parts[9] == "1"
                )
                // Previous build: partial + segmentation were a
                // single combined "aux" figure. Keep it readable:
                // it lands in the partial slot and segMs = -1
                // marks "combined, not split".
                8 -> SlowEvent(
                    parts[0].toLong(),
                    parts[1],
                    parts[2].toDouble(),
                    parts[3].toInt(),
                    parts[4].toDouble(),
                    parts[5].toDouble(),
                    parts[6].toInt(),
                    -1.0,
                    0,
                    parts[7] == "1"
                )
                else -> null
            }
        } catch (t: Throwable) {
            null
        }
    }

    private fun fmt(ms: Double): String =
        String.format(Locale.US, "%.1f", ms)
}
