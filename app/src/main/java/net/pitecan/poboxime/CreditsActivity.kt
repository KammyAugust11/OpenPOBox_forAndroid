package net.pitecan.poboxime

import android.app.Activity
import android.os.Bundle
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.TextView

/**
 * Acknowledgements: what this IME stands on. The engine is a
 * direct descendant of Toshiyuki Masui's OpenPOBox, the
 * conversion lexicon is built from Mozc's open dictionary
 * data, and the sentence converter was implemented with
 * help. This screen says so, with the licence facts; the
 * full licence texts live in THIRD_PARTY_NOTICES.txt in the
 * source repository.
 */
class CreditsActivity : Activity() {

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        val pad = (16 * resources.displayMetrics.density).toInt()

        val layout = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(pad, pad, pad, pad)
        }
        layout.addView(TextView(this).apply {
            text = "謝辞"
            textSize = 20f
        })
        layout.addView(TextView(this).apply {
            text = CREDITS_TEXT
            textSize = 14f
            layoutParams = LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT
            ).apply { topMargin = pad }
        })
        setContentView(ScrollView(this).apply { addView(layout) })
    }

    companion object {
        private const val CREDITS_TEXT = """このアプリ「俺式PoBOX」は、POBox の直系を名乗る Android 用キーボードです。POBox は増井俊之さんが発明した予測入力方式で、本アプリの変換エンジンはそのオープンソース実装 OpenPOBox の系譜にあります。

■ OpenPOBox
© Toshiyuki Masui（増井俊之）
変換エンジンは OpenPOBox 1.2.5 および masui/OpenPOBox を基に改変したもので、GNU General Public License v2 の下で公開されています。
フォーク元: https://github.com/masui/OpenPOBox
本アプリ: https://github.com/KammyAugust11/OpenPOBox_forAndroid

■ 変換辞書データ（pblex）
文章変換に使う辞書は、Mozc プロジェクト（Google）のオープンソース辞書データから生成しました（BSD ライセンス）。辞書エントリの多くは奈良先端科学技術大学院大学（NAIST）／ICOT フリーソフトウェア、および沖縄辞書（Public Domain）に由来します。ライセンス全文はソースコード内の THIRD_PARTY_NOTICES.txt にあります。
https://github.com/google/mozc

■ 郵便番号辞書
日本郵便の郵便番号データ（KEN_ALL）から生成しました。

■ IT用語の英語表記
同梱辞書の IT 用語の英語表記の一部は、JMdict（EDRDG）のコンピュータ分野のエントリから抽出した（読み，単語）のペアです。また、トゥ/ドゥを含む外来語のレイヤー（カタカナ表記と英語表記の両方）も同じ JMdict から抽出しました。JMdict は Creative Commons Attribution-ShareAlike 4.0 の下で提供されています。
https://www.edrdg.org/wiki/JMdict-EDICT_Dictionary_Project.html

■ 実装協力
文章変換エンジン（pbconv）と変換辞書（pblex）の実装には Fable の協力を得ました。

■ 開発
KammyAugust11 と あんこ（Muse / Meta の AI エージェント）

増井俊之さん、Mozc プロジェクトの皆さん、そして POBox を愛してきたすべての人に感謝します。"""
    }
}
