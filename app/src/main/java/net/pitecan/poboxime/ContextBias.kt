package net.pitecan.poboxime

import java.util.Calendar

/**
 * Context bias (design: docs/context-bias-v0.md).
 *
 * Resolves which vocabulary category the current input
 * target belongs to — work, private or SNS — and hands the
 * category's boost word list to the engine via
 * [PoBoxEngine.setContextBoost]; the engine lifts those
 * words inside their ranking group.
 *
 * SNS is its own category (Kammy, 2026-12-03): social
 * posting is where casual, broken-register expressions
 * belong, but it is not the same as private chat — and
 * someone who uses SNS for work can still pin the app to
 * a work genre per-app. Folding SNS into PRIVATE would
 * force the casual bias onto both of those cases.
 *
 * Resolution order (v0.1, with the per-app genre settings
 * screen):
 *  1. the user's per-app genre setting (the settings
 *     screen writes it to SharedPreferences; the service
 *     reads it into a map and passes it to [resolve]),
 *  2. the built-in package table below,
 *  3. the time-band fallback.
 * A user genre of OTHER resolves to no category at all:
 * the app gets no boost, whatever the table or the clock
 * would have said. With no user settings stored, [resolve]
 * behaves exactly as v0 did.
 *
 * This object is pure JVM (no Android imports) so the
 * resolution order can be exercised on a host.
 */
object ContextBias {

    /** The category the engine's boost set is built from.
     * Six-way taxonomy (Kammy + Amazon Quick consult,
     * 2026-12-03): work splits into chat and documents —
     * the registers genuinely differ — and gaming chat is
     * its own dense-slang world. Flat list on purpose: the
     * boost is weak and bounded, so a two-axis model would
     * double the settings cost for a capped gain. */
    enum class Category { WORK_CHAT, WORK_DOCS, PRIVATE, SNS, GAMING, MISC_BUSINESS, MISC_CASUAL }

    /**
     * The user-facing per-app genre. Each value maps to
     * the same-named [Category], except OTHER, which means
     * "none of them" and resolves to no boost. An absent
     * setting is the remaining state （未設定／自動） and is
     * not an enum value: it falls through to the table and
     * the time band.
     *
     * MISC_BUSINESS / MISC_CASUAL （その他・ビジネス／
     * その他・砕け） are manual-only leans (Kammy,
     * 2026-12-03): they exist purely as a per-app setting
     * for apps whose scene fits no named genre but whose
     * register should lean business or casual. They are
     * never in the package table and never guessed from
     * the clock — automatic classification is exactly
     * where a fuzzy-centred genre would mislead.
     *
     * OTHER switches the context bias off for that app
     * only. A broader "initial-conformance" coupling was
     * considered and declined (Kammy, 2026-12-03): one
     * switch controls one feature.
     */
    enum class Genre { WORK_CHAT, WORK_DOCS, PRIVATE, SNS, GAMING, MISC_BUSINESS, MISC_CASUAL, OTHER }

    /** SharedPreferences key prefix for the per-app genre
     * settings: prefix + packageName -> a [Genre] name.
     * Written by the genre settings screen, read by the
     * IME service. */
    const val PREF_GENRE_PREFIX = "appgenre_"

    /** SharedPreferences key for the StringSet of package
     * names the genre settings screen lists besides the
     * built-in table: apps the IME has actually served as
     * an input target (recorded by the service at input
     * start, on-device only) plus packages added by hand
     * on that screen. */
    const val PREF_SEEN_PACKAGES = "genre_seen_packages"

    /** Packages treated as work-chat contexts by the
     * table: real-time internal messaging. */
    private val WORK_CHAT_PACKAGES = setOf(
        "jp.co.chatwork", // Chatwork
        "com.Slack", // Slack
        "com.microsoft.teams", // Microsoft Teams
    )

    /** Packages treated as work-document contexts by the
     * table: asynchronous, formal writing — mail and
     * documents. */
    private val WORK_DOCS_PACKAGES = setOf(
        "com.microsoft.office.outlook", // Outlook
        "com.google.android.gm", // Gmail
        "com.google.android.apps.docs", // Google Docs
    )

    /** Packages treated as gaming-chat contexts by the
     * table. Discord only for now: it is also used for
     * ordinary communities, but its package is the one
     * concrete gaming-chat signal available; a user who
     * uses it otherwise can pin it per-app. */
    private val GAMING_PACKAGES = setOf(
        "com.discord", // Discord
    )

    /** Packages treated as private contexts by the table:
     * one-to-one / small-group messaging, not public
     * posting. */
    private val PRIVATE_PACKAGES = setOf(
        "jp.naver.line.android", // LINE
        "com.facebook.orca", // Messenger
        "com.whatsapp", // WhatsApp
    )

    /** Packages treated as SNS contexts by the table:
     * public / follower-facing posting, where the casual
     * register lives. Moved out of PRIVATE 2026-12-03. */
    private val SNS_PACKAGES = setOf(
        "com.instagram.android", // Instagram
        "com.twitter.android", // X
        "com.facebook.katana", // Facebook
        "com.instagram.barcelona", // Threads
        "xyz.blueskyweb.app", // Bluesky
        "org.joinmastodon.android", // Mastodon
        "com.zhiliaoapp.musically", // TikTok
    )

    /**
     * Boost seeds: generic work vocabulary. Surface forms;
     * the engine matches them exactly against candidate
     * words. Small on purpose — v0 proves the mechanism,
     * not the list.
     */
    /** Work chat: short acknowledgements and progress
     * words; abbreviations welcome, half-formal register. */
    val WORK_CHAT_WORDS = arrayOf(
        "了解", "承知", "進捗", "確認", "共有", "対応",
        "相談", "報告", "連絡", "調整", "依頼", "返信",
        "会議", "資料", "承認", "申請", "納期", "ミーティング",
    )

    /** Work documents: formal written register. Compact
     * surfaces only — long set phrases (お世話になって
     * おります etc.) rarely appear as a single candidate,
     * so they would never match the exact-surface boost. */
    val WORK_DOCS_WORDS = arrayOf(
        "何卒", "恐れ入ります", "添付", "資料", "見積", "見積書",
        "請求", "請求書", "送付", "確認", "申請", "承認",
        "契約", "納期", "発注", "受注", "拝見", "返信",
    )

    /** Gaming chat: dense slang and abbreviations, very
     * casual register. */
    val GAMING_WORDS = arrayOf(
        "乙", "草", "ワンチャン", "gg", "ナイス", "助かる",
        "ごめん", "強い", "弱い", "敵", "味方", "リスポーン",
        "回復", "攻撃", "防御", "行く", "来る", "待って",
    )

    /** その他・ビジネス (manual only): scene-neutral
     * business vocabulary — the shared core of the two
     * work genres without either's scene flavour. */
    val MISC_BUSINESS_WORDS = arrayOf(
        "確認", "対応", "連絡", "資料", "申請", "承認",
        "請求", "見積", "納期", "送付", "共有", "依頼",
        "報告", "相談", "調整", "返信", "会議", "契約",
    )

    /** その他・砕け (manual only): light casual vocabulary
     * with neither PRIVATE's intimacy nor SNS's posting
     * slang — forums, comment fields, communities,
     * marketplace messages. */
    val MISC_CASUAL_WORDS = arrayOf(
        "了解", "ありがとう", "ごめん", "すごい", "わかる", "大丈夫",
        "なるほど", "うれしい", "楽しみ", "写真", "映画", "旅行",
        "買い物", "今日", "明日", "昨日", "今夜", "またね",
    )

    /** Boost seeds: generic private vocabulary. */
    val PRIVATE_WORDS = arrayOf(
        "了解", "ありがとう", "ごめん", "お疲れ様", "またね", "楽しみ",
        "美味しい", "写真", "映画", "週末", "旅行", "買い物",
        "電車", "今日", "明日", "昨日", "今夜", "おやすみ",
    )

    /** Boost seeds: casual SNS register — the broken,
     * informal expressions that belong in a post rather
     * than a chat or a work message. */
    val SNS_WORDS = arrayOf(
        "草", "笑", "やばい", "すごい", "わかる", "いいね",
        "おはよう", "おつかれ", "推し", "動画", "投稿", "最高",
        "楽しい", "うれしい", "おめでとう", "がんばれ", "ありがとう", "写真",
    )

    fun wordsFor(category: Category): Array<String> =
        when (category) {
            Category.WORK_CHAT -> WORK_CHAT_WORDS
            Category.WORK_DOCS -> WORK_DOCS_WORDS
            Category.PRIVATE -> PRIVATE_WORDS
            Category.SNS -> SNS_WORDS
            Category.GAMING -> GAMING_WORDS
            Category.MISC_BUSINESS -> MISC_BUSINESS_WORDS
            Category.MISC_CASUAL -> MISC_CASUAL_WORDS
        }

    /** The built-in table's genre for a package, or null
     * when the table does not list it. The MISC genres are
     * deliberately absent here: manual-only by design. */
    fun tableGenre(packageName: String?): Genre? {
        if (packageName == null) return null
        if (packageName in WORK_CHAT_PACKAGES) return Genre.WORK_CHAT
        if (packageName in WORK_DOCS_PACKAGES) return Genre.WORK_DOCS
        if (packageName in PRIVATE_PACKAGES) return Genre.PRIVATE
        if (packageName in SNS_PACKAGES) return Genre.SNS
        if (packageName in GAMING_PACKAGES) return Genre.GAMING
        return null
    }

    /** The built-in table as (packageName, genre) pairs,
     * sorted by package name — the settings screen's
     * initial list. */
    fun knownPackages(): List<Pair<String, Genre>> =
        (WORK_CHAT_PACKAGES.map { it to Genre.WORK_CHAT } +
            WORK_DOCS_PACKAGES.map { it to Genre.WORK_DOCS } +
            PRIVATE_PACKAGES.map { it to Genre.PRIVATE } +
            SNS_PACKAGES.map { it to Genre.SNS } +
            GAMING_PACKAGES.map { it to Genre.GAMING })
            .sortedBy { it.first }

    /** Parses a stored genre name; null for anything else
     * (including an absent value). The pre-split name
     * "WORK" (stored by the two-genre version) is read as
     * WORK_CHAT, its closest successor. */
    fun genreFromName(name: String?): Genre? {
        if (name == "WORK") return Genre.WORK_CHAT
        return Genre.values().firstOrNull { it.name == name }
    }

    private fun Genre.toCategory(): Category? =
        when (this) {
            Genre.WORK_CHAT -> Category.WORK_CHAT
            Genre.WORK_DOCS -> Category.WORK_DOCS
            Genre.PRIVATE -> Category.PRIVATE
            Genre.SNS -> Category.SNS
            Genre.GAMING -> Category.GAMING
            Genre.MISC_BUSINESS -> Category.MISC_BUSINESS
            Genre.MISC_CASUAL -> Category.MISC_CASUAL
            Genre.OTHER -> null
        }

    /**
     * Resolves the boost category for an input target.
     * A user setting for the package wins over the table;
     * the table wins over the time band. Returns null only
     * when the user's setting says OTHER.
     */
    fun resolve(
        packageName: String?,
        userGenres: Map<String, Genre>
    ): Category? {
        if (packageName != null) {
            val user = userGenres[packageName]
            if (user != null) return user.toCategory()
            val table = tableGenre(packageName)
            if (table != null) return table.toCategory()
        }
        return timeBandCategory()
    }

    /**
     * Time-band fallback: weekday daytime (Mon–Fri,
     * 09:00–18:00 local) leans work chat, everything else
     * leans private. Deliberately a two-state band; it
     * only serves apps neither the user nor the table
     * has classified. SNS and GAMING are never guessed
     * from the clock — they are defined by audience
     * structure, which the time of day says nothing
     * about (Quick consult, 2026-12-03).
     */
    private fun timeBandCategory(): Category {
        val cal = Calendar.getInstance()
        val weekday = cal.get(Calendar.DAY_OF_WEEK) in
            Calendar.MONDAY..Calendar.FRIDAY
        val hour = cal.get(Calendar.HOUR_OF_DAY)
        return if (weekday && hour in 9 until 18) {
            Category.WORK_CHAT
        } else {
            Category.PRIVATE
        }
    }
}
