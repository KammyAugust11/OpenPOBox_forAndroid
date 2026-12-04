package net.pitecan.poboxime

import android.app.Activity
import android.content.SharedPreferences
import android.content.pm.PackageManager
import android.os.Bundle
import android.widget.Button
import android.widget.EditText
import android.widget.HorizontalScrollView
import android.widget.LinearLayout
import android.widget.RadioButton
import android.widget.RadioGroup
import android.widget.ScrollView
import android.widget.TextView
import android.widget.Toast
import java.util.Locale

/**
 * Per-app genre settings for the context bias
 * (design: docs/context-bias-v0.md).
 *
 * Each row is one app: its label (resolved through the
 * PackageManager when the package is visible to us, the
 * package name otherwise), the package name, and a
 * nine-way genre choice — 仕事チャット／仕事文書／
 * 私用／SNS／ゲーム／その他・ビジネス／その他・砕け／
 * その他（寄せない）／自動 —
 * that takes effect in place, without leaving the row.
 * The choice is stored in the shared preferences file
 * under ContextBias.PREF_GENRE_PREFIX + packageName;
 * 自動 stores nothing, which is what makes the app fall
 * through to the built-in table and the time band in
 * ContextBias.resolve.
 *
 * The list is the union of three sources (no
 * QUERY_ALL_PACKAGES permission):
 *  - packages the IME has actually served as an input
 *    target, recorded on-device by the service
 *    (ContextBias.PREF_SEEN_PACKAGES),
 *  - the built-in table (ContextBias.knownPackages), so
 *    an app can be classified before it is ever used,
 *  - packages with a genre already stored, plus any
 *    package added by hand at the top of this screen.
 *
 * With nothing stored here, resolution is exactly the
 * v0 behaviour.
 */
class AppCategoryActivity : Activity() {

    private lateinit var prefs: SharedPreferences
    private lateinit var listLayout: LinearLayout

    /** The 「現在の判定」 line of each row, by package, so a
     * genre change can refresh it without a rebuild. */
    private val noteViews = HashMap<String, TextView>()

    /** The nine choices of a row, in display order; a
     * null genre is 自動 (no stored setting) — its own
     * state, separate from the その他 family. */
    private val choices: List<Pair<String, ContextBias.Genre?>> = listOf(
        "仕事チャット" to ContextBias.Genre.WORK_CHAT,
        "仕事文書" to ContextBias.Genre.WORK_DOCS,
        "私用" to ContextBias.Genre.PRIVATE,
        "SNS" to ContextBias.Genre.SNS,
        "ゲーム" to ContextBias.Genre.GAMING,
        "その他・ビジネス" to ContextBias.Genre.MISC_BUSINESS,
        "その他・砕け" to ContextBias.Genre.MISC_CASUAL,
        "その他（寄せない）" to ContextBias.Genre.OTHER,
        "自動" to null
    )

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        prefs = getSharedPreferences(PREFS_NAME, MODE_PRIVATE)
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
            text = "アプリ別ジャンル設定"
            textSize = 20f
        })
        layout.addView(TextView(this).apply {
            text = "入力先のアプリごとに、コンテキストバイアスの" +
                "ジャンル（仕事チャット／仕事文書／私用／SNS／ゲーム）を" +
                "指定できます。「その他・ビジネス」「その他・砕け」は、" +
                "場面はどれにも当てはまらないけれど空気だけ寄せたいときの" +
                "手動専用の受け皿です。「その他（寄せない）」は、その" +
                "アプリだけバイアスを切ります（タイポモデルは設定画面の" +
                "専用スイッチ側で切り替わります）。" +
                "「自動」は既定のアプリ表と時間帯に任せます。" +
                "ジャンルはこのアプリ内の全アカウントに適用されます。" +
                "設定は次にキーボードを開いたときから反映されます。"
            layoutParams = rowParams(pad / 2)
        })

        // ---- manual package add ----
        val addRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            layoutParams = rowParams(pad)
        }
        val packageInput = EditText(this).apply {
            hint = "パッケージ名（例: jp.co.chatwork）"
            setSingleLine(true)
            layoutParams = LinearLayout.LayoutParams(
                0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f
            )
        }
        addRow.addView(packageInput)
        addRow.addView(Button(this).apply {
            text = "追加"
            setOnClickListener {
                val pkg = packageInput.text.toString().trim()
                if (pkg.isEmpty()) {
                    Toast.makeText(
                        this@AppCategoryActivity,
                        "パッケージ名を入力してください",
                        Toast.LENGTH_SHORT
                    ).show()
                } else {
                    addManualPackage(pkg)
                    packageInput.text.clear()
                    rebuildList()
                    Toast.makeText(
                        this@AppCategoryActivity,
                        "追加しました: $pkg",
                        Toast.LENGTH_SHORT
                    ).show()
                }
            }
        })
        layout.addView(addRow)
        layout.addView(TextView(this).apply {
            text = "一覧は、キーボードを実際に使ったアプリ、既定の" +
                "アプリ表、手動で追加したアプリの合計です。"
            layoutParams = rowParams(pad / 2)
        })

        listLayout = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            layoutParams = rowParams(pad / 2)
        }
        layout.addView(listLayout)

        setContentView(ScrollView(this).apply { addView(layout) })
        rebuildList()
    }

    override fun onResume() {
        super.onResume()
        // The seen set can grow while the keyboard is used
        // in other apps; pick new entries up on return.
        if (::listLayout.isInitialized) rebuildList()
    }

    /** The stored genre of a package; null = 自動. */
    private fun userGenre(pkg: String): ContextBias.Genre? =
        ContextBias.genreFromName(
            prefs.getString(ContextBias.PREF_GENRE_PREFIX + pkg, null)
        )

    private fun setUserGenre(pkg: String, genre: ContextBias.Genre?) {
        val editor = prefs.edit()
        val key = ContextBias.PREF_GENRE_PREFIX + pkg
        if (genre == null) editor.remove(key)
        else editor.putString(key, genre.name)
        editor.apply()
        noteViews[pkg]?.text = sourceNote(pkg)
    }

    /** Adds a package to the listed set without giving it
     * a genre yet (it starts out 自動）. */
    private fun addManualPackage(pkg: String) {
        val seen = prefs.getStringSet(
            ContextBias.PREF_SEEN_PACKAGES, emptySet()
        ) ?: emptySet()
        if (pkg !in seen) {
            prefs.edit().putStringSet(
                ContextBias.PREF_SEEN_PACKAGES, seen + pkg
            ).apply()
        }
    }

    /** App label through the PackageManager; packages we
     * cannot see (Android's package-visibility rules)
     * fall back to the package name itself. */
    private fun appLabel(pkg: String): String {
        return try {
            val info = packageManager.getApplicationInfo(pkg, 0)
            packageManager.getApplicationLabel(info).toString()
        } catch (e: PackageManager.NameNotFoundException) {
            pkg
        }
    }

    private fun genreLabel(genre: ContextBias.Genre): String =
        when (genre) {
            ContextBias.Genre.WORK_CHAT -> "仕事チャット"
            ContextBias.Genre.WORK_DOCS -> "仕事文書"
            ContextBias.Genre.PRIVATE -> "私用"
            ContextBias.Genre.SNS -> "SNS"
            ContextBias.Genre.GAMING -> "ゲーム"
            ContextBias.Genre.MISC_BUSINESS -> "その他・ビジネス"
            ContextBias.Genre.MISC_CASUAL -> "その他・砕け"
            ContextBias.Genre.OTHER -> "その他（寄せない）"
        }

    /** Where the current resolution of a package comes
     * from, for the row's note line. Mirrors the order in
     * ContextBias.resolve. */
    private fun sourceNote(pkg: String): String {
        val user = userGenre(pkg)
        if (user != null) {
            return "現在の判定: ${genreLabel(user)}（この画面の設定）"
        }
        val table = ContextBias.tableGenre(pkg)
        if (table != null) {
            return "現在の判定: ${genreLabel(table)}（既定のアプリ表）"
        }
        return "現在の判定: 時間帯で自動判定"
    }

    /** The packages to list: seen ∪ already-set ∪ table,
     * sorted by label (then package name). */
    private fun listedPackages(): List<Pair<String, String>> {
        val seen = prefs.getStringSet(
            ContextBias.PREF_SEEN_PACKAGES, emptySet()
        ) ?: emptySet()
        val alreadySet = prefs.all.keys
            .filter { it.startsWith(ContextBias.PREF_GENRE_PREFIX) }
            .map { it.substring(ContextBias.PREF_GENRE_PREFIX.length) }
        val known = ContextBias.knownPackages().map { it.first }
        val all = (seen + alreadySet + known).toSet()
        return all.map { it to appLabel(it) }
            .sortedWith(
                compareBy(
                    { it.second.lowercase(Locale.ROOT) },
                    { it.first }
                )
            )
    }

    private fun rebuildList() {
        listLayout.removeAllViews()
        noteViews.clear()
        val pad = (16 * resources.displayMetrics.density).toInt()
        for ((pkg, label) in listedPackages()) {
            val row = LinearLayout(this).apply {
                orientation = LinearLayout.VERTICAL
                layoutParams = LinearLayout.LayoutParams(
                    LinearLayout.LayoutParams.MATCH_PARENT,
                    LinearLayout.LayoutParams.WRAP_CONTENT
                ).apply { topMargin = pad / 2 }
            }
            row.addView(TextView(this).apply {
                text = label
                textSize = 16f
            })
            if (label != pkg) {
                row.addView(TextView(this).apply {
                    text = pkg
                    textSize = 12f
                })
            }
            val note = TextView(this).apply {
                text = sourceNote(pkg)
                textSize = 12f
            }
            noteViews[pkg] = note
            row.addView(note)

            val group = RadioGroup(this).apply {
                orientation = RadioGroup.HORIZONTAL
            }
            val buttons = choices.mapIndexed { index, (text, _) ->
                RadioButton(this).apply {
                    this.text = text
                    tag = index
                }.also { group.addView(it) }
            }
            val current = userGenre(pkg)
            val currentIndex = choices.indexOfFirst { it.second == current }
            buttons[currentIndex].isChecked = true
            // Attached after the initial state is set, so
            // building the row does not write anything back.
            group.setOnCheckedChangeListener { g, _ ->
                val checked = (0 until g.childCount)
                    .map { g.getChildAt(it) as RadioButton }
                    .firstOrNull { it.isChecked }
                val index = checked?.tag as? Int ?: return@setOnCheckedChangeListener
                setUserGenre(pkg, choices[index].second)
            }
            // Nine choices in one horizontal row are far wider
            // than a phone screen, and the page only scrolls
            // vertically: the choices past the edge (その他…,
            // 自動) could not be reached. Let the row scroll
            // sideways.
            row.addView(HorizontalScrollView(this).apply {
                isHorizontalScrollBarEnabled = true
                addView(group)
            })
            listLayout.addView(row)
        }
    }

    private companion object {
        // The same preferences file the IME service and
        // the settings screen use.
        const val PREFS_NAME = "pobox_ime"
    }
}
