package net.pitecan.poboxime

import android.app.Activity
import android.app.AlertDialog
import android.content.Intent
import android.os.Bundle
import android.text.Editable
import android.text.TextWatcher
import android.view.View
import android.view.ViewGroup
import android.widget.BaseAdapter
import android.widget.Button
import android.widget.EditText
import android.widget.LinearLayout
import android.widget.ListView
import android.widget.TextView
import android.widget.Toast
import java.io.File
import java.util.Locale

/**
 * User-dictionary editor: list, add, edit and delete the words
 * the learning dictionary holds.
 *
 * Consistency with the IME service: the service and this
 * activity run in one process, so there is exactly one engine
 * and one in-memory learning dictionary. When the keyboard has
 * not run yet in this process, the activity initialises the
 * engine itself over the same files (PoBoxEngine.prepareDictFiles,
 * the same preparation the service performs). Every change is
 * applied to that in-memory dictionary through the engine -
 * register() for adds, deleteLearned() for removals - and then
 * persisted with saveLearning(). The service's own saves write
 * the same in-memory state (its save is generation-guarded and
 * atomic), so an edit made here can neither be overwritten by
 * the service nor resurrect after deletion; and because the
 * dictionary itself changed, the change is already in effect
 * the next time the keyboard opens.
 *
 * Rows are (reading, word) pairs sorted by reading. Learning
 * also stores context variants of a pair; a row aggregates
 * them, and deleting the row removes every variant (otherwise
 * the word would keep surfacing from a variant the user never
 * saw). The bundled dictionary is read-only and not shown.
 */
class UserDictActivity : Activity() {

    /** One row of the list: a (pattern, word) pair. [sample]
     * is one raw engine entry of the pair, kept for its stored
     * bytes (deletion matches on them); [variants] counts the
     * raw entries the pair aggregates. */
    private class Row(
        val pattern: String,
        val word: String,
        val sample: PoBoxEngine.LearnEntry,
        val variants: Int
    )

    private var allRows: List<Row> = emptyList()
    private var shownRows: List<Row> = emptyList()
    private var ready = false

    private lateinit var countLabel: TextView
    private lateinit var listView: ListView
    private lateinit var filterInput: EditText
    private lateinit var readingInput: EditText
    private lateinit var wordInput: EditText
    private lateinit var addButton: Button
    private val adapter = RowAdapter()

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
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
            text = "ユーザー辞書"
            textSize = 20f
        })
        layout.addView(TextView(this).apply {
            text = "学習した単語の一覧です。行をタップすると編集・削除できます。" +
                "同梱辞書は対象外です。"
            layoutParams = rowParams(pad / 2)
        })
        countLabel = TextView(this).apply {
            text = "読み込み中…"
            layoutParams = rowParams(pad / 2)
        }
        layout.addView(countLabel)

        // ---- add form ----
        readingInput = EditText(this).apply {
            hint = "読み（ローマ字）"
            setSingleLine(true)
            layoutParams = rowParams(pad / 2)
        }
        layout.addView(readingInput)
        wordInput = EditText(this).apply {
            hint = "単語"
            setSingleLine(true)
            layoutParams = rowParams(0)
        }
        layout.addView(wordInput)
        addButton = Button(this).apply {
            text = "登録"
            isEnabled = false
            layoutParams = rowParams(pad / 2)
            setOnClickListener { addWord() }
        }
        layout.addView(addButton)

        // ---- learning management ----
        val manageRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            layoutParams = rowParams(pad / 2)
        }
        manageRow.addView(Button(this).apply {
            text = "つながり学習を削除"
            layoutParams = LinearLayout.LayoutParams(
                0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f
            )
            setOnClickListener { confirmClearPairs() }
        })
        manageRow.addView(Button(this).apply {
            text = "学習をすべて削除"
            layoutParams = LinearLayout.LayoutParams(
                0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f
            )
            setOnClickListener { confirmClearAll() }
        })
        layout.addView(manageRow)

        // ---- learning backup (export / import) ----
        val backupRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            layoutParams = rowParams(pad / 2)
        }
        backupRow.addView(Button(this).apply {
            text = "学習辞書を書き出し"
            layoutParams = LinearLayout.LayoutParams(
                0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f
            )
            setOnClickListener { exportLearning() }
        })
        backupRow.addView(Button(this).apply {
            text = "学習辞書を読み込み"
            layoutParams = LinearLayout.LayoutParams(
                0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f
            )
            setOnClickListener { confirmImport() }
        })
        layout.addView(backupRow)

        // ---- filter + list ----
        filterInput = EditText(this).apply {
            hint = "絞り込み（読み・単語）"
            setSingleLine(true)
            layoutParams = rowParams(pad / 2)
            addTextChangedListener(object : TextWatcher {
                override fun beforeTextChanged(
                    s: CharSequence?, start: Int, count: Int, after: Int
                ) {}
                override fun onTextChanged(
                    s: CharSequence?, start: Int, before: Int, count: Int
                ) {}
                override fun afterTextChanged(s: Editable?) { applyFilter() }
            })
        }
        layout.addView(filterInput)
        listView = ListView(this).apply {
            layoutParams = LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, 0, 1f
            )
            adapter = this@UserDictActivity.adapter
            setOnItemClickListener { _, _, position, _ ->
                if (ready) shownRows.getOrNull(position)?.let { showEditDialog(it) }
            }
        }
        layout.addView(listView)
        setContentView(layout)

        // Engine init loads the bundled dictionary; keep it off
        // the UI thread.
        Thread {
            if (!PoBoxEngine.isInitialized) {
                val files = PoBoxEngine.prepareDictFiles(this)
                if (files.learn.exists()) {
                    PoBoxEngine.init(files.learn, files.main, files.lexicon)
                }
            }
            val rows = buildRows()
            runOnUiThread {
                if (isFinishing) return@runOnUiThread
                allRows = rows
                ready = PoBoxEngine.isInitialized
                addButton.isEnabled = ready
                if (!ready) {
                    countLabel.text = "辞書を初期化できませんでした"
                }
                applyFilter()
            }
        }.start()
    }

    /** Aggregate the engine's raw entries into sorted rows. */
    private fun buildRows(): List<Row> {
        val byPair = LinkedHashMap<Pair<String, String>, Row>()
        val counts = HashMap<Pair<String, String>, Int>()
        for (entry in PoBoxEngine.learnEntries()) {
            val key = entry.pattern to entry.word
            counts[key] = (counts[key] ?: 0) + 1
            if (!byPair.containsKey(key)) {
                byPair[key] = Row(entry.pattern, entry.word, entry, 1)
            }
        }
        return byPair.values
            .map { Row(it.pattern, it.word, it.sample, counts[it.pattern to it.word] ?: 1) }
            .sortedWith(compareBy({ it.pattern }, { it.word }))
    }

    private fun reload() {
        allRows = buildRows()
        applyFilter()
    }

    /** Clear only the connection learning (the learned
     * previous-word -> word pairs); plain learned words stay. */
    private fun confirmClearPairs() {
        if (!ready) return
        AlertDialog.Builder(this)
            .setMessage("つながり学習（前に選んだ単語との組み合わせ）だけを削除します。単語の学習は残ります。")
            .setPositiveButton("削除") { _, _ ->
                val removed = PoBoxEngine.clearPairLearning()
                if (removed >= 0) {
                    PoBoxEngine.saveLearning()
                    reload()
                    Toast.makeText(
                        this, "つながり学習を${removed}件削除しました",
                        Toast.LENGTH_SHORT
                    ).show()
                }
            }
            .setNegativeButton("キャンセル", null)
            .show()
    }

    /** Clear the whole learning dictionary. */
    private fun confirmClearAll() {
        if (!ready) return
        AlertDialog.Builder(this)
            .setMessage("学習した単語とつながり学習をすべて削除します。同梱辞書には影響しません。")
            .setPositiveButton("すべて削除") { _, _ ->
                val removed = PoBoxEngine.clearAllLearning()
                if (removed >= 0) {
                    PoBoxEngine.saveLearning()
                    reload()
                    Toast.makeText(
                        this, "学習を${removed}件削除しました",
                        Toast.LENGTH_SHORT
                    ).show()
                }
            }
            .setNegativeButton("キャンセル", null)
            .show()
    }

    /** Export the learning dictionary (its own file format,
     * which the import reads back) to a user-chosen document,
     * so the learned words survive a device change. */
    private fun exportLearning() {
        if (!ready) return
        PoBoxEngine.saveLearning()
        val intent = Intent(Intent.ACTION_CREATE_DOCUMENT).apply {
            addCategory(Intent.CATEGORY_OPENABLE)
            type = "text/plain"
            putExtra(Intent.EXTRA_TITLE, "pobox-learndic.tsv")
        }
        startActivityForResult(intent, REQ_EXPORT)
    }

    /** Import a learning-dictionary backup: the current
     * learning is kept; only entries not yet present are
     * added. */
    private fun confirmImport() {
        if (!ready) return
        AlertDialog.Builder(this)
            .setMessage("学習辞書のバックアップファイルを読み込みます。今の学習は残り、まだ無いエントリだけが追加されます。")
            .setPositiveButton("ファイルを選ぶ") { _, _ ->
                val intent = Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
                    addCategory(Intent.CATEGORY_OPENABLE)
                    type = "*/*"
                }
                startActivityForResult(intent, REQ_IMPORT)
            }
            .setNegativeButton("キャンセル", null)
            .show()
    }

    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        super.onActivityResult(requestCode, resultCode, data)
        val uri = data?.data
        if (resultCode != RESULT_OK || uri == null) return
        when (requestCode) {
            REQ_EXPORT -> Thread {
                val ok = runCatching {
                    val src = PoBoxEngine.prepareDictFiles(this).learn
                    contentResolver.openOutputStream(uri)?.use { out ->
                        src.inputStream().use { input -> input.copyTo(out) }
                    } ?: error("no output stream")
                }.isSuccess
                runOnUiThread {
                    Toast.makeText(
                        this,
                        if (ok) "学習辞書を書き出しました" else "書き出しに失敗しました",
                        Toast.LENGTH_SHORT
                    ).show()
                }
            }.start()
            REQ_IMPORT -> Thread {
                val tmp = File(cacheDir, "learndic-import.tsv")
                val copied = runCatching {
                    contentResolver.openInputStream(uri)?.use { input ->
                        tmp.outputStream().use { output -> input.copyTo(output) }
                    } ?: error("no input stream")
                }.isSuccess
                val counts = if (copied) {
                    PoBoxEngine.importLearning(tmp.absolutePath)
                } else {
                    null
                }
                if (counts != null) PoBoxEngine.saveLearning()
                tmp.delete()
                runOnUiThread {
                    if (counts != null) {
                        reload()
                        Toast.makeText(
                            this,
                            "読み込みました：追加${counts[0]}件・既存${counts[1]}件・対象外${counts[2]}件",
                            Toast.LENGTH_LONG
                        ).show()
                    } else {
                        Toast.makeText(
                            this, "読み込みに失敗しました",
                            Toast.LENGTH_SHORT
                        ).show()
                    }
                }
            }.start()
        }
    }

    companion object {
        private const val REQ_EXPORT = 1
        private const val REQ_IMPORT = 2
    }

    private fun applyFilter() {
        val q = filterInput.text.toString().trim().lowercase(Locale.ROOT)
        shownRows = if (q.isEmpty()) {
            allRows
        } else {
            allRows.filter {
                it.pattern.lowercase(Locale.ROOT).contains(q) || it.word.contains(q)
            }
        }
        countLabel.text = if (!ready) {
            countLabel.text
        } else if (allRows.isEmpty()) {
            "学習した単語はまだありません"
        } else if (q.isEmpty()) {
            "全 ${allRows.size} 件"
        } else {
            "${shownRows.size} 件 / 全 ${allRows.size} 件"
        }
        adapter.notifyDataSetChanged()
    }

    /**
     * Validate an editor input pair. Returns the canonical
     * (pattern, word) to store - the reading lowercased and run
     * through the same nn normalisation the search applies, so
     * what is stored is the reading the search will look up -
     * or null after showing the problem as a toast.
     */
    private fun validated(readingRaw: String, wordRaw: String): Pair<String, String>? {
        val reading = readingRaw.trim().lowercase(Locale.ROOT)
        val word = wordRaw.trim()
        if (reading.isEmpty() || word.isEmpty()) {
            toast("読みと単語を入力してください")
            return null
        }
        if (!reading.all { it in 'a'..'z' || it in '0'..'9' || it == '\'' || it == '-' || it == '.' }) {
            toast("読みはローマ字で入力してください")
            return null
        }
        if (word.any { it == '\t' || it == '\n' || it == '\r' }) {
            toast("単語に使えない文字が含まれています")
            return null
        }
        return PoBoxEngine.normalizePattern(reading) to word
    }

    private fun addWord() {
        if (!ready) return
        val (pattern, word) = validated(
            readingInput.text.toString(), wordInput.text.toString()
        ) ?: return
        PoBoxEngine.register(word, pattern)
        PoBoxEngine.saveLearning()
        readingInput.text.clear()
        wordInput.text.clear()
        reload()
        toast("登録しました: $pattern → $word")
    }

    private fun showEditDialog(row: Row) {
        val pad = (16 * resources.displayMetrics.density).toInt()
        val container = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(pad, pad / 2, pad, 0)
        }
        val readingEdit = EditText(this).apply {
            setText(row.pattern)
            setSingleLine(true)
            hint = "読み（ローマ字）"
        }
        val wordEdit = EditText(this).apply {
            setText(row.word)
            setSingleLine(true)
            hint = "単語"
        }
        container.addView(readingEdit)
        container.addView(wordEdit)
        if (row.variants > 1) {
            container.addView(TextView(this).apply {
                text = "この単語には文脈つきの学習が ${row.variants} 件あります。" +
                    "削除するとすべて消えます。"
            })
        }
        AlertDialog.Builder(this)
            .setTitle("単語を編集")
            .setView(container)
            .setPositiveButton("保存") { _, _ ->
                val pair = validated(
                    readingEdit.text.toString(), wordEdit.text.toString()
                )
                if (pair != null) {
                    val (pattern, word) = pair
                    // Edit = delete the old pair (all variants), then
                    // register the new pair, like a fresh manual entry.
                    PoBoxEngine.deleteLearned(row.sample)
                    PoBoxEngine.register(word, pattern)
                    PoBoxEngine.saveLearning()
                    reload()
                    toast("保存しました: $pattern → $word")
                }
            }
            .setNeutralButton("削除") { _, _ ->
                val removed = PoBoxEngine.deleteLearned(row.sample)
                PoBoxEngine.saveLearning()
                reload()
                toast(
                    if (removed > 0) "削除しました: ${row.pattern} → ${row.word}"
                    else "削除できませんでした"
                )
            }
            .setNegativeButton("キャンセル", null)
            .show()
    }

    private fun toast(message: String) {
        Toast.makeText(this, message, Toast.LENGTH_SHORT).show()
    }

    private inner class RowAdapter : BaseAdapter() {
        override fun getCount(): Int = shownRows.size
        override fun getItem(position: Int): Row = shownRows[position]
        override fun getItemId(position: Int): Long = position.toLong()
        override fun getView(position: Int, convertView: View?, parent: ViewGroup?): View {
            val row = shownRows[position]
            val view = (convertView as? LinearLayout) ?: LinearLayout(this@UserDictActivity).apply {
                orientation = LinearLayout.VERTICAL
                val vPad = (8 * resources.displayMetrics.density).toInt()
                val hPad = (16 * resources.displayMetrics.density).toInt()
                setPadding(hPad, vPad, hPad, vPad)
                addView(TextView(this@UserDictActivity).apply { textSize = 16f })
                addView(TextView(this@UserDictActivity).apply { textSize = 12f })
            }
            (view.getChildAt(0) as TextView).text = row.word
            (view.getChildAt(1) as TextView).text =
                if (row.variants > 1) "${row.pattern}（学習 ${row.variants} 件）"
                else row.pattern
            return view
        }
    }
}
