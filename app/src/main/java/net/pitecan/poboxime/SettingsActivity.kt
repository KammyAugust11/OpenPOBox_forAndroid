package net.pitecan.poboxime

import android.app.Activity
import android.content.Intent
import android.os.Bundle
import android.provider.Settings
import android.view.inputmethod.InputMethodManager
import android.widget.Button
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.Switch
import android.widget.TextView
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale

/**
 * Minimal settings screen for the IME, reachable from the
 * app launcher and from Android's keyboard settings. It
 * shares the IME's SharedPreferences file; the IME re-reads
 * the values on every input start, so changes apply the next
 * time the keyboard opens. Future toggles land here.
 *
 * The lower half is the performance-instrumentation readout
 * (see PerfStats): the last startup's load timings, the
 * candidate-refresh aggregates, and the recorded slow
 * refreshes, so a stall can be diagnosed from the numbers on
 * this screen alone.
 */
class SettingsActivity : Activity() {

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        val prefs = getSharedPreferences(PREFS_NAME, MODE_PRIVATE)
        PerfStats.attach(prefs)
        val pad = (16 * resources.displayMetrics.density).toInt()

        fun rowParams(topMargin: Int) = LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.MATCH_PARENT,
            LinearLayout.LayoutParams.WRAP_CONTENT
        ).apply { this.topMargin = topMargin }

        val layout = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(pad, pad, pad, pad)
        }
        layout.addView(TextView(this).apply {
            text = "POBox IME 設定"
            textSize = 20f
        })
        layout.addView(Switch(this).apply {
            text = "キーを押したとき振動する（ハプティクス）"
            isChecked = prefs.getBoolean(PREF_HAPTICS, true)
            layoutParams = rowParams(pad)
            setOnCheckedChangeListener { _, checked ->
                prefs.edit().putBoolean(PREF_HAPTICS, checked).apply()
            }
        })
        layout.addView(TextView(this).apply {
            text = "設定はキーボードを開き直すと反映されます。"
            layoutParams = rowParams(pad / 2)
        })
        layout.addView(Button(this).apply {
            text = "キーボードを有効にする（Android の設定）"
            layoutParams = rowParams(pad)
            setOnClickListener {
                startActivity(Intent(Settings.ACTION_INPUT_METHOD_SETTINGS))
            }
        })
        layout.addView(Button(this).apply {
            text = "キーボードを切り替える"
            layoutParams = rowParams(pad / 2)
            setOnClickListener {
                (getSystemService(INPUT_METHOD_SERVICE) as InputMethodManager)
                    .showInputMethodPicker()
            }
        })

        // ---- performance instrumentation readout ----
        layout.addView(TextView(this).apply {
            text = "処理時間の計測"
            textSize = 18f
            layoutParams = rowParams(pad)
        })
        layout.addView(TextView(this).apply {
            text = "入力が重く感じたら、この画面の数字をそのまま教えてください。" +
                "とくに下の「遅かった候補更新」にある【何文字のときに何ms】が分かると、原因を特定できます。"
            layoutParams = rowParams(pad / 2)
        })
        layout.addView(TextView(this).apply {
            text = perfSummaryText()
            layoutParams = rowParams(pad / 2)
        })
        layout.addView(Button(this).apply {
            text = "計測データをクリア"
            layoutParams = rowParams(pad / 2)
            setOnClickListener {
                PerfStats.clear()
                recreate()
            }
        })

        setContentView(ScrollView(this).apply { addView(layout) })
    }

    /** The whole readout as one block of plain text. */
    private fun perfSummaryText(): String {
        val timeFmt = SimpleDateFormat("MM/dd HH:mm:ss", Locale.JAPAN)
        fun ms(v: Double): String = String.format(Locale.US, "%.1f ms", v)
        val sb = StringBuilder()

        val load = PerfStats.loadTiming()
        sb.append("■ 前回の起動\n")
        if (load == null) {
            sb.append("（まだ記録がありません）\n")
        } else {
            sb.append("時刻: ").append(timeFmt.format(Date(load.whenMs))).append('\n')
            sb.append("辞書ファイルの準備: ").append(ms(load.prepMs)).append('\n')
            sb.append("エンジン初期化＋辞書読み込み: ").append(ms(load.initMs)).append('\n')
        }
        // Bundled dictionary load state: the live count when
        // the engine is initialised in this process, else the
        // last startup's persisted count. A failed load used
        // to be invisible (the IME silently ran on the
        // learning dictionary alone); it is spelled out here.
        val dictEntries = if (PoBoxEngine.isInitialized) {
            PoBoxEngine.mainDictEntries()
        } else {
            PerfStats.mainDictEntries()
        }
        sb.append("同梱辞書: ")
        when {
            dictEntries == null ->
                sb.append("（まだ記録がありません）\n")
            dictEntries > 0 ->
                sb.append(String.format(Locale.US, "%,d", dictEntries))
                    .append(" 件\n")
            dictEntries == -2 ->
                sb.append("読み込まれていません（学習辞書のみで動作）\n")
            else ->
                sb.append("読み込み失敗 — 学習辞書のみで動作しています\n")
        }
        // Conversion lexicon (sentence conversion and next-word
        // candidates). Only known while the engine is loaded in
        // this process, i.e. after the keyboard has been opened.
        if (PoBoxEngine.isInitialized) {
            val lexEntries = PoBoxEngine.lexiconEntries()
            sb.append("変換用辞書: ")
            when {
                lexEntries > 0 ->
                    sb.append(String.format(Locale.US, "%,d", lexEntries))
                        .append(" 件\n")
                lexEntries == -2 ->
                    sb.append("読み込まれていません（簡易変換で動作）\n")
                else ->
                    sb.append("読み込み失敗 — 簡易変換で動作しています\n")
            }
        }

        val agg = PerfStats.aggregates()
        sb.append("\n■ 候補更新の集計\n")
        if (agg.count == 0L) {
            sb.append("（まだ記録がありません。キーボードを使うと記録されます）\n")
        } else {
            sb.append("計測回数: ").append(agg.count).append(" 回\n")
            sb.append("最大: ").append(ms(agg.maxMs)).append('\n')
            sb.append("直近平均: ").append(ms(agg.recentAvgMs)).append('\n')
            sb.append("50ms超え: ").append(agg.slowCount).append(" 回\n")
            sb.append("パターン長（ローマ字の文字数）ごと:\n")
            for (b in agg.bands) {
                sb.append("  ").append(b.label).append(": ")
                if (b.count == 0L) {
                    sb.append("記録なし\n")
                } else {
                    sb.append(b.count).append(" 回 / 最大 ")
                        .append(ms(b.maxMs)).append(" / 平均 ")
                        .append(ms(b.avgMs)).append('\n')
                }
            }
        }

        val events = PerfStats.slowEvents()
        sb.append("\n■ 遅かった候補更新（50ms超え・新しい順・最大20件）\n")
        if (events.isEmpty()) {
            sb.append("（記録なし）\n")
        } else {
            for (e in events) {
                if (e.kind == "context") {
                    sb.append(timeFmt.format(Date(e.whenMs)))
                    sb.append("  確定後のつながり候補  合計 ").append(ms(e.totalMs))
                    sb.append("（検索 ").append(ms(e.mainMs)).append("）\n")
                } else {
                    // Pattern length first: it is the number
                    // that identifies the stall condition.
                    sb.append("【").append(e.patternLength).append("文字】 合計 ")
                        .append(ms(e.totalMs)).append("  ")
                        .append(timeFmt.format(Date(e.whenMs))).append('\n')
                    sb.append("  本検索 ").append(ms(e.mainMs))
                    if (e.segMs < 0) {
                        // Recorded by the previous build: the
                        // auxiliary figure was not split yet.
                        sb.append(" / 補助（部分＋区切り） ").append(ms(e.partMs))
                        sb.append("・検索 ").append(e.partSearches).append(" 回")
                    } else {
                        sb.append(" / 部分 ").append(ms(e.partMs))
                        sb.append("・検索 ").append(e.partSearches).append(" 回")
                        sb.append(" / 区切り検知 ").append(ms(e.segMs))
                        sb.append("・検索 ").append(e.segSearches).append(" 回")
                    }
                    if (e.firstSinceStart) sb.append(" / 起動後初回")
                    sb.append('\n')
                }
            }
        }
        return sb.toString()
    }

    private companion object {
        // The same file/keys the IME service uses (its companion
        // object holds the canonical constants).
        const val PREFS_NAME = "pobox_ime"
        const val PREF_HAPTICS = "haptics"
    }
}
