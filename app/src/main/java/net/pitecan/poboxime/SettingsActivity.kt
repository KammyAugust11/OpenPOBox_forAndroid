package net.pitecan.poboxime

import android.app.Activity
import android.content.Intent
import android.os.Bundle
import android.provider.Settings
import android.view.inputmethod.InputMethodManager
import android.widget.Button
import android.widget.LinearLayout
import android.widget.Switch
import android.widget.TextView

/**
* Minimal settings screen for the IME, reachable from the
* app launcher and from Android's keyboard settings. It
* shares the IME's SharedPreferences file; the IME re-reads
* the values on every input start, so changes apply the next
* time the keyboard opens. Future toggles land here.
*/
class SettingsActivity: Activity() {

override fun onCreate(savedInstanceState: Bundle?) {
super.onCreate(savedInstanceState)
val prefs = getSharedPreferences(PREFS_NAME, MODE_PRIVATE)
val pad = (16 * resources.displayMetrics.density).toInt()

fun rowParams(topMargin: Int) = LinearLayout.LayoutParams(
LinearLayout.LayoutParams.MATCH_PARENT,
LinearLayout.LayoutParams.WRAP_CONTENT
).apply { this.topMargin = topMargin}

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
setContentView(layout)
}

private companion object {
// The same file/keys the IME service uses (its companion
// object holds the canonical constants).
const val PREFS_NAME = "pobox_ime"
const val PREF_HAPTICS = "haptics"
}
}
