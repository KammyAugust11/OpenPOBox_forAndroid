package net.pitecan.poboxime

import android.graphics.Color
import android.graphics.Typeface
import android.graphics.drawable.GradientDrawable
import android.inputmethodservice.InputMethodService
import android.text.SpannableString
import android.text.Spanned
import android.text.style.ForegroundColorSpan
import android.text.style.RelativeSizeSpan
import android.view.Gravity
import android.view.MotionEvent
import android.view.View
import android.view.inputmethod.EditorInfo
import android.widget.Button
import android.widget.HorizontalScrollView
import android.widget.LinearLayout
import android.widget.PopupWindow
import android.widget.TextView
import java.io.File

/**
 * POBox Touch-style IME for the OpenPOBox prototype.
 *
 * The design follows the POBox Touch interaction model, where the
 * candidate strip - not the key layout - is the centre of the UI:
 *
 *  1. The candidate strip is ALWAYS visible in a fixed-height row at
 *     the top of the input view, so the keyboard never resizes while
 *     typing. Candidates appear from the very first keystroke, before
 *     the reading is complete.
 *  2. Every keystroke re-runs the engine search in prefix/fuzzy mode
 *     (engine searchmode 0: non-exact; the engine's approximate
 *     matching is always active - see README). Partial readings and
 *     consonant skeletons therefore keep producing candidates.
 *  3. Candidates are large touch targets in a horizontally scrolling
 *     strip. Tapping one commits it immediately and moves on to the
 *     next input. The first candidate is highlighted: it is what the
 *     space/commit key accepts.
 *  4. Committing a candidate calls PoBoxEngine.select(), which makes
 *     the engine register the word (with its reading, and with the
 *     current context) in the learning dictionary and move it to the
 *     front of the dictionary, so it leads the candidate list next
 *     time the same reading is typed.
 *
 * Number input is by flick: the top letter row (q w e r t y u i o p)
 * carries digits (1 2 3 4 5 6 7 8 9 0) on flick-up, shown as a small
 * hint on each key and in a popup preview while the flick is engaged.
 * A digit flicked during composition first commits the top candidate
 * (the POBox way of finalising), then inserts the digit literally.
 *
 * The keyboard itself is intentionally minimal: code-generated QWERTY
 * rows, no settings UI. The candidate strip is the product here.
 */
class PoBoxImeService : InputMethodService() {

    private val composing = StringBuilder()
    private var candidates: List<String> = emptyList()

    private lateinit var candidateBar: LinearLayout
    private lateinit var candidateScroll: HorizontalScrollView
    private lateinit var readingLabel: TextView

    private var flickPreview: PopupWindow? = null
    private var flickPreviewText: TextView? = null

    private fun dp(value: Int): Int =
        (value * resources.displayMetrics.density).toInt()

    override fun onCreate() {
        super.onCreate()
        // The learning dictionary must live in writable app-private storage.
        // First run: seed it from assets (assets/learndic, UTF-8 conversion
        // is NOT applied yet - see README "Remaining issues"; the seed is
        // expected in the engine's native SJIS text-dict format).
        val learnDict = File(filesDir, "learndic")
        if (!learnDict.exists()) {
            runCatching {
                assets.open("learndic").use { input ->
                    learnDict.outputStream().use { input.copyTo(it) }
                }
            }
        }
        if (learnDict.exists()) {
            PoBoxEngine.init(learnDict)
        }
    }

    override fun onDestroy() {
        hideFlickPreview()
        PoBoxEngine.close()
        super.onDestroy()
    }

    override fun onCreateInputView(): View {
        val root = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }

        // ---- Candidate strip (always visible, fixed height) ----
        // Left: the current reading (romaji pattern). Right: the
        // horizontally scrolling candidate chips.
        val strip = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            layoutParams = LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, dp(CANDIDATE_BAR_HEIGHT_DP)
            )
        }
        readingLabel = TextView(this).apply {
            textSize = 15f
            setPadding(dp(10), 0, dp(6), 0)
            setTextColor(Color.DKGRAY)
        }
        strip.addView(readingLabel)

        candidateBar = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            layoutParams = LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT,
                LinearLayout.LayoutParams.MATCH_PARENT
            )
        }
        candidateScroll = HorizontalScrollView(this).apply {
            isHorizontalScrollBarEnabled = false
            layoutParams = LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.MATCH_PARENT, 1f)
            addView(candidateBar)
        }
        strip.addView(candidateScroll)
        root.addView(strip)

        // ---- Keyboard (minimal; the strip above is the main UI) ----
        // Top row carries digits on flick-up: q->1, w->2, ..., p->0.
        val topRow = "qwertyuiop"
        val topDigits = "1234567890"
        root.addView(keyRow { i ->
            val ch = topRow[i]
            flickKey(
                label = keyLabelWithHint(ch.toString(), topDigits[i].toString()),
                flickLabel = topDigits[i].toString(),
                onTap = { onLetter(ch) },
                onFlick = { onDigit(topDigits[i]) }
            )
        })
        val midRow = "asdfghjkl"
        root.addView(keyRow(rowSize = midRow.length) { i ->
            val ch = midRow[i]
            flickKey(label = ch.toString(), flickLabel = null, onTap = { onLetter(ch) })
        })
        val bottomRow = "zxcvbnm"
        root.addView(keyRow(rowSize = bottomRow.length + 1) { i ->
            if (i < bottomRow.length) {
                val ch = bottomRow[i]
                flickKey(label = ch.toString(), flickLabel = null, onTap = { onLetter(ch) })
            } else {
                flickKey(label = "⌫", flickLabel = null, onTap = { onDelete() })
            }
        })

        val bottom = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER
        }
        bottom.addView(
            flickKey(label = "空白/確定", flickLabel = null, onTap = { onSpaceOrCommit() })
                .apply {
                    layoutParams = LinearLayout.LayoutParams(0, dp(KEY_HEIGHT_DP), 3f)
                        .apply { setMargins(dp(2), dp(2), dp(2), dp(2)) }
                }
        )
        bottom.addView(
            flickKey(label = "改行", flickLabel = null, onTap = {
                currentInputConnection?.commitText("\n", 1)
                clearComposing()
            }).apply {
                layoutParams = LinearLayout.LayoutParams(0, dp(KEY_HEIGHT_DP), 1f)
                    .apply { setMargins(dp(2), dp(2), dp(2), dp(2)) }
            }
        )
        root.addView(bottom)
        return root
    }

    override fun onStartInput(attribute: EditorInfo?, restarting: Boolean) {
        super.onStartInput(attribute, restarting)
        clearComposing()
    }

    override fun onFinishInputView(finishingInput: Boolean) {
        hideFlickPreview()
        super.onFinishInputView(finishingInput)
    }

    // ---- input handling -------------------------------------------------

    private fun onLetter(ch: Char) {
        composing.append(ch)
        refreshCandidates()
    }

    private fun onDigit(digit: Char) {
        // A digit is a literal character, not part of a reading. If a
        // composition is in progress, finalise it the POBox way (top
        // candidate) before inserting the digit.
        if (composing.isNotEmpty()) {
            if (candidates.isNotEmpty()) {
                commitCandidate(0)
            } else {
                currentInputConnection?.commitText(composing.toString(), 1)
                clearComposing()
            }
        }
        currentInputConnection?.commitText(digit.toString(), 1)
    }

    private fun onDelete() {
        if (composing.isNotEmpty()) {
            composing.deleteCharAt(composing.length - 1)
            refreshCandidates()
        } else {
            currentInputConnection?.deleteSurroundingText(1, 0)
        }
    }

    private fun onSpaceOrCommit() {
        if (candidates.isNotEmpty()) {
            commitCandidate(0)
        } else if (composing.isNotEmpty()) {
            currentInputConnection?.commitText(composing.toString(), 1)
            clearComposing()
        } else {
            currentInputConnection?.commitText(" ", 1)
        }
    }

    private fun commitCandidate(index: Int) {
        val word = candidates.getOrNull(index) ?: return
        currentInputConnection?.commitText(word, 1)
        // Learning: select() registers the word in the learning
        // dictionary (front of the dictionary -> front of the
        // candidates next time). It must be called while the engine's
        // current candidate list is still the one on display, i.e.
        // before the next search - which only happens on the next
        // keystroke, so calling it here is safe.
        PoBoxEngine.select(index)
        clearComposing()
    }

    // ---- candidate / composing state ------------------------------------

    private fun refreshCandidates() {
        // Prefix/fuzzy search on every keystroke: the strip updates
        // incrementally and candidates exist before the reading is
        // complete (partial readings, consonant-only input included).
        candidates = if (composing.isEmpty()) {
            emptyList()
        } else {
            PoBoxEngine.search(composing.toString(), prefixMode = true)
        }
        renderCandidates()
        readingLabel.text = composing.toString()
        currentInputConnection?.setComposingText(composing.toString(), 1)
    }

    private fun renderCandidates() {
        candidateBar.removeAllViews()
        candidates.forEachIndexed { index, cand ->
            candidateBar.addView(candidateChip(index, cand))
        }
        // A new search restarts the strip from the left, POBox-style.
        candidateScroll.post { candidateScroll.scrollTo(0, 0) }
    }

    private fun candidateChip(index: Int, word: String): TextView {
        val first = index == 0
        return TextView(this).apply {
            text = word
            textSize = 16f
            gravity = Gravity.CENTER
            setPadding(dp(14), 0, dp(14), 0)
            layoutParams = LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT,
                LinearLayout.LayoutParams.MATCH_PARENT
            ).apply { setMargins(dp(3), dp(6), dp(3), dp(6)) }
            background = GradientDrawable().apply {
                cornerRadius = dp(8).toFloat()
                setColor(if (first) Color.rgb(0xC5, 0xE1, 0xF5) else Color.rgb(0xEE, 0xEE, 0xEE))
            }
            setTextColor(Color.BLACK)
            // The first candidate is the space/commit target: emphasise it.
            if (first) typeface = Typeface.DEFAULT_BOLD
            setOnClickListener { commitCandidate(index) }
        }
    }

    private fun clearComposing() {
        composing.setLength(0)
        candidates = emptyList()
        if (::candidateBar.isInitialized) candidateBar.removeAllViews()
        if (::readingLabel.isInitialized) readingLabel.text = ""
        currentInputConnection?.finishComposingText()
    }

    // ---- flick keys ------------------------------------------------------

    private fun keyRow(rowSize: Int = 10, makeKey: (Int) -> View): LinearLayout {
        val rowLayout = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER
        }
        for (i in 0 until rowSize) rowLayout.addView(makeKey(i))
        return rowLayout
    }

    /** Key label with a small flick-target hint, e.g. "q" + small "1". */
    private fun keyLabelWithHint(main: String, hint: String): CharSequence {
        val span = SpannableString(main + hint)
        span.setSpan(RelativeSizeSpan(0.6f), main.length, span.length, Spanned.SPAN_EXCLUSIVE_EXCLUSIVE)
        span.setSpan(
            ForegroundColorSpan(Color.GRAY),
            main.length, span.length, Spanned.SPAN_EXCLUSIVE_EXCLUSIVE
        )
        return span
    }

    private fun flickKey(
        label: CharSequence,
        flickLabel: String?,
        onTap: () -> Unit,
        onFlick: (() -> Unit)? = null
    ): FlickKeyButton {
        return FlickKeyButton(flickLabel, onTap, onFlick).apply {
            text = label
            setAllCaps(false)
            transformationMethod = null
            layoutParams = LinearLayout.LayoutParams(0, dp(KEY_HEIGHT_DP), 1f)
                .apply { setMargins(dp(2), dp(2), dp(2), dp(2)) }
        }
    }

    /**
     * A key that distinguishes a tap from an upward flick by tracking
     * the touch: crossing [FLICK_THRESHOLD_DP] upward arms the flick
     * (and shows the flick preview above the key); releasing while
     * armed fires the flick action instead of the tap action.
     */
    private inner class FlickKeyButton(
        private val flickLabel: String?,
        private val tapAction: () -> Unit,
        private val flickAction: (() -> Unit)?
    ) : Button(this@PoBoxImeService) {

        private var downY = 0f
        private var flickArmed = false

        override fun onTouchEvent(event: MotionEvent): Boolean {
            when (event.actionMasked) {
                MotionEvent.ACTION_DOWN -> {
                    downY = event.y
                    flickArmed = false
                    isPressed = true
                    return true
                }
                MotionEvent.ACTION_MOVE -> {
                    if (flickLabel != null && !flickArmed &&
                        downY - event.y >= dp(FLICK_THRESHOLD_DP)
                    ) {
                        flickArmed = true
                        showFlickPreview(this, flickLabel)
                    }
                    return true
                }
                MotionEvent.ACTION_UP -> {
                    isPressed = false
                    hideFlickPreview()
                    if (flickArmed && flickAction != null) {
                        flickAction.invoke()
                    } else {
                        performClick()
                        tapAction()
                    }
                    return true
                }
                MotionEvent.ACTION_CANCEL -> {
                    isPressed = false
                    hideFlickPreview()
                    return true
                }
            }
            return super.onTouchEvent(event)
        }

        override fun performClick(): Boolean {
            super.performClick()
            return true
        }
    }

    // ---- flick preview popup ----------------------------------------------

    private fun showFlickPreview(anchor: View, label: String) {
        hideFlickPreview()
        val size = dp(FLICK_PREVIEW_DP)
        val text = TextView(this).apply {
            text = label
            textSize = 26f
            gravity = Gravity.CENTER
            setTextColor(Color.BLACK)
            background = GradientDrawable().apply {
                cornerRadius = dp(10).toFloat()
                setColor(Color.rgb(0xFF, 0xF2, 0xCC))
                setStroke(dp(1), Color.GRAY)
            }
        }
        flickPreviewText = text
        flickPreview = PopupWindow(text, size, size, false).apply {
            isTouchable = false
            showAsDropDown(anchor, (anchor.width - size) / 2, -anchor.height - size)
        }
    }

    private fun hideFlickPreview() {
        flickPreview?.dismiss()
        flickPreview = null
        flickPreviewText = null
    }

    private companion object {
        const val CANDIDATE_BAR_HEIGHT_DP = 56
        const val KEY_HEIGHT_DP = 52
        const val FLICK_THRESHOLD_DP = 24
        const val FLICK_PREVIEW_DP = 56
    }
}
