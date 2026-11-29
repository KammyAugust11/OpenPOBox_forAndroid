package net.pitecan.poboxime

/**
 * Segmentation （区切り検知） phase 1: for a long romaji pattern
 * the plain POBox search cannot convert (it searches word by
 * word), split the pattern into 2-3 dictionary-verified pieces
 * and offer the concatenation as a candidate - e.g.
 * "bujiniieta" -> 無事に + 言え + た = 無事に言えた.
 *
 * How it works: every piece is validated by an exact engine
 * search on its reading (the same primitive partial-commit
 * candidates use, generalised from prefixes to all mora spans
 * of the pattern), so a piece exists only if the dictionary
 * really has a word with that reading. Complete tilings of
 * the pattern are enumerated (at most 3 pieces) and ranked by
 * a [SegmentScorer]; the search effort is hard-capped
 * ([MAX_SPAN_SEARCHES] exact searches, pattern length at most
 * [MAX_PATTERN_LENGTH]) so a keystroke stays bounded.
 *
 * The scorer is an interface on purpose: this phase ships a
 * heuristic implementation, but the enumeration only relies
 * on the two scoring methods below, so a learned scorer (a
 * small model scoring pieces and piece counts, e.g. via
 * LiteRT, possibly NPU-backed) can replace
 * [HeuristicSegmentScorer] without touching the search, the
 * enumeration, or the candidate assembly. The seam is this
 * file plus the single call in PoBoxImeService.
 */

/** One dictionary-verified piece of a segmentation. */
data class SegmentPiece(
    val word: String,
    /** The piece's reading: a substring of the typed pattern. */
    val reading: String,
    /** Position of [word] within its span's options (engine order). */
    val rank: Int
)

/** A complete segmentation: [word] is the pieces concatenated. */
data class SegmentedCandidate(
    val word: String,
    val pieces: List<SegmentPiece>,
    val score: Double
)

/**
 * Scores segmentations. Implementations must stay cheap:
 * the enumerator calls [pieceScore] for every piece of every
 * complete tiling it finds.
 */
interface SegmentScorer {
    /**
     * Score of one piece. [index] is the piece's position in
     * the segmentation, [isLast] marks the final piece, and
     * [prev] is the preceding piece (null for the first), so
     * join effects between neighbouring pieces can be scored.
     */
    fun pieceScore(
        piece: SegmentPiece,
        index: Int,
        isLast: Boolean,
        prev: SegmentPiece?
    ): Double

    /** Penalty for a segmentation of [pieceCount] pieces. */
    fun pieceCountPenalty(pieceCount: Int): Double
}

/**
 * Heuristic scorer, tuned against the desktop harness:
 * - longer readings are more specific words: a small bonus
 *   per character beyond the 2-character minimum piece;
 * - a particle piece （に/を/は/が/の...) in a non-final
 *   position is a natural joint: bonus;
 * - a single-hiragana piece right after a kanji+hiragana
 *   piece (言え + た) is the okurigana join: bonus. The
 *   kanji requirement keeps plain kana words (にゅうりょく
 *   + じ) from collecting it;
 * - pieces the dictionary itself ranks lower within their
 *   span cost a little per rank;
 * - every additional piece beyond the first costs a flat
 *   penalty, preferring fewer, longer pieces.
 */
class HeuristicSegmentScorer : SegmentScorer {
    override fun pieceScore(
        piece: SegmentPiece,
        index: Int,
        isLast: Boolean,
        prev: SegmentPiece?
    ): Double {
        var score = 0.4 * maxOf(0, piece.reading.length - 2)
        if (!isLast && piece.word in PARTICLE_WORDS) score += 1.2
        if (prev != null && piece.word.length == 1 &&
            piece.word[0] in 'ぁ'..'ゖ' &&
            prev.word.any { it in '一'..'鿿' } &&
            prev.word.last() in 'ぁ'..'ゖ'
        ) {
            score += 1.5
        }
        score -= 0.3 * piece.rank
        return score
    }

    override fun pieceCountPenalty(pieceCount: Int): Double =
        (pieceCount - 1) * 2.0

    companion object {
        private val PARTICLE_WORDS = setOf(
            "に", "を", "は", "が", "の", "へ", "と", "も", "で", "や", "か",
            "から", "まで", "より", "ほど", "だけ", "しか", "など", "ね", "よ"
        )
    }
}

object Segmenter {
    /** Segmentation engages only at this pattern length or above. */
    const val MIN_PATTERN_LENGTH = 7

    /** ...and not beyond this length (search effort bound). */
    const val MAX_PATTERN_LENGTH = 20

    /** A piece's reading is at least this many romaji characters. */
    private const val MIN_PIECE_LENGTH = 2

    /** ...and at most this many (longer spans are single words' job). */
    private const val MAX_PIECE_LENGTH = 12

    /** Hard cap on exact searches per segmentation run. */
    private const val MAX_SPAN_SEARCHES = 26

    /** Word options kept per span, in engine order. */
    private const val MAX_OPTIONS_PER_SPAN = 4

    /** Composites returned at most. */
    private const val MAX_RESULTS = 3

    private const val MAX_PIECES = 3

    /**
     * Segment [pattern], validating pieces through [searcher]
     * (an exact engine search returning word/reading pairs).
     * Returns up to [MAX_RESULTS] composites, best first.
     */
    fun segment(
        pattern: String,
        scorer: SegmentScorer,
        searcher: (String) -> List<Pair<String, String>>
    ): List<SegmentedCandidate> {
        if (pattern.length !in MIN_PATTERN_LENGTH..MAX_PATTERN_LENGTH) {
            return emptyList()
        }
        if (pattern.any { !it.isLetter() }) return emptyList()
        val bounds = boundaries(pattern) ?: return emptyList()
        val n = pattern.length

        // All boundary-to-boundary spans, earliest start first,
        // longest first within a start: if the search budget
        // runs out, the spans most likely to complete a tiling
        // have been searched already.
        val spanList = ArrayList<Pair<Int, Int>>()
        for (bi in bounds) {
            for (bj in bounds) {
                val len = bj - bi
                if (len in MIN_PIECE_LENGTH..MAX_PIECE_LENGTH) {
                    spanList.add(bi to bj)
                }
            }
        }
        spanList.sortWith(compareBy({ it.first }, { -(it.second - it.first) }))

        val optionsBySpan = HashMap<Pair<Int, Int>, List<SegmentPiece>>()
        val searchCache = HashMap<String, List<SegmentPiece>>()
        var searches = 0
        for ((bi, bj) in spanList) {
            val sub = pattern.substring(bi, bj)
            val cached = searchCache[sub]
            val options: List<SegmentPiece>
            if (cached != null) {
                options = cached
            } else {
                if (searches >= MAX_SPAN_SEARCHES) continue
                searches++
                options = spanOptions(sub, searcher(sub))
                searchCache[sub] = options
            }
            if (options.isNotEmpty()) optionsBySpan[bi to bj] = options
        }
        if (optionsBySpan.isEmpty()) return emptyList()

        // Enumerate complete tilings of 2..MAX_PIECES pieces.
        val results = ArrayList<SegmentedCandidate>()
        val current = ArrayList<SegmentPiece>()
        fun enumerate(pos: Int) {
            if (pos == n) {
                if (current.size in 2..MAX_PIECES) {
                    var score = -scorer.pieceCountPenalty(current.size)
                    for (i in current.indices) {
                        score += scorer.pieceScore(
                            current[i], i,
                            isLast = i == current.lastIndex,
                            prev = if (i > 0) current[i - 1] else null
                        )
                    }
                    results.add(
                        SegmentedCandidate(
                            word = current.joinToString("") { it.word },
                            pieces = ArrayList(current),
                            score = score
                        )
                    )
                }
                return
            }
            if (current.size >= MAX_PIECES) return
            for (bj in bounds) {
                if (bj <= pos) continue
                val options = optionsBySpan[pos to bj] ?: continue
                val reading = pattern.substring(pos, bj)
                for (piece in options) {
                    current.add(piece.copy(reading = reading))
                    enumerate(bj)
                    current.removeAt(current.lastIndex)
                }
            }
        }
        enumerate(0)

        results.sortByDescending { it.score }
        val seen = HashSet<String>()
        val out = ArrayList<SegmentedCandidate>()
        for (r in results) {
            if (seen.add(r.word)) {
                out.add(r)
                if (out.size >= MAX_RESULTS) break
            }
        }
        return out
    }

    /**
     * Word options for one span reading: the exact search's
     * candidates whose dictionary reading equals the span,
     * in engine order. Form variants of the reading (the
     * katakana / half-width / full-width / raw forms the
     * engine generates) are not pieces - a composite is built
     * from dictionary words; the hiragana form stays allowed
     * because it can be a genuine kana dictionary word
     * （する, の, た...), indistinguishable from the fallback.
     * Words without any Japanese character (symbol-table
     * entries like η) are not pieces either.
     */
    private fun spanOptions(
        span: String,
        results: List<Pair<String, String>>
    ): List<SegmentPiece> {
        val variants = formVariantForms(span)
        val options = ArrayList<SegmentPiece>()
        val seen = HashSet<String>()
        for ((word, pat) in results) {
            if (pat != span) continue
            if (word.isEmpty() || !seen.add(word)) continue
            if (word in variants) continue
            if (word.none {
                    it in 'ぁ'..'ゖ' || it in 'ァ'..'ヶ' ||
                        it in '一'..'鿿' || it == 'ー'
                }
            ) {
                continue
            }
            options.add(SegmentPiece(word, span, options.size))
            if (options.size >= MAX_OPTIONS_PER_SPAN) break
        }
        return options
    }

    /** The generated forms of [span] other than the hiragana one. */
    private fun formVariantForms(span: String): Set<String> {
        val hiragana = PoBoxEngine.roma2Kana(span)
        val katakana = StringBuilder()
        for (ch in hiragana) {
            katakana.append(
                if (ch in 'ぁ'..'ゖ') (ch.code + 0x60).toChar() else ch
            )
        }
        // Only a membership test is needed here. The
        // half-width katakana form needs no entry: its
        // characters (U+FF66-U+FF9D) fall outside the
        // Japanese-character ranges spanOptions requires,
        // so such a piece is rejected there.
        val forms = hashSetOf(katakana.toString(), span)
        val fullAscii = span.map { ch ->
            when {
                ch in '!'..'~' -> (ch.code + 0xFEE0).toChar()
                else -> ch
            }
        }.joinToString("")
        forms.add(fullAscii)
        return forms
    }

    /**
     * Mora boundaries of [pattern] as romaji offsets, or null
     * when the pattern does not convert cleanly. A prefix of
     * the pattern is a boundary when Roma2Kana converts it
     * completely (nothing left in romaji) AND the result is a
     * prefix of the full conversion - the same two conditions
     * the cursor split uses, so segment edges always land on
     * syllable boundaries the rest of the IME agrees with.
     * Always contains 0 and the pattern length.
     */
    private fun boundaries(pattern: String): List<Int>? {
        val kana = PoBoxEngine.roma2Kana(pattern)
        if (kana.any { it in 'a'..'z' || it in 'A'..'Z' }) return null
        val bounds = ArrayList<Int>()
        bounds.add(0)
        for (len in 1 until pattern.length) {
            val prefix = pattern.substring(0, len)
            val converted = PoBoxEngine.roma2Kana(prefix)
            if (converted == prefix) continue
            if (converted.any { it in 'a'..'z' || it in 'A'..'Z' }) continue
            if (!kana.startsWith(converted)) continue
            bounds.add(len)
        }
        bounds.add(pattern.length)
        return bounds
    }
}
