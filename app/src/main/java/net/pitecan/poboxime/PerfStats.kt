package net.pitecan.poboxime

import android.content.SharedPreferences
import java.util.ArrayDeque
import java.util.Locale

/**
 * Performance instrumentation for the IME (added to investigate
 * occasional input stalls reported on-device: a long pause with
 * a spinning cursor while typing).
 *
 * What is measured:
 * - Candidate refresh: the whole keystroke -> candidate-strip
 *   update (PoBoxImeService.refreshCandidates), with a breakdown
 *   of the main engine search vs. the auxiliary searches
 *   (partial candidates + segmentation: their combined time and
 *   how many engine searches they issued). Post-commit context
 *   (tsunagari) candidate updates are recorded the same way,
 *   tagged kind = "context".
 * - Startup: dictionary-file preparation (asset copies) and the
 *   engine initialisation call (which loads the dictionaries
 *   natively) of the most recent IME start.
 *
 * Normal refreshes only update in-memory aggregates (count,
 * max, recent average, slow count) - no I/O. A refresh slower
 * than [SLOW_THRESHOLD_MS] additionally appends a detail record
 * to a persistent ring buffer (newest [MAX_SLOW_EVENTS]) in
 * SharedPreferences, so it survives IME restarts and can be read
 * back on the settings screen.
 *
 * Every entry point is defensive: a failure inside the
 * instrumentation is swallowed and never reaches the input path.
 */
object PerfStats {

    /** Refreshes slower than this (ms) are recorded in detail. */
    const val SLOW_THRESHOLD_MS = 50.0

    private const val MAX_SLOW_EVENTS = 20
    private const val RECENT_WINDOW = 20

    private const val KEY_SLOW_EVENTS = "perf_slow_events"
    private const val KEY_AGG_COUNT = "perf_agg_count"
    private const val KEY_AGG_MAX_MS = "perf_agg_max_ms"
    private const val KEY_AGG_AVG_MS = "perf_agg_recent_avg_ms"
    private const val KEY_AGG_SLOW = "perf_agg_slow_count"
    private const val KEY_LOAD_WHEN = "perf_load_when"
    private const val KEY_LOAD_PREP_MS = "perf_load_prep_ms"
    private const val KEY_LOAD_INIT_MS = "perf_load_init_ms"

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

    data class SlowEvent(
        val whenMs: Long,
        /** "refresh" (typing) or "context" (post-commit). */
        val kind: String,
        val totalMs: Double,
        val patternLength: Int,
        val mainMs: Double,
        val auxMs: Double,
        /** Engine searches issued by partial + segmentation. */
        val auxSearches: Int,
        val firstSinceStart: Boolean
    )

    data class Aggregates(
        val count: Long,
        val maxMs: Double,
        val recentAvgMs: Double,
        val slowCount: Long
    )

    data class LoadTiming(
        val whenMs: Long,
        /** Dictionary files prepared (asset -> filesDir copies). */
        val prepMs: Double,
        /** PoBoxEngine.init() (native init + dictionary load). */
        val initMs: Double
    )

    /** Hand over the IME's SharedPreferences (idempotent). */
    fun attach(sharedPrefs: SharedPreferences) {
        prefs = sharedPrefs
    }

    /**
     * Record one candidate refresh. [mainMs] is the main engine
     * search, [auxMs] / [auxSearches] the partial + segmentation
     * searches combined.
     */
    @Synchronized
    fun recordRefresh(
        totalMs: Double,
        patternLength: Int,
        mainMs: Double,
        auxMs: Double,
        auxSearches: Int,
        firstSinceStart: Boolean
    ) {
        try {
            noteTotal(totalMs)
            if (totalMs > SLOW_THRESHOLD_MS) {
                appendSlowEvent(
                    SlowEvent(
                        System.currentTimeMillis(), "refresh",
                        totalMs, patternLength, mainMs, auxMs,
                        auxSearches, firstSinceStart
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
                        totalMs, 0, searchMs, 0.0, 1, false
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
            return Aggregates(refreshCount, maxMs, avg, slowCount)
        }
        return try {
            val p = prefs ?: return Aggregates(0, 0.0, 0.0, 0)
            Aggregates(
                p.getLong(KEY_AGG_COUNT, 0),
                p.getFloat(KEY_AGG_MAX_MS, 0f).toDouble(),
                p.getFloat(KEY_AGG_AVG_MS, 0f).toDouble(),
                p.getLong(KEY_AGG_SLOW, 0)
            )
        } catch (t: Throwable) {
            Aggregates(0, 0.0, 0.0, 0)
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
            prefs?.edit()
                ?.remove(KEY_SLOW_EVENTS)
                ?.remove(KEY_AGG_COUNT)
                ?.remove(KEY_AGG_MAX_MS)
                ?.remove(KEY_AGG_AVG_MS)
                ?.remove(KEY_AGG_SLOW)
                ?.remove(KEY_LOAD_WHEN)
                ?.remove(KEY_LOAD_PREP_MS)
                ?.remove(KEY_LOAD_INIT_MS)
                ?.apply()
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
            .apply()
    }

    private fun serialize(e: SlowEvent): String = listOf(
        e.whenMs.toString(),
        e.kind,
        fmt(e.totalMs),
        e.patternLength.toString(),
        fmt(e.mainMs),
        fmt(e.auxMs),
        e.auxSearches.toString(),
        if (e.firstSinceStart) "1" else "0"
    ).joinToString("|")

    private fun parseEvent(line: String): SlowEvent? {
        val parts = line.split('|')
        if (parts.size != 8) return null
        return try {
            SlowEvent(
                parts[0].toLong(),
                parts[1],
                parts[2].toDouble(),
                parts[3].toInt(),
                parts[4].toDouble(),
                parts[5].toDouble(),
                parts[6].toInt(),
                parts[7] == "1"
            )
        } catch (t: Throwable) {
            null
        }
    }

    private fun fmt(ms: Double): String =
        String.format(Locale.US, "%.1f", ms)
}
