package net.pitecan.poboxime

import android.content.SharedPreferences
import android.content.res.Configuration
import android.graphics.Color
import android.graphics.Typeface
import android.graphics.drawable.GradientDrawable
import android.graphics.drawable.StateListDrawable
import android.inputmethodservice.InputMethodService
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import android.util.Log
import android.util.TypedValue
import android.text.InputType
import android.text.SpannableString
import android.text.Spanned
import android.text.style.ForegroundColorSpan
import android.text.style.RelativeSizeSpan
import android.text.style.UnderlineSpan
import android.view.GestureDetector
import android.view.Gravity
import android.view.HapticFeedbackConstants
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.View
import android.view.ViewGroup
import android.view.inputmethod.EditorInfo
import android.widget.Button
import android.widget.HorizontalScrollView
import android.widget.LinearLayout
import android.widget.PopupWindow
import android.widget.ScrollView
import android.widget.TextView
import java.io.File

/**
* POBox Touch-style IME for the OpenPOBox prototype.
*
* The design follows the POBox Touch interaction model, where the
* candidate strip - not the key layout - is the centre of the UI:
*
* 1. The candidate strip is ALWAYS visible in a fixed-height row at
* the top of the input view, so the keyboard never resizes while
* typing. Candidates appear from the very first keystroke, before
* the reading is complete.
* 2. Every keystroke re-runs the engine search in prefix/fuzzy mode
* (engine searchmode 0: non-exact; the engine's approximate
* matching is always active - see README). Partial readings and
* consonant skeletons therefore keep producing candidates.
* 3. Candidates are large touch targets in a horizontally scrolling
* strip. Tapping one commits it immediately and moves on to the
* next input. The first candidate is highlighted: it is what the
* space/commit key accepts.
* 4. Committing a candidate calls PoBoxEngine.select(), which makes
* the engine register the word (with its reading, and with the
* current context) in the learning dictionary and move it to the
* front of the dictionary, so it leads the candidate list next
* time the same reading is typed.
*
* Below the strip there are four switchable surfaces:
*
* - LETTERS: minimal QWERTY rows. Numbers are by flick: the top
* letter row (q w e r t y u i o p) carries digits (1 2 3 4 5 6 7 8
* 9 0) on flick-up, shown as a small hint on each key and in a
* popup preview while the flick is engaged. Good for a quick
* single digit inside text.
* - NUMPAD: a telephone-layout 10-key pad (1-9, 0, ".", ",", delete)
* for runs of digits: phone numbers, amounts, postal codes.
* - SYMBOLS: a grid of Japanese-typography symbols with category
* filters (yakumono / units & operators / arrows & marks / all).
* - KAOMOJI: a palette fed by assets/kaomoji.txt (category header
* lines starting with "#", one kaomoji per line). Category chips
* switch the grid; tapping a kaomoji commits it as-is.
*
* Digits, symbols and kaomoji are literal inserts, not readings: if a
* composition is in progress, it is first finalised the POBox way
* (top candidate), then the literal text is inserted.
*
* A Japanese 10-key flick keyboard (a-ka-sa-ta-na...) is deliberately
* NOT provided - out of scope by product decision. Flick input exists
* only as the QWERTY top-row digit flick above.
*/
class PoBoxImeService: InputMethodService() {

private val TAG_ENTER = "PoBoxEnter"

private enum class Surface { LETTERS, NUMPAD, SYMBOLS, KAOMOJI}

/**
* One row of the candidate strip.
*
* [engineIndex] is set when the candidate comes from the most
* recent engine search: committing it goes through
* PoBoxEngine.select(), whose index refers to that search's
* result list (any later search would invalidate it, so the main
* search always runs LAST when a refresh performs several).
* [learnPattern] is set for a candidate that is learned by
* word+reading instead (PoBoxEngine.register).
* [convIndex] is set for a sentence-conversion candidate
* (PoBoxEngine.convert): it is learned through
* PoBoxEngine.convertSelect(), whose index refers to the most
* recent convert() result, and [consumedRaw] says how many
* characters of the raw composition it stands for - the whole
* searched pattern for a whole conversion, a prefix for a
* first-segment candidate, which commits its word and leaves
* the rest composing. [nextIndex] is set for a next-word
* candidate (PoBoxEngine.nextWords), committed through
* PoBoxEngine.nextSelect(). All of these null means a
* client-generated form variant (英数カナ), committed without
* learning.
*/
private data class DisplayCandidate(
val word: String,
val engineIndex: Int? = null,
val learnPattern: String? = null,
/** The candidate's dictionary reading (engine candidates only). */
val pattern: String? = null,
val convIndex: Int? = null,
val convReadings: List<String> = emptyList(),
val consumedRaw: Int? = null,
val nextIndex: Int? = null,
/** A punctuation variant for the mark just inserted:
* committing it replaces that mark (see commitCandidate). */
val punctVariant: Boolean = false,
/** The engine's typo tier for this candidate (engine
* candidates only; see PoBoxEngine.lastSearchTiers). */
val typoTier: Int = 0
)

private val composing = StringBuilder()
private var candidates: List<DisplayCandidate> = emptyList()

/** The typed pattern the current candidates were searched
* for, and the spelling the engine searched it in (see
* PoBoxEngine.lastSearchQuery): candidate patterns are in the
* engine's spelling, so prefix comparisons use the latter. */
private var candidatesTyped: String = ""
private var candidatesCanon: String = ""
/** Whether the current candidates come from an engine search
* for [candidatesTyped] (false for the locally generated forms
* of a very long input). */
private var candidatesSearched: Boolean = false

private var currentSurface = Surface.LETTERS

/**
* Cursor offset within the displayed composing text (kana
* characters), as last reported by onUpdateSelection; null
* when untracked - in particular right after typing, when
* the cursor sits at the end of the composition.
*/
private var cursorKanaOffset: Int? = null

/**
* Absolute start of the composing region in the editor
* text, as last reported by onUpdateSelection
* (candidatesStart); applyComposingText uses it to place
* the cursor back at the split point. -1 when unknown.
*/
private var composingStartAbs = -1

/**
* A cursor split of the current composition: the romaji
* head pattern before the cursor and its length in kana
* characters. Null means the cursor is at the end (or
* outside) and conversion covers the whole pattern.
*/
private data class CursorSplit(
val headPattern: String,
val headKanaLength: Int
)
private var activeSplit: CursorSplit? = null

/**
* The insertion point of the last mid-composition letter, in
* romaji (fix68). A cursor split is otherwise derived from
* the cursor's kana offset rounded DOWN to a mora boundary,
* so a letter that does not complete a mora (the c of "cho")
* was never part of the head: the next letter went in before
* it (cho -> おhc). The anchor keeps the head exactly where
* the last letter went. It is self-validating: it applies
* only while the composition is unchanged and the cursor is
* still reported at [headKanaLength]; any other edit or
* cursor move simply stops matching it.
*/
private data class InsertAnchor(
val composing: String,
val headLength: Int,
val headKanaLength: Int
)
private var insertAnchor: InsertAnchor? = null

/** The anchored split, if the anchor still describes the
* current composition and cursor. */
private fun anchoredSplit(): CursorSplit? {
val a = insertAnchor ?: return null
if (formOverride != null || cursorKanaOffset != a.headKanaLength ||
a.composing != composing.toString()) return null
return CursorSplit(a.composing.substring(0, a.headLength), a.headKanaLength)
}

/** True while the strip shows post-commit next-word candidates. */
private var showingContextCandidates = false

/** True while the strip shows punctuation variants for
* the mark just inserted (see showPunctVariants). */
private var showingPunctVariants = false

/**
* True while the current field asks not to be learned from:
* a password field (any of the password input types), or
* any field carrying IME_FLAG_NO_PERSONALIZED_LEARNING
* (browsers set it in private tabs). Nothing chosen there is
* written to the learning dictionary, and no next-word
* candidates are offered. Without this, a word picked while
* typing a password was learned like any other and offered
* again in every other app.
*/
private var privateInput = false

private fun isPrivateField(info: EditorInfo?): Boolean {
if (info == null) return false
if (info.imeOptions and
EditorInfo.IME_FLAG_NO_PERSONALIZED_LEARNING != 0
) {
return true
}
val variation = info.inputType and InputType.TYPE_MASK_VARIATION
return when (info.inputType and InputType.TYPE_MASK_CLASS) {
InputType.TYPE_CLASS_TEXT ->
variation == InputType.TYPE_TEXT_VARIATION_PASSWORD ||
variation == InputType.TYPE_TEXT_VARIATION_VISIBLE_PASSWORD ||
variation == InputType.TYPE_TEXT_VARIATION_WEB_PASSWORD
InputType.TYPE_CLASS_NUMBER ->
variation == InputType.TYPE_NUMBER_VARIATION_PASSWORD
else -> false
}
}

/** Instrumentation (see PerfStats): true until the first
 * candidate refresh after this service instance started, so a
 * slow event can be attributed to a cold start. */
private var perfFirstRefresh = true
private lateinit var expandContainer: LinearLayout
private lateinit var expandGrid: LinearLayout
private var expandedVisible = false

/** false = 予測変換 (prefix/fuzzy), true = 直変換 (exact). */
private var directMode = false
private lateinit var modeToggle: TextView

/** True while the user has paused learning from the strip
* toggle: selections are not recorded, but the context still
* advances so next-word candidates keep working. */
private var learningPaused = false
private lateinit var learnToggle: TextView

/** POBox Touch assist-keyboard modes, cycled from the strip. */
private enum class AssistMode(val label: String) {
NORMAL("通常"), WIDE("ワイド"), HIGHLIGHT("ハイライト"), DYNAMIC("ダイナミック")
}
private var assistMode = AssistMode.NORMAL
/** Dynamic assist keyboard is opt-in (settings toggle,
* default off): while off, the strip cycle skips it and a
* saved DYNAMIC mode falls back to NORMAL. */
private var dynamicEnabled = false
private lateinit var assistToggle: TextView
private val letterKeyViews = mutableMapOf<Char, View>()

/** English QWERTY mode: letters compose as-is, no conversion. */
private var englishMode = false
private var modeKeyView: TextView? = null

/**
* Shift state for English mode: OFF, ONE_SHOT (the next
* letter only) or LOCKED (caps lock). The third row's left
* key is the shift key in English mode and the 英数カナ
* form key in Japanese mode; switching modes clears the
* state (see updateShiftKey).
*/
private enum class ShiftState { OFF, ONE_SHOT, LOCKED }
private var shiftState = ShiftState.OFF
private var lastShiftTapMs = 0L
private var shiftKeyView: TextView? = null

/** Bottom-row mode-dependent keys (Touch 6.2 row): both
* modes put a 空白 (space) key in this slot - the Japanese
* one in Japanese mode, the English one in English mode.
* Their commit semantics differ (see the two builders). */
private var jpSpaceKeyView: View? = null
private var spaceKeyView: View? = null
private var commaKeyView: TextView? = null
private var periodKeyView: TextView? = null

/** Bottom-right key (Touch 6.2): state-dependent - 確定
* while a composition is pending, 改行 when idle. Its label
* follows the composition via updateEnterKey(). */
private var enterKeyView: TextView? = null

/** Form chosen with the 英数カナ key, overriding the kana
* rendering of the composing text until it changes. */
private var formOverride: String? = null
private var formOverrideIndex = -1

/** Key haptics toggle (settings screen; default on). */
private var hapticsEnabled = true

/** Haptic feedback for a key press, gated by the toggle. */
private fun View.keyHaptic() {
if (hapticsEnabled) {
performHapticFeedback(HapticFeedbackConstants.KEYBOARD_TAP)
}
}

/** Re-reads the haptics toggle (set from the settings
* screen); called at service start and on every input start
* so a change applies the next time the keyboard opens. */
private fun reloadHapticsPref() {
hapticsEnabled = getSharedPreferences(PREFS_NAME, MODE_PRIVATE)
.getBoolean(PREF_HAPTICS, true)
}

/** Reads the Dynamic assist-keyboard opt-in toggle
* (settings screen; absent means off). */
private fun loadDynamicEnabledPref(): Boolean =
getSharedPreferences(PREFS_NAME, MODE_PRIVATE)
.getBoolean(PREF_DYNAMIC_ENABLED, false)

/** Re-reads the Dynamic opt-in toggle; called at service
* start and on every input start, like the haptics toggle.
* When the toggle is off and the current mode is DYNAMIC,
* the mode falls back to NORMAL and the fallback is
* persisted, so the user is never stranded on a keyboard
* the settings say is disabled. */
private fun reloadDynamicEnabledPref() {
dynamicEnabled = loadDynamicEnabledPref()
if (!dynamicEnabled && assistMode == AssistMode.DYNAMIC) {
assistMode = AssistMode.NORMAL
getSharedPreferences(PREFS_NAME, MODE_PRIVATE).edit()
.putInt(PREF_ASSIST_MODE, assistMode.ordinal).apply()
updateAssistToggle()
updateAssistKeys()
}
}

/**
* Long-press assignment per letter key: the character a hold
* on the key inserts. Customisable in the settings screen;
* the defaults are the Gboard long-press map. A letter absent
* from the map has no long-press action.
*/
private var longPressMap: Map<Char, String> = DEFAULT_LONG_PRESS

/**
* How long a key must be held before its long-press fires.
* One shared timer drives every long-press (the letter-key
* assignments, the 123 key's symbol surface, the symbol
* keys), so this single value applies to all of them.
* Customisable in the settings screen; the default is the
* historical LONG_PRESS_DELAY_MS.
*/
private var longPressDelayMs: Long = LONG_PRESS_DELAY_MS

/** Reads the long-press duration: a stored value from the
* settings choices wins, anything else falls back to the
* default. */
private fun loadLongPressDelayPref(): Long {
val stored = getSharedPreferences(PREFS_NAME, MODE_PRIVATE)
.getInt(PREF_LONGPRESS_DELAY_MS, LONG_PRESS_DELAY_MS.toInt())
return if (stored in LONG_PRESS_DELAY_CHOICES_MS) stored.toLong()
else LONG_PRESS_DELAY_MS
}

/** Reads the fix90 approximate-pass A/B preference. */
private fun loadApproxPassPref(): Boolean =
getSharedPreferences(PREFS_NAME, MODE_PRIVATE)
.getBoolean(PREF_APPROX_PASS, true)

/** Reads the personal-typo-model preference. */
private fun loadTypoModelPref(): Boolean =
getSharedPreferences(PREFS_NAME, MODE_PRIVATE)
.getBoolean(PREF_TYPO_MODEL, false)

/** Reads the context-bias preference. */
private fun loadContextBiasPref(): Boolean =
getSharedPreferences(PREFS_NAME, MODE_PRIVATE)
.getBoolean(PREF_CONTEXT_BIAS, true)

/** Key of the boost set the engine currently holds: a
* ContextBias.Category name, "NONE" for a resolved
* no-boost target (the user set the app's genre to
* その他), or null when nothing has been pushed yet
* (or the bias is off). */
private var lastBiasKey: String? = null

/** Reads the per-app genre settings (written by the
* genre settings screen) as a packageName -> Genre map.
* Absent or unparseable entries are simply not in the
* map, which is what makes an unset app fall through to
* the table and the time band in ContextBias.resolve. */
private fun loadUserGenres(): Map<String, ContextBias.Genre> {
val prefs = getSharedPreferences(PREFS_NAME, MODE_PRIVATE)
val map = HashMap<String, ContextBias.Genre>()
for ((key, value) in prefs.all) {
if (!key.startsWith(ContextBias.PREF_GENRE_PREFIX)) continue
val genre = ContextBias.genreFromName(value as? String)
?: continue
map[key.substring(ContextBias.PREF_GENRE_PREFIX.length)] = genre
}
return map
}

/**
 * Context bias: resolve the category of the field
 * that is starting (user genre setting, then the
 * package table, then the time-band fallback — see
 * ContextBias) and push its boost set to the engine
 * when the resolution changed. A no-boost resolution
 * pushes an empty set, which the engine treats as a
 * no-op. With the preference off, the engine bias is
 * switched off and the candidate order is exactly the
 * pre-bias one.
 */
private fun applyContextBias(attribute: EditorInfo?) {
if (!loadContextBiasPref()) {
PoBoxEngine.setContextBias(false)
lastBiasKey = null
return
}
PoBoxEngine.setContextBias(true)
// その他（寄せない） switches the context bias off for
// that app only (resolve() yields no boost for it).
val category = ContextBias.resolve(
attribute?.packageName, loadUserGenres()
)
val key = category?.name ?: "NONE"
if (key != lastBiasKey) {
lastBiasKey = key
PoBoxEngine.setContextBoost(
if (category == null) emptyArray()
else ContextBias.wordsFor(category)
)
}
}

/**
 * Records the package name of the field that is
 * starting into the genre settings screen's list (see
 * ContextBias.PREF_SEEN_PACKAGES). On-device only: the
 * set lives in this app's SharedPreferences and is
 * never sent anywhere. Our own package is skipped —
 * the settings screens are not an input target worth
 * classifying. Runs regardless of the context-bias
 * preference: the list is also how the user discovers
 * which apps there are to classify.
 */
private fun recordSeenPackage(packageName: String?) {
if (packageName.isNullOrEmpty()) return
if (packageName == this.packageName) return
val prefs = getSharedPreferences(PREFS_NAME, MODE_PRIVATE)
val seen = prefs.getStringSet(
ContextBias.PREF_SEEN_PACKAGES, emptySet()
) ?: emptySet()
if (packageName !in seen) {
prefs.edit().putStringSet(
ContextBias.PREF_SEEN_PACKAGES, seen + packageName
).apply()
}
}

/** Reads the long-press assignments: a stored value wins
* (an empty stored value disables the key), an unset key
* falls back to the Gboard-style default. */
private fun loadLongPressPrefs(): Map<Char, String> {
val prefs = getSharedPreferences(PREFS_NAME, MODE_PRIVATE)
val map = HashMap<Char, String>()
for (ch in ('a'..'z') + '-') {
val key = PREF_LONGPRESS_PREFIX + ch
val value = if (prefs.contains(key)) prefs.getString(key, "")
else DEFAULT_LONG_PRESS[ch]
if (!value.isNullOrEmpty()) map[ch] = value.take(1)
}
return map
}

/** Re-reads the long-press assignments; called at service
* start and on every input start, like the haptics toggle.
* The key faces carry the assignment as a sub-label, so when
* the map changes the cached letters surface is dropped and
* rebuilt by the next showSurface. */
private fun reloadLongPressPrefs() {
val loaded = loadLongPressPrefs()
if (loaded != longPressMap) {
longPressMap = loaded
lettersView = null
}
}

private lateinit var candidateBar: LinearLayout
private lateinit var candidateScroll: HorizontalScrollView
private lateinit var readingLabel: TextView
private lateinit var keyboardContainer: LinearLayout
private lateinit var kaomojiContainer: LinearLayout
private lateinit var kaomojiChipsRow: LinearLayout
private lateinit var kaomojiGrid: LinearLayout

private var lettersView: View? = null
private var numpadView: View? = null
private var symbolsView: View? = null
private var symbolGrid: LinearLayout? = null
private var symbolFilter: String = SYMBOL_FILTER_ALL

private var kaomojiData: List<Pair<String, List<String>>> = emptyList()
private var kaomojiLoaded = false
private var kaomojiCategory: String = ""

private var flickPreview: PopupWindow? = null
private val repeatHandler = Handler(Looper.getMainLooper())
private var flickPreviewText: TextView? = null

private fun dp(value: Int): Int =
(value * resources.displayMetrics.density).toInt()

/** Which palette set is currently applied (false = light). */
private var paletteNight = false

/**
* Selects the light or dark palette from the system night
* mode (UI_MODE_NIGHT) and stores the choice in the COLOR_*
* vars. Surfaces are drawn from those vars at build/render
* time, so after a swap the input view must be rebuilt (see
* onConfigurationChanged) for the new colours to show.
* Dark set: backgrounds go near-black, key faces sit one
* step lighter than the background, and function keys take
* one step back toward the background (darker than the digit
* faces) - the modifier-key relationship of the light theme,
* mirrored the way mainstream dark keyboards do it.
*/
private fun applyPalette() {
val night = (resources.configuration.uiMode and
Configuration.UI_MODE_NIGHT_MASK) == Configuration.UI_MODE_NIGHT_YES
paletteNight = night
if (night) {
COLOR_BG_ROOT = Color.rgb(0x1B, 0x1D, 0x1F)
COLOR_BG_STRIP = Color.rgb(0x2A, 0x2D, 0x30)
COLOR_DIVIDER = Color.rgb(0x4A, 0x4E, 0x52)
COLOR_KEY_BG = Color.rgb(0x3A, 0x3D, 0x40)
COLOR_KEY_PRESSED = Color.rgb(0x55, 0x59, 0x5E)
COLOR_KEY_FUNC_BG = Color.rgb(0x2C, 0x2E, 0x31)
COLOR_KEY_FUNC_PRESSED = Color.rgb(0x45, 0x49, 0x4E)
COLOR_KEY_DISABLED = Color.rgb(0x2E, 0x30, 0x33)
COLOR_KEY_STROKE = Color.rgb(0x5A, 0x5E, 0x63)
COLOR_CHIP_SELECTED = Color.rgb(0x55, 0x59, 0x5E)
COLOR_TEXT = Color.rgb(0xEC, 0xEC, 0xEC)
COLOR_SUBTEXT = Color.rgb(0xB8, 0xB8, 0xB8)
} else {
COLOR_BG_ROOT = Color.rgb(0xDC, 0xDE, 0xE1)
COLOR_BG_STRIP = Color.rgb(0xEC, 0xEE, 0xEF)
COLOR_DIVIDER = Color.rgb(0xB4, 0xB9, 0xBD)
COLOR_KEY_BG = Color.rgb(0xFF, 0xFF, 0xFF)
COLOR_KEY_PRESSED = Color.rgb(0xC6, 0xCC, 0xD1)
COLOR_KEY_FUNC_BG = Color.rgb(0xE9, 0xEC, 0xEE)
COLOR_KEY_FUNC_PRESSED = Color.rgb(0xD0, 0xD5, 0xDA)
COLOR_KEY_DISABLED = Color.rgb(0xE4, 0xE7, 0xE9)
COLOR_KEY_STROKE = Color.rgb(0xAC, 0xB2, 0xB8)
COLOR_CHIP_SELECTED = Color.rgb(0xC6, 0xCC, 0xD1)
COLOR_TEXT = Color.rgb(0x21, 0x21, 0x21)
COLOR_SUBTEXT = Color.rgb(0x44, 0x44, 0x44)
}
}

override fun onConfigurationChanged(newConfig: Configuration) {
super.onConfigurationChanged(newConfig)
val wasNight = paletteNight
applyPalette()
if (paletteNight == wasNight) return
// Theme flipped while the IME is alive: rebuild the whole
// input view with the new palette and restore the surface
// and composition display that were on screen.
val surface = currentSurface
setInputView(onCreateInputView())
showSurface(surface)
when {
composing.isEmpty() -> renderCandidates()
englishMode -> refreshEnglishComposing()
else -> refreshCandidates()
}
}

override fun onCreate() {
super.onCreate()
applyPalette()
reloadHapticsPref()
longPressMap = loadLongPressPrefs()
longPressDelayMs = loadLongPressDelayPref()
PoBoxEngine.setApproxPass(loadApproxPassPref())
PoBoxEngine.setTypoModel(loadTypoModelPref())
PoBoxEngine.setContextBias(loadContextBiasPref())
PerfStats.attach(getSharedPreferences(PREFS_NAME, MODE_PRIVATE))
val prefs = getSharedPreferences(PREFS_NAME, MODE_PRIVATE)
directMode = prefs.getBoolean(PREF_DIRECT_MODE, false)
learningPaused = prefs.getBoolean(PREF_LEARNING_PAUSED, false)
assistMode = AssistMode.values()
.getOrElse(prefs.getInt(PREF_ASSIST_MODE, 0)) { AssistMode.NORMAL }
englishMode = prefs.getBoolean(PREF_ENGLISH_MODE, false)
reloadDynamicEnabledPref()
// Startup load timing (see PerfStats): the dictionary-file
// preparation below vs. the engine init call are timed
// separately, to test the "stall right after an update"
// report (first run copies the bundled dictionary out of
// the APK; later runs skip the copies).
val loadT0 = System.nanoTime()
// The dictionary files - the learning dictionary in writable
// storage, the bundled dictionary and the conversion lexicon
// extracted from assets - are prepared by PoBoxEngine (see
// prepareDictFiles): the settings' user-dictionary editor
// initialises the engine over exactly the same files, so the
// preparation lives in one place.
val dictFiles = PoBoxEngine.prepareDictFiles(this)
val loadT1 = System.nanoTime()
val engineWasInitialized = PoBoxEngine.isInitialized
if (dictFiles.learn.exists()) {
PoBoxEngine.init(
dictFiles.learn,
dictFiles.main,
dictFiles.lexicon
)
}
if (!engineWasInitialized && PoBoxEngine.isInitialized) {
PerfStats.recordLoad(
(loadT1 - loadT0) / 1_000_000.0,
(System.nanoTime() - loadT1) / 1_000_000.0
)
PerfStats.recordDictInfo(PoBoxEngine.mainDictEntries())
}
}

override fun onDestroy() {
hideFlickPreview()
repeatHandler.removeCallbacksAndMessages(null)
PoBoxEngine.close()
super.onDestroy()
}

override fun onCreateInputView(): View {
val root = LinearLayout(this).apply {
orientation = LinearLayout.VERTICAL
// POBox Touch "Standard"-style calm light backdrop for the
// whole input view (previously unset, so the keys floated
// over whatever the app behind showed through).
setBackgroundColor(COLOR_BG_ROOT)
}

// ---- Candidate strip (always visible, fixed height) ----
// Left: the current reading (romaji pattern). Right: the
// horizontally scrolling candidate chips.
val strip = LinearLayout(this).apply {
orientation = LinearLayout.HORIZONTAL
gravity = Gravity.CENTER_VERTICAL
setBackgroundColor(COLOR_BG_STRIP)
layoutParams = LinearLayout.LayoutParams(
LinearLayout.LayoutParams.MATCH_PARENT, dp(CANDIDATE_BAR_HEIGHT_DP)
)
}
readingLabel = TextView(this).apply {
textSize = 15f
setPadding(dp(10), 0, dp(6), 0)
setTextColor(COLOR_SUBTEXT)
}
strip.addView(readingLabel)

// A rebuilt keyboard gets fresh chips: pooled ones may still
// hang in the previous candidate bar.
chipPool.clear()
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

// Predictive/direct conversion toggle at the strip's right end,
// like the original's 直変/予測 switch on the candidate area.
modeToggle = TextView(this).apply {
textSize = 12f
gravity = Gravity.CENTER
setPadding(dp(10), 0, dp(10), 0)
layoutParams = LinearLayout.LayoutParams(
LinearLayout.LayoutParams.WRAP_CONTENT,
LinearLayout.LayoutParams.MATCH_PARENT
).apply { setMargins(dp(3), dp(6), dp(6), dp(6))}
background = GradientDrawable().apply {
cornerRadius = dp(8).toFloat()
setColor(COLOR_KEY_BG)
setStroke(dp(1), COLOR_KEY_STROKE)
}
setTextColor(COLOR_TEXT)
setOnClickListener { it.keyHaptic(); toggleDirectMode()}
}
updateModeToggle()
strip.addView(modeToggle)

// Assist-keyboard mode cycle button （通常/ワイド/ハイライト/
// ダイナミック), next to the conversion-mode toggle.
assistToggle = TextView(this).apply {
textSize = 11f
gravity = Gravity.CENTER
setPadding(dp(8), 0, dp(8), 0)
layoutParams = LinearLayout.LayoutParams(
LinearLayout.LayoutParams.WRAP_CONTENT,
LinearLayout.LayoutParams.MATCH_PARENT
).apply { setMargins(dp(0), dp(6), dp(6), dp(6))}
background = GradientDrawable().apply {
cornerRadius = dp(8).toFloat()
setColor(COLOR_KEY_BG)
setStroke(dp(1), COLOR_KEY_STROKE)
}
setTextColor(COLOR_TEXT)
setOnClickListener { it.keyHaptic(); cycleAssistMode()}
}
updateAssistToggle()
strip.addView(assistToggle)

// Learning pause toggle: while paused, selections are not
// recorded. For typing something once - a name, a code -
// without teaching it to the dictionary.
learnToggle = TextView(this).apply {
textSize = 11f
gravity = Gravity.CENTER
setPadding(dp(8), 0, dp(8), 0)
layoutParams = LinearLayout.LayoutParams(
LinearLayout.LayoutParams.WRAP_CONTENT,
LinearLayout.LayoutParams.MATCH_PARENT
).apply { setMargins(dp(0), dp(6), dp(6), dp(6))}
background = GradientDrawable().apply {
cornerRadius = dp(8).toFloat()
setColor(COLOR_KEY_BG)
setStroke(dp(1), COLOR_KEY_STROKE)
}
setTextColor(COLOR_TEXT)
setOnClickListener { it.keyHaptic(); toggleLearningPaused()}
}
updateLearnToggle()
strip.addView(learnToggle)
root.addView(strip)
// Hairline divider between the candidate strip and the keys.
root.addView(View(this).apply {
setBackgroundColor(COLOR_DIVIDER)
layoutParams = LinearLayout.LayoutParams(
LinearLayout.LayoutParams.MATCH_PARENT, dp(1)
)
})

// ---- Switchable surfaces below the strip ----
keyboardContainer = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL}
root.addView(keyboardContainer)

kaomojiContainer = buildKaomojiContainer()
kaomojiContainer.visibility = View.GONE
root.addView(kaomojiContainer)

expandContainer = buildExpandContainer()
expandContainer.visibility = View.GONE
root.addView(expandContainer)

// Flicking down on the candidate strip expands the candidate
// list (the original POBox Touch gesture): the keyboard hides
// and every candidate is shown as a grid.
val flingDetector = GestureDetector(this, object: GestureDetector.SimpleOnGestureListener() {
override fun onFling(
e1: MotionEvent?, e2: MotionEvent, vx: Float, vy: Float
): Boolean {
if (e1!= null && vy > 600f && e2.y - e1.y > dp(40) &&
kotlin.math.abs(vy) > kotlin.math.abs(vx)
) {
showExpandedCandidates()
return true
}
return false
}
})
candidateScroll.setOnTouchListener { _, ev ->
flingDetector.onTouchEvent(ev)
false
}

showSurface(Surface.LETTERS)
return root
}

private fun buildExpandContainer(): LinearLayout {
val container = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL}
val header = LinearLayout(this).apply {
orientation = LinearLayout.HORIZONTAL
gravity = Gravity.CENTER_VERTICAL
}
header.addView(TextView(this).apply {
text = "候補一覧"
textSize = 13f
setTextColor(COLOR_SUBTEXT)
setPadding(dp(10), dp(4), 0, dp(4))
layoutParams = LinearLayout.LayoutParams(
0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f
)
})
header.addView(plainKey("閉じる") { hideExpandedCandidates()}.apply {
layoutParams = LinearLayout.LayoutParams(0, dp(40), 1f)
.apply { setMargins(dp(2), dp(2), dp(2), dp(2))}
})
container.addView(header)
expandGrid = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL}
val scroll = ScrollView(this).apply {
layoutParams = LinearLayout.LayoutParams(
LinearLayout.LayoutParams.MATCH_PARENT, dp(EXPANDED_HEIGHT_DP)
)
addView(expandGrid)
}
container.addView(scroll)
return container
}

private fun showExpandedCandidates() {
if (candidates.none { it.word.isNotEmpty()}) return
expandedVisible = true
renderExpandedCandidates()
keyboardContainer.visibility = View.GONE
kaomojiContainer.visibility = View.GONE
expandContainer.visibility = View.VISIBLE
}

private fun hideExpandedCandidates() {
expandedVisible = false
expandContainer.visibility = View.GONE
showSurface(currentSurface)
}

private fun renderExpandedCandidates() {
expandGrid.removeAllViews()
val indexed = candidates.withIndex().filter { it.value.word.isNotEmpty()}
indexed.chunked(EXPANDED_COLUMNS).forEach { chunk ->
val row = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL}
chunk.forEach { (index, dc) ->
row.addView(TextView(this).apply {
text = dc.word
textSize = 16f
gravity = Gravity.CENTER
setPadding(dp(6), 0, dp(6), 0)
layoutParams = LinearLayout.LayoutParams(0, dp(48), 1f)
.apply { setMargins(dp(3), dp(3), dp(3), dp(3))}
background = GradientDrawable().apply {
cornerRadius = dp(8).toFloat()
setColor(COLOR_KEY_BG)
setStroke(dp(1), COLOR_KEY_STROKE)
}
setTextColor(COLOR_TEXT)
setOnClickListener {
it.keyHaptic()
hideExpandedCandidates()
commitCandidate(index)
}
setOnLongClickListener {
it.keyHaptic()
val done = deleteCandidateLearning(index)
if (done) renderExpandedCandidates()
done
}
})
}
repeat(EXPANDED_COLUMNS - chunk.size) {
row.addView(View(this).apply {
layoutParams = LinearLayout.LayoutParams(0, dp(48), 1f)
.apply { setMargins(dp(3), dp(3), dp(3), dp(3))}
})
}
expandGrid.addView(row)
}
}

override fun onStartInput(attribute: EditorInfo?, restarting: Boolean) {
dumpEditorInfo("onStartInput restarting=$restarting", attribute)
super.onStartInput(attribute, restarting)
reloadHapticsPref()
reloadLongPressPrefs()
longPressDelayMs = loadLongPressDelayPref()
PoBoxEngine.setApproxPass(loadApproxPassPref())
PoBoxEngine.setTypoModel(loadTypoModelPref())
PoBoxEngine.bumpTypoEpoch()
recordSeenPackage(attribute?.packageName)
applyContextBias(attribute)
reloadDynamicEnabledPref()
privateInput = isPrivateField(attribute)
clearComposing()
PoBoxEngine.clearContext()
if (::keyboardContainer.isInitialized) showSurface(Surface.LETTERS)
}

override fun onFinishInputView(finishingInput: Boolean) {
hideFlickPreview()
// The keyboard is going away: persist what was learned
// (see PoBoxEngine.saveLearning - onDestroy cannot be
// relied on for this).
PoBoxEngine.saveLearning()
super.onFinishInputView(finishingInput)
}

/**
* Tracks the cursor inside the composition. The framework
* reports the composing region itself (candidatesStart /
* candidatesEnd), so the offset within the displayed kana
* is exact - no guessing from the surrounding text. When
* the split point changes, the candidate strip is rebuilt
* for the new head pattern: the strip converts only what
* is before the cursor. Reports caused by our own
* applyComposingText (cursor placed back at the split
* point) recompute the same split and stop there, so this
* cannot loop. Reports whose composing region length no
* longer matches the current display were generated
* against an older composition text (e.g. before a
* backspace repeat's own deletion); their offsets are in
* the old text's coordinates and are dropped, so a late
* report cannot shift the next deletion by a mora.
*/
override fun onUpdateSelection(
oldSelStart: Int, oldSelEnd: Int,
newSelStart: Int, newSelEnd: Int,
candidatesStart: Int, candidatesEnd: Int
) {
super.onUpdateSelection(oldSelStart, oldSelEnd, newSelStart,
newSelEnd, candidatesStart, candidatesEnd)
if (candidatesStart >= 0) composingStartAbs = candidatesStart
if (englishMode || composing.isEmpty() ||
composing.none { it.isLetter()}
) {
cursorKanaOffset = null
return
}
if (candidatesStart >= 0 && candidatesEnd >= candidatesStart &&
candidatesEnd - candidatesStart!= displayComposing().length) return
val offset = if (candidatesStart < 0 || newSelStart!= newSelEnd) null
else (newSelStart - candidatesStart)
.takeIf { it in 0..displayComposing().length }
if (offset == cursorKanaOffset) return
cursorKanaOffset = offset
if (computeSplit()?.headPattern!= activeSplit?.headPattern) {
// The composing text itself has not changed - only the
// split point did - so rebuild the strip without writing
// to the editor. Re-applying the text and the selection
// in answer to a selection report races with reports
// that are still in flight (cursor-key repeat, handle
// drag) and makes the cursor jump back and forth.
refreshCandidates(applyToEditor = false)
}
}

// ---- surface switching ----------------------------------------------

private fun showSurface(surface: Surface) {
dismissPunctVariants()
val previous = currentSurface
if (surface!= previous) {
// A surface switch finalises any pending composition
// as a whole; a cursor split does not carry over.
clearSplitAndRefresh()
// Leaving the numpad with digits pending commits them as
// digits; entering it with a Japanese composition pending
// finalises that composition POBox-style (top candidate).
if (previous == Surface.NUMPAD) finalizeComposingRaw()
if (surface == Surface.NUMPAD && composing.isNotEmpty()) {
if (!showingContextCandidates && candidates.isNotEmpty()) {
commitCandidate(0)
} else {
finalizeComposingRaw()
}
}
}
currentSurface = surface
hideFlickPreview()
if (::expandContainer.isInitialized) {
expandContainer.visibility = View.GONE
expandedVisible = false
}
if (surface == Surface.KAOMOJI) {
ensureKaomojiLoaded()
keyboardContainer.visibility = View.GONE
kaomojiContainer.visibility = View.VISIBLE
return
}
kaomojiContainer.visibility = View.GONE
keyboardContainer.visibility = View.VISIBLE
val view = when (surface) {
Surface.LETTERS -> lettersView?: buildLettersKeyboard().also { lettersView = it}
Surface.NUMPAD -> numpadView?: buildNumpadKeyboard().also { numpadView = it}
Surface.SYMBOLS -> symbolsView?: buildSymbolsKeyboard().also { symbolsView = it}
Surface.KAOMOJI -> error("unreachable: handled above")
}
keyboardContainer.removeAllViews()
// POBOX-LANDSCAPE-01: the surface views are cached across
// input-view generations. After a configuration change this
// container is a fresh one while the cached view is still
// parented to the discarded container, and addView then
// throws "The specified child already has a parent". Detach
// first - the same idiom as the candidate chip pool.
(view.parent as? ViewGroup)?.removeView(view)
keyboardContainer.addView(view)
}

/** A plain (non-flick) key with the standard key styling. */
private fun plainKey(
label: CharSequence,
repeatable: Boolean = false,
function: Boolean = false,
fitLabel: Boolean = false,
onLongPress: (() -> Unit)? = null,
longPressLabel: String? = null,
action: () -> Unit
): View =
flickKey(label = label, flickLabel = null, onTap = action,
repeatable = repeatable, function = function, fitLabel = fitLabel,
onLongPress = onLongPress, longPressLabel = longPressLabel)

/**
* Navigation row shared by all surfaces: a button for every other
* surface plus delete. The current surface's own button is omitted.
*/
private fun navRow(current: Surface): LinearLayout {
val row = LinearLayout(this).apply {
orientation = LinearLayout.HORIZONTAL
gravity = Gravity.CENTER
}
if (current!= Surface.LETTERS) row.addView(plainKey("ABC") { showSurface(Surface.LETTERS)})
if (current!= Surface.NUMPAD) row.addView(plainKey("123") { showSurface(Surface.NUMPAD)})
if (current!= Surface.SYMBOLS) row.addView(plainKey("記号") { showSurface(Surface.SYMBOLS)})
if (current!= Surface.KAOMOJI) row.addView(plainKey("顔") { showSurface(Surface.KAOMOJI)})
row.addView(plainKey("⌫", repeatable = true) { onDelete()})
return row
}

private fun categoryLabel(name: String): TextView {
return TextView(this).apply {
text = name
textSize = 13f
setTextColor(COLOR_SUBTEXT)
setPadding(dp(8), dp(6), 0, dp(2))
}
}

// ---- LETTERS surface --------------------------------------------------

private fun buildLettersKeyboard(): View {
val layout = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL}

// Top row carries digits on flick-up: q->1, w->2,..., p->0.
val topRow = "qwertyuiop"
val topDigits = "1234567890"
layout.addView(keyRow { i ->
val ch = topRow[i]
flickKey(
label = letterKeyLabel(ch, topDigits[i].toString()),
flickLabel = topDigits[i].toString(),
onTap = { onLetter(ch)},
onFlick = { onDigit(topDigits[i])},
onLongPress = longPressActionFor(ch),
longPressLabel = longPressMap[ch]
).also { letterKeyViews[ch] = it}
})
val midRow = "asdfghjkl"
layout.addView(keyRow(rowSize = midRow.length + 1) { i ->
if (i < midRow.length) {
val ch = midRow[i]
flickKey(label = letterKeyLabel(ch), flickLabel = null,
onTap = { onLetter(ch)},
onLongPress = longPressActionFor(ch),
longPressLabel = longPressMap[ch])
.also { letterKeyViews[ch] = it}
} else {
// POBox Touch 6.2: a long-vowel key closes the second
// row. In the romaji pattern the long vowel is '-'
// (the dictionary readings use it too: ka-do), and
// Roma2Kana renders it as ー. Its long press gives
// the half-width slash by default, as on Gboard's key
// of the same place; the key is not a letter, but its
// assignment lives in the same map under '-' and is
// customisable in the settings screen like the
// letters' (and shown on the key face the same way).
val choonLongPress = longPressMap['-']
flickKey(
label = if (choonLongPress != null)
keyLabelWithHint("ー", choonLongPress) else "ー",
flickLabel = null, onTap = { onLetter('-')},
onLongPress = longPressActionFor('-'),
longPressLabel = choonLongPress)
.also { letterKeyViews['-'] = it}
}
})
val bottomRow = "zxcvbnm"
layout.addView(keyRow(rowSize = bottomRow.length + 2) { i ->
when {
i == 0 ->
// POBox Touch 6.2: 英数カナ key, function-tinted. It
// cycles the composing text through its form variants
// (see onFormCycleKey). In English mode the same slot
// is the Shift key instead (tap: one-shot, double-tap
// or long-press: caps lock - see onShiftTap); the
// label and face follow the mode via updateShiftKey.
flickKey(label = "英数カナ", flickLabel = null,
onTap = { if (englishMode) onShiftTap() else onFormCycleKey()},
onLongPress = { if (englishMode) onShiftLock() },
function = true, fitLabel = true)
.also { shiftKeyView = it}
i <= bottomRow.length -> {
val ch = bottomRow[i - 1]
flickKey(label = letterKeyLabel(ch), flickLabel = null,
onTap = { onLetter(ch)},
onLongPress = longPressActionFor(ch),
longPressLabel = longPressMap[ch])
.also { letterKeyViews[ch] = it}
}
else ->
flickKey(label = "⌫", flickLabel = null, onTap = { onDelete()},
repeatable = true, function = true)
}
})

// Bottom row in POBox Touch 6.2 order, all function-tinted:
// mode / 123 / 、 / space / 。 / cursor-left /
// cursor-right / confirm-enter. There is no wide space key:
// the confirm key commits the composing kana as-is
// （無変換確定）, and the candidates slot of the original
// layout is a space key here in both modes (both keys are
// built; visibility follows the mode). The bottom-right key is
// state-dependent, as in Touch 6.2: 確定 while a composition
// is pending, 改行 (a plain tap) when idle - see
// updateEnterKey().
val bottom = LinearLayout(this).apply {
orientation = LinearLayout.HORIZONTAL
gravity = Gravity.CENTER
}
// Mode key (bottom-left): toggles Japanese <-> English
// (see cycleInputMode); the numeric pad is reached via the
// 123 key. The label shows the current mode.
bottom.addView(
plainKey(if (englishMode) "A" else "あ", function = true) { cycleInputMode()}
// plainKey returns View; the underlying key is a Button.
.also { modeKeyView = it as TextView}
)
// 123 key: tap switches to the numpad; a long press opens
// the symbol palette directly - symbols live behind this
// key's hold, not on the digit keys themselves.
bottom.addView(plainKey("123", function = true,
onLongPress = { showSurface(Surface.SYMBOLS)},
longPressLabel = "記号") { showSurface(Surface.NUMPAD)})
bottom.addView(
plainKey(if (englishMode) "," else "、", function = true) {
onPunctuationKey(if (englishMode) "," else "、")
}
.also { commaKeyView = it as TextView}
)
bottom.addView(
// Space key (Japanese mode): a plain space key in the
// 6.2 layout's candidate slot - tapping it types a
// half-width space (see onJapaneseSpaceKey for the
// commit semantics). The expanded candidate grid is
// opened by flicking down on the candidate strip, not
// from this key. In English mode this slot is hidden
// and the English space key below shows instead.
plainKey("空白", function = true, fitLabel = true) { onJapaneseSpaceKey()}
.also { jpSpaceKeyView = it}
)
bottom.addView(
plainKey("空白", function = true, fitLabel = true) { onSpaceOrCommit()}
.also { spaceKeyView = it}
)
bottom.addView(
plainKey(if (englishMode) "." else "。", function = true) {
onPunctuationKey(if (englishMode) "." else "。")
}
.also { periodKeyView = it as TextView}
)
bottom.addView(plainKey("◀", repeatable = true, function = true) { onCursorKey(left = true)})
bottom.addView(plainKey("▶", repeatable = true, function = true) { onCursorKey(left = false)})
bottom.addView(
flickKey(label = if (composing.isNotEmpty()) "確定" else "改行",
flickLabel = null,
onTap = { onConfirmOrEnterKey()}, function = true,
fitLabel = true)
.also { enterKeyView = it}
)
layout.addView(bottom)
updateModeRowKeys()
updateAssistKeys()
return layout
}

// ---- NUMPAD surface ---------------------------------------------------

private fun buildNumpadKeyboard(): View {
val layout = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL}

fun digitRow(keys: List<String>) {
val row = LinearLayout(this).apply {
orientation = LinearLayout.HORIZONTAL
gravity = Gravity.CENTER
}
keys.forEach { key ->
when {
key == "⌫" ->
row.addView(plainKey(key, repeatable = true, function = true) { onDelete()})
key == "." || key == "," ->
row.addView(plainKey(key, function = true) { onNumpadPunct(key)})
else ->
row.addView(plainKey(key) { onNumpadDigit(key[0])})
}
}
layout.addView(row)
}
// Telephone layout: 1-9 in three rows, then 0 flanked by the
// surface switches; "." and "," ride along for amounts/versions.
digitRow(listOf("1", "2", "3", "⌫"))
digitRow(listOf("4", "5", "6", ","))
digitRow(listOf("7", "8", "9", "."))
val last = LinearLayout(this).apply {
orientation = LinearLayout.HORIZONTAL
gravity = Gravity.CENTER
}
// Bottom row: mode / 0 / kaomoji / symbols. The mode key
// leads the row: its key (labelled with the current mode)
// returns from the pad to the Japanese letters.
last.addView(plainKey("数", function = true) { cycleInputMode()})
last.addView(plainKey("0") { onNumpadDigit('0')})
last.addView(plainKey("顔", function = true) { showSurface(Surface.KAOMOJI)})
// 記号 key: tap opens the symbol palette, long-press opens
// the kaomoji palette (the 顔 key above remains as well).
last.addView(plainKey("記号", function = true,
onLongPress = { showSurface(Surface.KAOMOJI)}) { showSurface(Surface.SYMBOLS)})
layout.addView(last)
return layout
}

// ---- SYMBOLS surface ----------------------------------------------------

private fun buildSymbolsKeyboard(): View {
val layout = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL}

// Category filter chips: すべて + each category name.
val chipsRow = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL}
val chipNames = listOf(SYMBOL_FILTER_ALL) + SYMBOL_CATEGORIES.map { it.first}
chipNames.forEach { name ->
chipsRow.addView(filterChip(name, symbolFilter == name) {
symbolFilter = name
refreshSymbolChips(chipsRow)
renderSymbols()
})
}
val chipsScroll = HorizontalScrollView(this).apply {
isHorizontalScrollBarEnabled = false
layoutParams = LinearLayout.LayoutParams(
LinearLayout.LayoutParams.MATCH_PARENT, dp(CHIP_ROW_HEIGHT_DP)
)
addView(chipsRow)
}
layout.addView(chipsScroll)

val grid = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL}
symbolGrid = grid
val scroll = ScrollView(this).apply {
layoutParams = LinearLayout.LayoutParams(
LinearLayout.LayoutParams.MATCH_PARENT, dp(PALETTE_HEIGHT_DP)
)
addView(grid)
}
layout.addView(scroll)
layout.addView(navRow(Surface.SYMBOLS))
renderSymbols()
return layout
}

private fun refreshSymbolChips(chipsRow: LinearLayout) {
// Rebuild the chip row so the selected filter is highlighted.
val parent = chipsRow.parent as? HorizontalScrollView?: return
val newRow = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL}
val chipNames = listOf(SYMBOL_FILTER_ALL) + SYMBOL_CATEGORIES.map { it.first}
chipNames.forEach { name ->
newRow.addView(filterChip(name, symbolFilter == name) {
symbolFilter = name
refreshSymbolChips(newRow)
renderSymbols()
})
}
parent.removeAllViews()
parent.addView(newRow)
}

private fun renderSymbols() {
val grid = symbolGrid?: return
grid.removeAllViews()
for ((name, symbols) in SYMBOL_CATEGORIES) {
if (symbolFilter!= SYMBOL_FILTER_ALL && symbolFilter!= name) continue
grid.addView(categoryLabel(name))
symbols.chunked(SYMBOL_COLUMNS).forEach { chunk ->
val row = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL}
chunk.forEach { sym ->
row.addView(plainKey(sym) { insertLiteral(sym)})
}
repeat(SYMBOL_COLUMNS - chunk.size) {
row.addView(View(this).apply {
layoutParams = LinearLayout.LayoutParams(0, dp(KEY_HEIGHT_DP), 1f)
.apply { setMargins(dp(2), dp(2), dp(2), dp(2))}
})
}
grid.addView(row)
}
}
}

/** A toggle-style chip used for palette category filters. */
private fun filterChip(label: String, selected: Boolean, onClick: () -> Unit): TextView {
return TextView(this).apply {
text = label
textSize = 14f
gravity = Gravity.CENTER
setPadding(dp(12), 0, dp(12), 0)
layoutParams = LinearLayout.LayoutParams(
LinearLayout.LayoutParams.WRAP_CONTENT,
LinearLayout.LayoutParams.MATCH_PARENT
).apply { setMargins(dp(3), dp(6), dp(3), dp(6))}
background = GradientDrawable().apply {
cornerRadius = dp(16).toFloat()
setColor(if (selected) COLOR_CHIP_SELECTED else COLOR_KEY_BG)
setStroke(dp(1), COLOR_KEY_STROKE)
}
setTextColor(COLOR_TEXT)
if (selected) typeface = Typeface.DEFAULT_BOLD
setOnClickListener { it.keyHaptic(); onClick()}
}
}

// ---- KAOMOJI surface ----------------------------------------------------

private fun buildKaomojiContainer(): LinearLayout {
val container = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL}

kaomojiChipsRow = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL}
val chipsScroll = HorizontalScrollView(this).apply {
isHorizontalScrollBarEnabled = false
layoutParams = LinearLayout.LayoutParams(
LinearLayout.LayoutParams.MATCH_PARENT, dp(CHIP_ROW_HEIGHT_DP)
)
addView(kaomojiChipsRow)
}
container.addView(chipsScroll)

kaomojiGrid = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL}
val scroll = ScrollView(this).apply {
layoutParams = LinearLayout.LayoutParams(
LinearLayout.LayoutParams.MATCH_PARENT, dp(PALETTE_HEIGHT_DP)
)
addView(kaomojiGrid)
}
// Horizontal flicks on the grid switch the category (left
// flick = next, right flick = previous, clamped at both ends;
// no wrap). The listener never consumes the event, so
// vertical scrolling and chip taps are unaffected.
val categoryFling = GestureDetector(
this@PoBoxImeService,
object: GestureDetector.SimpleOnGestureListener() {
override fun onFling(
e1: MotionEvent?, e2: MotionEvent, vx: Float, vy: Float
): Boolean {
if (kotlin.math.abs(vx) > 600f &&
kotlin.math.abs(vx) > kotlin.math.abs(vy) * 1.5f
) {
switchKaomojiCategory(if (vx < 0) 1 else -1)
}
return false
}
}
)
scroll.setOnTouchListener { _, ev ->
categoryFling.onTouchEvent(ev)
false
}
container.addView(scroll)
container.addView(navRow(Surface.KAOMOJI))
return container
}

private fun ensureKaomojiLoaded() {
if (kaomojiLoaded) return
kaomojiLoaded = true
kaomojiData = loadKaomoji()
if (kaomojiData.isNotEmpty() && kaomojiCategory.isEmpty()) {
kaomojiCategory = kaomojiData.first().first
}
renderKaomojiChips()
renderKaomojiGrid()
}

/**
* Parses assets/kaomoji.txt: lines starting with "##" are comments,
* "# <name>" starts a category, any other non-blank line is one
* kaomoji entry in the current category.
*/
private fun loadKaomoji(): List<Pair<String, List<String>>> {
val parsed = mutableListOf<Pair<String, MutableList<String>>>()
runCatching {
assets.open(KAOMOJI_ASSET).bufferedReader(Charsets.UTF_8).useLines { lines ->
for (raw in lines) {
val line = raw.trim()
when {
line.startsWith("##") -> Unit
line.startsWith("#") ->
parsed.add(line.removePrefix("#").trim() to mutableListOf())
line.isNotEmpty() -> parsed.lastOrNull()?.second?.add(line)
}
}
}
}
return parsed
.map { (name, items) -> name to items.toList()}
.filter { it.second.isNotEmpty()}
}

/** Moves the kaomoji category by [delta], clamped at both ends. */
private fun switchKaomojiCategory(delta: Int) {
if (kaomojiData.isEmpty()) return
val idx = kaomojiData.indexOfFirst { it.first == kaomojiCategory}
if (idx < 0) return
val next = (idx + delta).coerceIn(0, kaomojiData.size - 1)
if (next == idx) return
kaomojiCategory = kaomojiData[next].first
renderKaomojiChips()
renderKaomojiGrid()
}

private fun renderKaomojiChips() {
kaomojiChipsRow.removeAllViews()
kaomojiData.forEach { (name, _) ->
kaomojiChipsRow.addView(filterChip(name, kaomojiCategory == name) {
kaomojiCategory = name
renderKaomojiChips()
renderKaomojiGrid()
})
}
}

private fun renderKaomojiGrid() {
kaomojiGrid.removeAllViews()
val entries = kaomojiData.firstOrNull { it.first == kaomojiCategory}?.second
?: return
entries.chunked(KAOMOJI_COLUMNS).forEach { chunk ->
val row = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL}
chunk.forEach { entry ->
row.addView(kaomojiChip(entry))
}
repeat(KAOMOJI_COLUMNS - chunk.size) {
row.addView(View(this).apply {
layoutParams = LinearLayout.LayoutParams(0, dp(KAOMOJI_CHIP_HEIGHT_DP), 1f)
.apply { setMargins(dp(3), dp(3), dp(3), dp(3))}
})
}
kaomojiGrid.addView(row)
}
}

private fun kaomojiChip(entry: String): TextView {
return TextView(this).apply {
text = entry
textSize = 15f
gravity = Gravity.CENTER
setPadding(dp(6), 0, dp(6), 0)
layoutParams = LinearLayout.LayoutParams(0, dp(KAOMOJI_CHIP_HEIGHT_DP), 1f)
.apply { setMargins(dp(3), dp(3), dp(3), dp(3))}
background = GradientDrawable().apply {
cornerRadius = dp(8).toFloat()
setColor(COLOR_KEY_BG)
setStroke(dp(1), COLOR_KEY_STROKE)
}
setTextColor(COLOR_TEXT)
// Kaomoji commit literally, exactly as registered.
setOnClickListener { it.keyHaptic(); insertLiteral(entry)}
}
}

// ---- input handling -------------------------------------------------

private fun onLetter(ch: Char) {
// With the cursor parked inside the composition, the
// letter goes in at the cursor's mora boundary instead
// of being appended at the tail (which used to yank the
// cursor back to the end and made mid-composition
// insertion impossible). The split is captured before
// the state resets below; the apostrophe separator
// reaches this path too (onLetterLongPress forwards to
// onLetter), so it inserts at the cursor as well.
val split = if (englishMode) null else computeSplit() ?: frontSplit()
// Whether the head came from the insertion anchor (this
// letter continues one just inserted mid-composition) -
// read before the cursor state is reset below.
val anchored = split != null && anchoredSplit() != null
formOverride = null
formOverrideIndex = -1
cursorKanaOffset = null
// English-mode shift uppercases letters only (the '-'
// of the long-vowel key and the like pass through
// unchanged and do not consume a one-shot).
val shifted = englishMode && shiftState!= ShiftState.OFF &&
ch.isLetter()
if (englishMode) {
// English mode is direct input: no conversion and no
// prediction, so each letter is committed on the spot
// instead of being held as composing text. The old
// word-sized composing span made English typing feel
// like Japanese unconfirmed input - the text stayed
// uncommitted until space / enter / a mode switch.
currentInputConnection?.commitText(
(if (shifted) ch.uppercaseChar() else ch).toString(), 1)
if (shifted && shiftState == ShiftState.ONE_SHOT) {
shiftState = ShiftState.OFF
updateShiftKey()
}
updateAssistKeys()
return
}
if (split != null) {
var head = split.headPattern
var tail = composing.substring(head.length)
// A separator this path put in at the insertion point
// is re-decided below for the new letter.
if (tail.startsWith("'")) tail = tail.substring(1)
// A head that ends in a single n the user SEES as ん (a
// mora boundary, not an n just typed here) keeps it: a
// vowel / y / n inserted after it would re-read it
// (はん + yo -> はにょ).
if (!anchored && PoBoxEngine.isPendingN(head) &&
PoBoxEngine.roma2KanaFinal(head).endsWith('ん') &&
ch in "aiueoyn") {
head += "'"
}
val newHead = head + ch
// The romaji of head and tail must not fuse across the
// insertion point (kan + no -> かんお, a + kiu -> あきう).
// Where they would, an apostrophe - the separator
// Roma2Kana already honours - keeps them apart. At the
// very front (empty head) there is no left reading to
// protect: the letter simply prepends to the romaji
// stream and may fuse with the tail's first mora
// (h + ondo -> ほんど).
val sep = if (head.isEmpty()) "" else if (
PoBoxEngine.roma2KanaFinal(newHead + tail) !=
PoBoxEngine.roma2KanaFinal(newHead) +
PoBoxEngine.roma2KanaFinal(tail)) "'" else ""
composing.setLength(0)
composing.append(newHead)
composing.append(sep)
composing.append(tail)
// The cursor stays right after the inserted letter,
// pending consonant included, and the next letter
// continues from there (see InsertAnchor).
val headKana = PoBoxEngine.roma2Kana(newHead).length
cursorKanaOffset = headKana
insertAnchor = InsertAnchor(composing.toString(), newHead.length, headKana)
refreshCandidates()
return
}
composing.append(ch)
refreshCandidates()
}

/**
* Long-press on a letter key: inserts the character assigned
* to the key (settings screen; Gboard-style defaults). The
* general rule is the literal-insertion convention - a pending
* composition is finalised with its top candidate, then the
* character is committed as text (see insertLiteral). The one
* exception is the apostrophe: while a pattern is being
* composed it belongs IN the pattern - it is the n'/vowel
* separator (itiban'ue = 一番上） - so it is appended to the
* romaji buffer like a letter instead of committed as text.
* With nothing composing it inserts literally, as usual.
*/
private fun onLetterLongPress(ch: Char) {
val assigned = longPressMap[ch]?: return
if (assigned == "'" && composing.isNotEmpty()) {
onLetter('\'')
} else {
insertLiteral(assigned)
}
}

/** The long-press action for a letter key, or null when the
* key has no assignment (a hold then does nothing). */
private fun longPressActionFor(ch: Char): (() -> Unit)? =
if (longPressMap.containsKey(ch)) ({ onLetterLongPress(ch)}) else null

/**
* Face label for a letter key: the letter with its long-press
* assignment as a small sub-label (the digit hints' style).
* The top row already carries the flick digit there, so the
* assignment joins it on the same hint line.
*/
private fun letterKeyLabel(ch: Char, flickHint: String? = null,
upper: Boolean = false): CharSequence {
val assigned = longPressMap[ch]
val hint = when {
flickHint != null && assigned != null -> "$flickHint $assigned"
flickHint != null -> flickHint
else -> assigned
}
val glyph = if (upper) ch.uppercase() else ch.toString()
return if (hint == null) glyph
else keyLabelWithHint(glyph, hint)
}

/**
* Letter key faces follow the shift state in English mode:
* while one-shot shift is armed or caps is locked, the glyphs
* show uppercase (the Gboard behaviour); the flick digit
* hints and the long-press sub-labels stay as they are.
* Called from updateShiftKey, the single place every shift
* state change already passes through.
*/
private fun updateLetterKeyCase() {
val upper = englishMode && shiftState != ShiftState.OFF
for ((ch, view) in letterKeyViews) {
if (ch == '-') continue
val hint = "qwertyuiop".indexOf(ch).takeIf { it >= 0}
?.let { "1234567890"[it].toString()}
(view as? TextView)?.text = letterKeyLabel(ch, hint, upper)
}
}

/**
* Mode key: on the letters surface it toggles Japanese <->
* English; on the numeric pad it returns to the Japanese
* letters (the pad's key sits in the pad's old ABC slot and
* is labelled 数）. The pad itself is reached via the 123
* key. Symbols and kaomoji are reached from the pad's
* 記号/顔 keys as before. Pending compositions are finalised
* by the transitions themselves (toggleEnglishMode for the
* letters toggle, showSurface for the pad transitions).
*/
private fun cycleInputMode() {
when {
currentSurface == Surface.NUMPAD -> {
// Numeric -> Japanese letters.
if (englishMode) {
englishMode = false
getSharedPreferences(PREFS_NAME, MODE_PRIVATE).edit()
.putBoolean(PREF_ENGLISH_MODE, false).apply()
modeKeyView?.text = "あ"
updateModeRowKeys()
}
showSurface(Surface.LETTERS)
}
currentSurface == Surface.LETTERS && englishMode ->
// English -> Japanese. The pad is not part of the mode
// key's cycle anymore: it is reached via the 123 key.
toggleEnglishMode()
currentSurface == Surface.LETTERS ->
// Japanese -> English.
toggleEnglishMode()
else -> Unit // symbols/kaomoji have no mode key
}
}

/**
* Japanese <-> English QWERTY toggle. A pending composition is
* finalised first (top candidate in Japanese mode, the raw word
* in English mode). The mode persists across sessions.
*/
private fun toggleEnglishMode() {
if (composing.isNotEmpty()) {
// The switch finalises the whole composition.
clearSplitAndRefresh()
if (!englishMode &&!showingContextCandidates && candidates.isNotEmpty()) {
commitCandidate(0)
} else {
finalizeComposingRaw()
}
}
englishMode =!englishMode
// A mode switch always drops the shift state.
shiftState = ShiftState.OFF
getSharedPreferences(PREFS_NAME, MODE_PRIVATE).edit()
.putBoolean(PREF_ENGLISH_MODE, englishMode).apply()
modeKeyView?.text = if (englishMode) "A" else "あ"
updateModeRowKeys()
candidates = emptyList()
showingContextCandidates = false
showingPunctVariants = false
renderCandidates()
updateAssistKeys()
}

/** The bottom-row space slot swaps with the mode: the
* Japanese space key in Japanese mode, the English one
* in English mode. */
private fun updateModeRowKeys() {
jpSpaceKeyView?.visibility = if (englishMode) View.GONE else View.VISIBLE
spaceKeyView?.visibility = if (englishMode) View.VISIBLE else View.GONE
commaKeyView?.text = if (englishMode) "," else "、"
periodKeyView?.text = if (englishMode) "." else "。"
updateShiftKey()
}

/**
* Refreshes the third row's left key for the current mode:
* 英数カナ in Japanese mode (any shift state is cleared),
* the Shift key in English mode. The shift state reads off
* the key itself: the plain function face when off, the
* pressed-tone face and bold ⇪ when one-shot is armed,
* and a deeper face with an underlined ⇪ when locked.
*/
private fun updateShiftKey() {
val view = shiftKeyView?: return
updateLetterKeyCase()
if (!englishMode) {
shiftState = ShiftState.OFF
view.text = "英数カナ"
view.typeface = Typeface.DEFAULT
view.background = keyBackground(true)
return
}
view.text = if (shiftState == ShiftState.LOCKED) {
SpannableString("⇪").apply {
setSpan(UnderlineSpan(), 0, length,
Spanned.SPAN_EXCLUSIVE_EXCLUSIVE)
}
} else {
"⇪"
}
view.typeface = if (shiftState == ShiftState.OFF) {
Typeface.DEFAULT
} else {
Typeface.DEFAULT_BOLD
}
view.background = when (shiftState) {
ShiftState.OFF -> keyBackground(true)
ShiftState.ONE_SHOT -> shiftFace(COLOR_KEY_FUNC_PRESSED)
ShiftState.LOCKED -> shiftFace(COLOR_CHIP_SELECTED)
}
}

/** A key face with [fill] as its resting colour, for the
* shift key's state display (pressed/disabled as usual). */
private fun shiftFace(fill: Int): StateListDrawable {
fun face(c: Int) = GradientDrawable().apply {
cornerRadius = dp(6).toFloat()
setColor(c)
setStroke(dp(1), COLOR_KEY_STROKE)
}
return StateListDrawable().apply {
addState(intArrayOf(android.R.attr.state_pressed),
face(COLOR_KEY_PRESSED))
addState(intArrayOf(-android.R.attr.state_enabled),
face(COLOR_KEY_DISABLED))
addState(intArrayOf(), face(fill))
}
}

/**
* Shift key tap (English mode): arms one-shot shift; a
* second tap while armed locks caps when it lands within
* the double-tap window and cancels otherwise; a tap
* while locked releases. The one-shot is consumed by the
* next letter typed (see onLetter).
*/
private fun onShiftTap() {
val now = SystemClock.uptimeMillis()
shiftState = when (shiftState) {
ShiftState.LOCKED -> ShiftState.OFF
ShiftState.ONE_SHOT ->
if (now - lastShiftTapMs <= SHIFT_DOUBLE_TAP_MS) {
ShiftState.LOCKED
} else {
ShiftState.OFF
}
ShiftState.OFF -> ShiftState.ONE_SHOT
}
lastShiftTapMs = now
updateShiftKey()
}

/** Shift key long-press (English mode): toggles caps lock. */
private fun onShiftLock() {
shiftState = if (shiftState == ShiftState.LOCKED) {
ShiftState.OFF
} else {
ShiftState.LOCKED
}
updateShiftKey()
}

/** Cursor keys: move the text cursor in the editor. */
private fun onCursorKey(left: Boolean) {
dismissPunctVariants()
if (left && composing.isNotEmpty()) {
val offset = cursorKanaOffset
if (offset != null && offset <= 0) {
// The cursor is already at the composition's start.
// One more step left leaves the composing region into
// text that is already committed, and editors commit
// or break the composition when the selection exits
// it - the mirror image of the fix55 right-edge guard.
// Stop at the boundary.
return
}
}
if (!left && composing.isNotEmpty()) {
val offset = cursorKanaOffset
if (offset != null && offset >= displayComposing().length) {
// The cursor is already at the composition's end.
// One more step right leaves the composing region,
// and editors (WebView-based ones in particular)
// commit the composition when the selection exits
// it - so a long-press repeat would silently fix
// the text mid-composition. Stop at the boundary.
return
}
}
val code = if (left) KeyEvent.KEYCODE_DPAD_LEFT else KeyEvent.KEYCODE_DPAD_RIGHT
currentInputConnection?.sendKeyEvent(KeyEvent(KeyEvent.ACTION_DOWN, code))
currentInputConnection?.sendKeyEvent(KeyEvent(KeyEvent.ACTION_UP, code))
}

/**
* The bottom-right key's tap (Touch 6.2, state-dependent):
* with a composition pending it is the confirm key (the
* established onSpaceOrCommit behaviour - 無変換確定 for a
* Japanese letter composition, the word commit in English
* mode); with nothing composing it is the enter key and
* inserts a newline via sendEnterKey(). The key's label
* follows the same rule (see updateEnterKey). An earlier
* build hid the newline on this key's flick-up instead;
* that was an invented behaviour with no POBox lineage and
* is removed.
*/
private fun onConfirmOrEnterKey() {
dismissPunctVariants()
if (composing.isNotEmpty()) onSpaceOrCommit() else sendEnterKey()
}

/**
* Keeps the bottom-right key's label in step with the
* composition: 確定 while composing, 改行 when idle (both
* modes). Called from renderCandidates() and
* clearComposing(), which together cover every composition
* change point (typing, deletion, commits, mode switches,
* input finish).
*/
private fun updateEnterKey() {
enterKeyView?.text = if (composing.isNotEmpty()) "確定" else "改行"
}

private fun dumpEditorInfo(where: String, info: EditorInfo?) {
if (info == null) {
Log.d(TAG_ENTER, "$where info=null")
return
}
val opt = info.imeOptions
Log.d(
TAG_ENTER,
"$where pkg=${info.packageName}" +
" fieldId=${info.fieldId}" +
" inputType=0x${Integer.toHexString(info.inputType)}" +
" multiLine=${info.inputType and InputType.TYPE_TEXT_FLAG_MULTI_LINE != 0}" +
" imeOptions=0x${Integer.toHexString(opt)}" +
" action=${opt and EditorInfo.IME_MASK_ACTION}" +
" noEnterAction=${opt and EditorInfo.IME_FLAG_NO_ENTER_ACTION != 0}" +
" actionId=${info.actionId}" +
" actionLabel=${info.actionLabel}" +
" hint=${info.hintText}"
)
}

/**
* Enter delivery. When the editor declares an action
* (send / go / search / next / done...) and does not set
* IME_FLAG_NO_ENTER_ACTION, perform that action - even
* for a multi-line field: the app asked for it
* (a search box submits, a chat box sends). Otherwise the
* newline is inserted as text, Gboard-style. A
* KEYCODE_ENTER key-event pair was tried in between
* (cddff4c), but some editors (React Native / WebView
* based fields, e.g. the Muse app and X) turn a key-event
* Enter into a space instead of a newline, while the same
* fields accept a committed "\n" - verified on-device
* against Gboard in the same fields. (The original LINE
* failure that motivated the key events was in hindsight
* the 24dp flick threshold: the newline flick never fired
* at all. The threshold is 12dp now.)
* fix80: the fallback now splits by line count. A
* single-line field that declares no action swallows a
* committed "\n" (it has nowhere to put a newline), so
* the tap read as a no-op - a Google search box was the
* reported case. Such fields listen for a real Enter key
* event, so single-line fields get the KEYCODE_ENTER
* pair. Multi-line fields keep the committed "\n", for
* the WebView reason above.
* fix81: the multi-line exclusion in the action branch
* is removed. fix80 still failed on-device for the
* Google search box; the suspected shape (per Fable's
* analysis, unverified until logcat confirms it) is a
* field declared multi-line WITH a search action -
* Chrome's google.com search box is a <textarea> - which
* fell through to the committed "\n" and swallowed it.
* The order is now Gboard's: declared action first (any
* line count), then a key-event Enter for single-line
* fields via sendDownUpKeyEvents (not a hand-built
* KeyEvent pair), then the committed "\n" for multi-line
* fields. finishComposingText() runs first so no
* composing region survives into the action, and
* dumpEditorInfo() logs the EditorInfo at onStartInput
* and in sendEnterKey (tag PoBoxEnter) so a field that
* still misbehaves identifies itself in logcat.
*/
private fun sendEnterKey() {
val ic = currentInputConnection ?: return
val info = currentInputEditorInfo
dumpEditorInfo("sendEnterKey", info)

// アプリ側に変換中の範囲が残っていたら先に解除する
ic.finishComposingText()

val options = info?.imeOptions ?: 0
val action = options and EditorInfo.IME_MASK_ACTION
val noEnterAction = (options and EditorInfo.IME_FLAG_NO_ENTER_ACTION) != 0
val multiLine = info != null &&
(info.inputType and InputType.TYPE_TEXT_FLAG_MULTI_LINE) != 0
val hasAction = action != EditorInfo.IME_ACTION_NONE &&
action != EditorInfo.IME_ACTION_UNSPECIFIED

// 1) アクション宣言あり かつ NO_ENTER_ACTION なし → 複数行でもアクション実行
if (info != null && !noEnterAction && hasAction) {
val ok = ic.performEditorAction(action)
Log.d(TAG_ENTER, "performEditorAction($action) -> $ok")
return
}

// 2) 1行の欄 → Enter キーイベント
if (!multiLine) {
Log.d(TAG_ENTER, "sendDownUpKeyEvents(ENTER)")
sendDownUpKeyEvents(KeyEvent.KEYCODE_ENTER)
return
}

// 3) 複数行の欄 → 改行文字（経緯2の欄はここに来る）
Log.d(TAG_ENTER, "commitText(\\n)")
ic.commitText("\n", 1)
}

/**
* 英数カナ key (POBox Touch 6.2, third row left): cycles the
* composing text through its form variants - hiragana ->
* full-width katakana -> half-width katakana -> full-width
* ASCII -> romaji - changing only the displayed form; the
* conversion candidates stay on the strip, and the confirm
* key commits the form on display. Typing or deleting
* returns to the kana form. No-op in English mode and with
* no composition in progress.
*/
private fun onFormCycleKey() {
if (englishMode || composing.isEmpty()) return
val variants = formVariants(composing.toString())
formOverrideIndex =
if (formOverride == null) 1 % variants.size
else (formOverrideIndex + 1) % variants.size
formOverride = variants[formOverrideIndex]
readingLabel.text = formOverride
currentInputConnection?.setComposingText(formOverride, 1)
}

/**
* English mode display update: the letters themselves are the
* composing text - no kana conversion, no Japanese candidates.
* English letters no longer compose (onLetter commits them
* directly); this remains for the paths that can still hold
* an English-mode composition (numpad digits) and for
* display refreshes.
*/
private fun refreshEnglishComposing() {
showingContextCandidates = false
candidates = emptyList()
renderCandidates()
updateAssistKeys()
readingLabel.text = composing.toString()
currentInputConnection?.setComposingText(composing.toString(), 1)
}

private fun onDigit(digit: Char) {
insertLiteral(digit.toString())
}

/**
* Numpad digits compose like letters: the strip searches the
* engine (prefix mode), so a postal code being typed offers
* address candidates; tapping one replaces the digits.
*/
private fun onNumpadDigit(digit: Char) {
composing.append(digit)
refreshCandidates()
}

/**
* Numpad punctuation finalises the pending digits as digits
* (not as the top candidate, which may be an address).
*/
private fun onNumpadPunct(text: String) {
finalizeComposingRaw()
currentInputConnection?.commitText(text, 1)
PoBoxEngine.setContext(text)
}

/** Dismisses the punctuation variants on display, if
* any: they only make sense while the mark they belong
* to is the character right before the cursor, so any
* action that inserts, deletes or moves away ends
* them. */
private fun dismissPunctVariants() {
if (!showingPunctVariants) return
showingPunctVariants = false
candidates = emptyList()
renderCandidates()
updateAssistKeys()
}

/**
* The dedicated punctuation keys (、/。): the mark is
* inserted like any literal, then its variants are
* offered in the candidate strip (the Gboard
* behaviour) - tapping one replaces the mark just
* inserted. The variants stay until the next key.
*/
private fun onPunctuationKey(text: String) {
insertLiteral(text)
showPunctVariants(text)
}

private fun showPunctVariants(mark: String) {
val variants = PUNCT_VARIANTS[mark]?: return
candidates = variants.map { DisplayCandidate(it, punctVariant = true) }
showingPunctVariants = true
renderCandidates()
updateAssistKeys()
}

private fun finalizeComposingRaw() {
if (composing.isEmpty()) return
currentInputConnection?.commitText(composing.toString(), 1)
clearComposing()
}

/**
* Raw-kana commit: the composing kana is committed exactly as
* displayed, with no conversion （無変換確定）. Conversion
* happens only by tapping a candidate chip - the POBox way.
* The kana becomes the engine context, so tsunagari next-word
* candidates follow just like after a candidate commit; no
* learning is registered, because nothing was selected.
*/
private fun commitComposingKana() {
if (composing.isEmpty()) return
val split = activeSplit
if (split == null) {
// Committing settles the composition: without a form
// override the final conversion is committed, so a
// pending trailing "n" lands as ん, not as a romaji
// letter. An override already holds a final form.
val kana = formOverride?: PoBoxEngine.roma2KanaFinal(composing.toString())
currentInputConnection?.commitText(kana, 1)
PoBoxEngine.setContext(kana)
clearComposing()
showContextCandidates()
return
}
// Cursor inside the composition: commit only the kana
// before the cursor (in the displayed form, so a form
// override applies to the head) and keep composing the
// rest - the same shrink-commit-recompose sequence as
// a partial candidate commit, minus the learning.
val headText = displayComposing().substring(0, split.headKanaLength)
val ic = currentInputConnection
ic?.beginBatchEdit()
ic?.setComposingText(headText, 1)
ic?.commitText(headText, 1)
ic?.endBatchEdit()
PoBoxEngine.setContext(headText)
composing.delete(0, split.headPattern.length)
formOverride = null
formOverrideIndex = -1
cursorKanaOffset = null
activeSplit = null
refreshCandidates()
}

/**
* Inserts literal text (digit, symbol, kaomoji). If a composition
* is in progress it is finalised first - the POBox way: the top
* candidate wins; with no candidates the raw reading is committed.
*/
private fun insertLiteral(text: String) {
dismissPunctVariants()
if (composing.isNotEmpty()) {
// The literal follows the composition as typed: the
// composition is committed in its displayed (kana)
// form, never converted. Committing the top candidate
// here let a digit flick or a long-press symbol
// silently convert the text - and for short readings
// the top candidate is a dictionary kanji (to -> 斗）,
// so typing 1, to, 2 came out as 1斗2. A cursor split
// is dropped first: the whole composition is what
// gets committed, in kana.
clearSplitAndRefresh()
currentInputConnection?.commitText(displayComposing(), 1)
clearComposing()
}
currentInputConnection?.commitText(text, 1)
PoBoxEngine.setContext(text)
}

/**
* Backspace with the text cursor inside the composition:
* removes the mora before the cursor (a cursor sitting
* inside a mora removes that mora) and leaves the cursor
* at the deletion point. Returns false when the cursor
* is not tracked inside the composition - the caller
* then deletes the pattern tail as before. The
* granularity here is the mora, not the romaji
* character: the framework reports the cursor in kana
* offsets, so a position inside the composition has no
* romaji address. (The tail path keeps its established
* romaji-character granularity.) A form override
* disables the path for one press: its offsets are
* measured against the overridden display, and the
* tail path's press reverts the display and re-syncs
* them.
*/
private fun deleteAtCursor(): Boolean {
if (englishMode || formOverride!= null) return false
val offset = cursorKanaOffset?: return false
val pattern = composing.toString()
if (pattern.none { it.isLetter()}) return false
val kana = PoBoxEngine.roma2Kana(pattern)
if (offset <= 0 || offset >= kana.length) return false
val bounds = moraBoundaries(pattern, kana)
// The unit before the cursor - or, with the cursor inside
// a unit (between the two kana of きゃ), that unit - is
// removed (fix69). Units are the spans between boundaries;
// zero-width separators belong to neither side. The two
// remaining sides are re-joined so they cannot fuse, and
// separators that stopped mattering are cleaned up.
val start = bounds.last { it.second < offset }
val end = bounds.firstOrNull { it.second == offset } ?: bounds.first { it.second > offset }
val newPattern = dropRedundantSeparators(joinRomaji(
pattern.substring(0, start.first),
pattern.substring(end.first).trimStart('\'')
))
val newOffset = start.second
composing.setLength(0)
composing.append(newPattern)
insertAnchor = null
cursorKanaOffset = newOffset
refreshCandidates()
if (newOffset == 0 && newPattern.isNotEmpty() &&
composingStartAbs >= 0) {
// No split exists at offset 0, so applyComposingText
// did not place the cursor; put it back at the
// composition start explicitly.
currentInputConnection?.setSelection(
composingStartAbs, composingStartAbs)
}
return true
}

/**
* Deletes one displayed unit from the pattern tail: the
* last mora when the tail is converted kana (kaka -> ka,
* konn -> ko - one press, one kana, never leaving a bare
* consonant behind), or the last raw character when the
* tail is still unconverted romaji (kak -> ka) or not
* letters at all (digits and symbols delete one character,
* as before).
*/
private fun deleteTailUnit() {
val pattern = composing.toString()
if (pattern.any { it.isLetter()}) {
val kana = PoBoxEngine.roma2Kana(pattern)
val bounds = moraBoundaries(pattern, kana)
// The last boundary before the final kana starts the
// last displayed unit - a whole mora, a ん, or a raw
// letter (fix69). Separators have no width: a boundary
// sitting at the same kana offset as the end is skipped.
val start = bounds.lastOrNull { it.second < kana.length }
if (start != null && kana.isNotEmpty()) {
composing.deleteRange(start.first, pattern.length)
return
}
}
composing.deleteCharAt(composing.length - 1)
}

private fun onDelete() {
if (composing.isNotEmpty()) {
// Cursor inside the composition: delete there,
// not at the pattern tail.
if (deleteAtCursor()) return
formOverride = null
formOverrideIndex = -1
// Deleting works on the pattern tail; a cursor
// split does not survive it.
cursorKanaOffset = null
deleteTailUnit()
when {
englishMode && composing.isNotEmpty() -> refreshEnglishComposing()
englishMode -> clearComposing()
else -> refreshCandidates()
}
} else {
// Deleting already-committed text invalidates the context
// candidates on display (and the context itself).
dismissPunctVariants()
if (showingContextCandidates) {
candidates = emptyList()
showingContextCandidates = false
renderCandidates()
updateAssistKeys()
PoBoxEngine.clearContext()
}
currentInputConnection?.deleteSurroundingText(1, 0)
}
}

private fun onSpaceOrCommit() {
dismissPunctVariants()
when {
englishMode -> {
// English mode keeps its established behaviour: commit the
// current word (its top candidate is the word itself), or
// insert a space when nothing is composing.
if (!showingContextCandidates && candidates.isNotEmpty()) {
commitCandidate(0)
} else if (composing.isNotEmpty()) {
currentInputConnection?.commitText(composing.toString(), 1)
clearComposing()
} else {
currentInputConnection?.commitText(" ", 1)
}
}
// Japanese mode with a letter composition: the confirm key
// commits the composing kana as-is （無変換確定）. Conversion
// is by candidate chip only.
composing.isNotEmpty() && composing.any { it.isLetter()} ->
commitComposingKana()
// Any other pending composition (e.g. digits): established
// behaviour - top candidate if there is one, else raw.
composing.isNotEmpty() -> {
if (!showingContextCandidates && candidates.isNotEmpty()) {
commitCandidate(0)
} else {
currentInputConnection?.commitText(composing.toString(), 1)
clearComposing()
}
}
else -> currentInputConnection?.commitText(" ", 1)
}
}

/**
* The Japanese-mode space key: a half-width space. A
* pending letter composition is finalised as kana first
* （無変換確定 - a cursor split is dropped so the whole
* composition finalises, like a literal insert), then
* the space follows. Any other pending composition
* finalises the established way (top candidate, else
* raw).
*/
private fun onJapaneseSpaceKey() {
when {
composing.isNotEmpty() && composing.any { it.isLetter()} -> {
if (activeSplit != null) clearSplitAndRefresh()
commitComposingKana()
}
composing.isNotEmpty() -> {
if (!showingContextCandidates && candidates.isNotEmpty()) {
commitCandidate(0)
} else {
currentInputConnection?.commitText(composing.toString(), 1)
clearComposing()
}
}
}
currentInputConnection?.commitText(" ", 1)
}

private fun commitCandidate(index: Int) {
val dc = candidates.getOrNull(index)?: return
if (dc.punctVariant) {
// A variant of the punctuation mark just inserted:
// replace that mark with the chosen one. Nothing is
// learned; the chosen mark becomes the context.
currentInputConnection?.deleteSurroundingText(1, 0)
currentInputConnection?.commitText(dc.word, 1)
PoBoxEngine.setContext(dc.word)
showingPunctVariants = false
candidates = emptyList()
renderCandidates()
updateAssistKeys()
return
}
// How much of the romaji pattern this candidate consumes:
// a conversion candidate says so itself, as a character
// count of the raw composition (a first-segment candidate
// consumes a prefix of it); a candidate learned by
// word+reading consumes that reading; anything else
// consumes the whole searched pattern - which, with a
// cursor split active, is only the head pattern before the
// cursor.
val fullPattern = composing.toString()
val consumed = when {
dc.consumedRaw != null ->
fullPattern.take(dc.consumedRaw.coerceIn(0, fullPattern.length))
else -> dc.learnPattern?: effectivePattern()
}
val rest = if (fullPattern.startsWith(consumed)) {
fullPattern.substring(consumed.length)
} else {
// Defensive: a candidate that does not consume a
// prefix of the pattern falls back to the whole-
// composition commit below.
""
}
if (rest.isEmpty() || consumed.isEmpty()) {
// The whole composition is consumed: the established
// flow - commit over the composing region, learn,
// and offer the tsunagari next-word candidates.
currentInputConnection?.commitText(dc.word, 1)
learnSelection(dc)
clearComposing()
showContextCandidates()
return
}
// Partial consumption (a first-segment candidate, or any
// candidate tapped with the cursor inside the
// composition): shrink the composing region to the
// consumed part, commit the word over it, and keep
// composing the rest. The editor calls are batched so
// the intermediate state (tail briefly missing) is
// never presented.
val ic = currentInputConnection
ic?.beginBatchEdit()
ic?.setComposingText(PoBoxEngine.roma2Kana(consumed), 1)
ic?.commitText(dc.word, 1)
ic?.endBatchEdit()
learnSelection(dc)
composing.delete(0, consumed.length)
formOverride = null
formOverrideIndex = -1
cursorKanaOffset = null
activeSplit = null
refreshCandidates()
}

/**
* The learning side of choosing [dc]: select() registers
* the word in the learning dictionary (front of the
* dictionary -> front of the candidates next time). It
* must be called while the engine's current candidate
* list is still the one on display, i.e. before the next
* search. Conversion candidates are learned segment by
* segment through convertSelect() (which also moves the
* next-word context to their last segment) - likewise
* before the next convert(). Candidates carrying a
* learnPattern register by word+reading instead; form
* variants are committed without learning.
*/
private fun learnSelection(dc: DisplayCandidate) {
if (privateInput) {
// Nothing typed here is learned or remembered, not
// even as the next-word context (see privateInput).
PoBoxEngine.clearContext()
return
}
if (learningPaused) {
// Paused from the strip toggle: record nothing, but
// still advance the context so next-word candidates
// keep working from what was learned earlier.
PoBoxEngine.setContext(dc.word)
return
}
when {
dc.nextIndex != null -> PoBoxEngine.nextSelect(dc.nextIndex)
dc.engineIndex!= null -> PoBoxEngine.select(dc.engineIndex)
dc.convIndex != null ->
PoBoxEngine.convertSelect(dc.convIndex, dc.convReadings)
dc.learnPattern!= null -> {
PoBoxEngine.register(dc.word, dc.learnPattern)
PoBoxEngine.setContext(dc.word)
}
else -> PoBoxEngine.setContext(dc.word)
}
}

/**
* Long-press on a candidate: forget that word's learning -
* the plain entry and every context variant under its
* reading - so learning stops boosting it. The bundled
* dictionary is untouched: the word can still appear, just
* without the learned priority. Only candidates carrying a
* reading can be forgotten this way. Returns true when
* something was actually removed.
*/
private fun deleteCandidateLearning(index: Int): Boolean {
if (composing.isEmpty()) return false
val dc = candidates.getOrNull(index)?: return false
val reading = dc.pattern?: dc.learnPattern?: return false
val removed = PoBoxEngine.deleteLearnedPair(dc.word, reading)
if (removed <= 0) return false
PoBoxEngine.saveLearning()
refreshCandidates()
return true
}

/**
* Post-commit next-word candidates for the context the JNI
* layer now holds (the committed word): see
* PoBoxEngine.nextWords. This used to be an empty-pattern
* engine search, which returned the learned pairs followed
* by the head of the dictionary - so the strip showed the
* same unrelated words after every commit. The list now
* holds only words that follow from what was committed, and
* is empty (the strip stays clear) when there are none.
* Their indices refer to the nextWords() result and stay
* valid for nextSelect() until the next commit.
*/
private fun showContextCandidates() {
// Timed like refreshCandidates (see PerfStats); recorded
// as a "context" update.
val perfT0 = System.nanoTime()
val res = if (privateInput) emptyList() else PoBoxEngine.nextWords()
val perfSearchMs = (System.nanoTime() - perfT0) / 1_000_000.0
candidates = res.mapIndexed { i, w ->
DisplayCandidate(w, nextIndex = i)
}
showingContextCandidates = true
renderCandidates()
updateAssistKeys()
PerfStats.recordContext(
(System.nanoTime() - perfT0) / 1_000_000.0, perfSearchMs
)
}

// ---- candidate / composing state ------------------------------------

private fun toggleDirectMode() {
directMode =!directMode
getSharedPreferences(PREFS_NAME, MODE_PRIVATE).edit()
.putBoolean(PREF_DIRECT_MODE, directMode).apply()
updateModeToggle()
if (composing.isNotEmpty() &&!englishMode) refreshCandidates()
}

private fun updateModeToggle() {
if (::modeToggle.isInitialized) {
modeToggle.text = if (directMode) "直変" else "予測"
}
}

private fun toggleLearningPaused() {
learningPaused =!learningPaused
getSharedPreferences(PREFS_NAME, MODE_PRIVATE).edit()
.putBoolean(PREF_LEARNING_PAUSED, learningPaused).apply()
updateLearnToggle()
}

private fun updateLearnToggle() {
if (::learnToggle.isInitialized) {
learnToggle.text = if (learningPaused) "学習オフ" else "学習オン"
}
}

private fun cycleAssistMode() {
// Dynamic is opt-in: while its settings toggle is off it
// is skipped, so the cycle is 通常/ワイド/ハイライト only.
val values = AssistMode.values().filter {
dynamicEnabled || it!= AssistMode.DYNAMIC
}
val current = values.indexOf(assistMode)
assistMode = values[(current + 1) % values.size]
getSharedPreferences(PREFS_NAME, MODE_PRIVATE).edit()
.putInt(PREF_ASSIST_MODE, assistMode.ordinal).apply()
updateAssistToggle()
updateAssistKeys()
}

private fun updateAssistToggle() {
if (::assistToggle.isInitialized) {
assistToggle.text = assistMode.label
}
}

/**
* Next characters that can follow the current pattern, derived
* from the readings of the current engine candidates: a
* character c is possible when some candidate's reading starts
* with (pattern + c). Null means "unknown - treat all as
* possible" (no candidates, or only fuzzy/fallback candidates
* whose readings do not extend the pattern).
*/
private fun possibleNextChars(): Set<Char>? {
// Candidate patterns are dictionary readings (canonical
// form), so the typed prefix is canonicalised before the
// startsWith comparison, as in refreshCandidates.
val typedPrefix = PoBoxEngine.normalizePattern(effectivePattern())
// ... in the engine's spelling when the candidates on
// display were searched for exactly this input ("si" was
// searched as "shi": no reading starts with "si").
val prefix = if (typedPrefix == candidatesTyped &&
candidatesCanon.isNotEmpty()) candidatesCanon else typedPrefix
// No pattern, no constraint: with an empty composing the
// strip may be showing context candidates, but those
// predict the next word, not the next keystroke - letting
// their first letters dim the keyboard leaves a stale
// "prediction" behind after commits and deletes.
if (prefix.isEmpty()) return null
val next = mutableSetOf<Char>()
for (dc in candidates) {
val p = dc.pattern?: continue
if (p.length > prefix.length && p.startsWith(prefix)) {
next.add(p[prefix.length])
}
}
// The comparison above is in the engine's spelling, which
// is not what a kunrei-style typist presses next: after "s"
// the readings continue with "h" (shi, sha), yet the keys
// that lead there are i and y; after "t" the key u leads to
// "tsu". Without this, those keys were dimmed or hidden.
// The engine judges every letter key by where it leads.
if (candidatesSearched && typedPrefix == candidatesTyped) {
val mask = PoBoxEngine.nextKeys(typedPrefix)
if (mask and PoBoxEngine.NEXT_KEYS_EVIDENCE != 0) {
for (i in 0 until 26) {
if (mask and (1 shl i) != 0) next.add('a' + i)
}
}
}
return if (next.isEmpty()) null else next
}

/**
* Applies the assist-keyboard mode to the QWERTY letter keys:
* WIDE enlarges the vowels and hides Q (useless for romaji);
* HIGHLIGHT greys out keys that cannot come next; DYNAMIC
* additionally hides impossible keys and widens likely vowels.
*/
private fun updateAssistKeys() {
if (letterKeyViews.isEmpty()) return
val possible = possibleNextChars()
// Assist keyboards are a Japanese-mode feature; English mode
// always uses the plain layout.
val mode = if (englishMode) AssistMode.NORMAL else assistMode
for ((ch, view) in letterKeyViews) {
var weight = 1f
var visibility = View.VISIBLE
var enabled = true
var alpha = 1f
when (mode) {
AssistMode.WIDE -> {
if (ch == 'q') visibility = View.GONE
if (ch in "aiueo") weight = 1.7f
}
AssistMode.HIGHLIGHT -> {
if (possible!= null && ch !in possible) {
enabled = false
alpha = 0.35f
}
}
AssistMode.DYNAMIC -> {
if (possible!= null && ch !in possible) {
visibility = View.GONE
} else if (ch in "aiueo") {
weight = 2.0f
}
}
AssistMode.NORMAL -> Unit
}
view.visibility = visibility
view.isEnabled = enabled
view.alpha = alpha
val lp = view.layoutParams as LinearLayout.LayoutParams
if (lp.weight!= weight) {
lp.weight = weight
view.layoutParams = lp
}
}
}

/** The composing text as shown: romaji converted to kana
* progressively, or the form chosen with the 英数カナ key. */
private fun displayComposing(): String {
formOverride?.let { return it }
val display = PoBoxEngine.roma2Kana(composing.toString())
// An n just inserted in the middle is undecided, exactly
// like one typed at the end: it shows as n until the next
// keystroke settles it (fix69). The kana offset is the
// same either way (n and ん are one character each).
val a = anchoredSplit() ?: return display
val i = a.headKanaLength - 1
if (PoBoxEngine.isPendingN(a.headPattern) && i in display.indices &&
display[i] == 'ん' &&
PoBoxEngine.roma2KanaFinal(a.headPattern).endsWith('ん')) {
return display.substring(0, i) + "n" + display.substring(i + 1)
}
return display
}

/** [a] + [b] as one pattern, with a separator between them
* where the romaji would otherwise read across the junction
* (ka|n + o, ta|k + wa, ...) - each side keeps the kana it
* had (fix69). */
private fun joinRomaji(a: String, b: String): String {
if (a.isEmpty() || b.isEmpty()) return a + b
val fused = PoBoxEngine.roma2KanaFinal(a + b)
val apart = PoBoxEngine.roma2KanaFinal(a) +
PoBoxEngine.roma2KanaFinal(b)
return if (fused != apart) "$a'$b" else a + b
}

/** Drops separators that no longer change the conversion
* (left over after a mid-composition deletion). A separator
* at the very end is kept: it is the user's n' before a
* vowel still to come. */
private fun dropRedundantSeparators(pattern: String): String {
var s = pattern
var i = s.indexOf('\'')
while (i >= 0 && i < s.length - 1) {
val t = s.removeRange(i, i + 1)
if (PoBoxEngine.roma2KanaFinal(t) == PoBoxEngine.roma2KanaFinal(s)) {
s = t
i = s.indexOf('\'', i)
} else {
i = s.indexOf('\'', i + 1)
}
}
return s
}

/** The pattern the candidate search runs on: the head
* pattern before the cursor while a cursor split is
* active, the whole pattern otherwise. */
private fun effectivePattern(): String =
activeSplit?.headPattern?: composing.toString()

/**
* Mora boundaries of [pattern] as (romaji length, kana
* length) pairs in increasing order. A position is a
* boundary when the two sides convert independently to
* the whole (fix69): the final conversion of the prefix
* plus the final conversion of the rest equals the final
* conversion of the pattern. This makes every displayed
* unit a unit here too - a whole mora, a ん before a
* consonant, and a raw letter still waiting for its vowel
* (the k of か k き). Not a boundary: inside a digraph
* (ky|a), inside nn + vowel (kun|n|iku), or between an n
* and the vowel it reads with (ka|n|ai). The old rule
* (no romaji left in the prefix conversion) fused a raw
* letter with the kana after it, so one backspace removed
* both. Always contains (0, 0) and the full-length pair.
*/
private fun moraBoundaries(
pattern: String, kana: String
): List<Pair<Int, Int>> {
val bounds = mutableListOf(0 to 0)
val whole = PoBoxEngine.roma2KanaFinal(pattern)
for (len in 1 until pattern.length) {
val converted = PoBoxEngine.roma2KanaFinal(pattern.substring(0, len))
val rest = PoBoxEngine.roma2KanaFinal(pattern.substring(len))
if (converted + rest != whole) continue
bounds.add(len to converted.length)
}
bounds.add(pattern.length to kana.length)
return bounds
}

/**
* The cursor split of the current composition, derived
* from the cursor offset last reported by
* onUpdateSelection. Null - whole-pattern behaviour - when
* the cursor is untracked, at the end of the composition,
* or when the displayed form's length differs from the
* plain hiragana form (half-width and ASCII form overrides
* have no kana-offset correspondence). A cursor inside a
* mora (e.g. between the two kana of a digraph like きゃ)
* rounds down to the previous mora boundary, so the head
* always ends at a syllable boundary: the split can
* neither crash nor half-convert a syllable.
*/
private fun computeSplit(): CursorSplit? {
val offset = cursorKanaOffset?: return null
if (englishMode || composing.isEmpty()) return null
val pattern = composing.toString()
if (pattern.none { it.isLetter()}) return null
val hiragana = PoBoxEngine.roma2Kana(pattern)
if (displayComposing().length!= hiragana.length) return null
if (offset >= hiragana.length) return null
anchoredSplit()?.let { return it }
// The last boundary at or before the cursor (boundaries
// are the points where head and tail convert
// independently - see moraBoundaries).
val boundary = moraBoundaries(pattern, hiragana)
.lastOrNull { it.second <= offset } ?: return null
if (boundary.first == 0 || boundary.first == pattern.length) {
return null
}
return CursorSplit(
pattern.substring(0, boundary.first), boundary.second
)
}

/** The split for a letter typed with the cursor parked at
* the very front of the composition: an empty head.
* computeSplit() returns null there - at rest, the whole
* pattern's candidates are the right display - but a typed
* letter must still go in at the cursor instead of being
* appended at the tail (fix76). Same guards as
* computeSplit(): the cursor is tracked at offset 0 and the
* displayed form is the plain hiragana form. */
private fun frontSplit(): CursorSplit? {
if (cursorKanaOffset != 0 || composing.isEmpty()) return null
val pattern = composing.toString()
if (pattern.none { it.isLetter() }) return null
if (displayComposing().length !=
PoBoxEngine.roma2Kana(pattern).length) return null
return CursorSplit("", 0)
}

/**
* Applies the composing text to the editor. With a cursor
* split active, the cursor is placed back at the split
* point afterwards, so refreshing the candidates does not
* yank it to the end of the composition. (setSelection
* positions are absolute in the editor text; the
* composing region start is tracked from
* onUpdateSelection. The pair of calls is batched so the
* editor does not report the intermediate end-of-text
* position back to us.)
*/
private fun applyComposingText(display: String) {
val ic = currentInputConnection?: return
ic.beginBatchEdit()
ic.setComposingText(display, 1)
val split = activeSplit
if (split!= null && composingStartAbs >= 0) {
val pos = composingStartAbs + split.headKanaLength
ic.setSelection(pos, pos)
}
ic.endBatchEdit()
}

/**
* Drops the cursor split and rebuilds the candidates for
* the whole pattern. Used by the paths that finalise the
* composition as a whole (literal insertion, enter, mode
* and surface switches): their top candidate must be the
* whole pattern's, not the head's.
*/
private fun clearSplitAndRefresh() {
if (activeSplit == null) return
cursorKanaOffset = null
activeSplit = null
refreshCandidates()
}

private fun refreshCandidates(applyToEditor: Boolean = true) {
dismissPunctVariants()
// Instrumentation (see PerfStats): the whole refresh is
// timed, with the main search and the partial candidates
// broken out separately (time and engine-search count
// each). Recording is aggregate-only
// unless the refresh is slow, and can never throw into
// the input path.
val perfT0 = System.nanoTime()
var perfPatternLen = 0
var perfMainMs = 0.0
var perfPartMs = 0.0
var perfPartSearches = 0
// Search on every keystroke: the strip updates incrementally
// and candidates exist before the reading is complete
// (partial readings, consonant-only input included).
showingContextCandidates = false
activeSplit = computeSplit()
if (composing.isEmpty()) {
candidates = emptyList()
} else {
// With the cursor inside the composition, the strip
// converts only the part before the cursor, so the
// search (and the partial candidates and the ranking)
// run on the head pattern; the display still shows
// the whole composition. The pattern is canonicalised
// to the dictionary's reading convention first ("nn"
// typed for ん collapses to "n" - see
// PoBoxEngine.normalizePattern); the raw composition
// stays untouched for the commit arithmetic, which
// counts raw romaji characters.
val rawPattern = effectivePattern()
val pattern = PoBoxEngine.normalizePattern(rawPattern)
perfPatternLen = pattern.length
// Sentence conversion (see PoBoxEngine.convert): the
// reading split into dictionary words. It runs on the RAW
// pattern - it works on the kana the composition shows,
// and its consumed counts are offsets into the raw
// composition. It does not issue engine searches (it has
// its own index), so it is recorded with 0 searches in
// the "partial" slot of PerfStats, whose auxiliary exact
// searches it replaces.
val perfSearches0 = PoBoxEngine.searchCount
val perfPartT0 = System.nanoTime()
val conversion = if (rawPattern.any { it.isLetter()}) {
PoBoxEngine.convert(rawPattern)
} else {
null
}
val wholes = mutableListOf<DisplayCandidate>()
val heads = mutableListOf<DisplayCandidate>()
conversion?.candidates?.forEachIndexed { i, c ->
val dc = DisplayCandidate(
c.word, convIndex = i, convReadings = c.readings,
consumedRaw = c.consumed
)
// First-segment candidates are a predictive-mode aid
// (as the partial candidates they replace were); whole
// conversions are offered in both modes.
if (c.whole) wholes.add(dc) else if (!directMode) heads.add(dc)
}
val convLeads = conversion?.leads == true
perfPartMs = (System.nanoTime() - perfPartT0) / 1_000_000.0
perfPartSearches = (PoBoxEngine.searchCount - perfSearches0).toInt()
val perfMainT0 = System.nanoTime()
// The engine search matches the pattern against single
// dictionary readings. Past MAX_ENGINE_PATTERN characters
// there is nothing left for it to find (no reading is
// that long), yet every keystroke would still pay for
// several full scans of the dictionary - which is what
// makes long input lag. Its generated forms (kana and the
// raw pattern) are produced locally instead; they carry
// no engine index and are committed without learning.
// The spelling the candidate patterns are in: the engine
// canonicalises the reading it searches ("sinbun" ->
// "shinbun"), so coverage is measured against that.
var canon = pattern
val mainDc = if (pattern.length > MAX_ENGINE_PATTERN) {
PoBoxEngine.generatedCandidates(pattern).map { (w, p) ->
DisplayCandidate(w, pattern = p)
}
} else {
val found = PoBoxEngine.searchWithPatterns(
pattern, prefixMode = !directMode
)
canon = PoBoxEngine.lastSearchQuery.ifEmpty { pattern }
val tiers = PoBoxEngine.lastSearchTiers
found.mapIndexed { i, (w, p) ->
DisplayCandidate(
w, engineIndex = i, pattern = p,
typoTier = if (i < tiers.size) tiers[i].toInt() else 0
)
}
}
candidatesTyped = pattern
candidatesCanon = canon
candidatesSearched = pattern.length <= MAX_ENGINE_PATTERN
perfMainMs = (System.nanoTime() - perfMainT0) / 1_000_000.0
// Digit-only input is the numeric pad (postal codes): keep
// the established presentation order there. Letter input is
// ranked by reading coverage (see assembleRanked).
candidates = if (pattern.all { it.isDigit()}) {
assembleInEngineOrder(mainDc, heads, pattern)
} else {
assembleRanked(mainDc, wholes, convLeads, heads, pattern, canon)
}
}
renderCandidates()
updateAssistKeys()
val display = displayComposing()
readingLabel.text = display
if (applyToEditor) applyComposingText(display)
// The segMs / segSearches slots stay in PerfStats but
// are always 0: segmentation was removed.
PerfStats.recordRefresh(
(System.nanoTime() - perfT0) / 1_000_000.0,
perfPatternLen, perfMainMs,
perfPartMs, perfPartSearches, 0.0, 0,
perfFirstRefresh
)
perfFirstRefresh = false
}

/**
* The pre-ranking assembly, kept for digit-only (numeric pad)
* input: main candidates in engine order, then partial
* candidates, then form variants, deduplicated by word. The
* main search results are always kept in full - partial
* candidates and variants only ever append.
*/
private fun assembleInEngineOrder(
main: List<DisplayCandidate>,
partials: List<DisplayCandidate>,
pattern: String
): List<DisplayCandidate> {
val list = main.toMutableList()
val seen = main.map { it.word}.toMutableSet()
for (pc in partials) {
if (seen.add(pc.word)) list.add(pc)
}
for (variant in formVariants(pattern)) {
if (seen.add(variant)) list.add(DisplayCandidate(variant))
}
return list
}

/** Length of the common prefix of [a] and [b]. */
private fun commonPrefixLength(a: String, b: String): Int {
var n = 0
while (n < a.length && n < b.length && a[n] == b[n]) n++
return n
}

/**
* Ranked assembly for Japanese letter input. Presentation
* order:
* 0. when [convLeads]: the whole-sentence conversions
*    ([wholes], best first). The converter sets convLeads
*    when its best conversion is a better answer than any
*    word that merely starts with the input - e.g. 今日は
*    for "kyouha", ahead of both the rare exact word 教派
*    and the predictions 脅迫... When it is not set (a
*    frequent word starts with the input: "arigato" ->
*    ありがとう), the conversions follow group 2 instead;
* 1. dictionary candidates whose reading covers the whole
*    typed pattern (exact matches first), engine order kept.
*    If none exists, the candidate equal to the pattern's
*    hiragana form leads instead (see the promotion note in
*    the code: kana-written dictionary words are
*    indistinguishable from that fallback);
* 2. remaining dictionary candidates by reading coverage
*    (how much of the pattern their dictionary reading
*    matches), longest coverage first, engine order within
*    the same coverage;
* 3. kana form fallbacks (the pattern itself rendered as
*    hiragana/katakana/romaji, engine- or client-generated);
* 4. first-segment candidates ([partials]: the words that
*    can start the reading, most plausible first - they
*    commit their word and leave the rest composing);
* 5. client-generated form variants not already present;
* 6. demoted dictionary candidates: coverage of 2 or less
*    against a pattern of 5+ characters - typically a short
*    stem entry wearing the rest of the pattern as kana,
*    which reads as garbage next to real conversions.
* Reordering only rearranges DisplayCandidate objects; each
* keeps its engineIndex, so select() still refers to the
* main search result it came from.
*
* Okurigana composites need special handling: the engine
* emits them only when no dictionary candidate matched at
* all, as (stem word + kana tail) with the *typed pattern*
* as their pattern, so their coverage cannot be read off
* the pattern directly. When every dictionary candidate in
* the result has that composite shape, their true coverage
* is the stem reading length, recovered from the word (see
* okuriganaStemCoverage), and they rank by it like other
* candidates: a composite whose stem covers most of the
* pattern (気がする for "kigasuru", stem coverage 3) is a
* real conversion and leads the dictionary group, while a
* stem of coverage 2 or less (β/♭ symbols wearing the whole
* pattern as kana) stays demoted by the rule in point 6.
* (While the engine's mixed-encoding candidate bug was
* live, composites displayed as mojibake and were demoted
* as a group regardless of coverage; that workaround went
* away with the decode fix.)
*/
private fun assembleRanked(
main: List<DisplayCandidate>,
wholes: List<DisplayCandidate>,
convLeads: Boolean,
partials: List<DisplayCandidate>,
pattern: String,
canon: String = pattern
): List<DisplayCandidate> {
// [pattern] is what was typed (the form variants are built
// from it); [canon] is the spelling the engine searched in,
// which is the spelling of every candidate pattern. Coverage
// used to be measured against the typed pattern: for
// "sinbun" every candidate (reading "shinbun") then covered
// one character, so none counted as exact and all of them
// were demoted to the very end of the list.
val variants = formVariants(pattern)
// The engine's raw-pattern fallback is spelled canonically.
val variantSet = variants.toSet() + canon
val fallbacks = main.filter { it.word in variantSet}
val dicts = main.filter { it.word !in variantSet}
// Every group is appended through add(): a word already
// in the list is not repeated, and the first occurrence
// (the higher-ranked group's object, with its own way of
// learning) is the one that stays.
val list = mutableListOf<DisplayCandidate>()
val seen = mutableSetOf<String>()
fun add(dc: DisplayCandidate) {
if (seen.add(dc.word)) list.add(dc)
}
if (dicts.isEmpty()) {
// No dictionary candidate at all. With a leading
// conversion: conversions, then the kana form
// fallbacks. Otherwise the fallbacks lead and the
// conversions follow. Then the first-segment
// candidates and the remaining form variants.
if (convLeads) wholes.forEach { add(it)}
fallbacks.forEach { add(it)}
wholes.forEach { add(it)}
partials.forEach { add(it)}
for (variant in variants) add(DisplayCandidate(variant))
return list
}
// Okurigana scenario: no direct dictionary hit exists (the
// engine gates okurigana generation on an empty result),
// recognisable because every dictionary candidate carries
// the typed pattern as its pattern AND has the composite
// shape. If any candidate has a different pattern, or any
// candidate lacks the shape, the result is a direct one
// and patterns are true dictionary readings.
val stemCoverage = HashMap<DisplayCandidate, Int>()
val okuriganaScenario = dicts.all { it.pattern == canon} &&
dicts.all { dc ->
val cov = okuriganaStemCoverage(dc.word, canon)
if (cov != null) stemCoverage[dc] = cov
cov != null
}
fun coverage(dc: DisplayCandidate): Int =
if (okuriganaScenario) stemCoverage[dc]?: 0
else commonPrefixLength(dc.pattern?: "", canon)
fun demoted(dc: DisplayCandidate): Boolean =
canon.length >= 5 && coverage(dc) <= 2
val exact = dicts.filter { !okuriganaScenario && coverage(it) == canon.length}
// Typo model: a rescue (a learned / plausible substitution
// or a syllable transposition) differs from the input early
// as often as late, so its prefix coverage says nothing:
// "kotoro" -> ところ covers 0 characters and was demoted to
// the end of the list, and the coverage sort below undid
// the engine's plausibility order. With the model on, the
// rescues keep the engine's order (tier, then cost) ahead of
// the other approximate candidates and are never demoted.
// The engine marks them (0x10 in the tier byte): it alone
// knows a rescue made in the typed spelling ("rukue" ->
// 机, reading "tsukue": r for t in "tukue").
val typoOn = PoBoxEngine.isTypoModelOn() && !okuriganaScenario
fun rescue(dc: DisplayCandidate): Boolean =
typoOn && (dc.typoTier and PoBoxEngine.TIER_RESCUE) != 0
val demotedGroup = dicts.filter { it !in exact && !rescue(it) && demoted(it)}
val rest = dicts.filter { it !in exact && it !in demotedGroup}
val middle = rest.filter { rescue(it)} +
rest.filter { !rescue(it)}.sortedByDescending { coverage(it)}
val promoted = if (exact.isEmpty() &&
!(okuriganaScenario && middle.isNotEmpty()))
fallbacks.firstOrNull { it.word == variants[0]} else null
if (convLeads) wholes.forEach { add(it)}
exact.forEach { add(it)}
if (promoted != null) add(promoted)
// An okurigana composite is the engine's own guess at a
// reading it found no word for; where a conversion
// exists it is the better guess and goes first.
if (okuriganaScenario) wholes.forEach { add(it)}
middle.forEach { add(it)}
wholes.forEach { add(it)}
fallbacks.forEach { add(it)}
partials.forEach { add(it)}
for (variant in variants) add(DisplayCandidate(variant))
demotedGroup.forEach { add(it)}
return list
}

/**
* If [word] looks like an okurigana composite for [pattern]
* - a kana-free head (the dictionary stem word) followed by
* a hiragana tail that is exactly the kana rendering of a
* suffix of the pattern starting at a consonant (the stem
* reading's last character, per the engine's okurigana
* rule) - returns the stem reading length (the candidate's
* true coverage). Otherwise null.
*/
private fun okuriganaStemCoverage(word: String, pattern: String): Int? {
for (j in pattern.indices) {
if (pattern[j] !in "bcdfghjklmpqrstvwxyz") continue
val tail = PoBoxEngine.roma2KanaFinal(pattern.substring(j))
if (tail.isEmpty() || tail == pattern.substring(j)) continue
if (tail.any { it !in 'ぁ'..'ゖ' && it != 'ー'}) continue
if (!word.endsWith(tail)) continue
val head = word.dropLast(tail.length)
if (head.isEmpty()) continue
if (head.any { it in 'ぁ'..'ゖ'}) continue
return j + 1
}
return null
}

/**
* Form variants of the current romaji input, POBox Touch 英数カナ
* style: hiragana, full-width katakana, half-width katakana,
* full-width ASCII, and the raw romaji. (The engine itself already
* offers hiragana/katakana/raw in many cases; those are removed
* by the caller's deduplication.)
*/
private fun formVariants(pattern: String): List<String> {
// Form variants are commit targets (strip candidates,
// and the override the confirm key commits), so they
// take the final conversion: a trailing "n" resolves
// to ん here even though the composing display keeps
// it pending.
val hiragana = PoBoxEngine.roma2KanaFinal(pattern)
val katakana = hiraganaToKatakana(hiragana)
val halfKatakana = katakanaToHalfwidth(katakana)
val fullAscii = pattern.map { ch ->
when {
ch in '!'..'~' -> (ch.code + 0xFEE0).toChar()
ch == ' ' -> '　'
else -> ch
}
}.joinToString("")
return listOf(hiragana, katakana, halfKatakana, fullAscii, pattern)
}

private fun hiraganaToKatakana(s: String): String {
val sb = StringBuilder(s.length)
for (ch in s) {
sb.append(if (ch in 'ぁ'..'ゖ') (ch.code + 0x60).toChar() else ch)
}
return sb.toString()
}

private fun katakanaToHalfwidth(s: String): String {
val sb = StringBuilder()
for (ch in s) sb.append(HALFWIDTH_KATAKANA[ch]?: ch.toString())
return sb.toString()
}

private fun renderCandidates() {
updateEnterKey()
candidateBar.removeAllViews()
var used = 0
candidates.forEachIndexed { index, cand ->
// Empty candidates (the engine's empty-pattern fallback)
// keep their slot in the list - indices must stay aligned
// with the engine's result list - but render no chip.
if (cand.word.isEmpty()) return@forEachIndexed
// Chips are reused across refreshes (performance): every
// keystroke used to construct a TextView and a drawable
// per candidate - up to a hundred allocations and view
// set-ups on the typing path. A pooled chip only gets its
// text and candidate index replaced.
val chip = if (used < chipPool.size) chipPool[used]
else candidateChip().also { chipPool.add(it) }
used++
chip.tag = index
if (chip.text.toString() != cand.word) chip.text = cand.word
(chip.parent as? ViewGroup)?.removeView(chip)
candidateBar.addView(chip)
}
// A new search restarts the strip from the left, POBox-style.
candidateScroll.post { candidateScroll.scrollTo(0, 0)}
}

/** Reusable candidate chips (see renderCandidates). */
private val chipPool = ArrayList<TextView>()

/** A candidate chip; its candidate index is carried in its tag,
* set by renderCandidates each time it is shown. */
private fun candidateChip(): TextView {
return TextView(this).apply {
textSize = 16f
gravity = Gravity.CENTER
setPadding(dp(14), 0, dp(14), 0)
layoutParams = LinearLayout.LayoutParams(
LinearLayout.LayoutParams.WRAP_CONTENT,
LinearLayout.LayoutParams.MATCH_PARENT
).apply { setMargins(dp(3), dp(6), dp(3), dp(6))}
// Uniform, understated chips like the original POBox Touch:
// no special colour or bold for the first candidate (it is
// still the space/commit target, just not shouted about).
background = GradientDrawable().apply {
cornerRadius = dp(8).toFloat()
setColor(COLOR_KEY_BG)
setStroke(dp(1), COLOR_KEY_STROKE)
}
setTextColor(COLOR_TEXT)
setOnClickListener {
val index = it.tag as? Int ?: return@setOnClickListener
it.keyHaptic(); commitCandidate(index)
}
setOnLongClickListener {
val index = it.tag as? Int ?: return@setOnLongClickListener false
it.keyHaptic()
deleteCandidateLearning(index)
}
}
}

private fun clearComposing() {
composing.setLength(0)
formOverride = null
formOverrideIndex = -1
cursorKanaOffset = null
activeSplit = null
composingStartAbs = -1
insertAnchor = null
candidates = emptyList()
showingContextCandidates = false
showingPunctVariants = false
if (::candidateBar.isInitialized) candidateBar.removeAllViews()
if (::readingLabel.isInitialized) readingLabel.text = ""
updateEnterKey()
currentInputConnection?.finishComposingText()
// The composing is gone: drop any assist-keyboard
// next-character constraints with it.
updateAssistKeys()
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

/** Key label with a small flick-target hint below the main
* letter, e.g. "q" over a small "1". The hint goes on its own
* line so the Button centres it under the letter at the key's
* horizontal centre for every key: as an inline suffix its
* position used to depend on the letter's glyph width (only
* the wide "w" landed centre-bottom; narrow letters pushed
* the digit to the bottom-right). */
private fun keyLabelWithHint(main: String, hint: String): CharSequence {
val span = SpannableString(main + "\n" + hint)
val hintStart = main.length + 1
span.setSpan(RelativeSizeSpan(0.6f), hintStart, span.length, Spanned.SPAN_EXCLUSIVE_EXCLUSIVE)
span.setSpan(
ForegroundColorSpan(COLOR_SUBTEXT),
hintStart, span.length, Spanned.SPAN_EXCLUSIVE_EXCLUSIVE
)
return span
}

private fun flickKey(
label: CharSequence,
flickLabel: String?,
onTap: () -> Unit,
onFlick: (() -> Unit)? = null,
repeatable: Boolean = false,
function: Boolean = false,
fitLabel: Boolean = false,
onLongPress: (() -> Unit)? = null,
longPressLabel: String? = null
): FlickKeyButton {
return FlickKeyButton(flickLabel, onTap, onFlick, repeatable, onLongPress,
longPressLabel).apply {
text = label
setAllCaps(false)
transformationMethod = null
textSize = 16f
if (fitLabel) {
// Multi-kanji labels （候補/確定/空白 in a one-eighth-width
// key, 英数カナ in a one-ninth-width key) wrap to two lines
// at 16sp and spill out of the key. Keep one line and
// shrink the text to fit the key.
maxLines = 1
setAutoSizeTextTypeUniformWithConfiguration(
8, 16, 1, TypedValue.COMPLEX_UNIT_SP)
}
setTextColor(COLOR_TEXT)
// Custom key face instead of the stock Button drawing:
// white rounded rect with a hairline stroke, darker while
// pressed, flat grey when disabled (assist keyboards).
// Function keys get a slightly deeper face (see
// keyBackground) so they read as modifiers.
background = keyBackground(function)
stateListAnimator = null
elevation = 0f
layoutParams = LinearLayout.LayoutParams(0, dp(KEY_HEIGHT_DP), 1f)
.apply { setMargins(dp(2), dp(2), dp(2), dp(2))}
}
}

/** Fresh state-list key face (drawables must not be shared across keys). */
private fun keyBackground(function: Boolean = false): StateListDrawable {
fun face(fill: Int) = GradientDrawable().apply {
cornerRadius = dp(6).toFloat()
setColor(fill)
setStroke(dp(1), COLOR_KEY_STROKE)
}
return StateListDrawable().apply {
addState(intArrayOf(android.R.attr.state_pressed),
face(if (function) COLOR_KEY_FUNC_PRESSED else COLOR_KEY_PRESSED))
addState(intArrayOf(-android.R.attr.state_enabled), face(COLOR_KEY_DISABLED))
addState(intArrayOf(), face(if (function) COLOR_KEY_FUNC_BG else COLOR_KEY_BG))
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
private val flickAction: (() -> Unit)?,
private val repeatable: Boolean = false,
private val longPressAction: (() -> Unit)? = null,
private val longPressLabel: String? = null
): Button(this@PoBoxImeService) {

private var downY = 0f
private var flickArmed = false
private var repeatFired = false
private var longPressFired = false

// Long-press: fires once after longPressDelayMs held, and
// consumes the touch (the tap action does not run on release).
private val longPressTick = object: Runnable {
override fun run() {
val action = longPressAction?: return
// A touch that has already armed a flick belongs to
// the flick: the hold must not also fire (the flick
// action runs on release as usual).
if (flickArmed) return
longPressFired = true
// Keys that name a long-press result (the digit keys'
// symbols) preview it like a flick target, so the user
// sees what the hold produced; the preview dismisses on
// release as usual. Other long-press keys just clear any
// flick preview, as before.
if (longPressLabel != null) {
showFlickPreview(this@FlickKeyButton, longPressLabel)
keyHaptic()
} else {
hideFlickPreview()
}
action()
}
}

private fun startLongPress() {
if (longPressAction == null) return
repeatHandler.removeCallbacks(longPressTick)
repeatHandler.postDelayed(longPressTick, longPressDelayMs)
}

private fun stopLongPress() {
repeatHandler.removeCallbacks(longPressTick)
}

// Key repeat (used by the backspace keys): while the key stays
// held, the first repeat fires REPEAT_INITIAL_DELAY_MS after the
// press and further repeats follow every REPEAT_INTERVAL_MS.
// Each repeat re-invokes the tap action, i.e. the existing
// single-delete semantics repeated unchanged.
private val repeatTick = object: Runnable {
override fun run() {
repeatFired = true
tapAction()
repeatHandler.postDelayed(this, REPEAT_INTERVAL_MS)
}
}

private fun startRepeat() {
if (!repeatable) return
repeatHandler.removeCallbacks(repeatTick)
repeatHandler.postDelayed(repeatTick, REPEAT_INITIAL_DELAY_MS)
}

private fun stopRepeat() {
repeatHandler.removeCallbacks(repeatTick)
}

override fun onTouchEvent(event: MotionEvent): Boolean {
// Disabled keys (assist-keyboard grey-out) swallow touches.
if (!isEnabled) return true
when (event.actionMasked) {
MotionEvent.ACTION_DOWN -> {
downY = event.y
flickArmed = false
repeatFired = false
longPressFired = false
isPressed = true
keyHaptic()
startRepeat()
startLongPress()
return true
}
MotionEvent.ACTION_MOVE -> {
if (flickLabel!= null &&!flickArmed &&
downY - event.y >= dp(FLICK_THRESHOLD_DP)
) {
flickArmed = true
showFlickPreview(this, flickLabel)
}
return true
}
MotionEvent.ACTION_UP -> {
isPressed = false
stopRepeat()
stopLongPress()
hideFlickPreview()
if (flickArmed && flickAction!= null) {
flickAction.invoke()
} else if (!repeatFired &&!longPressFired) {
performClick()
tapAction()
}
return true
}
MotionEvent.ACTION_CANCEL -> {
isPressed = false
stopRepeat()
stopLongPress()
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

override fun onDetachedFromWindow() {
stopRepeat()
stopLongPress()
super.onDetachedFromWindow()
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
setTextColor(COLOR_TEXT)
background = GradientDrawable().apply {
cornerRadius = dp(10).toFloat()
setColor(COLOR_KEY_BG)
setStroke(dp(1), COLOR_KEY_STROKE)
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
// POBox Touch "Standard"-inspired calm palette. The vars hold
// the LIGHT values by default; applyPalette() rewrites them
// with the dark set when the system is in night mode. Every
// surface is drawn from these, so swapping the values and
// rebuilding the input view re-skins the whole keyboard.
var COLOR_BG_ROOT = Color.rgb(0xDC, 0xDE, 0xE1)
var COLOR_BG_STRIP = Color.rgb(0xEC, 0xEE, 0xEF)
var COLOR_DIVIDER = Color.rgb(0xB4, 0xB9, 0xBD)
var COLOR_KEY_BG = Color.rgb(0xFF, 0xFF, 0xFF)
var COLOR_KEY_PRESSED = Color.rgb(0xC6, 0xCC, 0xD1)
// Function/symbol keys: one subtle step deeper than the
// letter/digit faces, like modifier keys on other keyboards.
var COLOR_KEY_FUNC_BG = Color.rgb(0xE9, 0xEC, 0xEE)
var COLOR_KEY_FUNC_PRESSED = Color.rgb(0xD0, 0xD5, 0xDA)
var COLOR_KEY_DISABLED = Color.rgb(0xE4, 0xE7, 0xE9)
var COLOR_KEY_STROKE = Color.rgb(0xAC, 0xB2, 0xB8)
var COLOR_CHIP_SELECTED = Color.rgb(0xC6, 0xCC, 0xD1)
var COLOR_TEXT = Color.rgb(0x21, 0x21, 0x21)
var COLOR_SUBTEXT = Color.rgb(0x44, 0x44, 0x44)

// Longest pattern handed to the engine's predictive search;
// longer input is served by the sentence conversion alone
// (see refreshCandidates).
const val MAX_ENGINE_PATTERN = 32

const val CANDIDATE_BAR_HEIGHT_DP = 56
const val KEY_HEIGHT_DP = 52
// 12dp of upward travel arms a flick: at the previous 24dp
// (nearly half the key height) a short, quick flick-up
// often ended before the threshold was crossed and the
// flick did not register (the old newline flick on the
// confirm key was the reported case).
const val FLICK_THRESHOLD_DP = 12
const val FLICK_PREVIEW_DP = 56
const val REPEAT_INITIAL_DELAY_MS = 400L
const val REPEAT_INTERVAL_MS = 50L
const val LONG_PRESS_DELAY_MS = 500L
const val SHIFT_DOUBLE_TAP_MS = 600L
const val CHIP_ROW_HEIGHT_DP = 44
const val PALETTE_HEIGHT_DP = 208
const val EXPANDED_HEIGHT_DP = 264
const val EXPANDED_COLUMNS = 4
const val KAOMOJI_CHIP_HEIGHT_DP = 48
const val SYMBOL_COLUMNS = 6
const val KAOMOJI_COLUMNS = 2
const val KAOMOJI_ASSET = "kaomoji.txt"
const val SYMBOL_FILTER_ALL = "すべて"
const val PREFS_NAME = "pobox_ime"
const val PREF_DIRECT_MODE = "direct_mode"
const val PREF_LEARNING_PAUSED = "learning_paused"
const val PREF_ASSIST_MODE = "assist_mode"
const val PREF_DYNAMIC_ENABLED = "dynamic_enabled"
const val PREF_ENGLISH_MODE = "english_mode"
const val PREF_HAPTICS = "haptics"
// Per-letter long-press assignment (see longPressMap):
// the key is the prefix + the letter, the value the single
// assigned character; a stored empty string disables the
// key, an absent key falls back to DEFAULT_LONG_PRESS.
const val PREF_LONGPRESS_PREFIX = "longpress_"
// Long-press duration (see longPressDelayMs): the stored
// value is one of LONG_PRESS_DELAY_CHOICES_MS; an absent
// or out-of-list value falls back to LONG_PRESS_DELAY_MS.
const val PREF_LONGPRESS_DELAY_MS = "longpress_delay_ms"
// fix90 A/B: the engine's approximate (1-mismatch) candidate
// pass; absent = on (historical behaviour).
const val PREF_APPROX_PASS = "approx_pass"
// Personal typo model: plausibility weighting, on-device
// pair learning and the transposition rescue for the
// approximate pass; absent = OFF (the merged line's
// default; the 9080X line defaulted to on); off =
// pre-model ordering. The model is NOT coupled to the
// genre bias: it keeps following this switch alone
// (Kammy, 2026-12-03).
const val PREF_TYPO_MODEL = "typo_model"
// Context bias: lift the active context's vocabulary
// inside its ranking group; absent = on; off = pre-bias
// ordering.
const val PREF_CONTEXT_BIAS = "context_bias"
val LONG_PRESS_DELAY_CHOICES_MS = listOf(150, 200, 250, 300, 400, 500, 650, 800)

/**
* Default long-press assignments: the Gboard long-press
* map, so the holds do what the user's fingers already
* expect (n -> ! and m -> ? among them). The apostrophe
* on c doubles as the romaji separator during composition
* (see onLetterLongPress). Every entry is customisable
* in the settings screen.
*/
val DEFAULT_LONG_PRESS: Map<Char, String> = mapOf(
'q' to "%", 'w' to "\\", 'e' to "|", 'r' to "=", 't' to "[",
'y' to "]", 'u' to "<", 'i' to ">", 'o' to "{", 'p' to "}",
'a' to "@", 's' to "#", 'd' to "¥", 'f' to "_", 'g' to "&",
'h' to "-", 'j' to "+", 'k' to "(", 'l' to ")",
'z' to "*", 'x' to "\"", 'c' to "'", 'v' to ":", 'b' to ";",
'n' to "!", 'm' to "?", '-' to "/"
)

/**
* Variants offered in the candidate strip right after a
* punctuation mark is inserted by its dedicated key
* (see showPunctVariants): the mark itself first, then
* the other marks it commonly converts to, Gboard-style.
*/
val PUNCT_VARIANTS: Map<String, List<String>> = mapOf(
"、" to listOf("、", "，", "・", "：", "；", "？", "！", "‥", "…", "．"),
"。" to listOf("。", "・", "．", "，", "‥", "…", "：", "；", "？", "！")
)

/** Full-width katakana -> half-width (dakuten forms become 2 chars). */
val HALFWIDTH_KATAKANA: Map<Char, String> = mapOf(
'ァ' to "ｧ", 'ア' to "ｱ", 'ィ' to "ｨ", 'イ' to "ｲ", 'ゥ' to "ｩ",
'ウ' to "ｳ", 'ェ' to "ｪ", 'エ' to "ｴ", 'ォ' to "ｫ", 'オ' to "ｵ",
'カ' to "ｶ", 'ガ' to "ｶﾞ", 'キ' to "ｷ", 'ギ' to "ｷﾞ", 'ク' to "ｸ",
'グ' to "ｸﾞ", 'ケ' to "ｹ", 'ゲ' to "ｹﾞ", 'コ' to "ｺ", 'ゴ' to "ｺﾞ",
'サ' to "ｻ", 'ザ' to "ｻﾞ", 'シ' to "ｼ", 'ジ' to "ｼﾞ", 'ス' to "ｽ",
'ズ' to "ｽﾞ", 'セ' to "ｾ", 'ゼ' to "ｾﾞ", 'ソ' to "ｿ", 'ゾ' to "ｿﾞ",
'タ' to "ﾀ", 'ダ' to "ﾀﾞ", 'チ' to "ﾁ", 'ヂ' to "ﾁﾞ", 'ッ' to "ｯ",
'ツ' to "ﾂ", 'ヅ' to "ﾂﾞ", 'テ' to "ﾃ", 'デ' to "ﾃﾞ", 'ト' to "ﾄ",
'ド' to "ﾄﾞ", 'ナ' to "ﾅ", 'ニ' to "ﾆ", 'ヌ' to "ﾇ", 'ネ' to "ﾈ",
'ノ' to "ﾉ", 'ハ' to "ﾊ", 'バ' to "ﾊﾞ", 'パ' to "ﾊﾟ", 'ヒ' to "ﾋ",
'ビ' to "ﾋﾞ", 'ピ' to "ﾋﾟ", 'フ' to "ﾌ", 'ブ' to "ﾌﾞ", 'プ' to "ﾌﾟ",
'ヘ' to "ﾍ", 'ベ' to "ﾍﾞ", 'ペ' to "ﾍﾟ", 'ホ' to "ﾎ", 'ボ' to "ﾎﾞ",
'ポ' to "ﾎﾟ", 'マ' to "ﾏ", 'ミ' to "ﾐ", 'ム' to "ﾑ", 'メ' to "ﾒ",
'モ' to "ﾓ", 'ャ' to "ｬ", 'ヤ' to "ﾔ", 'ュ' to "ｭ", 'ユ' to "ﾕ",
'ョ' to "ｮ", 'ヨ' to "ﾖ", 'ラ' to "ﾗ", 'リ' to "ﾘ", 'ル' to "ﾙ",
'レ' to "ﾚ", 'ロ' to "ﾛ", 'ヮ' to "ﾜ", 'ワ' to "ﾜ", 'ヰ' to "ｲ",
'ヱ' to "ｴ", 'ヲ' to "ｦ", 'ン' to "ﾝ", 'ヴ' to "ｳﾞ", 'ヵ' to "ｶ",
'ヶ' to "ｹ", 'ー' to "ｰ", '・' to "･", '。' to "｡", '、' to "､",
'「' to "｢", '」' to "｣"
)

/**
* Symbol palette data, grouped for the filter chips. Full-width
* forms are the default for Japanese typography; a small set of
* half-width ASCII operators is included in 演算・単位 for
* technical input.
*/
val SYMBOL_CATEGORIES: List<Pair<String, List<String>>> = listOf(
"約物" to listOf(
"、", "。", "・", "：", "；", "？", "！", "゛", "゜", "´", "｀", "¨",
"＾", "￣", "＿", "ヽ", "ヾ", "ゝ", "ゞ", "〃", "仝", "々", "〆", "〇",
"ー", "―", "‐", "／", "＼", "～", "∥", "…", "‥", "（", "）", "【", "】",
"｛", "｝", "「", "」", "『", "』", "〈", "〉", "《", "》", "“", "”", "‘", "’",
"［", "］", "＜", "＞", "｜"
),
"演算・単位" to listOf(
"＋", "－", "±", "×", "÷", "＝", "≠", "≦", "≧", "∞", "∴", "∵",
"°", "′", "″", "℃", "￥", "＄", "％", "＃", "＆", "＊", "＠", "§",
"¢", "£", "€", "¥", "$", "%", "#", "&", "*", "@", "+", "-", "="
),
"矢印・マーク" to listOf(
"☆", "★", "○", "●", "◎", "◇", "◆", "□", "■", "△", "▲", "▽", "▼",
"※", "〒", "→", "←", "↑", "↓", "↗", "↖", "↘", "↙", "⇒", "♂", "♀",
"♥", "♪", "♫", "✓", "✔", "✕", "✗", "©", "®", "™"
)
)
}
}
