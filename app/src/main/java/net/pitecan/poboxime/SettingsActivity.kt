package net.pitecan.poboxime

import android.app.Activity
import android.content.Intent
import android.os.Bundle
import android.provider.Settings
import android.text.Editable
import android.text.TextWatcher
import android.view.Gravity
import android.view.inputmethod.InputMethodManager
import android.widget.Button
import android.widget.EditText
import android.widget.LinearLayout
import android.widget.RadioButton
import android.widget.RadioGroup
import android.widget.ScrollView
import android.widget.Switch
import android.widget.TextView
import android.widget.Toast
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
        // ---- approximate candidate pass (fix90 A/B) ----
        layout.addView(TextView(this).apply {
            text = "近似一致"
            textSize = 18f
            layoutParams = rowParams(pad)
        })
        layout.addView(TextView(this).apply {
            text = "読みが1文字違う辞書語も候補に出す、原典POBox由来の" +
                "近似検索です。OFFにすると一致した候補だけになり、" +
                "すっきりする代わりに打ち間違いへは弱くなります。" +
                "比較用の設定で、標準はONです。"
            layoutParams = rowParams(pad / 2)
        })
        layout.addView(Switch(this).apply {
            text = "近似一致を使う"
            isChecked = prefs.getBoolean(PREF_APPROX_PASS, true)
            layoutParams = rowParams(pad / 2)
            setOnCheckedChangeListener { _, checked ->
                prefs.edit().putBoolean(PREF_APPROX_PASS, checked).apply()
            }
        })
        // ---- personal typo model ----
        layout.addView(TextView(this).apply {
            text = "個人タイポモデル"
            textSize = 18f
            layoutParams = rowParams(pad)
        })
        layout.addView(TextView(this).apply {
            text = "近似一致の候補のうち、QWERTY隣接キーや母音の" +
                "取り違えのような「あり得る打ち間違い」でたどり" +
                "着ける語を前に、あり得ない置換の語を後にする" +
                "重み付けです。完全一致の候補の順序は変わり" +
                "ません。標準はOFFで、ONにすると有効になり、" +
                "OFFでは従来の並びに完全に戻ります。"
            layoutParams = rowParams(pad / 2)
        })
        layout.addView(Switch(this).apply {
            text = "個人タイポモデルを使う"
            isChecked = prefs.getBoolean(PREF_TYPO_MODEL, false)
            layoutParams = rowParams(pad / 2)
            setOnCheckedChangeListener { _, checked ->
                prefs.edit().putBoolean(PREF_TYPO_MODEL, checked).apply()
            }
        })
        layout.addView(TextView(this).apply {
            text = "さらに、近似候補の中から埋もれた語を選ぶと、" +
                "その打ち間違いの置換パターンを端末内だけで学習" +
                "します（タイポモデル v1）。同じパターンが複数" +
                "セッションで繰り返し確認されると、そのパターン" +
                "の候補が前に出るようになります。学習はこの" +
                "端末の外に出ません。"
            layoutParams = rowParams(pad / 2)
        })
        layout.addView(Button(this).apply {
            text = "タイポ学習をリセット"
            layoutParams = rowParams(pad / 2)
            setOnClickListener {
                PoBoxEngine.resetTypoLearning(this@SettingsActivity)
                Toast.makeText(
                    this@SettingsActivity,
                    "タイポ学習をリセットしました",
                    Toast.LENGTH_SHORT
                ).show()
            }
        })
        // ---- context bias ----
        layout.addView(TextView(this).apply {
            text = "コンテキストバイアス"
            textSize = 18f
            layoutParams = rowParams(pad)
        })
        layout.addView(TextView(this).apply {
            text = "入力先のアプリのジャンル（仕事チャット／仕事文書／" +
                "私用／SNS／ゲームなど）と時間帯に合わせて、その場に" +
                "合った語彙の候補を、候補グループの中で前に寄せます。" +
                "候補の集合、先頭候補、文脈・学習で固定された候補の" +
                "位置は変わりません。標準はONで、OFFにすると従来の" +
                "並びに完全に戻ります。"
            layoutParams = rowParams(pad / 2)
        })
        layout.addView(Switch(this).apply {
            text = "コンテキストバイアスを使う"
            isChecked = prefs.getBoolean(PREF_CONTEXT_BIAS, true)
            layoutParams = rowParams(pad / 2)
            setOnCheckedChangeListener { _, checked ->
                prefs.edit().putBoolean(PREF_CONTEXT_BIAS, checked).apply()
            }
        })
        layout.addView(TextView(this).apply {
            text = "アプリごとのジャンルは専用画面で指定できます。" +
                "指定したアプリは、既定のアプリ表や時間帯より" +
                "優先されます。"
            layoutParams = rowParams(pad / 2)
        })
        layout.addView(Button(this).apply {
            text = "アプリ別ジャンル設定を開く"
            layoutParams = rowParams(pad / 2)
            setOnClickListener {
                startActivity(
                    Intent(
                        this@SettingsActivity,
                        AppCategoryActivity::class.java
                    )
                )
            }
        })
        // ---- assist keyboards ----
        layout.addView(TextView(this).apply {
            text = "アシストキーボード"
            textSize = 18f
            layoutParams = rowParams(pad)
        })
        layout.addView(TextView(this).apply {
            text = "ダイナミックは、次に打てないキーを隠して母音を広げる" +
                "アシストキーボードです。標準では無効で、キーボードの" +
                "切り替えボタンにも現れません。使うときだけ有効にしてください。"
            layoutParams = rowParams(pad / 2)
        })
        layout.addView(Switch(this).apply {
            text = "ダイナミックキーボードを使う"
            isChecked = prefs.getBoolean(PREF_DYNAMIC_ENABLED, false)
            layoutParams = rowParams(pad / 2)
            setOnCheckedChangeListener { _, checked ->
                prefs.edit().putBoolean(PREF_DYNAMIC_ENABLED, checked).apply()
            }
        })
        // ---- long-press key assignments ----
        layout.addView(TextView(this).apply {
            text = "キー長押し"
            textSize = 18f
            layoutParams = rowParams(pad)
        })
        layout.addView(TextView(this).apply {
            text = "各キーを長押ししたときに入力される文字です。1文字まで、" +
                "空欄にするとそのキーの長押しは無効になります。" +
                "「'」（アポストロフィ）は変換中は読みの区切りとして働きます（例: itiban'ue → 一番上）。"
            layoutParams = rowParams(pad / 2)
        })
        // One editable cell per letter, laid out in the
        // keyboard's own row order. The long-vowel key
        // (stored under '-') closes the second row, as
        // it does on the keyboard itself.
        val cellParams = LinearLayout.LayoutParams(
            0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f
        )
        fun addCell(rowLayout: LinearLayout, ch: Char, header: String) {
            val prefKey = PREF_LONGPRESS_PREFIX + ch
            val current = if (prefs.contains(prefKey)) {
                prefs.getString(prefKey, "")
            } else {
                DEFAULT_LONG_PRESS[ch] ?: ""
            }
            val cell = LinearLayout(this).apply {
                orientation = LinearLayout.VERTICAL
                layoutParams = cellParams
            }
            cell.addView(TextView(this).apply {
                text = header
                gravity = Gravity.CENTER
            })
            cell.addView(EditText(this).apply {
                layoutParams = LinearLayout.LayoutParams(
                    LinearLayout.LayoutParams.MATCH_PARENT,
                    LinearLayout.LayoutParams.WRAP_CONTENT
                )
                setText(current)
                setSingleLine(true)
                gravity = Gravity.CENTER
                // Added after setText so the initial value
                // is not written back as an explicit pref.
                addTextChangedListener(object : TextWatcher {
                    override fun beforeTextChanged(
                        s: CharSequence?, start: Int, count: Int, after: Int
                    ) {}
                    override fun onTextChanged(
                        s: CharSequence?, start: Int, before: Int, count: Int
                    ) {}
                    override fun afterTextChanged(s: Editable?) {
                        val text = s?.toString() ?: ""
                        // One character at most; a fresh
                        // keystroke replaces the old value.
                        val value = if (text.length <= 1) text
                            else text.substring(text.length - 1)
                        if (value != text) {
                            setText(value)
                            setSelection(value.length)
                        }
                        prefs.edit().putString(prefKey, value).apply()
                    }
                })
            })
            rowLayout.addView(cell)
        }
        for (letters in listOf("qwertyuiop", "asdfghjkl", "zxcvbnm")) {
            val rowLayout = LinearLayout(this).apply {
                orientation = LinearLayout.HORIZONTAL
                layoutParams = rowParams(pad / 2)
            }
            for (ch in letters) addCell(rowLayout, ch, ch.toString())
            if (letters == "asdfghjkl") addCell(rowLayout, '-', "ー")
            layout.addView(rowLayout)
        }
        layout.addView(Button(this).apply {
            text = "長押しの割り当てを初期値に戻す"
            layoutParams = rowParams(pad / 2)
            setOnClickListener {
                val editor = prefs.edit()
                for (ch in ('a'..'z') + '-') editor.remove(PREF_LONGPRESS_PREFIX + ch)
                editor.apply()
                recreate()
            }
        })

        // ---- long-press duration ----
        layout.addView(TextView(this).apply {
            text = "長押し時間"
            textSize = 18f
            layoutParams = rowParams(pad)
        })
        layout.addView(TextView(this).apply {
            text = "長押しが成立するまでの時間です。上の文字キーの割り当てのほか、" +
                "123キーの記号面など、すべての長押しに共通です。"
            layoutParams = rowParams(pad / 2)
        })
        // The stored value is the delay itself; an absent
        // or out-of-list value means the default. The delay
        // doubles as the radio button id.
        val storedDelay = prefs.getInt(
            PREF_LONGPRESS_DELAY_MS, LONG_PRESS_DELAY_DEFAULT_MS
        )
        val currentDelay = if (storedDelay in LONG_PRESS_DELAY_CHOICES_MS) {
            storedDelay
        } else {
            LONG_PRESS_DELAY_DEFAULT_MS
        }
        layout.addView(RadioGroup(this).apply {
            orientation = LinearLayout.VERTICAL
            layoutParams = rowParams(pad / 2)
            for (ms in LONG_PRESS_DELAY_CHOICES_MS) {
                addView(RadioButton(this@SettingsActivity).apply {
                    id = ms
                    text = if (ms == LONG_PRESS_DELAY_DEFAULT_MS) {
                        "$ms ms（標準）"
                    } else {
                        "$ms ms"
                    }
                    isChecked = ms == currentDelay
                })
            }
            setOnCheckedChangeListener { _, checkedId ->
                prefs.edit().putInt(PREF_LONGPRESS_DELAY_MS, checkedId).apply()
            }
        })

        // ---- user dictionary ----
        layout.addView(TextView(this).apply {
            text = "ユーザー辞書"
            textSize = 18f
            layoutParams = rowParams(pad)
        })
        layout.addView(TextView(this).apply {
            text = "学習した単語の一覧・登録・編集・削除ができます。" +
                "同梱辞書は対象外です。"
            layoutParams = rowParams(pad / 2)
        })
        layout.addView(Button(this).apply {
            text = "ユーザー辞書を開く"
            layoutParams = rowParams(pad / 2)
            setOnClickListener {
                startActivity(Intent(this@SettingsActivity, UserDictActivity::class.java))
            }
        })

        layout.addView(Button(this).apply {
            text = "謝辞"
            layoutParams = rowParams(pad / 2)
            setOnClickListener {
                startActivity(Intent(this@SettingsActivity, CreditsActivity::class.java))
            }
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
        const val PREF_DYNAMIC_ENABLED = "dynamic_enabled"
        const val PREF_LONGPRESS_PREFIX = "longpress_"
        const val PREF_LONGPRESS_DELAY_MS = "longpress_delay_ms"
        const val PREF_APPROX_PASS = "approx_pass"
        const val PREF_TYPO_MODEL = "typo_model"
        const val PREF_CONTEXT_BIAS = "context_bias"
        const val LONG_PRESS_DELAY_DEFAULT_MS = 500

        // Mirror of the service's LONG_PRESS_DELAY_CHOICES_MS.
        val LONG_PRESS_DELAY_CHOICES_MS = listOf(150, 200, 250, 300, 400, 500, 650, 800)

        // Mirror of the service's DEFAULT_LONG_PRESS (the
        // Gboard long-press map).
        val DEFAULT_LONG_PRESS: Map<Char, String> = mapOf(
            'q' to "%", 'w' to "\\", 'e' to "|", 'r' to "=", 't' to "[",
            'y' to "]", 'u' to "<", 'i' to ">", 'o' to "{", 'p' to "}",
            'a' to "@", 's' to "#", 'd' to "¥", 'f' to "_", 'g' to "&",
            'h' to "-", 'j' to "+", 'k' to "(", 'l' to ")",
            'z' to "*", 'x' to "\"", 'c' to "'", 'v' to ":", 'b' to ";",
            'n' to "!", 'm' to "?", '-' to "/"
        )
    }
}
