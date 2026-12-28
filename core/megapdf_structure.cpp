// Contract 9: document structure (#142, #353, #358, SDD §3.9/§6.2 contract 6).
//
// Two paths, one contract. Every page in the loaded range is read from PDFium's
// FPDF_TEXTPAGE (the same source megapdf_search_page reads, not megapdf_text_load's
// page-level text objects — see megapdf_core.h's contract 9 banner and design §1 item 2, the
// 2026-09-24 staged-design comment on #142), grouped into words, lines, regions and blocks by
// the rules in design §1.2 (the heuristic path, #353), and returned as one reading-ordered,
// page-range-wide snapshot. When the page has a structure tree that passes the trust rule
// (design §1.1, #358, "Tagged path" below), the tree supplies the order and the block kinds
// instead — headings at their tagged level, list items, table rows with cells, figures with
// alt text — and only the character-level rules (words, lines, hyphens, spans) are shared.
// The two are never merged on one page; `source` per page says which ran.
//
// Pipeline, in the order the code below runs it, per page:
//   1. characters (from FPDF_TEXTPAGE) -> words (glyph-gap grouping) -> lines (BuildLines'
//      vertical-centre-overlap rule, reused at word granularity)
//   2. furniture candidates set aside (top/bottom-band lines, matched across the range)
//   3. body size over the whole range (character-weighted modal size)
//   4a. tagged page (unless MEGAPDF_STRUCTURE_HEURISTIC_ONLY): the structure tree's elements,
//       depth-first, become blocks; characters reach them through marked-content IDs
//   4b. otherwise, remaining lines -> reading order, by recursive XY-cut
//   5. reading order -> blocks: headings, list items, paragraphs (hyphen-joining; a
//      trailing paragraph for rotated/unclassified text)
//   6. figures (image page objects) and form fields (contract 3) spliced into the order
//   7. per-page confidence
// then a whole-range pass assigns heading levels (heuristic pages only; tagged levels are
// the tree's) and cross-page paragraph continuation.
//
// Every numeric threshold below is a single named constant with a comment saying whether it
// is design §1.2's own stated value (this phase has not run the corpus battery; #354 does
// that) or an implementation choice the design left unstated (span segmentation, style
// detection — below the design's level of description).

#include "megapdf_core.h"
#include "megapdf_core_internal.h"
#include "megapdf_font_names.h"
#include "megapdf_letters.h"

#include "fpdf_edit.h"
#include "fpdf_structtree.h"
#include "fpdf_text.h"
#include "fpdfview.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <map>
#include <memory>
#include <new>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

using megapdf_internal::IsCancelled;
using megapdf_internal::Lock;
using megapdf_internal::PageHandle;
using megapdf_internal::PageTurns;
using megapdf_internal::PageUnit;
using megapdf_internal::SetLastError;
using megapdf_internal::ToCropPoint;
using megapdf_internal::ToCropRect;

using U16 = std::vector<unsigned short>;

// ---------------------------------------------------------------------------
// Named, corpus-tuned constants (design §1.2).
// ---------------------------------------------------------------------------

// Words: gap > kWordGapEm ends a word. Design §1.2 states 0.2 em; #363's corpus-scale
// investigation (2026-09-24) found that value does not survive contact with
// FPDFText_GetLooseCharBox's real-world behaviour: measured over a sample of the pdf-test
// corpus, the loose-box gap between two CONSECUTIVE characters of the SAME text run (same
// page object, weight, italic, mono and font size -- not a style change, not a different
// line) exceeded 0.2 em for tens of thousands of character pairs per few hundred documents,
// with a median just above the threshold (~0.31 em) and a long tail. Comparing every
// "invented" excess token (present in the heuristic output but nowhere in FPDFText_GetText
// for that page, per #354's measure 1) against the page's own raw token stream showed 100%
// of them are a SUBSTRING of some real raw token -- i.e. this is real single words being
// chopped into multiple fragments by exactly this test, not fabricated or duplicated text.
// A controlled sweep (kWordGapEm alone, `structure_check diag`, #363) found F1 improving
// from 0.962 to 0.987 by 0.8 em with sharply diminishing returns beyond it (1.5 em: 0.988),
// and the reverse-direction mismatch (raw tokens with no heuristic match) *falling* at every
// step rather than rising, i.e. no sign this trades over-splitting for over-merging. 0.8 is
// therefore a corpus-measured recalibration of design's own constant for the box
// representation actually in use, not a free hyperparameter tweak: the file header's own
// note that these values await #354's corpus battery is exactly what ran here. A further,
// smaller contributor (same-run characters split by the baseline test despite a normal
// horizontal gap) was investigated in a follow-up round -- see the kBaselineEm/
// kSuperscriptGapEm comment just below.
constexpr double kWordGapEm = 0.8;
// #363 follow-up (2026-09-24): the baseline test itself (BuildWords, below) also splits some
// same-run pairs that pass the word-gap test above. `structure_check diagbaseline`'s corpus
// evidence found that residual population dominated -- roughly 9 in 10 of a 500-document
// sample's 2,011 such pairs -- by a coincidentally small (often NEGATIVE) horizontal gap
// between the last character of one line and the first of a wholly unrelated next line or
// paragraph, not a genuine same-word offset: matrix skew measured EXACTLY zero on every one
// of them (ruling out a rotated line outright) and font size was within 5% on 78% (ruling out
// a classic shrink-based superscript as the dominant cause). The baseline test is CORRECTLY
// keeping those apart; the prior round's broad loosening attempts mostly admitted more of
// that false-join majority, which is why they under-delivered, and comparing against the
// word's start instead of its immediate predecessor (widening the effective net further)
// actively hurt F1. A narrow minority is different in kind: a genuinely TIGHT forward gap (a
// coincidental different-line proximity is never this tight -- it clusters at 0.2-0.8 em or
// is negative) together with a moderate vertical offset, which the two constants below admit
// as the same word without touching the majority case above.
constexpr double kBaselineEm = 0.35;
constexpr double kSuperscriptGapEm = 0.2;     // tight forward gap only -- a letter-spacing range, not kWordGapEm's line-proximity range.
constexpr double kSuperscriptOffsetEm = 1.0;  // vertical offset ceiling for that tight-gap case only.
constexpr double kLineCentreOverlapFactor = 0.5;        // Lines: BuildLines' own constant, reused (megapdf_core.h:292-295).
constexpr double kLineSplitFontSizeFactor = 2.0;        // ...and its horizontal-gap line split, mirrored.
constexpr double kMarkerTabMaxEm = 6.0;                 // #836: ...except after a list marker, whose tab may be this wide.

constexpr int kMaxCutDepth = 3;                                // XY-cut depth.
constexpr double kHorizontalBandPitchFactor = 1.5;             // a horizontal gap > 1.5x median pitch cuts.
constexpr double kVerticalGutterEm = 1.5;                      // a full-height gutter > 1.5 em cuts.
constexpr int kVerticalGutterMinLines = 4;                     // ...over a region of >= 4 lines.
constexpr int kMaxVerticalCuts = 3;                            // more than 3 -> row-by-row, confidence penalty.

constexpr double kHeadingSizeRatio = 1.15;                     // size >= 1.15x body is a heading on size alone.
constexpr double kHeadingBoldColumnWidthFactor = 0.70;         // a bold-at-body heading is < 70% of its column width.
constexpr double kHeadingBoldGapPitchFactor = 0.6;             // ...followed by a gap >= 0.6x line pitch.
constexpr int kHeadingMaxLines = 3;                            // a longer group is a paragraph.
constexpr int kMaxHeadingLevel = 6;

// #375: the bold-at-body-size heading rule above over-fires on tabular/invoice/statement
// documents -- table column headers, address fragments, dollar values, form-field labels all
// pass "bold, <= body size, narrower than 70% of the column, followed by a gap" just as
// easily as a genuine subheading does. tools/structure-check headingdiag's corpus-scale
// diagnosis (#375's PR description has the full numbers) found the column-width test alone
// (this rule's only existing per-region signal) does not separate the two cases -- a real
// two-column article's subheading and an invoice's table-cell label both sit in a narrow
// leaf the XY-cut produced -- and neither does the issue's own suggested XY-cut-multi-column
// proxy on its own: a coordinator hand-read of 25 corpus documents found the same over-firing
// on a single-column forwarded-email header block and a label/value form summary, neither one
// a multi-column layout by any column-count definition.
//
// What the diagnosis DID find, corpus-wide: a genuine heading is a rare, isolated structural
// marker (this issue's own legal-contract counter-example -- 3 correct headings out of 137
// lines, none adjacent to another); a false positive from this rule overwhelmingly comes
// stacked with others of its own kind, back-to-back in the page's own content stream, with
// nothing else between them -- a table's column of cells, a forwarded email's header block, a
// form's label/value list. kHeadingRunSuppressThreshold names how many back-to-back
// bold-at-body HEADING candidates it takes before DemoteFalsePositiveHeadingRuns (below)
// stops trusting the rule for that whole run: 2, not 3 -- the coordinator's own form-summary
// example ("Status" then "No", two lines) is a run of exactly two, and the corpus data shows
// no meaningful population of genuine two-heading-with-nothing-between-them runs to protect
// (a real document almost always puts body text, not another same-size bold line, right after
// a heading). kHeadingNumericLikeSuppressed is independent of run length: no genuine section
// heading is pure digits/currency/punctuation with no letter in it at all, so a single
// numeric-like bold-at-body candidate is demoted even when it stands alone (the diagnosis
// found isolated numeric-like false positives -- a lone dollar figure or account number
// classified as a heading with nothing else nearby to cluster it into a run).
constexpr size_t kHeadingRunSuppressThreshold = 2;

constexpr double kParagraphPitchFactor = 1.4;                  // consecutive lines within 1.4x median pitch.
constexpr double kParagraphLeftEdgeToleranceEm = 1.0;          // left edges within 1 em: same paragraph.
constexpr double kParagraphIndentEm = 1.0;                     // indent >= 1 em starts a new paragraph.
constexpr double kParagraphGapPitchFactor = 1.5;               // gap >= 1.5x pitch ends a paragraph.
// #496: a paragraph whose FIRST line is indented and whose later lines return to the margin
// (a typeset body paragraph) has its second line this far or less to the LEFT of its first. The
// UN document that measured it indents the first line 2.4 em; 4 em covers a 1.27 cm indent at
// 10 pt (3.6 em), which is where word processors put it by default. Beyond that the second line
// is a different thing (a hanging outdent, a new column), not the rest of the same paragraph.
constexpr double kFirstLineIndentMaxEm = 4.0;
// Not in design §1.2: "median pitch" is measured from the page's own lines, so a page whose
// every line sits in isolation (a form, a list of one-line fields — `doubled.pdf`'s six
// unrelated single lines, each 40 pt apart, is the fixture that found this) has no small
// pitch on it to be the outlier against, and the median IS the isolated gap, so nothing
// merges that should not, but nothing SHOULD merge either — every "paragraph" candidate then
// measures within its own (large) median and wrongly reads as one block. Ordinary single
// line spacing is rarely more than about 2x the font size in practice, so block-grouping
// caps the pitch it compares against at that multiple of the body size, never trusting a
// bigger page-median than that. #354's corpus measurement may move the multiple; it does not
// remove the need for some absolute anchor alongside the page-relative one design §1.2 gives.
constexpr double kMaxSingleLinePitchToBodySizeRatio = 1.5;

constexpr double kListMarkerGapEm = 0.5;                       // marker -> body text gap >= 0.5 em.
// #664: the same gap for a marker that can only be a marker. 0.5 em was chosen to be wider
// than an ordinary word space, so that a dash or an ordinal in running prose is not read as a
// list -- a test an unambiguous bullet glyph does not need, and fails on real documents. The
// 184-item laser-welder manual in the private corpus sets its bullet-to-text gap at 0.235-0.463
// em (measured over its first 20 items, mean 0.33), so 63 of its items missed the bar on the
// gap alone even once the glyph was recognised. This only has to be wide enough to tell a
// marker followed by text from one glyph abutting the next.
constexpr double kGlyphMarkerGapEm = 0.15;
constexpr double kListDepthClusterEm = 1.0;                    // marker x-clusters, 1 em tolerance.

constexpr double kFurnitureBandFraction = 0.08;                // top/bottom 8% of the page.
constexpr int kPageNumberRunPages = 3;                         // #837: this many pages counting up by 1...
constexpr size_t kPageNumberMaxWords = 3;                      // ...in a first or last line this short.
constexpr size_t kBracketColumnMin = 3;                        // #843: this many lone ")" in a column are a border...
constexpr double kBracketColumnEdgeEm = 0.5;                   // ...at one left edge...
constexpr double kBracketColumnStepEm = 3.0;                   // ...no further apart than this.
constexpr double kLayoutPhraseGapEm = 1.0;                     // #882: up to this, a gap is a word space, stretched or not.
constexpr size_t kSignatureRuleMin = 5;                        // #843: underscores that make a line to sign on...
constexpr double kSignatureRuleEm = 2.5;                       // ...and how far under it the name may stand.

// #382: a reported font size below this never votes for the body size. Char::font_size is the
// raw Tf operand (times the page unit), NOT the size the glyph is drawn at -- a producer that
// writes `/F 0.01 Tf` and scales through Tm reports a size that ComputeBodySize's 0.5 pt
// rounding turns into exactly 0, and a modal bucket of 0 made `line_size >= 1.15 * 0` true
// for every line on the page: hundreds of HEADING blocks per document (#375's "1,000+
// spurious headings" shape, found by `structure_check headingdiag` on 17 of 4,263 corpus
// documents). `structure_check bodysizediag` over the full corpus (4,084 documents opened,
// 26.9M characters; #382's PR has the whole table) measured what those sizes are: 193K
// characters report under 0.25 pt, none of them in an invisible render mode (so not the
// hidden-OCR-layer guess the issue made), 84% of them drawing under 4 pt even with their text
// matrix applied and the rest at 6-14 pt -- microtext and matrix-scaled runs, never a page's
// body; only 1,557 characters in the whole corpus report between 0.25 pt and 1 pt, and no
// document's modal bucket is 0.5 pt, so a floor at 1 pt changes exactly those 17 documents'
// body size and no other's. Such characters still become blocks (design §1 item 8); they
// simply cannot be the size everything else is measured against. When NOTHING on the range
// clears the floor (6 of the 17), the body size falls back to ComputeBodySize's existing 12 pt
// default, and the sub-floor lines measure as ordinary body text against it (size_ratio near
// 0, never a size-based heading). After the change those 17 documents produce 1,084 HEADING
// blocks among 15,204 and no page with a run of 50 or more (110 such pages before).
constexpr double kBodySizeFloorPt = 1.0;

constexpr double kFigureMinAreaCm2 = 1.0;                      // image objects smaller than this are not figures.
constexpr double kPointsPerCm = 72.0 / 2.54;

// Confidence penalties (design §1 item 6): the design's three fixed deductions. The fourth
// ("minus the share of characters left in no block") is proportional, so there is no fixed
// number to name for it — see ComputeConfidence() below.
constexpr int kConfidenceTooManyColumnsPenalty = 30;
constexpr int kConfidenceRotatedTextPenalty = 30;
constexpr double kConfidenceRotatedTextShare = 0.10;
constexpr int kConfidenceOverlapPenalty = 20;

// #384 mitigation: a fourth deduction, same scale/mechanism as the three above (one fixed,
// named, one-strike-per-page penalty), for a page whose heuristic reading order takes an
// implausible jump between two adjacent blocks -- see HasImplausibleReadingOrderJump()'s own
// comment for the exact geometric test. Grounded in a corpus-scale sweep (#384/#387's
// prevalence measurement, extended with tools/structure-check's MaxBackwardJumpUnits over the
// full personal corpus, /mnt/pdf-test: 4,084 documents opened ok, 17,388 tau_ref-measured
// pages): pages with NO qualifying jump scored tau_ref < 0.9 (the reading-order-quality line
// #354 already uses) at 21.6%, in line with the corpus's own 21.8% baseline, while pages with
// a jump at or above kConfidenceReadingOrderJumpBodySizes scored below that line 36.7% of the
// time (578 pages, 3.3% of all measured pages) -- a real, sizeable lift (a much looser 0.5x
// cutoff gives only 27.8%, barely above baseline; the lift keeps climbing at 3x/5x but the
// flagged population shrinks further, so 2x sits at the point of real, not marginal,
// separation), comparable in magnitude to #387's own sparsest-decile finding (37.2%). This is
// a distinct population from that sparsest-decile one, not a re-discovery of it: of the pages
// this flags, only 5.4% are also in the corpus's sparsest quartile by token count (vs. 25.2%
// of all pages) -- i.e. this signal is not, in practice, just another way of saying "short
// page" (the false-positive class #384's own review worried about), it independently finds a
// real, comparably-sized population of bad-reading-order pages via geometry alone. Reusing
// kConfidenceOverlapPenalty's point value rather than inventing a new number: both are "a
// geometric implausibility on this page", the same class of signal design §1 item 6 already
// covers.
constexpr int kConfidenceReadingOrderJumpPenalty = kConfidenceOverlapPenalty;
constexpr double kConfidenceReadingOrderJumpBodySizes = 2.0;
// Two blocks count as "the same column" (a jump between them is eligible for the penalty
// above) only when their horizontal extents overlap by more than this fraction of the
// narrower block's width -- otherwise the jump is exactly the ordinary column-to-column or
// page-to-page transition #384 asks this mitigation NOT to penalize, however large the jump.
constexpr double kReadingOrderJumpOverlapFrac = 0.3;

// #358, design §1.1's trust rule. A page's structure tree is used only when at least this
// share of the page's real characters lands in a tree element of a known type (or in an
// /Artifact sequence, which is outside the tree by definition -- furniture) AND the tree's
// depth-first order visits no marked-content ID twice; otherwise the page falls back to the
// heuristic path with its confidence capped at kTaggedFallbackConfidenceCap. Design §1.1
// states 0.9; the corpus measurement behind keeping (or moving) it is in #358's PR: the
// battery reports coverage and each path's order agreement with poppler per tagged page, so
// the value is the coverage below which the tree's order agrees with poppler LESS than the
// heuristic's does. A tree with any duplicate reference is not "slightly worse", it is not a
// reading order at all (some content would be read twice), hence the separate hard rule.
constexpr double kTaggedMinCoverage = 0.90;
constexpr int kTaggedFallbackConfidenceCap = 80;
// A page needs at least this many real characters before the coverage ratio means anything;
// below it the tree is used whenever it covers every character there is (a title page with
// one tagged word should not fall back over a single stray untagged glyph, nor be trusted
// because 1 of 1 is 100%).
constexpr int kTaggedMinCharsForRatio = 10;
constexpr int kTaggedMaxDepth = 64;   // structure-tree recursion guard (a malformed /K loop)

// Implementation choices below design §1.2's level of description:
constexpr double kFontSizeSpanToleranceRatio = 0.02;   // +-2%: two adjacent same-style runs count as one span.
constexpr double kCoveringImageMinArea = 0.9;          // #878: a picture over this much of the page hides the text under it.
constexpr int kBoldWeightThreshold = 600;              // FPDFText_GetFontWeight >= this is bold (400 normal, 700 bold).
constexpr unsigned int kFontDescriptorItalicFlag = 0x40;      // PDF 1.7 Table 123, bit 7.
constexpr unsigned int kFontDescriptorFixedPitchFlag = 0x1;   // ...bit 1.
constexpr double kRotationSkewTolerance = 0.02;        // FS_MATRIX b/c beyond this (relative to a) is "rotated".

constexpr unsigned int kSoftHyphen = 0x00AD;
constexpr unsigned int kHyphenMinus = 0x002D;
constexpr unsigned int kHyphenChar = 0x2010;

// Bullet code points design §1.2 names explicitly, plus the Symbol/ZapfDingbats bullets Word
// and LibreOffice are documented to export via their PDF ToUnicode CMap into the Private Use
// Area (Symbol and ZapfDingbats have no natural Unicode bullet of their own). U+F0B7 is the
// common, well-documented case (Symbol's bullet, code 0xB7 in Symbol's built-in encoding);
// U+F0A7 is LibreOffice's own square-bullet export through the same mechanism.
//
// #664 is the census the comment here used to anticipate. Scanning the private corpus for
// line-leading single-character words found two documents whose every list comes out as prose
// for no reason but a missing code point, and both are ordinary glyphs no producer could mean
// as anything else:
//
//   U+25CF BLACK CIRCLE   184 items, T700w_Manual.pdf      (1 of 184 classified before this)
//   U+2610 BALLOT BOX     100 items, Rain Contingency.pdf  (0 of 100 classified before this)
//
// Those two are measured. The rest below are their immediate repertoire siblings — the
// geometric-shape and ballot-box fills and outlines, and the dingbat bullets a Wingdings or
// ZapfDingbats list exports to — added with them because a producer picking the hollow square
// over the filled one is making a typographic choice, not a semantic one, and splitting the
// family would leave the same bug waiting behind the next document. None of them is ever a
// letter or a digit, so widening here cannot change how prose is read; the corpus run on #664
// confirms that (see the issue for the before/after counts).
bool IsBulletCodepoint(unsigned int cp) {
    switch (cp) {
        case 0x2022: case 0x25E6: case 0x25AA: case 0x2013: case 0x2014: case 0x00B7:
        case '*': case '-':
        case 0xF0B7: case 0xF0A7:
        // Geometric shapes used as bullets (U+25A0 block): filled and hollow squares, small
        // squares, triangles pointing right, circles. U+25CF is the measured one.
        case 0x25A0: case 0x25A1: case 0x25AB: case 0x25B6: case 0x25B8: case 0x25BA:
        case 0x25CB: case 0x25CF: case 0x25D8: case 0x25D9:
        // Ballot boxes, as a checklist's bullets. U+2610 is the measured one; a list whose
        // items are already ticked or crossed is the same list.
        case 0x2610: case 0x2611: case 0x2612:
        // Bullet-family punctuation: hyphen bullet, and the two-dot/four-dot punctuation
        // LibreOffice exports for its own list levels.
        case 0x2043: case 0x204C: case 0x204D:
        // Operators producers reach for as small bullets (bullet operator, ring operator).
        case 0x2219: case 0x2218:
        // Dingbat bullets (ZapfDingbats/Wingdings): arrowheads, stars, diamonds, and the
        // check and cross marks a checklist uses as its marker.
        case 0x27A2: case 0x279E: case 0x2794: case 0x2726: case 0x2727: case 0x2756:
        case 0x2713: case 0x2714: case 0x2717: case 0x2718:
        // More of the same Symbol/Wingdings PUA exports as U+F0B7/U+F0A7 above: Wingdings'
        // own filled square and the open and filled circles of its list levels.
        case 0xF06C: case 0xF071: case 0xF0A8:
            return true;
        default:
            return false;
    }
}

// #664: a bullet glyph that cannot be anything else at the start of a line, as against the
// members of the set above that genuinely occur in prose -- '-', '*', the en and em dashes,
// the middle dot, and the two ring/bullet operators a formula uses. The distinction exists
// only to set how wide the gap to the body text has to be (kListMarkerGapEm below): a lone
// filled circle followed by text is a list item at any gap, while "-- as it happens --" is
// not, so the ambiguous ones keep the strict bar.
bool IsUnambiguousBulletCodepoint(unsigned int cp) {
    switch (cp) {
        case '*': case '-': case 0x2013: case 0x2014: case 0x00B7: case 0x2219: case 0x2218:
            return false;
        default:
            return IsBulletCodepoint(cp);
    }
}

bool IsRomanLetter(unsigned int cp) {
    const unsigned int lower = (cp >= 'A' && cp <= 'Z') ? cp + 32 : cp;
    return lower == 'i' || lower == 'v' || lower == 'x' || lower == 'l' || lower == 'c' || lower == 'd' || lower == 'm';
}
bool IsAsciiDigit(unsigned int cp) { return cp >= '0' && cp <= '9'; }
bool IsAsciiLetter(unsigned int cp) { return (cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z'); }

bool IsWhitespaceCp(unsigned int cp) {
    return cp == ' ' || cp == '\t' || cp == '\r' || cp == '\n' || cp == 0x00A0 || cp == 0x2028 || cp == 0x2029 ||
           (cp >= 0x2000 && cp <= 0x200B) || cp == 0x202F || cp == 0x205F || cp == 0x3000;
}

// design §1.2 "Lists": a single bullet glyph, or an ordinal — \d+[.)], [a-zA-Z][.)], a roman
// numeral + [.)], or (\d+) — as the WHOLE marker word (the gap to body text is the caller's).
bool IsListMarker(const std::vector<unsigned int>& cps) {
    if (cps.empty()) return false;
    if (cps.size() == 1) return IsBulletCodepoint(cps[0]);
    if (cps.front() == '(' && cps.back() == ')' && cps.size() >= 3) {
        bool digits = true;
        for (size_t i = 1; i + 1 < cps.size(); i++) {
            if (!IsAsciiDigit(cps[i])) { digits = false; break; }
        }
        if (digits) return true;
    }
    const unsigned int last = cps.back();
    if (last != '.' && last != ')') return false;
    const size_t body_len = cps.size() - 1;
    if (body_len == 0) return false;
    bool all_digits = true, all_roman = true;
    for (size_t i = 0; i < body_len; i++) {
        if (!IsAsciiDigit(cps[i])) all_digits = false;
        if (!IsRomanLetter(cps[i])) all_roman = false;
    }
    if (all_digits) return true;
    if (body_len == 1 && IsAsciiLetter(cps[0])) return true;
    if (all_roman) return true;
    return false;
}

// #664: a single character that is a word in its own right in one of our three locales, so it
// can stand alone at the start of a line as prose. The letter-marker rule below must never
// fire on one of these, because "A " and "I " really do begin English sentences and « y » and
// « à » begin French ones. Everything else -- 'l' is the case #664 reports -- is not a word,
// which is what makes a repeated one evidence of a marker.
bool IsPlausibleSingleLetterWord(unsigned int cp) {
    switch (cp) {
        case 'a': case 'A':          // English article; French verb ("il a")
        case 'i': case 'I':          // English pronoun
        case 'y': case 'Y':          // French pronoun ("il y a")
        case 0x00E0: case 0x00C0:    // a-grave: French preposition
        case 'o': case 'O':          // vocative O, and a lone O is read as a word often enough
            return true;
        default:
            return false;
    }
}

U16 EncodeUtf16(const std::vector<unsigned int>& cps) {
    U16 out;
    out.reserve(cps.size());
    for (unsigned int cp : cps) {
        if (cp > 0xFFFF && cp <= 0x10FFFF) {
            const unsigned int v = cp - 0x10000;
            out.push_back(static_cast<unsigned short>(0xD800 + (v >> 10)));
            out.push_back(static_cast<unsigned short>(0xDC00 + (v & 0x3FF)));
        } else {
            out.push_back(static_cast<unsigned short>(cp));
        }
    }
    return out;
}

// ---------------------------------------------------------------------------
// Characters, words, lines (per page)
// ---------------------------------------------------------------------------

struct Char {
    unsigned int unicode = 0;
    double l = 0, b = 0, r = 0, t = 0;                    // crop space, the advance box (#873; ReadChars), else the
                                                            // tight ink box when PDFium has no font metrics for it
    double loose_l = 0, loose_r = 0;                       // crop space, the advance box (#873), else
                                                            // FPDFText_GetLooseCharBox (word-gap test)
    double loose_t = 0, loose_b = 0;                       // ...its top/bottom, needed only for #363's
                                                            // rotation-aware BuildWords (a rotated box's
                                                            // leading corner along the advance is not always
                                                            // the one loose_l/loose_r alone would pick).
    double origin_x = 0, origin_y = 0;   // crop space
    double font_size = 0;                // crop space points: the size the glyph is actually DRAWN at.
                                          // #496: FPDFText_GetFontSize hands back the raw Tf operand, which
                                          // is only the drawn size when the text matrix carries no scale of
                                          // its own. A producer that writes `/F 1 Tf` and puts the 10 in Tm
                                          // reports 1 for 10 pt text -- measured on a 190-page UN document
                                          // whose every one of 400,000+ characters does exactly that (mean
                                          // Tf 1.000, mean drawn em 10.0), against a sibling document in the
                                          // same corpus that reports 9.914 with a unit matrix. #382 hit the
                                          // same thing from the other end (its kBodySizeFloorPt comment
                                          // describes `/F 0.01 Tf` scaled through Tm) and floored the
                                          // symptom; this is the size itself, so every page-space consumer
                                          // below -- BuildLines' line split, ComputeBodySize, LineFontSize,
                                          // LineStartsListItem, the span's own reported font_size -- gets a
                                          // number that is in the same space as the box coordinates it is
                                          // compared against. `text_em` below keeps the raw operand for the
                                          // one caller that genuinely needs it.
    double text_em = 0;                  // the raw Tf operand times the page unit -- the em in this
                                          // character's OWN text space, which is the space #363's
                                          // rotation-aware BuildWords does its gap/baseline arithmetic in
                                          // (see the Char::mat_a comment). Page-space `font_size` is wrong
                                          // there by exactly the matrix scale that BuildWords' `inv` has
                                          // already divided out.
    // The linear (rotation/scale, no translation) part of FPDFText_GetMatrix, unscaled -- #363's
    // rotation-aware BuildWords inverts this to map a page-space gap/baseline test into this
    // character's own text space, where its advance runs along local +x and font_size (above) is
    // genuinely the em, whether or not the character is rotated. Defaults to the identity so a
    // character PDFium fails to hand back a matrix for behaves exactly as the old page-space code
    // did (identity's inverse is itself).
    double mat_a = 1, mat_b = 0, mat_c = 0, mat_d = 1;
    int object_index = -1;               // the page-level text object, -1 for a form-XObject run
    bool bold = false, italic = false, mono = false;
    bool rotated = false;
    // PDFium inserted at least one generated character (a space or a CR/LF pair) between
    // this character and the previous real one, so it judged this NOT a continuation of the
    // same run even when the two sit close together geometrically — found on the #98
    // schematic, whose producer draws every glyph as its own text-showing object: PDFium
    // generates a CR/LF between consecutive same-line, same-object-boundary characters, and
    // its own FPDFText_FindNext (and so search parity, design §2 bar 2) never matches across
    // one. Design §1.2 says a generated character's TEXT is ignored ("spacing is ours"); this
    // is the read that its BREAK is not — PDFium already decided these are not one run.
    bool preceded_by_break = false;
    // FPDFText_IsHyphen(tp, i): PDFium's own judgement that this character is a hyphen at a
    // line-wrap point. Found necessary, not optional: for such a character
    // FPDFText_GetUnicode returns 2, not the hyphen's real code point (measured on this
    // fixture's own "hyphen-" / "ISO-" lines — U+002D read back as U+0002 both times), so
    // BuildPieces' hyphen-joining test cannot rely on the unicode value alone.
    bool is_hyphen = false;
    // #358: the marked-content ID of this character's text object (FPDFPageObj_GetMarkedContentID,
    // -1 when unmarked) — how the structure tree's elements find their characters — and whether
    // that object sits inside an /Artifact marked-content sequence (pagination, layout and page
    // artifacts are outside the tree by definition; the tagged path treats them as furniture).
    int mcid = -1;
    bool artifact = false;
    // #358: set by the tagged path on characters under a /Link element (MEGAPDF_SPAN_LINK).
    bool link = false;
    // #514: the family name PDFium reports for this character's font, interned into the owning
    // PageWork's `fonts` set so this is 8 bytes per character and not a string per character --
    // a 190-page corpus document has over 400,000 of these, and contract 9's own memory budget
    // (the #514 spike's criterion 3) is measured. nullptr when PDFium names no font. Interning
    // also makes "same family" a pointer comparison, which is what SliceIntoSpans needs.
    const std::string* font = nullptr;
};

// A run of consecutive (PDFium's own character order) real characters joined while the
// glyph-box gap stays within kWordGapEm of the font size (design §1.2 "Words"). Indices are
// into the owning PageWork's `chars`.
struct Word {
    std::vector<int> chars;
    double l = 0, b = 0, r = 0, t = 0;
    double font_size = 0;
};

struct Line {
    std::vector<int> words;   // indices into PageWork::words, left to right
    double l = 0, b = 0, r = 0, t = 0;
};

// #472: THE LAYOUT FRAME.
//
// Contract 9 lays a page out in crop space — the frame the reader sees, which #439 made every
// reported rectangle turn with. Two of its tests are direction-sensitive: BuildWords measures a
// gap along the advance axis, and BuildLines clusters on a vertical centre and then sorts on a
// left edge. Both are right when the page's text advances along crop +x, which is the ordinary
// case and also the case of a page whose content was authored sideways precisely so that
// /Rotate turns it upright.
//
// They are wrong when a page's text advances along some other crop-space axis — content drawn
// upright and then turned by /Rotate, which is what qpdf's own page-rotation fixtures do and
// what #472 reported: at 180 the advance runs backwards, so a line's words sort into reverse
// order, and at 90 or 270 the gap is measured across the axis the text advances along, so every
// word splits off alone and the spaces between them vanish.
//
// The fix is to lay such a page out in the frame its own text reads in, then put the turn back
// before reporting. Crucially the frame is derived from THE TEXT, not from /Rotate: a page whose
// content is already upright in crop space keeps a frame of 0 whatever its /Rotate says, and so
// does a page of mixed orientations — an overlay or a stamp turned one way over body text turned
// another — where no single frame is right and crop space, which is what the reader sees, stays
// the least wrong choice. Only a page that is overwhelmingly one non-zero direction turns.
struct PageFrame {
    int turns = 0;    // quarter turns clockwise to undo for layout, 0-3
    double w = 0;     // the page's crop width with that turn undone, in points
    double h = 0;     // ... and its height
};

// Crop -> layout. The same switch megapdf_core.cpp's InPoint uses, on points already scaled.
void UnturnPoint(const PageFrame& f, double x, double y, double* out_x, double* out_y) {
    switch (f.turns) {
        case 1:  *out_x = f.w - y; *out_y = x;       break;
        case 2:  *out_x = f.w - x; *out_y = f.h - y; break;
        case 3:  *out_x = y;       *out_y = f.h - x; break;
        default: *out_x = x;       *out_y = y;       break;
    }
}
// Layout -> crop. The same switch OutPoint uses, likewise.
void TurnPoint(const PageFrame& f, double x, double y, double* out_x, double* out_y) {
    switch (f.turns) {
        case 1:  *out_x = y;       *out_y = f.w - x; break;
        case 2:  *out_x = f.w - x; *out_y = f.h - y; break;
        case 3:  *out_x = f.h - y; *out_y = x;       break;
        default: *out_x = x;       *out_y = y;       break;
    }
}
// Both corners turn and the result is normalised, because a turn swaps which corner is which —
// the same reason megapdf_core.cpp's SpaceRect normalises.
megapdf_rect TurnedRect(const PageFrame& f, const megapdf_rect& r, bool forward) {
    double ax, ay, cx, cy;
    if (forward) { TurnPoint(f, r.left, r.bottom, &ax, &ay);   TurnPoint(f, r.right, r.top, &cx, &cy); }
    else         { UnturnPoint(f, r.left, r.bottom, &ax, &ay); UnturnPoint(f, r.right, r.top, &cx, &cy); }
    return megapdf_rect{(std::min)(ax, cx), (std::min)(ay, cy), (std::max)(ax, cx), (std::max)(ay, cy)};
}
megapdf_rect ToLayoutRect(const PageFrame& f, const megapdf_rect& r) { return TurnedRect(f, r, false); }
megapdf_rect ToReportedRect(const PageFrame& f, const megapdf_rect& r) { return TurnedRect(f, r, true); }

// A character's advance direction in CROP space, as a quarter turn (0 = crop +x, 1 = +y, and so
// on), or -1 when it is not within kFrameAxisTolerance of an axis. The character's own matrix is
// page-space (FPDFText_GetMatrix does not turn with /Rotate), so the page's turn composes onto it
// -- that composition is the whole of the mismatch #472 is about.
constexpr double kFrameAxisTolerance = 0.25;   // |off-axis| / |along-axis| for "this is that axis"

int AdvanceQuarter(const Char& c, int page_turns) {
    // The text matrix's own advance (its +x column), then the page's turn on top of it.
    double dx = c.mat_a, dy = c.mat_b;
    for (int i = 0; i < page_turns; i++) { const double t = dx; dx = dy; dy = -t; }
    const double ax = std::fabs(dx), ay = std::fabs(dy);
    if (ax >= ay) {
        if (ax <= 1e-9 || ay > kFrameAxisTolerance * ax) return -1;
        return dx >= 0 ? 0 : 2;
    }
    if (ay <= 1e-9 || ax > kFrameAxisTolerance * ay) return -1;
    return dy >= 0 ? 1 : 3;
}

// The share of a page's characters that must agree before the page is laid out in their frame.
// Deliberately high: a frame is a page-wide decision, and getting it wrong on a mixed page costs
// more than leaving a uniformly turned page in crop space would.
constexpr double kFrameDominantShare = 0.9;

// #482: VERTICAL WRITING (tb-rl) IS A FRAME, TOO.
//
// AdvanceQuarter above reads a character's own GLYPH matrix, which is the right signal for
// #472's case (content drawn upright and turned by /Rotate: every glyph's matrix says so). It
// is the wrong signal for Japanese/Chinese vertical writing, where the glyphs stay upright —
// their matrix is the identity — and it is the ORIGIN that steps down the page, one em at a
// time, column by column from the right edge to the left. #451 already taught BuildWords to
// recognise that shape one character pair at a time, so the words come out whole; but BuildLines
// clusters words on a vertical centre and sorts them on a left edge, and the XY-cut cuts
// horizontal bands before vertical gutters, so the page above that is still read as if it were
// horizontal: every column lands in one enormous "line" sorted LEFT TO RIGHT — the exact reverse
// of the order a tb-rl page is read in.
//
// Measured on 18 generated vertical-Japanese documents (39 pages, the #471-part-2 sample this
// issue was filed from), scored against the source text the generator laid out, so the true
// reading order is known exactly rather than inferred from another extractor: the heuristic path
// returned every character but only 24.4% of them in source order. Nothing is lost, everything
// is in the wrong place.
//
// So: derive the frame from the ORIGIN STEP between consecutive characters as well as from the
// glyph matrix. A page whose text advances down is laid out with one quarter turn undone, which
// maps "down the column" onto layout +x and "the next column to the left" onto layout -y — after
// which every rule below is measuring the axis it was written for, unchanged.
//
// Columns march RIGHT to left, and that is taken as given rather than measured. Vertical writing
// in PDF is CJK vertical writing: PDF 32000-1 §9.7.4.3's vertical writing mode (WMode 1) exists
// for the CJK vertical CMaps, and those lay columns out right-to-left without exception. The one
// vertical script that runs the other way, Mongolian, would in any case need a REFLECTION rather
// than a quarter turn -- no frame in PageFrame's vocabulary can express it -- so nothing is given
// up by not trying to tell the two apart.
//
// Measuring it was tried first and rejected on the evidence: on the 39-page sample the sign of
// the origin step at a column break voted tb-rl on 27 pages, tb-lr on 8 and tied on 4, and the
// correlation between a character's x and its position in PDFium's stream ran -0.97 to -0.99 on
// most pages but +0.13 to +0.94 on four. Both signals read PDFium's CHARACTER ORDER, and that is
// exactly what is not to be trusted here: PDFium re-sorts the text objects of one "line" group by
// x before emitting them (CPDF_TextPage::ProcessTextObject), which on a page whose every glyph is
// its own text object shuffles the stream in the one dimension the vote depends on. The frame
// below does not need the stream to be in order -- it puts the GEOMETRY the right way round, and
// BuildLines then derives the order from that -- so a wrong vote could only ever undo a page the
// unmeasured constant gets right.
constexpr double kVerticalAdvanceShare = 0.8;   // share of stepped pairs that must run down the page
constexpr int kVerticalAdvanceMinPairs = 24;    // ...over at least this many, so a stray short run cannot decide
constexpr double kVerticalAdvanceColumnEm = 0.35;   // |dx| within this of zero is "same column" (kBaselineEm)
constexpr double kVerticalAdvanceStepEm = 0.5;      // |dy| beyond this is a real step, not glyph jitter

// True when `chars` (crop space, PDFium's own order) advance down the page rather than across it.
//
// Counts only consecutive pairs PDFium did NOT break, which is both the population BuildWords'
// own continuation test looks at and what keeps this off ordinary horizontal text: there, the
// step from the end of one line to the start of the next is exactly where PDFium puts a generated
// line break, so an ordinary page contributes essentially nothing to `down` however many lines it
// has. What is counted is a character following its predecessor one em FURTHER DOWN THE SAME
// COLUMN with no break between them, which horizontal text does not do.
bool ReadsVertically(const std::vector<Char>& chars) {
    long long down = 0, across = 0;
    for (size_t i = 1; i < chars.size(); i++) {
        const Char& c = chars[i];
        const Char& p = chars[i - 1];
        if (c.preceded_by_break) continue;
        const double size = c.font_size > 0 ? c.font_size : p.font_size;
        const double em = size > 0 ? size : 1.0;   // Em(), declared below with PageWork
        const double dx = c.origin_x - p.origin_x;
        const double dy = c.origin_y - p.origin_y;
        if (dy < -kVerticalAdvanceStepEm * em && std::fabs(dx) <= kVerticalAdvanceColumnEm * em) {
            down++;                                   // the next character, one em further down
        } else if (std::fabs(dx) > kVerticalAdvanceColumnEm * em && std::fabs(dx) >= std::fabs(dy)) {
            across++;                                 // ordinary horizontal advance
        }
    }
    if (down < kVerticalAdvanceMinPairs) return false;
    return static_cast<double>(down) >= kVerticalAdvanceShare * static_cast<double>(down + across);
}

PageFrame ChooseFrame(const megapdf_page* page, const std::vector<Char>& chars) {
    PageFrame f;
    const double cw = megapdf_page_width(page);
    const double ch = megapdf_page_height(page);
    f.w = cw;
    f.h = ch;
    if (chars.empty()) return f;
    const int page_turns = PageTurns(page);
    int best = 0;
    if (page_turns != 0) {
        int counts[4] = {0, 0, 0, 0};
        int classified = 0;
        for (const Char& c : chars) {
            const int q = AdvanceQuarter(c, page_turns);
            if (q < 0) continue;
            counts[q]++;
            classified++;
        }
        if (classified > 0) {
            for (int q = 1; q < 4; q++) if (counts[q] > counts[best]) best = q;
            // mixed: leave it in crop space, the least wrong frame for a page with no one answer
            if (counts[best] < kFrameDominantShare * static_cast<double>(chars.size())) best = 0;
        }
    }
    // #482: no glyph-matrix frame applies, so ask whether the ORIGINS read down the page instead.
    // Crop space is what `chars` is already in, so a tb-rl page wants exactly one quarter turn
    // undone whatever its /Rotate was.
    if (best == 0 && ReadsVertically(chars)) best = 3;
    if (best == 0) return f;                                                   // already reads along crop +x
    // `best` is the direction the text advances in; the frame is the turn that UNDOES it, so
    // that in the layout frame the advance points along +x again. The two coincide at 180 and
    // are each other's opposite at 90 and 270.
    f.turns = (4 - best) % 4;
    // Undoing an odd turn swaps which way round the page is.
    if ((f.turns & 1) != 0) { f.w = ch; f.h = cw; }
    return f;
}

struct PageWork {
    int page_index = 0;
    double width = 0, height = 0;
    std::vector<Char> chars;
    std::vector<Word> words;          // excludes characters flagged rotated
    std::vector<Word> bracket_words;  // #843: a signature block's column of ")", taken out of `words`
    std::vector<Word> leftover_words; // rotated characters, grouped the same way, kept separately
    std::vector<Line> lines;          // built from `words`; furniture lines removed before block-building
    std::unordered_set<int> page_number_chars;   // #837: the characters of a page number found by counting
    int total_real_chars = 0;
    int rotated_chars = 0;
    PageFrame frame;                  // #472: the frame this page's layout ran in
    // #514: the distinct font family names on this page, interned so Char::font can be a
    // pointer. std::unordered_set, not vector, because its nodes have stable addresses: a
    // vector would rehome every string on a grow and leave every Char::font dangling.
    std::unordered_set<std::string> fonts;

    // Interns `name`, or returns nullptr for the empty name (a font PDFium cannot name).
    const std::string* InternFont(const std::string& name) {
        if (name.empty()) return nullptr;
        return &*fonts.insert(name).first;
    }
};

double Em(double font_size) { return font_size > 0 ? font_size : 1.0; }

// #514: `out_name` receives the family name as the document writes it -- the /BaseFont name,
// subset tag and all. ClassifyStyle already read it to decide bold/italic/mono from the name,
// so handing it back costs nothing beyond the copy.
void ClassifyStyle(FPDF_TEXTPAGE tp, int i, bool hidden, bool* bold, bool* italic, bool* mono, std::string* out_name) {
    *bold = *italic = *mono = false;
    if (out_name != nullptr) out_name->clear();
    const int weight = FPDFText_GetFontWeight(tp, i);
    if (weight >= kBoldWeightThreshold) *bold = true;
    char name_buf[256] = {0};
    int flags = 0;
    const unsigned long len = FPDFText_GetFontInfo(tp, i, name_buf, sizeof(name_buf), &flags);
    std::string name;
    if (len > 0 && len <= sizeof(name_buf)) {
        const size_t n = name_buf[len - 1] == '\0' ? len - 1 : len;
        name.assign(name_buf, n <= sizeof(name_buf) ? n : sizeof(name_buf));
    }
    if (flags & static_cast<int>(kFontDescriptorItalicFlag)) *italic = true;
    if (flags & static_cast<int>(kFontDescriptorFixedPitchFlag)) *mono = true;
    std::string lower;
    lower.reserve(name.size());
    for (char c : name) lower += static_cast<char>((c >= 'A' && c <= 'Z') ? c + 32 : c);
    if (!*bold && lower.find("bold") != std::string::npos) *bold = true;
    // #878. Not for text nobody can see: a scan's recognised text names whatever face the recogniser
    // guessed, and on one scan that made 5,534 headings out of running text.
    if (!*bold && !hidden && NameHasHeavyWeightWord(name)) *bold = true;
    if (!*italic && (lower.find("italic") != std::string::npos || lower.find("oblique") != std::string::npos)) *italic = true;
    if (!*mono && (lower.find("mono") != std::string::npos || lower.find("courier") != std::string::npos)) *mono = true;
    if (out_name != nullptr) *out_name = name;
}

// #514: a font name as PDFium hands it over (bytes) into the UTF-16 every string accessor in
// this header returns. A /BaseFont name is ASCII in all but pathological files; a byte above
// 0x7F is read as UTF-8 when it starts a well-formed sequence and as Latin-1 otherwise, so a
// name is never silently truncated or turned into replacement characters.
U16 EncodeFontName(const std::string& name) {
    std::vector<unsigned int> cps;
    cps.reserve(name.size());
    const unsigned char* p = reinterpret_cast<const unsigned char*>(name.data());
    const size_t n = name.size();
    for (size_t i = 0; i < n;) {
        const unsigned char b = p[i];
        size_t extra = 0;
        unsigned int cp = b;
        if (b < 0x80) { extra = 0; }
        else if ((b & 0xE0) == 0xC0) { extra = 1; cp = b & 0x1Fu; }
        else if ((b & 0xF0) == 0xE0) { extra = 2; cp = b & 0x0Fu; }
        else if ((b & 0xF8) == 0xF0) { extra = 3; cp = b & 0x07u; }
        else { cps.push_back(b); i++; continue; }          // not a UTF-8 lead: Latin-1
        if (extra > 0 && i + extra >= n) { cps.push_back(b); i++; continue; }   // truncated: Latin-1
        bool ok = true;
        for (size_t k = 1; k <= extra; k++) {
            if ((p[i + k] & 0xC0) != 0x80) { ok = false; break; }
            cp = (cp << 6) | (p[i + k] & 0x3Fu);
        }
        if (!ok) { cps.push_back(b); i++; continue; }       // bad continuation: Latin-1
        cps.push_back(cp);
        i += extra + 1;
    }
    return EncodeUtf16(cps);
}

// The page-level object a character's text object is, or -1 for a form-XObject run (design
// §1 item 2: FPDFText_GetTextObject maps a character back to its object; a page-object index
// map is built once so the O(1) lookup does not repeat megapdf_text_load's #149 fix).
std::unordered_map<FPDF_PAGEOBJECT, int> IndexPageObjects(FPDF_PAGE page) {
    std::unordered_map<FPDF_PAGEOBJECT, int> map;
    const int count = FPDFPage_CountObjects(page);
    for (int i = 0; i < count; i++) {
        FPDF_PAGEOBJECT obj = FPDFPage_GetObject(page, i);
        if (obj != nullptr) map[obj] = i;
    }
    return map;
}

// #878: the index of the last picture that covers the page and cannot be seen through, or -1. Text
// drawn before it is under it: that is one of the two ways a scan carries its recognised text.
int CoveringImage(FPDF_PAGE page) {
    FS_RECTF box{};
    if (!FPDF_GetPageBoundingBox(page, &box)) return -1;
    const double area = std::fabs((box.right - box.left) * (box.top - box.bottom));
    for (int i = FPDFPage_CountObjects(page) - 1; i >= 0 && area > 0; i--) {
        FPDF_PAGEOBJECT obj = FPDFPage_GetObject(page, i);
        if (obj == nullptr || FPDFPageObj_GetType(obj) != FPDF_PAGEOBJ_IMAGE || FPDFPageObj_HasTransparency(obj)) continue;
        float l = 0, b = 0, r = 0, t = 0;
        if (!FPDFPageObj_GetBounds(obj, &l, &b, &r, &t)) continue;
        const double w = (std::min)(r, box.right) - (std::max)(l, box.left);
        const double h = (std::min)(t, box.top) - (std::max)(b, box.bottom);
        if (w > 0 && h > 0 && w * h >= kCoveringImageMinArea * area) return i;
    }
    return -1;
}

// #358: a text object's marked-content facts, read once per distinct object (a page has far
// fewer text objects than characters) — its marked-content ID, and whether one of its content
// marks is named /Artifact.
struct ObjectMarks {
    int mcid = -1;
    bool artifact = false;
};

ObjectMarks ReadObjectMarks(FPDF_PAGEOBJECT obj) {
    ObjectMarks m;
    if (obj == nullptr) return m;
    m.mcid = FPDFPageObj_GetMarkedContentID(obj);
    const int marks = FPDFPageObj_CountMarks(obj);
    for (int k = 0; k < marks; k++) {
        FPDF_PAGEOBJECTMARK mark = FPDFPageObj_GetMark(obj, k);
        if (mark == nullptr) continue;
        FPDF_WCHAR name[16] = {0};
        unsigned long len = 0;
        if (!FPDFPageObjMark_GetName(mark, name, sizeof(name), &len)) continue;
        // "Artifact" as UTF-16LE, NUL-terminated: 9 code units.
        static const FPDF_WCHAR kArtifact[] = {'A', 'r', 't', 'i', 'f', 'a', 'c', 't', 0};
        bool same = true;
        for (size_t i = 0; i < sizeof(kArtifact) / sizeof(kArtifact[0]); i++) {
            if (name[i] != kArtifact[i]) { same = false; break; }
        }
        if (same) { m.artifact = true; break; }
    }
    return m;
}

// (std::min) and (std::max) in parentheses throughout this file: <windef.h>, which pdfium
// pulls in on Windows, defines min and max macros (see megapdf_core.cpp's PaintBox comment).
//
// Reads every character of `page` into crop space and splits real content from generated
// separators (design §1.2 "Words": "generated characters are ignored").
void ReadChars(const megapdf_page* page, PageWork* out) {
    FPDF_PAGE raw = PageHandle(page);
    FPDF_TEXTPAGE tp = FPDFText_LoadPage(raw);
    if (tp == nullptr) return;
    const double unit = PageUnit(page);
    const auto obj_index = IndexPageObjects(raw);
    const int covering_image = CoveringImage(raw);
    std::unordered_map<FPDF_PAGEOBJECT, ObjectMarks> marks_of;   // #358, per distinct text object
    const int count = FPDFText_CountChars(tp);
    out->chars.reserve(static_cast<size_t>((std::max)(0, count)));
    bool pending_break = false;   // a generated or whitespace character was skipped since the last real one
    for (int i = 0; i < count; i++) {
        if (FPDFText_IsGenerated(tp, i) == 1) { pending_break = true; continue; }
        const unsigned int u = FPDFText_GetUnicode(tp, i);
        if (u == 0 || IsWhitespaceCp(u)) { pending_break = true; continue; }
        double l = 0, r = 0, b = 0, t = 0;
        if (!FPDFText_GetCharBox(tp, i, &l, &r, &b, &t)) continue;
        double ox = 0, oy = 0;
        FPDFText_GetCharOrigin(tp, i, &ox, &oy);
        Char c;
        c.unicode = u;
        // One rect through the transform, which turns the page's /Rotate in and normalises
        // (#439): on a rotated page the glyph's left edge is not the crop-space left one.
        const megapdf_rect box = ToCropRect(page, l, b, r, t);
        c.l = box.left;
        c.r = box.right;
        c.b = box.bottom;
        c.t = box.top;
        ToCropPoint(page, ox, oy, &c.origin_x, &c.origin_y);
        c.text_em = FPDFText_GetFontSize(tp, i) * unit;
        // The tight ink box (above) understates many glyphs' true advance — "l", "i", a
        // narrow numeral — so gapping words on it alone over-splits exactly those words
        // (measured on the #98 schematic while building this: "Hardware" split into five
        // words). FPDFText_GetLooseCharBox covers the glyph's full advance rather than its
        // ink, and is what BuildWords compares against kWordGapEm.
        FS_RECTF loose{};
        if (FPDFText_GetLooseCharBox(tp, i, &loose)) {
            const megapdf_rect wide = ToCropRect(page, loose.left, loose.bottom, loose.right, loose.top);
            c.loose_l = wide.left;
            c.loose_r = wide.right;
            c.loose_b = wide.bottom;
            c.loose_t = wide.top;
        } else {
            c.loose_l = c.l;
            c.loose_r = c.r;
            c.loose_t = c.t;
            c.loose_b = c.b;
        }
#if MEGAPDF_PDFIUM_PATCHES >= 34
        // #873: both boxes above depend on the glyph's outline, the ink box directly and the
        // loose box because PDFium unions the ink onto it. For a font the document does not
        // embed, the outline comes from whatever font this machine substitutes (Windows and
        // macOS have Times New Roman and Arial; Linux falls back to PDFium's built-in fonts),
        // so the same file gave different words, lines and columns on different machines:
        // 94 of 513 public documents extracted differently on Linux than on Windows and macOS.
        // The advance box is built only from what the document declares (the origin, the
        // width from the font's width table, the font's ascent and descent, the matrix), so
        // every geometric decision below is made on it whenever PDFium can build it. The ink
        // and loose boxes stay only for a character with no font metrics, where PDFium has
        // nothing else to offer.
        FS_RECTF advance{};
        if (FPDFText_GetCharAdvanceBox(tp, i, &advance)) {
            const megapdf_rect adv = ToCropRect(page, advance.left, advance.bottom, advance.right, advance.top);
            c.l = c.loose_l = adv.left;
            c.r = c.loose_r = adv.right;
            c.b = c.loose_b = adv.bottom;
            c.t = c.loose_t = adv.top;
        }
#endif
        FPDF_PAGEOBJECT obj = FPDFText_GetTextObject(tp, i);
        const auto it = obj != nullptr ? obj_index.find(obj) : obj_index.end();
        c.object_index = it != obj_index.end() ? it->second : -1;
        if (obj != nullptr) {
            auto mit = marks_of.find(obj);
            if (mit == marks_of.end()) mit = marks_of.emplace(obj, ReadObjectMarks(obj)).first;
            c.mcid = mit->second.mcid;
            c.artifact = mit->second.artifact;
        }
        std::string font_name;
        const bool hidden = (c.object_index >= 0 && c.object_index < covering_image) ||
                            (obj != nullptr && FPDFTextObj_GetTextRenderMode(obj) == FPDF_TEXTRENDERMODE_INVISIBLE);
        ClassifyStyle(tp, i, hidden, &c.bold, &c.italic, &c.mono, &font_name);
        c.font = out->InternFont(font_name);   // #514
        c.preceded_by_break = pending_break;
        pending_break = false;
        c.is_hyphen = FPDFText_IsHyphen(tp, i) == 1;
        // #584: PDFium masks a line-end hyphen's own GetUnicode to 2 (see Char::is_hyphen's
        // comment above) rather than reporting its real code point. Fixed up once here, at the
        // source, so every consumer of Char::unicode -- not just BuildPieces' join branch --
        // gets a printable character: MEGAPDF_BLOCK_TEXT for a hyphen BuildPieces does not
        // special-case, WordCodepoints, NormaliseLineText and the furniture matcher. A hyphen
        // BuildPieces strips (two halves joined back into one word) is unaffected either way --
        // it is popped from the piece stream regardless of which code point it carried.
        if (c.is_hyphen && c.unicode == 2) {
            c.unicode = kHyphenMinus;
        }
        FS_MATRIX m{1, 0, 0, 1, 0, 0};
        if (FPDFText_GetMatrix(tp, i, &m)) {
            const double a = std::fabs(m.a) > 1e-6 ? std::fabs(m.a) : 1.0;
            c.rotated = std::fabs(m.b) > kRotationSkewTolerance * a || std::fabs(m.c) > kRotationSkewTolerance * a;
        }
        // Stored regardless of whether FPDFText_GetMatrix succeeded above: on failure `m` is
        // still the identity it was initialised to, which is exactly the fallback #363's
        // rotation-aware BuildWords wants (see the Char::mat_a comment).
        c.mat_a = m.a; c.mat_b = m.b; c.mat_c = m.c; c.mat_d = m.d;
        // #496: the drawn em. A unit vector along the character's own local +y maps to
        // (m.c, m.d) in page space (FS_MATRIX's convention, fpdfview.h: x' = a*x + c*y,
        // y' = b*x + d*y), so that column's length is the factor between the Tf operand and
        // the size the glyph is drawn at. Deliberately the y column and not sqrt(|det|): a run
        // with horizontal scaling (Tz) has a != d, and Tz does not change the font's size. When
        // FPDFText_GetMatrix failed, `m` is still the identity it was initialised to, the
        // factor is 1, and this is exactly the old value.
        const double em_scale = std::sqrt(m.c * m.c + m.d * m.d);
        c.font_size = c.text_em * (em_scale > 1e-9 ? em_scale : 1.0);
        out->chars.push_back(c);
    }
    FPDFText_ClosePage(tp);
    out->total_real_chars = static_cast<int>(out->chars.size());
    for (const Char& c : out->chars) if (c.rotated) out->rotated_chars++;

    // #472: everything above is crop space. Pick the frame this page's text actually reads in
    // and take that turn back out, so every gap and ordering test below runs along the axis the
    // text advances on. For the overwhelming majority of pages this is the identity.
    out->frame = ChooseFrame(page, out->chars);
    if (out->frame.turns != 0) {
        for (Char& c : out->chars) {
            const megapdf_rect box = ToLayoutRect(out->frame, megapdf_rect{c.l, c.b, c.r, c.t});
            c.l = box.left; c.b = box.bottom; c.r = box.right; c.t = box.top;
            const megapdf_rect loose = ToLayoutRect(out->frame, megapdf_rect{c.loose_l, c.loose_b, c.loose_r, c.loose_t});
            c.loose_l = loose.left; c.loose_b = loose.bottom; c.loose_r = loose.right; c.loose_t = loose.top;
            UnturnPoint(out->frame, c.origin_x, c.origin_y, &c.origin_x, &c.origin_y);
        }
    }
}

// #363 (rotation-aware BuildWords, "variant H" of the issue's investigation): the gap and
// baseline tests below are run in a character's own TEXT space rather than page space, so a
// 90-degree-rotated run (whose advance moves along page Y, not page X) is judged by the exact
// same rule that already works for upright text, instead of having every consecutive pair fail
// the page-space baseline test and every rotated character come out as its own one-glyph word
// (measured on the real corpus: 3.4% of characters, ~97% of the token-fidelity excess this
// closes). `Linear2` is the linear (rotation/scale, translation dropped) part of a character's
// FPDFText_GetMatrix; every use below transforms a DIFFERENCE of two page-space points (a gap,
// a baseline delta), and translation cancels exactly in a difference, which is why dropping it
// is safe rather than an approximation. For upright, unscaled text this matrix is the identity,
// its inverse is the identity too, and the arithmetic below reduces to exactly the page-space
// gap/baseline arithmetic kWordGapEm/kBaselineEm were calibrated against — one code path, both
// halves, matching the design's requirement that the normal case not regress.
struct Linear2 { double a = 1, b = 0, c = 0, d = 1; };

// Inverts the 2x2 linear map [a c; b d] (FS_MATRIX's own a/b/c/d convention, fpdfview.h: x' =
// a*x + c*y, y' = b*x + d*y). A near-singular matrix should not occur for a real glyph, but
// falls back to the identity — i.e. the old page-space arithmetic — rather than dividing by
// (near) zero.
Linear2 InvertLinear(const Linear2& m) {
    const double det = m.a * m.d - m.b * m.c;
    if (std::fabs(det) < 1e-9) return Linear2();
    const double inv_det = 1.0 / det;
    Linear2 r;
    r.a = m.d * inv_det;
    r.b = -m.b * inv_det;
    r.c = -m.c * inv_det;
    r.d = m.a * inv_det;
    return r;
}

void ApplyLinear(const Linear2& inv, double x, double y, double* xp, double* yp) {
    *xp = inv.a * x + inv.c * y;
    *yp = inv.b * x + inv.d * y;
}

// The min/max x' (`inv`'s space) among a page-space axis-aligned box's four corners — needed
// because a box that is axis-aligned in page space is not, in general, axis-aligned once mapped
// through a rotated character's inverse matrix, so its "leading" and "trailing" corners along
// the transformed advance are not always the ones loose_l/loose_r alone would pick.
double TransformBoxMinX(const Linear2& inv, double l, double r, double b, double t) {
    double x, y, m;
    ApplyLinear(inv, l, b, &x, &y); m = x;
    ApplyLinear(inv, l, t, &x, &y); m = (std::min)(m, x);
    ApplyLinear(inv, r, b, &x, &y); m = (std::min)(m, x);
    ApplyLinear(inv, r, t, &x, &y); m = (std::min)(m, x);
    return m;
}
double TransformBoxMaxX(const Linear2& inv, double l, double r, double b, double t) {
    double x, y, m;
    ApplyLinear(inv, l, b, &x, &y); m = x;
    ApplyLinear(inv, l, t, &x, &y); m = (std::max)(m, x);
    ApplyLinear(inv, r, b, &x, &y); m = (std::max)(m, x);
    ApplyLinear(inv, r, t, &x, &y); m = (std::max)(m, x);
    return m;
}
// The Y-axis counterparts of the two functions above (#444): a composite font whose CMap
// selects vertical writing (WMode 1 -- Identity-V or a CJK vertical CMap; found on veraPDF's
// composite-font/CMap conformance fixtures, #444) advances each successive character DOWN the
// page rather than across it, while the character's own glyph matrix stays upright (unlike a
// 90-degree-rotated run, #363's `rotated` flag never fires: mat_b/mat_c measure zero skew).
// BuildWords' existing test always treats local +x as "the" advance axis and local y as the
// baseline, which is correct for horizontal and for matrix-rotated text but wrong here: every
// consecutive pair fails the baseline test (the true advance shows up entirely as a y
// difference) and the run comes out as one one-glyph "word" per character -- measured on #444's
// two zero-F1 fixtures as a real "Hello"/"world" collapsing to ten single-letter tokens.
double TransformBoxMinY(const Linear2& inv, double l, double r, double b, double t) {
    double x, y, m;
    ApplyLinear(inv, l, b, &x, &y); m = y;
    ApplyLinear(inv, l, t, &x, &y); m = (std::min)(m, y);
    ApplyLinear(inv, r, b, &x, &y); m = (std::min)(m, y);
    ApplyLinear(inv, r, t, &x, &y); m = (std::min)(m, y);
    return m;
}
double TransformBoxMaxY(const Linear2& inv, double l, double r, double b, double t) {
    double x, y, m;
    ApplyLinear(inv, l, b, &x, &y); m = y;
    ApplyLinear(inv, l, t, &x, &y); m = (std::max)(m, y);
    ApplyLinear(inv, r, b, &x, &y); m = (std::max)(m, y);
    ApplyLinear(inv, r, t, &x, &y); m = (std::max)(m, y);
    return m;
}

// design §1.2 "Words": consecutive real characters (PDFium's own order) on one baseline join
// while the glyph-box gap is <= 0.2 em. `only_rotated` selects which half of PageWork::chars
// this builds words from (the design's "unclassified" text — rotated, overlapping — is kept
// out of normal line/heading/paragraph grouping and becomes one trailing paragraph instead).
std::vector<Word> BuildWords(const std::vector<Char>& chars, const std::vector<int>& indices) {
    std::vector<Word> words;
    Word cur;
    double cur_text_em = 0;   // #496: Word::font_size is page space; this is the same word's text-space em.
    bool have = false;
    int prev = -1;
    for (int i : indices) {
        const Char& c = chars[static_cast<size_t>(i)];
        bool start_new = !have || c.preceded_by_break;   // PDFium's own generated break, respected (see Char::preceded_by_break)
        if (have && !start_new) {
            const Char& p = chars[static_cast<size_t>(prev)];
            // Both characters' loose boxes and origins, mapped into c's own text space (#363,
            // "variant H" -- see the comment above Linear2).
            const Linear2 inv = InvertLinear(Linear2{c.mat_a, c.mat_b, c.mat_c, c.mat_d});
            const double p_max_x = TransformBoxMaxX(inv, p.loose_l, p.loose_r, p.loose_b, p.loose_t);
            const double c_min_x = TransformBoxMinX(inv, c.loose_l, c.loose_r, c.loose_b, c.loose_t);
            const double gap = c_min_x - p_max_x;
            double p_origin_xp, p_origin_yp, c_origin_xp, c_origin_yp;
            ApplyLinear(inv, p.origin_x, p.origin_y, &p_origin_xp, &p_origin_yp);
            ApplyLinear(inv, c.origin_x, c.origin_y, &c_origin_xp, &c_origin_yp);
            const double baseline_delta = std::fabs(c_origin_yp - p_origin_yp);
            // #496: the TEXT-space em, not the page-space one. Every quantity in this test has
            // already been mapped through `inv`, which divides the matrix scale out, so the
            // threshold has to be the raw operand or the two are in different spaces. Before
            // #496 the two were the same number and this read `c.font_size`.
            const double em = Em(c.text_em > 0 ? c.text_em : cur_text_em);
            bool same_baseline = baseline_delta <= kBaselineEm * em;
            // #363 follow-up: a tight forward gap with a moderate vertical offset (see the
            // kSuperscriptGapEm/kSuperscriptOffsetEm comment above) is treated as one word even
            // though the plain baseline test above rejects it.
            if (!same_baseline && gap >= 0.0 && gap <= kSuperscriptGapEm * em &&
                baseline_delta <= kSuperscriptOffsetEm * em) {
                same_baseline = true;
            }
            bool same_run = same_baseline && gap <= kWordGapEm * em;
            if (!same_run) {
                // #444: a vertical-writing-mode (WMode 1) composite font run -- upright glyphs
                // (mat_b/mat_c read ~0, so #363's `rotated` flag above never fires) whose true
                // advance is along local y, not local x (found on veraPDF's composite-font/CMap
                // conformance fixtures: PDFium reports each successive character's origin
                // stepping DOWN the page while the glyph matrix stays identity-like). The test
                // above always treats local +x as "the" advance axis and local y as the
                // baseline -- correct for horizontal and for #363's matrix-rotated runs, wrong
                // here -- so every consecutive pair failed the baseline test and a real
                // "Hello"/"world" came out as ten one-glyph words. Recognised the same way #363
                // recognises a matrix-rotated run: swap which axis is "along the advance" and
                // which is "the baseline", then apply the exact same kBaselineEm/kWordGapEm
                // thresholds. Gated on the local displacement being ACTUALLY more vertical than
                // horizontal (|dx_local| <= baseline_delta), so an ordinary horizontal run or a
                // #363 matrix-rotated run -- whose local displacement is overwhelmingly along x
                // by construction -- never reaches it.
                const double dx_local = c_origin_xp - p_origin_xp;
                if (std::fabs(dx_local) <= baseline_delta) {
                    const bool same_column = std::fabs(dx_local) <= kBaselineEm * em;
                    double vgap;
                    if (c_origin_yp <= p_origin_yp) {
                        // c sits below p -- the common case (a vertical CMap's default DW2 w1 is
                        // -1000: each next character moves one em down the page).
                        const double p_min_y = TransformBoxMinY(inv, p.loose_l, p.loose_r, p.loose_b, p.loose_t);
                        const double c_max_y = TransformBoxMaxY(inv, c.loose_l, c.loose_r, c.loose_b, c.loose_t);
                        vgap = p_min_y - c_max_y;
                    } else {
                        const double p_max_y = TransformBoxMaxY(inv, p.loose_l, p.loose_r, p.loose_b, p.loose_t);
                        const double c_min_y = TransformBoxMinY(inv, c.loose_l, c.loose_r, c.loose_b, c.loose_t);
                        vgap = c_min_y - p_max_y;
                    }
                    same_run = same_column && vgap <= kWordGapEm * em;
                }
            }
            if (!same_run) start_new = true;
        }
        if (start_new) {
            if (have) words.push_back(cur);
            cur = Word();
            cur.l = c.l; cur.b = c.b; cur.r = c.r; cur.t = c.t; cur.font_size = c.font_size;
            cur_text_em = c.text_em;
            have = true;
        } else {
            cur.l = (std::min)(cur.l, c.l);
            cur.b = (std::min)(cur.b, c.b);
            cur.r = (std::max)(cur.r, c.r);
            cur.t = (std::max)(cur.t, c.t);
        }
        cur.chars.push_back(i);
        prev = i;
    }
    if (have) words.push_back(cur);
    return words;
}

double WordHeight(const Word& w) { return w.t - w.b; }
double WordCentre(const Word& w) { return (w.t + w.b) / 2.0; }
double LineCentre(const Line& l) { return (l.t + l.b) / 2.0; }

std::vector<unsigned int> WordCodepoints(const std::vector<Char>& chars, const Word& w) {
    std::vector<unsigned int> cps;
    cps.reserve(w.chars.size());
    for (int i : w.chars) cps.push_back(chars[static_cast<size_t>(i)].unicode);
    return cps;
}

// #843: takes a signature block's border out of `words`: a column of kBracketColumnMin or more words
// that are nothing but ")". Left in, each one lands in the middle of the text beside it. A row with a
// "(" that nothing else closes keeps its ")": "(45,000 )" in a column of negative amounts is text.
std::vector<Word> TakeBracketColumns(const std::vector<Char>& chars, std::vector<Word>* words) {
    std::vector<size_t> lone;
    for (size_t i = 0; i < words->size(); i++) {
        const auto cps = WordCodepoints(chars, (*words)[i]);
        if (cps.size() == 1 && cps[0] == ')') lone.push_back(i);
    }
    if (lone.size() < kBracketColumnMin) return {};
    lone.erase(std::remove_if(lone.begin(), lone.end(), [&](size_t i) {
        const Word& bracket = (*words)[i];
        std::vector<std::pair<double, int>> parens;   // the row's other parentheses, by position
        for (const Word& w : *words) {
            const double tol = (std::max)(WordHeight(w), WordHeight(bracket)) * kLineCentreOverlapFactor;
            if (std::fabs(WordCentre(w) - WordCentre(bracket)) > tol) continue;
            if (w.chars.size() == 1 && chars[static_cast<size_t>(w.chars[0])].unicode == ')') continue;
            for (int ci : w.chars) {
                const Char& c = chars[static_cast<size_t>(ci)];
                if (c.unicode == '(' || c.unicode == ')') parens.emplace_back(c.l, c.unicode == '(' ? 1 : -1);
            }
        }
        std::sort(parens.begin(), parens.end());
        int open = 0;
        for (const auto& paren : parens) open = (std::max)(0, open + paren.second);   // "a)" closes nothing
        return open > 0;
    }), lone.end());
    std::stable_sort(lone.begin(), lone.end(), [&](size_t a, size_t b) { return (*words)[a].t > (*words)[b].t; });
    std::vector<bool> taken(words->size(), false), seen(words->size(), false);
    for (size_t first = 0; first < lone.size(); first++) {
        if (seen[lone[first]]) continue;
        std::vector<size_t> column{lone[first]};
        for (size_t k = first + 1; k < lone.size(); k++) {
            const Word& above = (*words)[column.back()];
            const Word& next = (*words)[lone[k]];
            const double em = Em((std::max)(above.font_size, next.font_size));
            if (seen[lone[k]] || std::fabs(next.l - above.l) > kBracketColumnEdgeEm * em) continue;
            if (above.t - next.t > kBracketColumnStepEm * em) break;
            column.push_back(lone[k]);
        }
        for (size_t i : column) {
            seen[i] = true;
            if (column.size() >= kBracketColumnMin) taken[i] = true;
        }
    }
    std::vector<Word> brackets, kept;
    for (size_t i = 0; i < words->size(); i++) (taken[i] ? brackets : kept).push_back(std::move((*words)[i]));
    *words = std::move(kept);
    return brackets;
}

// #836: a word that is a marker whatever follows it. A lone "-" or "*" is as likely to be a table's
// empty cell, so a single character has to be a bullet and nothing else.
bool IsTabbedMarker(const std::vector<unsigned int>& cps) {
    return cps.size() == 1 ? IsUnambiguousBulletCodepoint(cps[0]) : IsListMarker(cps);
}

// design §1.2 "Lines": the same rule BuildLines uses (megapdf_core.h:292-295), reused here at
// word granularity so the two policies never drift apart: words whose vertical centres are
// within half the taller word's height share a baseline cluster. Each row is indices into
// `words`, left to right; the rows come in the order of their first words.
std::vector<std::vector<size_t>> GroupRows(const std::vector<Word>& words) {
    std::vector<std::vector<size_t>> rows;
    std::vector<bool> used(words.size(), false);
    for (size_t i = 0; i < words.size(); i++) {
        if (used[i]) continue;
        std::vector<size_t> members{i};
        used[i] = true;
        for (size_t j = i + 1; j < words.size(); j++) {
            if (used[j]) continue;
            const double tol = (std::max)(WordHeight(words[i]), WordHeight(words[j])) * kLineCentreOverlapFactor;
            if (std::fabs(WordCentre(words[i]) - WordCentre(words[j])) <= tol) {
                members.push_back(j);
                used[j] = true;
            }
        }
        std::stable_sort(members.begin(), members.end(), [&](size_t a, size_t b) { return words[a].l < words[b].l; });
        rows.push_back(std::move(members));
    }
    return rows;
}

// Whether a row breaks into two lines between `prev` and `next`: the gap exceeds twice the larger of
// the two font sizes — the column/page-number-gutter split BuildLines also makes.
//
// #836: with `chars`, a list marker standing alone keeps its text across a tab of up to
// kMarkerTabMaxEm. A half-inch hanging indent at 12 pt leaves about 27 pt after "4.", over the
// split, and a marker on a line of its own is then read after its first line, or as a column of
// markers ahead of all their text.
bool RowSplitsBetween(const Word& prev, const Word& next, bool prev_starts_line, const std::vector<Char>* chars) {
    const double gap = next.l - prev.r;
    const double bigger = (std::max)(prev.font_size, next.font_size);
    if (gap <= bigger * kLineSplitFontSizeFactor) return false;
    return !(gap <= bigger * kMarkerTabMaxEm && prev_starts_line && chars != nullptr &&
             IsTabbedMarker(WordCodepoints(*chars, prev)));
}

std::vector<Line> BuildLines(const std::vector<Word>& words, const std::vector<Char>* chars = nullptr) {
    std::vector<Line> lines;
    for (const std::vector<size_t>& members : GroupRows(words)) {
        std::vector<size_t> current{members[0]};
        auto flush = [&]() {
            Line line;
            line.words.assign(current.begin(), current.end());
            const auto& first = words[current[0]];
            line.l = first.l; line.b = first.b; line.r = first.r; line.t = first.t;
            for (size_t k = 1; k < current.size(); k++) {
                const auto& w = words[current[k]];
                line.l = (std::min)(line.l, w.l);
                line.b = (std::min)(line.b, w.b);
                line.r = (std::max)(line.r, w.r);
                line.t = (std::max)(line.t, w.t);
            }
            lines.push_back(std::move(line));
        };
        for (size_t k = 1; k < members.size(); k++) {
            if (RowSplitsBetween(words[current.back()], words[members[k]], current.size() == 1, chars)) {
                flush();
                current.clear();
            }
            current.push_back(members[k]);
        }
        flush();
    }
    std::stable_sort(lines.begin(), lines.end(), [](const Line& a, const Line& b) {
        if (a.t != b.t) return a.t > b.t;
        if (a.l != b.l) return a.l < b.l;
        return a.words[0] < b.words[0];
    });
    return lines;
}

// The line's words, digit-normalised (a maximal run of digits becomes one '#') and joined by
// single spaces — the key furniture repeats are matched on (design §1.2 "Furniture").
std::u32string NormaliseLineText(const std::vector<Char>& chars, const std::vector<Word>& words, const Line& line) {
    std::u32string out;
    for (size_t k = 0; k < line.words.size(); k++) {
        if (k > 0) out.push_back(U' ');
        const auto cps = WordCodepoints(chars, words[static_cast<size_t>(line.words[k])]);
        bool in_digits = false;
        for (unsigned int cp : cps) {
            const unsigned int lower = (cp >= U'A' && cp <= U'Z') ? cp + 32 : cp;
            if (IsAsciiDigit(cp)) {
                if (!in_digits) { out.push_back(U'#'); in_digits = true; }
            } else {
                in_digits = false;
                out.push_back(static_cast<char32_t>(lower));
            }
        }
    }
    return out;
}

// design §1.2 "Furniture": "any such line that is only a number, `Page # of #`, `#/#` or
// `- # -`" — checked against the normalised text with its spaces collapsed away, since the
// exact spacing of a page-number line is not the point.
bool MatchesBarePageNumberShape(const std::u32string& normalised) {
    std::u32string tight;
    for (char32_t c : normalised) if (c != U' ') tight.push_back(c);
    if (tight == U"#") return true;
    if (tight == U"#/#") return true;
    if (tight == U"-#-") return true;
    // "page # of #", spaces already stripped from `tight`.
    if (tight == U"page#of#") return true;
    return false;
}

// #837: the number a bare page-number line carries, or -1 when `line` is not one.
long PageNumberOf(const PageWork& pw, const Line& line) {
    if (line.words.size() > kPageNumberMaxWords) return -1;
    if (!MatchesBarePageNumberShape(NormaliseLineText(pw.chars, pw.words, line))) return -1;
    long number = -1;
    for (int wi : line.words) {
        for (unsigned int cp : WordCodepoints(pw.chars, pw.words[static_cast<size_t>(wi)])) {
            if (IsAsciiDigit(cp)) {
                number = (number < 0 ? 0 : number * 10) + static_cast<long>(cp - '0');
                if (number > 999999) return -1;
            } else if (number >= 0) {
                return number;   // "5/12": the page, not the count
            }
        }
        if (number >= 0) return number;
    }
    return number;
}

struct FurnitureLine {
    int page_index;
    int line_index;   // index into that page's `lines` before removal
};

// Cross-page furniture detection (design §1.2 "Furniture"): a top/bottom-8%-band line whose
// digit-normalised text recurs on at least three pages or half the loaded range, whichever
// is smaller, or that alone matches a bare page-number shape.
//
// "Recurs" needs at least two occurrences by its ordinary meaning; design §1.2's "at least
// three pages or half the loaded pages, whichever is smaller" is degenerate for a one-page
// load (min(3, ceil(1/2)) = 1), which the single-page page-number-shape rule exists to
// cover on its own — so the repeat rule here has a floor of 2 pages regardless of the
// formula, a judgment call this file's PR description explains.
//
// #837: outside the band, a page number is known by its counting: the first or last line of
// kPageNumberRunPages or more pages in a row, going up by exactly 1. Its characters are also
// noted on the page, because a tagged page is built from its tree and not from these lines.
std::vector<FurnitureLine> DetectFurniture(std::vector<PageWork>& pages) {
    std::vector<FurnitureLine> furniture;
    std::map<std::u32string, std::vector<FurnitureLine>> groups;
    for (auto& pw : pages) {
        for (size_t li = 0; li < pw.lines.size(); li++) {
            const Line& line = pw.lines[li];
            if (pw.height <= 0) continue;
            const double centre = (line.t + line.b) / 2.0;
            const bool top_band = (pw.height - centre) <= pw.height * kFurnitureBandFraction;
            const bool bottom_band = centre <= pw.height * kFurnitureBandFraction;
            if (!top_band && !bottom_band) continue;
            const std::u32string norm = NormaliseLineText(pw.chars, pw.words, line);
            if (norm.empty()) continue;
            if (MatchesBarePageNumberShape(norm)) {
                furniture.push_back({pw.page_index, static_cast<int>(li)});
                continue;
            }
            groups[norm].push_back({pw.page_index, static_cast<int>(li)});
        }
    }
    const int page_count = static_cast<int>(pages.size());
    const int required = (std::max)(2, (std::min)(3, (page_count + 1) / 2));
    for (auto& entry : groups) {
        if (static_cast<int>(entry.second.size()) >= required) {
            furniture.insert(furniture.end(), entry.second.begin(), entry.second.end());
        }
    }
    for (const bool top : {true, false}) {
        std::vector<int> line_of(pages.size(), -1);
        std::vector<long> number_of(pages.size(), -1);
        for (size_t p = 0; p < pages.size(); p++) {
            const auto& lines = pages[p].lines;
            for (size_t li = 0; li < lines.size(); li++) {
                const int best = line_of[p];
                if (best < 0 || (top ? lines[li].t > lines[static_cast<size_t>(best)].t
                                     : lines[li].b < lines[static_cast<size_t>(best)].b)) {
                    line_of[p] = static_cast<int>(li);
                }
            }
            if (line_of[p] >= 0) number_of[p] = PageNumberOf(pages[p], lines[static_cast<size_t>(line_of[p])]);
        }
        for (size_t first = 0, end = 0; first < pages.size(); first = end) {
            end = first + 1;
            if (number_of[first] < 0) continue;
            while (end < pages.size() && number_of[end] == number_of[end - 1] + 1) end++;
            if (end - first < static_cast<size_t>(kPageNumberRunPages)) continue;
            for (size_t p = first; p < end; p++) {
                furniture.push_back({pages[p].page_index, line_of[p]});
                for (int wi : pages[p].lines[static_cast<size_t>(line_of[p])].words) {
                    const Word& w = pages[p].words[static_cast<size_t>(wi)];
                    pages[p].page_number_chars.insert(w.chars.begin(), w.chars.end());
                }
            }
        }
    }
    return furniture;
}

// design §1.2 "Body size": the character-count-weighted modal font size over the loaded
// range, rounded to 0.5 pt. Ties (equally frequent sizes) resolve to the smaller size, since
// std::map iterates its keys ascending — deterministic, and documented here rather than left
// to iteration order accidentally deciding it.
// Character-weighted modal size over `pages`' LINES, not their raw character lists: called
// after furniture is pulled out of each page's `lines` (BuildStructure does this before
// calling), so a running header/footer repeated on every page cannot out-vote the body text
// it surrounds. A furniture.pdf fixture with a 10 pt header/footer and 12 pt body is what
// found this — counted over every character, the two 10 pt furniture lines per page
// out-weigh the one 12 pt body line, so the body text itself came out above the (wrong) 10 pt
// "body" size and mis-read as a heading.
double ComputeBodySize(const std::vector<PageWork>& pages) {
    std::map<double, long long> counts;
    for (const auto& pw : pages) {
        for (const auto& line : pw.lines) {
            for (int wi : line.words) {
                const Word& w = pw.words[static_cast<size_t>(wi)];
                for (int ci : w.chars) {
                    const double size = pw.chars[static_cast<size_t>(ci)].font_size;
                    if (size < kBodySizeFloorPt) continue;   // #382: a sub-floor size never votes (see the constant)
                    counts[std::round(size * 2.0) / 2.0]++;
                }
            }
        }
    }
    double best = 12.0;
    long long best_count = -1;
    for (const auto& entry : counts) {
        if (entry.second > best_count) { best_count = entry.second; best = entry.first; }
    }
    return best;
}

// ---------------------------------------------------------------------------
// Reading order: recursive XY-cut (design §1.2 "Columns and reading order").
// ---------------------------------------------------------------------------

struct XyCutter {
    const std::vector<Line>& lines;
    int vertical_cuts = 0;
    std::vector<int> order;
    // The width of the leaf region each line ended up in — an approximation of "column
    // width" for the heading test (design §1.2: a bold-at-body heading is "shorter than 70%
    // of its column width"), which the design does not otherwise define outside a column
    // layout. Indexed by the same line index as `lines`; -1 until a leaf assigns it.
    std::vector<double> column_width;
    // #710: which leaf region each line ended up in (0-based, in the order the leaves were
    // emitted), parallel to `lines`. Contract 11's hit test picks a region before a line, so a
    // point past the end of a short line stays on that line rather than jumping to a longer
    // one below it, and a point in a column's margin stays in that column. Reading order does
    // not use it; it is recorded where a leaf is emitted, so OrderLines' row-by-row fallback,
    // which re-sorts every line, leaves it describing the geometry the cut found.
    std::vector<int> leaf_of;
    int leaves = 0;

    explicit XyCutter(const std::vector<Line>& l) : lines(l), column_width(l.size(), -1), leaf_of(l.size(), -1) {}

    void EmitLeaf(std::vector<int>* idx) {
        SortLeaf(idx);
        order.insert(order.end(), idx->begin(), idx->end());
        for (int i : *idx) leaf_of[static_cast<size_t>(i)] = leaves;
        leaves++;
    }

    void SortLeaf(std::vector<int>* idx) {
        std::stable_sort(idx->begin(), idx->end(), [&](int a, int b) {
            if (lines[static_cast<size_t>(a)].t != lines[static_cast<size_t>(b)].t)
                return lines[static_cast<size_t>(a)].t > lines[static_cast<size_t>(b)].t;
            return lines[static_cast<size_t>(a)].l < lines[static_cast<size_t>(b)].l;
        });
        double lo = 1e18, hi = -1e18;
        for (int i : *idx) {
            lo = (std::min)(lo, lines[static_cast<size_t>(i)].l);
            hi = (std::max)(hi, lines[static_cast<size_t>(i)].r);
        }
        const double width = idx->empty() ? 0 : (hi - lo);
        for (int i : *idx) column_width[static_cast<size_t>(i)] = width;
    }

    double MedianPitch(const std::vector<int>& idx) const {
        std::vector<double> centres;
        centres.reserve(idx.size());
        for (int i : idx) centres.push_back((lines[static_cast<size_t>(i)].t + lines[static_cast<size_t>(i)].b) / 2.0);
        std::sort(centres.begin(), centres.end(), std::greater<double>());
        std::vector<double> pitches;
        for (size_t i = 1; i < centres.size(); i++) pitches.push_back(centres[i - 1] - centres[i]);
        if (pitches.empty()) return 12.0;
        std::sort(pitches.begin(), pitches.end());
        return pitches[pitches.size() / 2];
    }

    // The largest horizontal whitespace band between vertically-adjacent lines, if it beats
    // the threshold. Returns {gap_size, split_y} or gap_size < 0 when none qualifies.
    std::pair<double, double> BestHorizontalCut(const std::vector<int>& idx, double median_pitch) const {
        std::vector<int> byTop = idx;
        std::stable_sort(byTop.begin(), byTop.end(), [&](int a, int b) {
            return lines[static_cast<size_t>(a)].t > lines[static_cast<size_t>(b)].t;
        });
        double best_gap = -1, best_y = 0;
        for (size_t i = 1; i < byTop.size(); i++) {
            const Line& above = lines[static_cast<size_t>(byTop[i - 1])];
            const Line& below = lines[static_cast<size_t>(byTop[i])];
            const double gap = above.b - below.t;
            if (gap > kHorizontalBandPitchFactor * median_pitch && gap > best_gap) {
                best_gap = gap;
                best_y = (above.b + below.t) / 2.0;
            }
        }
        return {best_gap, best_y};
    }

    // A vertical whitespace gutter with no line's [l, r] interval crossing it, over the
    // region's full height (implicit: it is free across every line, regardless of that
    // line's own y-position). Returns {gutter_width, split_x} or width < 0 when none
    // qualifies, or the region has fewer than kVerticalGutterMinLines lines.
    std::pair<double, double> BestVerticalCut(const std::vector<int>& idx, double em) const {
        if (static_cast<int>(idx.size()) < kVerticalGutterMinLines) return {-1, 0};
        std::vector<std::pair<double, int>> events;   // x, +1 start / -1 end
        for (int i : idx) {
            events.emplace_back(lines[static_cast<size_t>(i)].l, 1);
            events.emplace_back(lines[static_cast<size_t>(i)].r, -1);
        }
        std::sort(events.begin(), events.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        double best_width = -1, best_x = 0;
        int coverage = 0;
        double free_start = 0;
        bool in_free = false;
        for (size_t k = 0; k < events.size(); k++) {
            if (coverage == 0 && k > 0 && events[k].first > events[k - 1].first) {
                in_free = true;
                free_start = events[k - 1].first;
            }
            if (in_free && coverage > 0) in_free = false;
            coverage += events[k].second;
            if (in_free && coverage != 0) {
                const double width = events[k].first - free_start;
                if (width > kVerticalGutterEm * em && width > best_width) {
                    best_width = width;
                    best_x = (free_start + events[k].first) / 2.0;
                }
                in_free = false;
            }
        }
        return {best_width, best_x};
    }

    void Cut(std::vector<int> idx, int depth) {
        if (idx.size() <= 1 || depth > kMaxCutDepth) {
            EmitLeaf(&idx);
            return;
        }
        double sum_size = 0;
        int n = 0;
        for (int i : idx) {
            const Line& l = lines[static_cast<size_t>(i)];
            sum_size += (l.t - l.b);
            n++;
        }
        const double em = n > 0 ? sum_size / n : 10.0;
        const double median_pitch = MedianPitch(idx);
        const auto horiz = BestHorizontalCut(idx, median_pitch);
        const auto vert = BestVerticalCut(idx, em);
        const bool has_h = horiz.first > 0;
        const bool has_v = vert.first > 0;
        if (!has_h && !has_v) {
            EmitLeaf(&idx);
            return;
        }
        // "cut on the larger gap first".
        if (has_v && (!has_h || vert.first >= horiz.first)) {
            vertical_cuts++;
            std::vector<int> left, right;
            for (int i : idx) {
                const Line& l = lines[static_cast<size_t>(i)];
                ((l.l + l.r) / 2.0 < vert.second ? left : right).push_back(i);
            }
            if (left.empty() || right.empty()) {   // degenerate: treat as a leaf instead of looping
                EmitLeaf(&idx);
                return;
            }
            Cut(std::move(left), depth + 1);
            Cut(std::move(right), depth + 1);
        } else {
            std::vector<int> top, bottom;
            for (int i : idx) {
                const Line& l = lines[static_cast<size_t>(i)];
                (((l.t + l.b) / 2.0) > horiz.second ? top : bottom).push_back(i);
            }
            if (top.empty() || bottom.empty()) {
                EmitLeaf(&idx);
                return;
            }
            Cut(std::move(top), depth + 1);
            Cut(std::move(bottom), depth + 1);
        }
    }
};

// Returns the reading order (indices into `lines`) and whether the row-by-row fallback fired
// (design §1.2: "A page that needs more than three vertical cuts ... is read row by row ...
// with the confidence penalty"). `column_width` comes back parallel to `lines`: the width of
// the leaf region each line ended up in (see XyCutter::SortLeaf).
//
// `leaf_of` (#710, may be NULL) comes back parallel to `lines` too: the leaf region of the cut
// each line belongs to (XyCutter::leaf_of), for contract 11's hit test.
std::vector<int> OrderLines(const std::vector<Line>& lines, bool* too_many_columns, std::vector<double>* column_width,
                            std::vector<int>* leaf_of = nullptr) {
    *too_many_columns = false;
    column_width->assign(lines.size(), 0.0);
    if (leaf_of != nullptr) leaf_of->assign(lines.size(), 0);
    if (lines.empty()) return {};
    std::vector<int> all(lines.size());
    for (size_t i = 0; i < lines.size(); i++) all[i] = static_cast<int>(i);
    XyCutter cutter(lines);
    cutter.Cut(all, 0);
    std::vector<int> result = cutter.order;
    if (cutter.vertical_cuts > kMaxVerticalCuts) {
        *too_many_columns = true;
        cutter.SortLeaf(&all);
        result = all;
    }
    *column_width = cutter.column_width;
    if (leaf_of != nullptr) *leaf_of = cutter.leaf_of;
    return result;
}

// ---------------------------------------------------------------------------
// Blocks: spans, headings, list items, paragraphs, hyphen-joining.
// ---------------------------------------------------------------------------

struct SpanImpl {
    megapdf_span info{};
    U16 text;
    U16 font;   // #514: megapdf_block_span_font's answer; empty when no font was named
};

struct BlockImpl {
    megapdf_block info{};   // zero-initialised: every construction site sets only the fields it needs
    U16 text;
    U16 marker;
    U16 alt;
    megapdf_block_image_info image{};   // #671: FIGURE/PAGE_IMAGE only; zero for every other kind
    std::vector<SpanImpl> spans;
    // Bookkeeping for the whole-range passes below; not part of the public surface.
    double heading_size = 0;
    bool heading_bold_at_body = false;
    bool heading_tabbed_marker = false;   // #836: ...and it starts with a marker a tab away from its text
    bool level_fixed = false;   // #358: a tagged heading's level is the tree's; AssignHeadingLevels leaves it
};

// One character (or one synthetic separator: a space, or nothing when a hyphen is joined
// away) in a block's final text, in order. `has_bounds` is false for a separator: it has a
// glyph-less place in the text but contributes nothing to any span's bounds. Building a
// block's text and its spans from the same Piece stream is what keeps
// "MEGAPDF_BLOCK_TEXT is exactly the concatenation of its spans" (SDD §6.2 contract 6)
// true by construction rather than by convention.
struct Piece {
    unsigned int cp = 0;
    bool has_bounds = false;
    double l = 0, b = 0, r = 0, t = 0;
    int object_index = -1;
    bool bold = false, italic = false, mono = false;
    bool link = false;   // #358: under a /Link element (tagged pages only)
    double font_size = 0;
    // #514: the interned Char::font this piece came from (a separator inherits the previous
    // piece's, like every other style field here). Pointer identity IS family identity, because
    // the whole page interns into one set -- see PageWork::InternFont.
    const std::string* font = nullptr;
};

// The three parallel tables a block is built from: a page's characters, a word list over them
// and a line list over the words. The heuristic path hands in PageWork's own three; the
// leftover, furniture and (#358) tagged builders hand in a word/line list of their own over the
// same characters, which is why this is a view rather than PageWork itself (the earlier shape
// copied the whole character vector into a stand-in PageWork per block).
struct TextView {
    const std::vector<Char>& chars;
    const std::vector<Word>& words;
    const std::vector<Line>& lines;
};

TextView ViewOf(const PageWork& pw) { return TextView{pw.chars, pw.words, pw.lines}; }

void AppendWordPieces(std::vector<Piece>* out, const TextView& v, const Word& w) {
    for (int ci : w.chars) {
        const Char& c = v.chars[static_cast<size_t>(ci)];
        Piece p;
        p.cp = c.unicode;
        p.has_bounds = true;
        p.l = c.l; p.b = c.b; p.r = c.r; p.t = c.t;
        p.object_index = c.object_index;
        p.bold = c.bold; p.italic = c.italic; p.mono = c.mono;
        p.link = c.link;
        p.font_size = c.font_size;
        p.font = c.font;
        out->push_back(p);
    }
}

void AppendSeparator(std::vector<Piece>* out, unsigned int cp) {
    Piece p;
    p.cp = cp;
    p.has_bounds = false;
    if (!out->empty()) {
        const Piece& prev = out->back();
        p.object_index = prev.object_index;
        p.bold = prev.bold; p.italic = prev.italic; p.mono = prev.mono;
        p.link = prev.link;
        p.font_size = prev.font_size;
        p.font = prev.font;
    }
    out->push_back(p);
}

// Builds the piece stream for a run of lines already chosen as one block (design §1.2):
// words within a line join with a single space; a wrapped line joins the next with a single
// space, EXCEPT when the line ends in a hyphen-like character (design §1.2 "Hyphenation"):
// U+00AD is always removed and the halves joined with no space; a trailing U+002D/U+2010 is
// removed and joined with no space when the next line starts with a lowercase letter,
// otherwise it stays and the halves still join with no space. `first_word_offset` skips a
// list item's marker word (index 0) on its first line.
std::vector<Piece> BuildPieces(const TextView& v, const std::vector<int>& line_indices, size_t first_word_offset) {
    std::vector<Piece> pieces;
    bool any_emitted = false;
    bool suppress_next_separator = false;
    for (size_t li = 0; li < line_indices.size(); li++) {
        const Line& line = v.lines[static_cast<size_t>(line_indices[li])];
        const size_t wstart = (li == 0) ? (std::min)(first_word_offset, line.words.size()) : 0;
        for (size_t wi = wstart; wi < line.words.size(); wi++) {
            if (any_emitted && !suppress_next_separator) AppendSeparator(&pieces, ' ');
            suppress_next_separator = false;
            AppendWordPieces(&pieces, v, v.words[static_cast<size_t>(line.words[wi])]);
            any_emitted = true;
        }
        if (li + 1 < line_indices.size() && line.words.size() > wstart) {
            const Word& last_word = v.words[static_cast<size_t>(line.words.back())];
            const auto last_cps = WordCodepoints(v.chars, last_word);
            const unsigned int last_cp = last_cps.empty() ? 0 : last_cps.back();
            // Char::is_hyphen's comment explains why this cannot just compare last_cp: PDFium
            // masks a line-end hyphen's own GetUnicode to 2, so it is checked directly, and
            // the literal code points are kept as a second path for a hyphen PDFium did not
            // flag (e.g. one it did not consider to be at a line-wrap position).
            const bool last_is_hyphen_char = !last_word.chars.empty() && v.chars[static_cast<size_t>(last_word.chars.back())].is_hyphen;
            const Line& next_line = v.lines[static_cast<size_t>(line_indices[li + 1])];
            bool hyphen_join = false, strip = false;
            if (last_cp == kSoftHyphen) {
                hyphen_join = true;
                strip = true;
            } else if (last_cp == kHyphenMinus || last_cp == kHyphenChar || last_is_hyphen_char) {
                hyphen_join = true;
                if (!next_line.words.empty()) {
                    const auto next_cps = WordCodepoints(v.chars, v.words[static_cast<size_t>(next_line.words[0])]);
                    strip = !next_cps.empty() && IsLowerLetter(next_cps[0]);
                }
            }
            if (hyphen_join) {
                if (strip) {
                    // Removed outright: the two halves are joined back into one word, so it
                    // does not matter here which code point this piece carried (ReadChars'
                    // #584 fix-up or the original masked 2 -- it is discarded either way).
                    if (!pieces.empty()) pieces.pop_back();
                }
                // Kept (strip == false): no rewrite needed here any more. #584 -- ReadChars
                // now substitutes U+002D for PDFium's masked code point 2 as soon as a
                // character is read, so `pieces.back()` already carries the real hyphen by
                // the time it gets here, same as a literal U+002D/U+2010 always did.
                suppress_next_separator = true;
            }
        }
    }
    return pieces;
}

// Slices a piece stream into spans (design §1's megapdf_span): maximal runs sharing the same
// page-level object, weight/italic/monospace flags and font size (within
// kFontSizeSpanToleranceRatio of the run's first real character) — a break the design leaves
// to the implementation (it specifies spans' *fields*, not their segmentation).
//
// #514 adds the font FAMILY to that test, so megapdf_block_span_font can describe every
// character of the span it is asked about rather than only its first. Two families that share
// weight, slant, pitch and size inside one page object used to collapse into one span; they are
// now two. This can only split a span, never merge two, so the block's text -- "exactly the
// concatenation of its spans", SDD §6.2 contract 6 -- is the same string either way.
std::vector<SpanImpl> SliceIntoSpans(const std::vector<Piece>& pieces) {
    std::vector<SpanImpl> spans;
    size_t i = 0;
    while (i < pieces.size()) {
        const Piece& anchor = pieces[i];
        size_t j = i;
        double l = 1e18, b = 1e18, r = -1e18, t = -1e18;
        bool any_bounds = false;
        std::vector<unsigned int> cps;
        while (j < pieces.size()) {
            const Piece& p = pieces[j];
            if (p.has_bounds) {
                const bool same_style = p.object_index == anchor.object_index && p.bold == anchor.bold &&
                    p.italic == anchor.italic && p.mono == anchor.mono && p.link == anchor.link &&
                    p.font == anchor.font &&   // #514: interned, so this is family equality
                    std::fabs(p.font_size - anchor.font_size) <= kFontSizeSpanToleranceRatio * (std::max)(1.0, anchor.font_size);
                if (!same_style) break;
                l = (std::min)(l, p.l); b = (std::min)(b, p.b); r = (std::max)(r, p.r); t = (std::max)(t, p.t);
                any_bounds = true;
            }
            cps.push_back(p.cp);
            j++;
        }
        SpanImpl span;
        span.info.flags = (anchor.bold ? MEGAPDF_SPAN_BOLD : 0) | (anchor.italic ? MEGAPDF_SPAN_ITALIC : 0) |
                          (anchor.mono ? MEGAPDF_SPAN_MONOSPACE : 0) | (anchor.link ? MEGAPDF_SPAN_LINK : 0);
        span.info.font_size = anchor.font_size;
        span.info.size_ratio = 0;   // filled in once the range's body size is known (needs a second pass)
        span.info.bounds = any_bounds ? megapdf_rect{l, b, r, t} : megapdf_rect{0, 0, 0, 0};
        span.info.object_index = anchor.object_index;
        span.font = anchor.font != nullptr ? EncodeFontName(*anchor.font) : U16{};   // #514
        span.text = EncodeUtf16(cps);
        spans.push_back(std::move(span));
        i = j;
    }
    return spans;
}

U16 ConcatSpanText(const std::vector<SpanImpl>& spans) {
    U16 out;
    for (const auto& s : spans) out.insert(out.end(), s.text.begin(), s.text.end());
    return out;
}

double LineFontSize(const PageWork& pw, const Line& line) {
    double weighted = 0;
    int n = 0;
    for (int wi : line.words) {
        const Word& w = pw.words[static_cast<size_t>(wi)];
        weighted += w.font_size * static_cast<double>(w.chars.size());
        n += static_cast<int>(w.chars.size());
    }
    return n > 0 ? weighted / n : 0;
}

bool WordIsRule(const PageWork& pw, int wi) {
    const Word& w = pw.words[static_cast<size_t>(wi)];
    return std::all_of(w.chars.begin(), w.chars.end(), [&](int ci) { return pw.chars[static_cast<size_t>(ci)].unicode == '_'; });
}

// A row of underscores and nothing else: a line to sign on, or the one above a page's footnotes.
bool LineIsRule(const PageWork& pw, const Line& line) {
    return std::all_of(line.words.begin(), line.words.end(), [&](int wi) { return WordIsRule(pw, wi); });
}

// #843: `line` is part of a signature block, so it is a name to sign over and not a title: it is a row
// of underscores, stands right under one, or stands beside the block's column of ")". A rule drawn as
// a path is not seen: this pass reads text only.
bool LineIsInSignatureBlock(const PageWork& pw, const Line& line, double line_size) {
    if (LineIsRule(pw, line)) return true;
    for (const Word& bracket : pw.bracket_words) {
        if (std::fabs(WordCentre(bracket) - LineCentre(line)) <= kBracketColumnStepEm / 2 * Em(line_size)) return true;
    }
    for (size_t wi = 0; wi < pw.words.size(); wi++) {
        const Word& w = pw.words[wi];
        const double above = WordCentre(w) - LineCentre(line);
        if (above <= 0 || above > kSignatureRuleEm * Em(line_size) || w.r <= line.l || w.l >= line.r) continue;
        if (w.chars.size() >= kSignatureRuleMin && WordIsRule(pw, static_cast<int>(wi))) return true;
    }
    return false;
}

bool LineIsBold(const PageWork& pw, const Line& line) {
    int bold_chars = 0, total = 0;
    for (int wi : line.words) {
        for (int ci : pw.words[static_cast<size_t>(wi)].chars) {
            total++;
            if (pw.chars[static_cast<size_t>(ci)].bold) bold_chars++;
        }
    }
    return total > 0 && bold_chars * 2 >= total;
}

double PageMedianPitch(const std::vector<Line>& lines) {
    std::vector<double> centres;
    centres.reserve(lines.size());
    for (const auto& l : lines) centres.push_back((l.t + l.b) / 2.0);
    std::sort(centres.begin(), centres.end(), std::greater<double>());
    std::vector<double> pitches;
    for (size_t i = 1; i < centres.size(); i++) pitches.push_back(centres[i - 1] - centres[i]);
    if (pitches.empty()) return 12.0;
    std::sort(pitches.begin(), pitches.end());
    return pitches[pitches.size() / 2];
}

// #664: the letter-valued markers one page repeats, which is the only evidence there is that
// such a marker is a marker.
//
// A producer may draw its bullets with a symbol face whose ToUnicode maps the glyph to an
// ordinary letter -- #664's 257-page manual draws all 576 of its bullets with a glyph that
// reads back as U+006C, lowercase L. No code point rule can catch that: 'l' is a letter, and
// a roman numeral, and widening IsBulletCodepoint to admit it would turn every "l" in the
// corpus into a bullet.
//
// The font was the obvious discriminator and it does not survive measurement. Probing
// FPDFText_GetFontInfo across the corpus's own bullet documents:
//
//   T700w_Manual.pdf        marker and body are BOTH MMOKCB+OPPOSans-M, both symbolic
//   Rain Contingency.pdf    marker Menlo-Regular symbolic, body TimesNewRomanPSMT not
//   Semco proposal_6.pdf    marker font is literally named "Symbol" and reports NOT symbolic
//
// So "the marker's face differs from the body's" finds nothing on the first, and the
// descriptor's own Symbolic bit is producer-set and wrong on the third. #664 reports its
// manual's body face as unnamed, which removes the name comparison there too. A font rule
// would have been three different rules, each right about one document.
//
// What is left is the property that makes a list a list: the marker repeats, at one x, down
// the page. A lone "l " is prose; eight lines beginning "l " at the same indent are a list,
// whatever the glyph was drawn with. So a letter-valued single-character word counts as a
// marker only where this page puts at least kMinRepeatedLetterMarker of them in one x-cluster
// -- which is also why this is page-local state and not a property of the character.
//
// #669 added the document as a second witness (see DocumentMarker below) without touching this
// number: a page that fails the threshold may borrow only from signatures other pages passed it
// with, and only on the same glyph, face and indent. Lowering the threshold was tried by nobody
// and is wrong: a lone letter at a line start is ordinary prose far too often.
constexpr int kMinRepeatedLetterMarker = 3;

// #669: a letter-valued marker the DOCUMENT has confirmed. The per-page rule above needs three
// repeats on one page, and a manual that draws every bullet with the same symbol face has
// pages with one or two items -- the 2.2.1 residue, 59 literal "l " items on 33 pages of #664's
// manual. Those pages carry no evidence of their own, but the document does: the same glyph,
// in the same named symbol face, already passed the per-page rule on other pages. The
// per-page threshold is NOT lowered; a lone letter still needs the document behind it.
//
// The indent is deliberately not part of the signature. The first version of this rule matched
// it (within an em of a confirming cluster) and measurement showed that was wrong: the
// reporter's manual has a nested item list on a page of its own, one level deeper than any
// indent the confirming pages use, and the rule left its two items as prose. What guards the
// borrow is the code point, the named face, and that face being a different family from the
// text it leads (MarkerFaceIsDistinct); an indent only ever decided the depth, which the
// depth clusters already do.
struct DocumentMarker {
    unsigned int cp = 0;
    std::string font;           // the marker's /BaseFont as the document writes it; never empty
};

// A signature must pass the per-page rule on at least this many different pages before a page
// that fails it borrows the result. Two, not one: a single page of three lines proves that page,
// and "a document does this" needs more than one witness.
constexpr int kMinConfirmingPages = 2;

struct ListMarkerContext {
    // The letter code points this page has earned the right to read as markers.
    std::vector<unsigned int> letters;
    // #669: the document-level signatures.
    const std::vector<DocumentMarker>* document = nullptr;

    bool AdmitsLetter(unsigned int cp) const {
        return std::find(letters.begin(), letters.end(), cp) != letters.end();
    }

    // #669: cp AND the marker's named face match a signature the document confirmed. An
    // unnamed face never matches -- with nothing to tell it from prose, it has no signature.
    bool AdmitsDocumentLetter(unsigned int cp, const std::string* font) const {
        if (document == nullptr || font == nullptr) return false;
        for (const DocumentMarker& m : *document) {
            if (m.cp == cp && m.font == *font) return true;
        }
        return false;
    }
};

// The geometry every marker route needs: `line`'s first word, and the gap from it to the body
// text that follows, in ems of the marker's own size. Returns false when the line has no body
// text after its first word at all. The gap each route then demands is its own business --
// #664 measured that one bar does not fit both.
bool LineMarkerCandidate(const PageWork& pw, const Line& line, std::vector<unsigned int>* cps, double* gap_em) {
    if (line.words.size() < 2) return false;
    const Word& marker = pw.words[static_cast<size_t>(line.words[0])];
    *cps = WordCodepoints(pw.chars, marker);
    if (cps->empty()) return false;
    const Word& body0 = pw.words[static_cast<size_t>(line.words[1])];
    *gap_em = (body0.l - marker.r) / Em(marker.font_size);
    return true;
}

// #669: a face's family: the /BaseFont with its subset tag removed, lower-cased, reduced to
// letters, and stripped of the words that only name a style ("Arial-BoldMT" and "ArialMT" are
// both "arial"). Two names with one family are one typeface in two styles, not two typefaces.
std::string FaceFamily(const std::string& name) {
    std::string out;
    const size_t plus = name.find('+');
    for (size_t i = plus == std::string::npos ? 0 : plus + 1; i < name.size(); i++) {
        const unsigned char c = static_cast<unsigned char>(name[i]);
        if (std::isalpha(c)) out.push_back(static_cast<char>(std::tolower(c)));
    }
    static const char* const kStyleWords[] = {"semibold", "bold", "italic", "oblique", "regular", "roman",
                                              "black", "heavy", "medium", "light", "condensed", "narrow",
                                              "mt", "ps"};
    for (bool changed = true; changed;) {
        changed = false;
        for (const char* w : kStyleWords) {
            const size_t at = out.find(w);
            if (at != std::string::npos && out.size() > std::strlen(w)) {
                out.erase(at, std::strlen(w));
                changed = true;
            }
        }
    }
    return out;
}

// #669: the document-level borrow needs the marker drawn in a typeface of its own. Measured on
// the public and private corpora, a marker in the SAME typeface as the text after it is not a
// bullet glyph more often than it is: a tax form's multiplication "x" opens lines in the body
// face on every page of the form, a form's bold line labels "b", "c", "d" are the body family
// in bold, and a letter-spaced "S u m m a r y" opens lines with one-letter words. A symbol face
// (Wingdings, Symbol, ZapfDingbats, a producer's own bullet font) is a different family from
// the text it leads. Documents that draw bullets in the body family keep the per-page rule
// alone, as before.
bool MarkerFaceIsDistinct(const std::string* marker, const std::string* body) {
    if (marker == nullptr || body == nullptr) return false;
    const std::string m = FaceFamily(*marker);
    return !m.empty() && m != FaceFamily(*body);
}

// A line's first word is a marker (design §1.2 "Lists") followed by a gap and more body text
// on the same line. `ctx` carries the page's repeated letter markers (#664).
bool LineStartsListItem(const PageWork& pw, const Line& line, const ListMarkerContext& ctx) {
    std::vector<unsigned int> cps;
    double gap_em = 0;
    if (!LineMarkerCandidate(pw, line, &cps, &gap_em)) return false;
    if (IsListMarker(cps)) {
        // A glyph that can only be a marker needs only to be separated from the text; a dash,
        // a middle dot or an ordinal has to clear a gap wider than a word space (#664).
        const bool unambiguous = cps.size() == 1 && IsUnambiguousBulletCodepoint(cps[0]);
        return gap_em >= (unambiguous ? kGlyphMarkerGapEm : kListMarkerGapEm);
    }
    // A letter-valued marker has already earned its place by repeating down the page, so the
    // strict gap would be asking the same question twice.
    if (cps.size() != 1 || IsPlausibleSingleLetterWord(cps[0]) || gap_em < kGlyphMarkerGapEm) return false;
    if (ctx.AdmitsLetter(cps[0])) return true;
    // #669: this page is short of evidence; the document may not be.
    const Word& marker = pw.words[static_cast<size_t>(line.words[0])];
    const std::string* font = marker.chars.empty() ? nullptr : pw.chars[static_cast<size_t>(marker.chars[0])].font;
    const Word& body0 = pw.words[static_cast<size_t>(line.words[1])];
    const std::string* body_font = body0.chars.empty() ? nullptr : pw.chars[static_cast<size_t>(body0.chars[0])].font;
    return MarkerFaceIsDistinct(font, body_font) && ctx.AdmitsDocumentLetter(cps[0], font);
}

// #836: `line` starts with a marker and a gap that only the marker rule in BuildLines keeps whole.
bool LineHasTabbedMarker(const PageWork& pw, const Line& line) {
    std::vector<unsigned int> cps;
    double gap_em = 0;
    return LineMarkerCandidate(pw, line, &cps, &gap_em) && gap_em > kLineSplitFontSizeFactor && IsTabbedMarker(cps);
}

// One letter-valued marker candidate: where it starts and what it was drawn with (#669).
struct SeenLetterMarker {
    unsigned int cp;
    double x;
    const std::string* font;   // nullptr when PDFium could not name it
    const std::string* body_font;   // the face of the word after the marker, likewise
};

// Every line on the page that opens with a letter-valued single-character word standing off
// from the text after it. Order does not matter to the callers, which only count.
std::vector<SeenLetterMarker> CollectLetterMarkers(const PageWork& pw, const std::vector<int>& order) {
    std::vector<SeenLetterMarker> seen;
    for (int li : order) {
        const Line& line = pw.lines[static_cast<size_t>(li)];
        std::vector<unsigned int> cps;
        double gap_em = 0;
        if (!LineMarkerCandidate(pw, line, &cps, &gap_em)) continue;
        if (cps.size() != 1 || gap_em < kGlyphMarkerGapEm) continue;
        const unsigned int cp = cps[0];
        // A letter, and not one that stands alone as a word. Anything IsListMarker already
        // accepts is not this rule's business.
        if (!IsAsciiLetter(cp) && cp != 0x00E0 && cp != 0x00C0) continue;
        if (IsPlausibleSingleLetterWord(cp)) continue;
        if (IsListMarker(cps)) continue;
        const Word& marker = pw.words[static_cast<size_t>(line.words[0])];
        const std::string* font = marker.chars.empty() ? nullptr : pw.chars[static_cast<size_t>(marker.chars[0])].font;
        const Word& body0 = pw.words[static_cast<size_t>(line.words[1])];
        const std::string* body_font = body0.chars.empty() ? nullptr : pw.chars[static_cast<size_t>(body0.chars[0])].font;
        seen.push_back(SeenLetterMarker{cp, line.l, font, body_font});
    }
    return seen;
}

bool SameFont(const std::string* a, const std::string* b) {
    if (a == nullptr || b == nullptr) return a == b;
    return *a == *b;
}

// Which letter-valued single-character markers this page repeats at a stable x (#664). Run
// before classification, on the same reading order the classifier walks, and deliberately
// ignorant of IsBulletCodepoint: a code point that is already a bullet needs no evidence.
ListMarkerContext ComputeListMarkerContext(const PageWork& pw, const std::vector<int>& order, double body_size,
                                           const std::vector<DocumentMarker>* document) {
    const std::vector<SeenLetterMarker> seen = CollectLetterMarkers(pw, order);
    ListMarkerContext ctx;
    ctx.document = document;
    for (size_t i = 0; i < seen.size(); i++) {
        if (ctx.AdmitsLetter(seen[i].cp)) continue;
        // Count this code point's occurrences that share an x-cluster with this one, at the
        // same tolerance the depth clusters use.
        int in_cluster = 0;
        for (size_t k = 0; k < seen.size(); k++) {
            if (seen[k].cp != seen[i].cp) continue;
            if (std::fabs(seen[k].x - seen[i].x) <= kListDepthClusterEm * Em(body_size)) in_cluster++;
        }
        if (in_cluster >= kMinRepeatedLetterMarker) ctx.letters.push_back(seen[i].cp);
    }
    return ctx;
}

// #669: the signatures the per-page rule confirms, gathered across every page. A page
// confirms (cp, font) when at least kMinRepeatedLetterMarker lines open with that glyph in
// that named face inside one x-cluster -- the per-page rule's own test, with the face added.
// The signature is then good for kMinConfirmingPages or more such pages.
std::vector<DocumentMarker> ComputeDocumentMarkers(const std::vector<PageWork>& pages, double body_size) {
    const double tol = kListDepthClusterEm * Em(body_size);
    std::vector<DocumentMarker> out;
    std::vector<int> pages_confirming;   // parallel to `out`
    for (const PageWork& pw : pages) {
        if (pw.lines.empty()) continue;
        std::vector<int> order(pw.lines.size());
        for (size_t i = 0; i < order.size(); i++) order[i] = static_cast<int>(i);
        const std::vector<SeenLetterMarker> seen = CollectLetterMarkers(pw, order);
        std::vector<size_t> touched;   // signatures this page has already counted for
        for (size_t i = 0; i < seen.size(); i++) {
            // A marker in the very face of the text beside it is no signature (see
            // MarkerFaceIsDistinct), and neither is one PDFium cannot name.
            if (!MarkerFaceIsDistinct(seen[i].font, seen[i].body_font)) continue;
            int in_cluster = 0;
            for (size_t k = 0; k < seen.size(); k++) {
                if (seen[k].cp == seen[i].cp && SameFont(seen[k].font, seen[i].font) &&
                    MarkerFaceIsDistinct(seen[k].font, seen[k].body_font) &&
                    std::fabs(seen[k].x - seen[i].x) <= tol) in_cluster++;
            }
            if (in_cluster < kMinRepeatedLetterMarker) continue;
            size_t idx = out.size();
            for (size_t m = 0; m < out.size(); m++) {
                if (out[m].cp == seen[i].cp && out[m].font == *seen[i].font) { idx = m; break; }
            }
            if (idx == out.size()) {
                DocumentMarker dm;
                dm.cp = seen[i].cp;
                dm.font = *seen[i].font;
                out.push_back(std::move(dm));
                pages_confirming.push_back(0);
            }
            if (std::find(touched.begin(), touched.end(), idx) == touched.end()) {
                touched.push_back(idx);
                pages_confirming[idx]++;
            }
        }
    }
    std::vector<DocumentMarker> kept;
    for (size_t m = 0; m < out.size(); m++) {
        if (pages_confirming[m] >= kMinConfirmingPages) kept.push_back(std::move(out[m]));
    }
    return kept;
}

std::vector<double> ComputeListDepthClusters(const PageWork& pw, const std::vector<int>& order, double body_size,
                                             const ListMarkerContext& ctx) {
    std::vector<double> xs;
    for (int li : order) {
        const Line& line = pw.lines[static_cast<size_t>(li)];
        if (LineStartsListItem(pw, line, ctx)) xs.push_back(line.l);
    }
    std::sort(xs.begin(), xs.end());
    std::vector<double> clusters;
    for (double x : xs) {
        if (clusters.empty() || x - clusters.back() > kListDepthClusterEm * Em(body_size)) clusters.push_back(x);
    }
    return clusters;
}

int DepthForX(const std::vector<double>& clusters, double x) {
    int best = 0;
    double best_dist = 1e18;
    for (size_t i = 0; i < clusters.size(); i++) {
        const double d = std::fabs(x - clusters[i]);
        if (d < best_dist) { best_dist = d; best = static_cast<int>(i); }
    }
    return best + 1;
}

// A tentative heading test for ONE line (design §1.2 "Headings"), used both to decide
// whether to start a heading group and, for the size-based route, whether a following line
// continues it. The bold-at-body route additionally needs the gap that follows the whole
// group, which the caller checks once the group's extent is known.
bool LineQualifiesBySize(double line_size, double body_size) { return line_size >= kHeadingSizeRatio * body_size; }

// design §1.2 "Paragraphs" / "Headings": gathers consecutive lines from `order[i]` into one
// content block, dispatching to a heading, a list item or a paragraph. Returns the number of
// lines consumed (always >= 1).
size_t GatherOneBlock(const PageWork& pw, const std::vector<int>& order, size_t i, double body_size,
                      double raw_median_pitch, const std::vector<double>& column_width,
                      const std::vector<double>& list_clusters, const ListMarkerContext& marker_ctx,
                      int page_index, BlockImpl* out) {
    const int li = order[i];
    const Line& line = pw.lines[static_cast<size_t>(li)];
    const double line_size = LineFontSize(pw, line);
    const double col_w = (li < static_cast<int>(column_width.size()) && column_width[static_cast<size_t>(li)] > 0)
                              ? column_width[static_cast<size_t>(li)]
                              : pw.width;
    // kMaxSingleLinePitchToBodySizeRatio's comment explains why: the page-relative median
    // alone cannot tell isolated lines from a wrapped paragraph when every line on the page
    // is equally isolated.
    const double median_pitch = (std::min)(raw_median_pitch, body_size * kMaxSingleLinePitchToBodySizeRatio);

    // --- Heading: size-based, up to kHeadingMaxLines lines ---
    const bool by_size = LineQualifiesBySize(line_size, body_size);
    const bool line_bold = LineIsBold(pw, line);
    const bool signatory = (by_size || line_bold) && LineIsInSignatureBlock(pw, line, line_size);
    if (by_size && !signatory) {
        std::vector<int> group{li};
        size_t j = i + 1;
        while (j < order.size() && group.size() < static_cast<size_t>(kHeadingMaxLines)) {
            const int nli = order[j];
            const Line& nline = pw.lines[static_cast<size_t>(nli)];
            const double nsize = LineFontSize(pw, nline);
            const double pitch = LineCentre(pw.lines[static_cast<size_t>(group.back())]) - LineCentre(nline);
            if (LineQualifiesBySize(nsize, body_size) && pitch >= 0.5 * median_pitch && pitch < kParagraphPitchFactor * median_pitch) {
                group.push_back(nli);
                j++;
            } else {
                break;
            }
        }
        out->info.kind = MEGAPDF_BLOCK_HEADING;
        out->info.page = page_index;
        out->info.object_index = -1;
        out->heading_size = line_size;
        out->heading_bold_at_body = false;
        const auto pieces = BuildPieces(ViewOf(pw), group,0);
        out->spans = SliceIntoSpans(pieces);
        out->text = ConcatSpanText(out->spans);
        double l = 1e18, b = 1e18, r = -1e18, t = -1e18;
        for (int gi : group) {
            const Line& gl = pw.lines[static_cast<size_t>(gi)];
            l = (std::min)(l, gl.l); b = (std::min)(b, gl.b); r = (std::max)(r, gl.r); t = (std::max)(t, gl.t);
        }
        out->info.bounds = megapdf_rect{l, b, r, t};
        return group.size();
    }

    // --- Heading: bold-at-body, one line, needs the trailing gap ---
    double next_gap = -1;
    if (i + 1 < order.size()) {
        const Line& nxt = pw.lines[static_cast<size_t>(order[i + 1])];
        next_gap = LineCentre(line) - LineCentre(nxt);
    }
    const double line_width = line.r - line.l;
    if (line_bold && !signatory && line_size >= body_size - 0.01 && line_width < kHeadingBoldColumnWidthFactor * col_w &&
        next_gap >= kHeadingBoldGapPitchFactor * median_pitch) {
        out->info.kind = MEGAPDF_BLOCK_HEADING;
        out->info.page = page_index;
        out->info.object_index = -1;
        out->heading_size = line_size;
        out->heading_bold_at_body = true;
        out->heading_tabbed_marker = LineHasTabbedMarker(pw, line);
        const std::vector<int> group{li};
        const auto pieces = BuildPieces(ViewOf(pw), group,0);
        out->spans = SliceIntoSpans(pieces);
        out->text = ConcatSpanText(out->spans);
        out->info.bounds = megapdf_rect{line.l, line.b, line.r, line.t};
        return 1;
    }

    // --- List item ---
    if (LineStartsListItem(pw, line, marker_ctx)) {
        const Word& marker_word = pw.words[static_cast<size_t>(line.words[0])];
        const Word& first_body_word = pw.words[static_cast<size_t>(line.words[1])];
        std::vector<int> group{li};
        size_t j = i + 1;
        const double item_text_left = first_body_word.l;
        // #496: a numbered paragraph's continuation lines often return to the margin, under the
        // NUMBER rather than under the text after it. Cutting the item there left a wrap hyphen on
        // the item's first line stranded in a block of its own: on one UN document, 179 of 367
        // such hyphens, each one a word the reference side counts once and this side twice.
        double item_marker_left = line.l;
        while (j < order.size()) {
            const int nli = order[j];
            const Line& nline = pw.lines[static_cast<size_t>(nli)];
            if (LineStartsListItem(pw, nline, marker_ctx)) break;
            if (LineQualifiesBySize(LineFontSize(pw, nline), body_size)) break;
            if (std::fabs(nline.l - item_text_left) > kParagraphLeftEdgeToleranceEm * Em(body_size) &&
                std::fabs(nline.l - item_marker_left) > kParagraphLeftEdgeToleranceEm * Em(body_size)) {
                // An indented item ("a)", "b)" under a numbered paragraph) whose second line
                // returns to the margin, to the LEFT of its own number: the same first-line
                // indent the paragraph rule below allows, on the number instead. 144 of the 367
                // stranded hyphens on the UN document. Only the second line is read that way,
                // and the margin is then the item's left edge.
                const double left_of_marker = item_marker_left - nline.l;
                if (group.size() == 1 && left_of_marker > 0 && left_of_marker <= kFirstLineIndentMaxEm * Em(body_size)) {
                    item_marker_left = nline.l;
                } else {
                    break;
                }
            }
            const double pitch = LineCentre(pw.lines[static_cast<size_t>(group.back())]) - LineCentre(nline);
            if (pitch >= kParagraphGapPitchFactor * median_pitch) break;
            group.push_back(nli);
            j++;
        }
        out->info.kind = MEGAPDF_BLOCK_LIST_ITEM;
        out->info.page = page_index;
        out->info.object_index = -1;
        out->info.level = DepthForX(list_clusters, line.l);
        const auto marker_cps = WordCodepoints(pw.chars, marker_word);
        out->marker = EncodeUtf16(marker_cps);
        const auto pieces = BuildPieces(ViewOf(pw), group,1);
        out->spans = SliceIntoSpans(pieces);
        out->text = ConcatSpanText(out->spans);
        double l = 1e18, b = 1e18, r = -1e18, t = -1e18;
        for (int gi : group) {
            const Line& gl = pw.lines[static_cast<size_t>(gi)];
            l = (std::min)(l, gl.l); b = (std::min)(b, gl.b); r = (std::max)(r, gl.r); t = (std::max)(t, gl.t);
        }
        out->info.bounds = megapdf_rect{l, b, r, t};
        return group.size();
    }

    // --- Paragraph (the default) ---
    {
        std::vector<int> group{li};
        size_t j = i + 1;
        double first_left = line.l;
        const bool alone = signatory && LineIsRule(pw, line);   // #843: what follows is not its text
        while (!alone && j < order.size()) {
            const int nli = order[j];
            const Line& nline = pw.lines[static_cast<size_t>(nli)];
            if (LineQualifiesBySize(LineFontSize(pw, nline), body_size)) break;
            if (LineStartsListItem(pw, nline, marker_ctx)) break;
            const double pitch = LineCentre(pw.lines[static_cast<size_t>(group.back())]) - LineCentre(nline);
            if (pitch >= kParagraphGapPitchFactor * median_pitch || pitch >= kParagraphPitchFactor * median_pitch) break;
            const double left_diff = nline.l - first_left;
            if (left_diff > kParagraphIndentEm * Em(body_size)) break;   // a first-line indent starts a new paragraph
            if (std::fabs(left_diff) > kParagraphLeftEdgeToleranceEm * Em(body_size)) {
                // #496: the first line of a typeset paragraph is indented and the rest return to
                // the margin. Only the SECOND line is read that way (the group still holds just
                // the first), and from then on the margin is the paragraph's left edge, so a
                // later line is compared with that and not with the indented first line.
                if (group.size() == 1 && -left_diff <= kFirstLineIndentMaxEm * Em(body_size)) {
                    first_left = nline.l;
                } else {
                    break;
                }
            }
            group.push_back(nli);
            j++;
        }
        out->info.kind = MEGAPDF_BLOCK_PARAGRAPH;
        out->info.page = page_index;
        out->info.object_index = -1;
        const auto pieces = BuildPieces(ViewOf(pw), group,0);
        out->spans = SliceIntoSpans(pieces);
        out->text = ConcatSpanText(out->spans);
        double l = 1e18, b = 1e18, r = -1e18, t = -1e18;
        for (int gi : group) {
            const Line& gl = pw.lines[static_cast<size_t>(gi)];
            l = (std::min)(l, gl.l); b = (std::min)(b, gl.b); r = (std::max)(r, gl.r); t = (std::max)(t, gl.t);
        }
        out->info.bounds = megapdf_rect{l, b, r, t};
        return group.size();
    }
}

// No genuine section heading is pure digits/currency/punctuation with no letter in it at all
// (a dollar amount, an account number, a bare code, a lone colon or dash) -- but this is a
// POSITIVE allowlist (digits plus the punctuation such a value is made of), not "contains no
// Latin letter": code review on this PR caught that the obvious negative phrasing (this file
// already has an ASCII/Latin-1/Latin-Extended-A IsLetterCp-style test elsewhere, e.g.
// IsAsciiLetter/IsRomanLetter above) would demote a genuine, isolated heading written in any
// script that test does not cover -- Cyrillic, Greek, Arabic, CJK -- merely because none of its
// letters are recognised, which is exactly the over-suppression this fix must not introduce.
// An allowlist cannot make that mistake: a real word in ANY script is not made entirely of
// digits and this punctuation set, whether or not this file's letter-detection covers its
// alphabet. At least one digit is required, so a heading that is pure punctuation (not a
// realistic bold-at-body heading, and not a numeric label either) does not qualify.
bool IsNumericLikePunctuation(unsigned int cp) {
    switch (cp) {
        case '.': case ',': case ':': case ';': case '-': case '(': case ')': case '/':
        case '%': case '#': case '$': case 0x00A3 /* £ */: case 0x20AC /* € */: case ' ':
            return true;
        default:
            return false;
    }
}

bool IsNumericLikeText(const U16& text) {
    bool saw_digit = false;
    for (unsigned short u : text) {
        if (IsAsciiDigit(u)) { saw_digit = true; continue; }
        if (!IsNumericLikePunctuation(u)) return false;
    }
    return saw_digit;
}

// #375: demotes (to PARAGRAPH -- every character stays in a block, design §1 item 8) the
// bold-at-body-size HEADING blocks kHeadingRunSuppressThreshold's comment explains are almost
// never real headings: a run of kHeadingRunSuppressThreshold or more of them back-to-back in
// `content` (HEADING/PARAGRAPH/LIST_ITEM blocks only, in reading order -- the same set
// BuildPageContent's own content stream holds before figures/fields/furniture are spliced in,
// so one of those between two heading candidates does not itself break a run), or a single one
// whose whole text is numeric-like regardless of run length. Runs are found by kind and
// heading_bold_at_body alone (not by proximity/style beyond that): a run's members already
// share "bold, <= body size, wide enough of a gap to end the previous block" by construction,
// since GatherOneBlock only emits a HEADING block that way.
//
// #836: a heading that starts with a marker a tab away ("1.   Subscription") starts a new run.
// Its number says it is not a label of the line above it.
//
// Called once per page (BuildPageContent), on that page's own `content` alone: a tabular/label
// run whose last row falls on one page and continues at the top of the next is judged as two
// separate, shorter runs rather than one, which can leave a short remainder run (as short as a
// single block on each side) unsuppressed by the run-length signal alone. Not joined across the
// page boundary here -- BuildPageContent has no easy access to the next/previous page's already-
// built content at the point this runs, and the corpus measurement in this PR's PR description
// (run lengths, not page boundaries) does not show this materially understating the fix's
// effect. The numeric-like check is unaffected either way, since it does not depend on run
// length.
void DemoteFalsePositiveHeadingRuns(std::vector<BlockImpl>* content) {
    size_t k = 0;
    while (k < content->size()) {
        BlockImpl& first = (*content)[k];
        if (first.info.kind != MEGAPDF_BLOCK_HEADING || !first.heading_bold_at_body) {
            k++;
            continue;
        }
        size_t j = k + 1;
        while (j < content->size() && (*content)[j].info.kind == MEGAPDF_BLOCK_HEADING &&
               (*content)[j].heading_bold_at_body && !(*content)[j].heading_tabbed_marker) {
            j++;
        }
        const size_t run_len = j - k;
        const bool demote_run = run_len >= kHeadingRunSuppressThreshold;
        for (size_t m = k; m < j; m++) {
            BlockImpl& cand = (*content)[m];
            if (demote_run || IsNumericLikeText(cand.text)) {
                cand.info.kind = MEGAPDF_BLOCK_PARAGRAPH;
            }
        }
        k = j;
    }
}

// design §1 item 8 / §1.2: rotated or otherwise unclassified characters are kept out of
// normal grouping (BuildOnePage never hands them to GatherOneBlock) and become one trailing
// paragraph at the end of the page's order, rather than vanishing.
bool BuildLeftoverParagraph(const PageWork& pw, int page_index, BlockImpl* out) {
    if (pw.leftover_words.empty()) return false;
    std::vector<Line> leftover_lines = BuildLines(pw.leftover_words);
    if (leftover_lines.empty()) return false;
    std::vector<int> all(leftover_lines.size());
    for (size_t i = 0; i < all.size(); i++) all[i] = static_cast<int>(i);
    std::stable_sort(all.begin(), all.end(), [&](int a, int b) {
        if (leftover_lines[static_cast<size_t>(a)].t != leftover_lines[static_cast<size_t>(b)].t)
            return leftover_lines[static_cast<size_t>(a)].t > leftover_lines[static_cast<size_t>(b)].t;
        return leftover_lines[static_cast<size_t>(a)].l < leftover_lines[static_cast<size_t>(b)].l;
    });
    const auto pieces = BuildPieces(TextView{pw.chars, pw.leftover_words, leftover_lines}, all, 0);
    out->info.kind = MEGAPDF_BLOCK_PARAGRAPH;
    out->info.page = page_index;
    out->info.object_index = -1;
    out->spans = SliceIntoSpans(pieces);
    out->text = ConcatSpanText(out->spans);
    double l = 1e18, b = 1e18, r = -1e18, t = -1e18;
    for (int gi : all) {
        const Line& gl = leftover_lines[static_cast<size_t>(gi)];
        l = (std::min)(l, gl.l); b = (std::min)(b, gl.b); r = (std::max)(r, gl.r); t = (std::max)(t, gl.t);
    }
    out->info.bounds = megapdf_rect{l, b, r, t};
    return true;
}

// #671: an image object's stored resolution, for a consumer that has to describe a picture it
// is not going to show. 0x0 when PDFium will not say -- the caller then omits it rather than
// printing a confident "0 x 0 px".
//
// #677: and what PDFium already computes alongside it and we used to throw away -- the effective
// resolution against the size the image occupies, the bit depth, and the colour space. A 1-bit
// image is a bilevel document scan, the strongest "OCR will work here" sign there is. All of it is
// zero when PDFium will not say, which is also what a caller must treat as "unknown".
// How an image is stored, as far as describing it is concerned (#696). PDFium answers
// FPDFImageObj_GetImageMetadata's bit depth and colour space for JPEG 2000 and JBIG2 by decoding
// the whole image: a 1,710-page JPEG 2000 scan took 382 s to export as Markdown, against 14 s
// before #677, nearly all of it decoding pictures nobody was going to see. The filter names come
// from the image's own dictionary, which costs nothing.
enum class ImageCodec { Other, Jpx, Jbig2 };

ImageCodec CodecOf(FPDF_PAGEOBJECT obj) {
    const int filters = FPDFImageObj_GetImageFilterCount(obj);
    for (int k = 0; k < filters; k++) {
        char name[32] = {};
        const unsigned long n = FPDFImageObj_GetImageFilter(obj, k, name, sizeof name);
        if (n == 0 || n > sizeof name) continue;
        if (std::strcmp(name, "JPXDecode") == 0) return ImageCodec::Jpx;
        if (std::strcmp(name, "JBIG2Decode") == 0) return ImageCodec::Jbig2;
    }
    return ImageCodec::Other;
}

void ReadImagePixelSize(FPDF_PAGE page, FPDF_PAGEOBJECT obj, megapdf_block_image_info* out) {
    unsigned int w = 0, h = 0;
    if (obj == nullptr || !FPDFImageObj_GetImagePixelSize(obj, &w, &h)) return;
    out->pixel_width = static_cast<int>(w);
    out->pixel_height = static_cast<int>(h);
    // Rounded to a whole DPI, negatives and NaN to 0: the field is an int and "unknown" is 0. A
    // positive resolution never rounds DOWN to 0 -- a 2 px image stretched over a page is 0.24 DPI,
    // which is a real and useless answer, not the same thing as PDFium declining to say.
    auto whole = [](float dpi) { return dpi > 0.0f ? (std::max)(1, static_cast<int>(std::lround(dpi))) : 0; };
    // The effective resolution is PDFium's own formula (pixels over the object's bounding rect,
    // in inches), computed here so it does not cost a decode (#696).
    float l = 0, b = 0, r = 0, t = 0;
    if (FPDFPageObj_GetBounds(obj, &l, &b, &r, &t) && r > l && t > b) {
        out->dpi_horizontal = whole(static_cast<float>(w) / (r - l) * 72.0f);
        out->dpi_vertical = whole(static_cast<float>(h) / (t - b) * 72.0f);
    }
    switch (CodecOf(obj)) {
    case ImageCodec::Jbig2:
        // Bilevel by definition (ISO 32000-1 7.4.7: BitsPerComponent 1), which is the one fact
        // #677 wanted the depth for. The colour space stays unknown.
        out->bits_per_pixel = 1;
        return;
    case ImageCodec::Jpx:
        // The depth is in the codestream: unknown (0) rather than decoded to find out.
        return;
    case ImageCodec::Other:
        break;
    }
    FPDF_IMAGEOBJ_METADATA meta{};
    if (!FPDFImageObj_GetImageMetadata(obj, page, &meta)) return;
    out->bits_per_pixel = static_cast<int>(meta.bits_per_pixel);
    out->colorspace = meta.colorspace;
}

// True when an image object's placed size meets design §1.2's figure rule. `bounds` is already
// in the layout frame.
bool IsFigureSized(const megapdf_rect& bounds) {
    const double w_cm = (bounds.right - bounds.left) / kPointsPerCm;
    const double h_cm = (bounds.top - bounds.bottom) / kPointsPerCm;
    return w_cm * h_cm >= kFigureMinAreaCm2;
}

// design §1.2 "Figures": image page objects with an area >= 1 cm^2.
std::vector<BlockImpl> BuildFigures(const megapdf_page* page, int page_index, const PageFrame& frame) {
    std::vector<BlockImpl> figures;
    FPDF_PAGE raw = PageHandle(page);
    const int count = megapdf_page_object_count(page);
    for (int i = 0; i < count; i++) {
        if (megapdf_object_type(page, i) != 3 /* FPDF_PAGEOBJ_IMAGE */) continue;
        megapdf_rect bounds{};
        if (megapdf_object_bounds(page, i, &bounds) != MEGAPDF_OK) continue;
        bounds = ToLayoutRect(frame, bounds);   // #472: reported turned, laid out in the text's frame
        if (!IsFigureSized(bounds)) continue;
        BlockImpl b;
        b.info.kind = MEGAPDF_BLOCK_FIGURE;
        b.info.page = page_index;
        b.info.bounds = bounds;
        b.info.object_index = i;
        b.image.count = 1;
        ReadImagePixelSize(raw, FPDFPage_GetObject(raw, i), &b.image);
        figures.push_back(std::move(b));
    }
    return figures;
}

// #671: what a textless page's lone PAGE_IMAGE block says it stands for. A scanned page and a
// genuinely empty one both reach BuildPageContent's no-text branch and used to produce the same
// "[Page N has no text layer]" byte for byte, which is the one thing a caller cannot act on.
// Counts by the same figure size rule, so a page carrying nothing but a hairline rule or a
// 4 mm icon still reads as empty rather than as a picture.
megapdf_block_image_info SummarisePageImages(const megapdf_page* page, const PageFrame& frame) {
    megapdf_block_image_info out{};
    FPDF_PAGE raw = PageHandle(page);
    const int count = megapdf_page_object_count(page);
    int only = -1;
    for (int i = 0; i < count; i++) {
        if (megapdf_object_type(page, i) != 3 /* FPDF_PAGEOBJ_IMAGE */) continue;
        megapdf_rect bounds{};
        if (megapdf_object_bounds(page, i, &bounds) != MEGAPDF_OK) continue;
        if (!IsFigureSized(ToLayoutRect(frame, bounds))) continue;
        only = out.count == 0 ? i : -1;   // a resolution to report only while there is one image
        out.count++;
    }
    if (only >= 0) ReadImagePixelSize(raw, FPDFPage_GetObject(raw, only), &out);
    return out;
}

// design §1 item 7: form fields are blocks (kind FIELD), from the existing
// megapdf_form_fields_load (contract 3); empty text fields and unchecked boxes are omitted
// unless MEGAPDF_STRUCTURE_ALL_FIELDS.
std::vector<BlockImpl> BuildFields(const megapdf_page* page, int page_index, unsigned int flags, const PageFrame& frame) {
    std::vector<BlockImpl> out;
    megapdf_form_fields* fields = megapdf_form_fields_load(page);
    if (fields == nullptr) return out;
    const bool all_fields = (flags & MEGAPDF_STRUCTURE_ALL_FIELDS) != 0;
    const size_t n = megapdf_form_field_count(fields);
    for (size_t i = 0; i < n; i++) {
        megapdf_form_field f{};
        if (megapdf_form_field_get(fields, i, &f) != MEGAPDF_OK) continue;
        const size_t name_len = megapdf_form_field_string(fields, i, MEGAPDF_FIELD_NAME, nullptr, 0);
        U16 name(name_len);
        if (name_len > 0) megapdf_form_field_string(fields, i, MEGAPDF_FIELD_NAME, name.data(), name_len);
        const size_t value_len = megapdf_form_field_string(fields, i, MEGAPDF_FIELD_VALUE, nullptr, 0);
        U16 value(value_len);
        if (value_len > 0) megapdf_form_field_string(fields, i, MEGAPDF_FIELD_VALUE, value.data(), value_len);

        const bool is_checkish = f.kind == MEGAPDF_FIELD_CHECKBOX || f.kind == MEGAPDF_FIELD_RADIO;
        const bool has_content = is_checkish ? f.is_checked != 0 : !value.empty();
        if (!has_content && !all_fields) continue;

        BlockImpl b;
        b.info.kind = MEGAPDF_BLOCK_FIELD;
        b.info.page = page_index;
        b.info.bounds = ToLayoutRect(frame, f.bounds);   // #472
        b.info.object_index = -1;
        b.marker = name;
        b.text = value;
        out.push_back(std::move(b));
    }
    megapdf_form_fields_free(fields);
    return out;
}

// Splices `extra` blocks (figures, fields) into the already-ordered `content` sequence by
// vertical position: `content`'s own relative order is authoritative (it is what the XY-cut
// worked out), so an extra block is inserted just before the first content block that is
// below it, never used to reorder the content blocks themselves.
void SpliceByPosition(std::vector<BlockImpl>* content, std::vector<BlockImpl>&& extra) {
    for (auto& item : extra) {
        size_t pos = content->size();
        for (size_t k = 0; k < content->size(); k++) {
            if ((*content)[k].info.bounds.top < item.info.bounds.top) { pos = k; break; }
        }
        content->insert(content->begin() + static_cast<long>(pos), std::move(item));
    }
}

bool RectsOverlap(const megapdf_rect& a, const megapdf_rect& b) {
    constexpr double kEps = 0.5;   // points; touching edges are not an overlap
    return a.left < b.right - kEps && b.left < a.right - kEps && a.bottom < b.top - kEps && b.bottom < a.top - kEps;
}

// #384: true when `content_blocks` (already in final reading order) contains a pair of
// reading-order-adjacent blocks that are "geometrically distant" in the specific sense #384
// describes -- a jump that does not correspond to a normal column-to-column or page-to-page
// transition. Concretely: the two blocks sit in essentially the same horizontal band
// (kReadingOrderJumpOverlapFrac of the narrower one's width or more overlaps the other's) --
// so this is NOT a move to a new column, which legitimately jumps far with no horizontal
// overlap at all, whatever the distance -- yet the later block starts above where the earlier
// one ended by more than kConfidenceReadingOrderJumpBodySizes body-size units, i.e. the
// reading order went backward within what looks like one column. tools/structure-check's
// MaxBackwardJumpUnits (kept in sync by hand, the same convention structure_check.cpp's own
// kSoftHyphen comment documents for another #354-era measure) computes the identical test
// against contract 9's public bounds, which is how the constants above were picked and how
// #384's PR verifies this fires on the pages the corpus measurement flagged.
bool HasImplausibleReadingOrderJump(const std::vector<BlockImpl>& content_blocks, double body_size) {
    if (body_size <= 0) return false;
    for (size_t i = 1; i < content_blocks.size(); i++) {
        const megapdf_rect& a = content_blocks[i - 1].info.bounds;
        const megapdf_rect& b = content_blocks[i].info.bounds;
        const double overlap = (std::min)(a.right, b.right) - (std::max)(a.left, b.left);
        const double min_width = (std::min)(a.right - a.left, b.right - b.left);
        if (min_width <= 0 || overlap <= kReadingOrderJumpOverlapFrac * min_width) continue;   // different column
        const double backward = b.top - a.bottom;   // > 0: b starts above where a ended
        if (backward > kConfidenceReadingOrderJumpBodySizes * body_size) return true;
    }
    return false;
}

// design §1 item 6: 0-100 per page. Starts at 100; the three fixed deductions are named
// constants above; the fourth ("the share of characters left in no block") has none to name
// since it is proportional — see the comment at BuildOnePage's PAGE_IMAGE-free-text branch
// for why this implementation's share is close to zero in practice (rotated/unclassified
// text still becomes a block, just a lower-confidence trailing one). A fifth, #384's own
// reading-order-jump deduction, is folded in here too rather than kept as a separate pass, for
// the same reason the other four already share one function: this is the one place design §1
// item 6's whole point -- one page-level confidence number -- gets computed.
int ComputeConfidence(const PageWork& pw, bool too_many_columns, const std::vector<BlockImpl>& content_blocks,
                      double body_size) {
    int score = 100;
    if (pw.total_real_chars > 0) {
        const double rotated_share = static_cast<double>(pw.rotated_chars) / pw.total_real_chars;
        if (rotated_share > kConfidenceRotatedTextShare) score -= kConfidenceRotatedTextPenalty;
    }
    if (too_many_columns) score -= kConfidenceTooManyColumnsPenalty;
    for (size_t i = 0; i < content_blocks.size(); i++) {
        for (size_t j = i + 1; j < content_blocks.size(); j++) {
            if (RectsOverlap(content_blocks[i].info.bounds, content_blocks[j].info.bounds)) {
                score -= kConfidenceOverlapPenalty;
                i = content_blocks.size();   // once is enough (design: "minus 20 when blocks overlap", not per pair)
                break;
            }
        }
    }
    if (HasImplausibleReadingOrderJump(content_blocks, body_size)) score -= kConfidenceReadingOrderJumpPenalty;
    return (std::max)(0, (std::min)(100, score));
}

// #781: a wrap hyphen at the end of a block whose continuation is the first word of the NEXT
// block.
//
// BuildPieces joins a hyphen-ending line only to the next line of the same block. When the
// paragraph builder cuts the block at that line (the pitch rule against a median dragged down by
// side-by-side columns, a left-edge or indent break), the hyphen is stranded: `alimen-` ends one
// block and `tation` starts the next, and the fidelity reference, which reads PDFium's content
// order and joins them, counts one word where this side counts two (3 unmatched words each; on
// the vendor corpus 336 of 912, #781). Measured, not assumed: 120 of the 184 breaks after a
// hyphen-ending line were the pitch rule.
//
// The repair moves that ONE word. The block boundary stays where the paragraph builder put it
// (a real paragraph break must not be erased by a hyphen), the prefix's block takes the
// continuation word with the hyphen stripped, and the next block loses its first word. Only the
// cases BuildPieces' own join decides the same way are touched, and no more:
//   - the prefix's last character is one PDFium flagged as a wrap hyphen (Char::is_hyphen), or a
//     soft hyphen (BuildPieces joins a soft hyphen whatever follows; here it also needs the
//     lowercase test below, because a soft hyphen in a run of digits was measured to cost a match). A literal U+002D/U+2010 PDFium did not flag is NOT joined here, although
//     BuildPieces does join those inside a block: the reference does not, and across a block
//     boundary there is no line geometry to say it was a wrap. A lone "-" word is not a prefix.
//   - the continuation is the character the producer drew right after the hyphen (PDFium's own
//     order), not merely the next block's first word; see the test below for why.
//   - the next block is a PARAGRAPH (never a heading, list item or figure) whose first word
//     starts with a lower-case letter, BuildPieces' own `strip` test (IsLowerLetter, #756).
//     Upper case or a digit leaves both blocks alone.
//   - the prefix's block is a PARAGRAPH or LIST_ITEM.
// `groups[k]` holds block k's line indices; `content` and `groups` are parallel. A next block
// whose only content was that word is removed.
void JoinHyphenAcrossBlocks(const PageWork& pw, std::vector<BlockImpl>* content,
                            const std::vector<std::vector<int>>& groups) {
    const size_t n = content->size();
    if (n < 2 || groups.size() != n) return;
    const TextView view = ViewOf(pw);
    std::vector<int> tail(n, -1);        // word index appended to block k
    std::vector<char> skip_first(n, 0);  // block k's first word was handed to block k-1
    bool any = false;
    for (size_t k = 0; k + 1 < n; k++) {
        BlockImpl& a = (*content)[k];
        BlockImpl& b = (*content)[k + 1];
        if (a.info.kind != MEGAPDF_BLOCK_PARAGRAPH && a.info.kind != MEGAPDF_BLOCK_LIST_ITEM) continue;
        if (b.info.kind != MEGAPDF_BLOCK_PARAGRAPH) continue;
        const auto& ga = groups[k];
        const auto& gb = groups[k + 1];
        if (ga.empty() || gb.empty() || tail[k] >= 0) continue;
        const Line& a_last = pw.lines[static_cast<size_t>(ga.back())];
        const Line& b_first = pw.lines[static_cast<size_t>(gb.front())];
        if (b_first.words.empty() || a_last.words.empty()) continue;
        // A list item's marker is not a prefix, and a first line already handed on has nothing
        // left to end on.
        size_t a_first_word = (a.info.kind == MEGAPDF_BLOCK_LIST_ITEM && ga.size() == 1) ? 1 : 0;
        if (skip_first[k] && ga.size() == 1) a_first_word = 1;
        if (a_last.words.size() <= a_first_word) continue;
        const Word& last_word = pw.words[static_cast<size_t>(a_last.words.back())];
        if (last_word.chars.size() < 2) continue;
        const Char& last_char = pw.chars[static_cast<size_t>(last_word.chars.back())];
        const auto last_cps = WordCodepoints(pw.chars, last_word);
        const bool soft = !last_cps.empty() && last_cps.back() == kSoftHyphen;
        if (!last_char.is_hyphen && !soft) continue;
        const int next_word_index = b_first.words.front();
        const auto next_cps = WordCodepoints(pw.chars, pw.words[static_cast<size_t>(next_word_index)]);
        if (next_cps.empty()) continue;
        if (!IsLowerLetter(next_cps[0])) continue;
        // The continuation must be what the producer drew NEXT: the character right after the
        // hyphen in PDFium's order (`chars` holds only real, non-whitespace characters, so
        // consecutive indices are consecutive in the content). Without this, a prefix ending a
        // block in one column took the first lowercase word of whatever block came next in
        // reading order -- a different word from the one the hyphen wraps into -- and glued two
        // unrelated words together. 30 of 4,084 private documents got worse that way before the
        // test existed (measured, #781); the interleaved-column cases whose real continuation is
        // elsewhere are the diagnosis's class (b) and stay stranded rather than wrongly joined.
        if (pw.words[static_cast<size_t>(next_word_index)].chars.front() != last_word.chars.back() + 1) continue;
        tail[k] = next_word_index;
        skip_first[k + 1] = 1;
        any = true;
    }
    if (!any) return;

    std::vector<char> drop(n, 0);
    for (size_t k = 0; k < n; k++) {
        if (tail[k] < 0 && !skip_first[k]) continue;
        BlockImpl& blk = (*content)[k];
        const auto& g = groups[k];
        std::vector<Line> local;
        std::vector<int> idx;
        local.reserve(g.size() + 1);
        for (int li : g) {
            idx.push_back(static_cast<int>(local.size()));
            local.push_back(pw.lines[static_cast<size_t>(li)]);
        }
        if (tail[k] >= 0) {
            const Word& w = pw.words[static_cast<size_t>(tail[k])];
            Line synthetic;
            synthetic.words.push_back(tail[k]);
            synthetic.l = w.l; synthetic.b = w.b; synthetic.r = w.r; synthetic.t = w.t;
            idx.push_back(static_cast<int>(local.size()));
            local.push_back(std::move(synthetic));
        }
        size_t first_offset = blk.info.kind == MEGAPDF_BLOCK_LIST_ITEM ? 1 : 0;
        if (skip_first[k]) first_offset = 1;
        const auto pieces = BuildPieces(TextView{view.chars, view.words, local}, idx, first_offset);
        if (pieces.empty()) {
            drop[k] = 1;
            continue;
        }
        blk.spans = SliceIntoSpans(pieces);
        blk.text = ConcatSpanText(blk.spans);
        if (skip_first[k] && pw.lines[static_cast<size_t>(g.front())].words.size() <= 1 && g.size() > 1) {
            // The first line held only the handed-over word: the block's extent is the rest.
            double l = 1e18, bb = 1e18, r = -1e18, t = -1e18;
            for (size_t gi = 1; gi < g.size(); gi++) {
                const Line& gl = pw.lines[static_cast<size_t>(g[gi])];
                l = (std::min)(l, gl.l); bb = (std::min)(bb, gl.b); r = (std::max)(r, gl.r); t = (std::max)(t, gl.t);
            }
            blk.info.bounds = megapdf_rect{l, bb, r, t};
        }
    }
    std::vector<BlockImpl> kept;
    kept.reserve(n);
    for (size_t k = 0; k < n; k++) {
        if (!drop[k]) kept.push_back(std::move((*content)[k]));
    }
    *content = std::move(kept);
}

struct PageResult {
    std::vector<BlockImpl> blocks;
    int confidence = 100;
};

// One page's blocks, in final reading order: PAGE_IMAGE alone for a page with no usable
// text (design §1 item 8); otherwise headings/paragraphs/list items in XY-cut order, a
// trailing paragraph for rotated/unclassified text, then figures and fields spliced in by
// position, furniture already removed (or kept, per `flags`) by the caller.
PageResult BuildPageContent(const megapdf_page* page, PageWork* pw, int page_index, double body_size,
                            unsigned int flags, const std::vector<BlockImpl>& furniture_blocks,
                            const std::vector<DocumentMarker>* document_markers) {
    PageResult result;
    if (pw->words.empty() && pw->leftover_words.empty()) {
        BlockImpl b;
        b.info.kind = MEGAPDF_BLOCK_PAGE_IMAGE;
        b.info.page = page_index;
        b.info.bounds = megapdf_rect{0, 0, pw->width, pw->height};
        b.info.object_index = -1;
        b.info.confidence = 100;
        b.image = SummarisePageImages(page, pw->frame);   // #671
        result.blocks.push_back(std::move(b));
        result.confidence = 100;
        return result;
    }

    bool too_many_columns = false;
    std::vector<double> column_width;
    const std::vector<int> order = OrderLines(pw->lines, &too_many_columns, &column_width);
    const double median_pitch = PageMedianPitch(pw->lines);
    // #664: the page's repeated letter markers first -- the depth clusters and the classifier
    // both have to agree about what counts as a marker, so they read the same context.
    const ListMarkerContext marker_ctx = ComputeListMarkerContext(*pw, order, body_size, document_markers);
    const std::vector<double> list_clusters = ComputeListDepthClusters(*pw, order, body_size, marker_ctx);

    std::vector<BlockImpl> content;
    std::vector<std::vector<int>> groups;   // #781: content[k]'s line indices
    size_t i = 0;
    while (i < order.size()) {
        BlockImpl block;
        const size_t consumed = GatherOneBlock(*pw, order, i, body_size, median_pitch, column_width, list_clusters,
                                               marker_ctx, page_index, &block);
        block.info.source = MEGAPDF_STRUCTURE_SOURCE_HEURISTIC;
        content.push_back(std::move(block));
        // GatherOneBlock consumes consecutive entries of `order`, so the block's lines are that run.
        groups.emplace_back(order.begin() + static_cast<std::ptrdiff_t>(i),
                            order.begin() + static_cast<std::ptrdiff_t>((std::min)(order.size(), i + (std::max<size_t>)(1, consumed))));
        i += (std::max<size_t>)(1, consumed);
    }
    DemoteFalsePositiveHeadingRuns(&content);
    JoinHyphenAcrossBlocks(*pw, &content, groups);   // #781
    BlockImpl leftover;
    if (BuildLeftoverParagraph(*pw, page_index, &leftover)) {
        leftover.info.source = MEGAPDF_STRUCTURE_SOURCE_HEURISTIC;
        content.push_back(std::move(leftover));
    }

    result.confidence = ComputeConfidence(*pw, too_many_columns, content, body_size);

    if (flags & MEGAPDF_STRUCTURE_KEEP_FURNITURE) {
        std::vector<BlockImpl> furniture_copy = furniture_blocks;
        SpliceByPosition(&content, std::move(furniture_copy));
    }

    SpliceByPosition(&content, BuildFigures(page, page_index, pw->frame));
    SpliceByPosition(&content, BuildFields(page, page_index, flags, pw->frame));
    for (auto& b : content) {
        b.info.source = MEGAPDF_STRUCTURE_SOURCE_HEURISTIC;
        b.info.confidence = result.confidence;   // one score per page (design §1 item 6); every block on it carries it
    }
    result.blocks = std::move(content);
    return result;
}

BlockImpl BuildFurnitureBlock(const std::vector<Char>& chars, const std::vector<Word>& words, const Line& line,
                              int page_index) {
    BlockImpl b;
    b.info.kind = MEGAPDF_BLOCK_FURNITURE;
    b.info.page = page_index;
    b.info.object_index = -1;
    b.info.bounds = megapdf_rect{line.l, line.b, line.r, line.t};
    const std::vector<Line> one{line};
    const std::vector<int> single{0};
    const auto pieces = BuildPieces(TextView{chars, words, one}, single, 0);
    b.spans = SliceIntoSpans(pieces);
    b.text = ConcatSpanText(b.spans);
    return b;
}

// ---------------------------------------------------------------------------
// Tagged path (#358, design §1.1): the page's structure tree, read through PDFium's
// FPDF_StructTree_* API, supplies the reading order and the block kinds. Characters reach an
// element through marked-content IDs (Char::mcid on the object side,
// FPDF_StructElement_GetChildMarkedContentID on the tree side); inside an element they keep
// the heuristic path's word, line, hyphen and span rules (BuildWords/BuildPieces/
// SliceIntoSpans above), so the two paths never disagree about what a word or a bold run is.
// ---------------------------------------------------------------------------

// Standard structure types (PDF 32000-1 §14.8.4, after PDFium's own /RoleMap resolution in
// FPDF_StructElement_GetType — verified on tagged.pdf's /MyHeading -> /H2 mapping), grouped
// by what the walker does with them. Anything else is Unknown: its own marked content counts
// against the trust rule's coverage (design §1.1: "an element with a known type"), though its
// typed descendants still map normally.
enum class TagRole {
    Container,       // Document, Part, Art, Sect, Div, ...: transparent, recurse
    Heading,         // H, H1..H6, Title
    Paragraph,       // P, Caption, TOCI, Formula, ...
    Inline,          // Span, Quote, Em, Strong, ...: joins the enclosing block
    Link,            // Link: inline, sets MEGAPDF_SPAN_LINK
    List,            // L: nesting depth
    ListItem,        // LI
    Label,           // Lbl: a list item's marker
    Table,           // Table
    TableRow,        // TR
    TableCell,       // TD
    TableHeaderCell, // TH
    Figure,          // Figure: alt text
    Artifact,        // Artifact (as an element; the usual marked-content form is Char::artifact)
    Unknown
};

std::string ElementTypeAscii(FPDF_STRUCTELEMENT el) {
    unsigned short buf[64] = {0};
    const unsigned long bytes = FPDF_StructElement_GetType(el, buf, sizeof(buf));
    std::string out;
    if (bytes == 0 || bytes > sizeof(buf)) return out;
    for (size_t i = 0; i < bytes / 2; i++) {
        if (buf[i] == 0) break;
        out.push_back(buf[i] < 0x80 ? static_cast<char>(buf[i]) : '?');
    }
    return out;
}

U16 ElementAltText(FPDF_STRUCTELEMENT el) {
    const unsigned long bytes = FPDF_StructElement_GetAltText(el, nullptr, 0);
    if (bytes < 2 || bytes > 1u << 20) return U16();
    std::vector<unsigned short> buf(bytes / 2 + 1, 0);
    FPDF_StructElement_GetAltText(el, buf.data(), bytes);
    U16 out;
    for (unsigned short u : buf) {
        if (u == 0) break;
        out.push_back(u);
    }
    return out;
}

TagRole ClassifyTag(const std::string& t, int* heading_level) {
    *heading_level = 0;
    if (t.size() == 2 && t[0] == 'H' && t[1] >= '1' && t[1] <= '6') { *heading_level = t[1] - '0'; return TagRole::Heading; }
    if (t == "H" || t == "Title") return TagRole::Heading;
    if (t == "P" || t == "Caption" || t == "TOCI" || t == "Formula" || t == "FENote") return TagRole::Paragraph;
    if (t == "Span" || t == "Quote" || t == "Em" || t == "Strong" || t == "Sub" || t == "Code" || t == "Note" ||
        t == "Reference" || t == "BibEntry" || t == "Annot" || t == "Ruby" || t == "RB" || t == "RT" || t == "RP" ||
        t == "Warichu" || t == "WT" || t == "WP") {
        return TagRole::Inline;
    }
    if (t == "Link") return TagRole::Link;
    if (t == "L") return TagRole::List;
    if (t == "LI") return TagRole::ListItem;
    if (t == "Lbl") return TagRole::Label;
    if (t == "Table") return TagRole::Table;
    if (t == "TR") return TagRole::TableRow;
    if (t == "TD") return TagRole::TableCell;
    if (t == "TH") return TagRole::TableHeaderCell;
    if (t == "Figure") return TagRole::Figure;
    if (t == "Artifact") return TagRole::Artifact;
    if (t == "Document" || t == "Part" || t == "Art" || t == "Sect" || t == "Div" || t == "BlockQuote" ||
        t == "TOC" || t == "Index" || t == "NonStruct" || t == "Private" || t == "Aside" || t == "DocumentFragment" ||
        t == "Form" || t == "THead" || t == "TBody" || t == "TFoot" || t == "LBody") {
        return TagRole::Container;
    }
    return TagRole::Unknown;
}

// One block-to-be, in tree order: which marked-content IDs feed it, and the per-kind extras.
struct TaggedUnit {
    int kind = 0;                            // MEGAPDF_BLOCK_*
    int level = 0;                           // heading level, list depth, or 1-based row number
    std::vector<int> mcids;                  // in tree order (a TABLE_ROW's include every cell's)
    std::vector<int> marker_mcids;           // LIST_ITEM: the /Lbl's
    std::vector<std::vector<int>> cells;     // TABLE_ROW: per cell, in order
    std::vector<bool> cell_header;           // TABLE_ROW: TH rather than TD, per cell
    U16 alt;                                 // FIGURE
    bool continues = false;                  // TABLE_ROW: not the table's first row
};

struct TreeWalk {
    std::vector<TaggedUnit> units;
    std::unordered_map<int, int> owner;      // mcid -> unit index (a known-typed home)
    std::unordered_set<int> link_mcids;
    std::unordered_set<int> seen;            // every mcid the walk referenced, for the duplicate rule
    bool duplicate = false;
    int list_depth = 0;
    int sect_depth = 0;
    int rows_in_table = 0;
    int cell_open = -1;                      // index into the open TABLE_ROW's cells, or -1
};

constexpr int kNoUnit = -1;

void AddMcid(TreeWalk* w, int unit, int mcid, bool marker) {
    if (mcid < 0) return;
    if (!w->seen.insert(mcid).second) { w->duplicate = true; return; }
    if (unit == kNoUnit) return;   // an unknown-typed home: counted as uncovered
    TaggedUnit& u = w->units[static_cast<size_t>(unit)];
    w->owner[mcid] = unit;   // a known-typed home either way: a marker's characters are covered too
    if (marker) {
        u.marker_mcids.push_back(mcid);
        return;
    }
    u.mcids.push_back(mcid);
    if (u.kind == MEGAPDF_BLOCK_TABLE_ROW) {
        if (w->cell_open < 0 || static_cast<size_t>(w->cell_open) >= u.cells.size()) {
            u.cells.emplace_back();
            u.cell_header.push_back(false);
            w->cell_open = static_cast<int>(u.cells.size()) - 1;
        }
        u.cells[static_cast<size_t>(w->cell_open)].push_back(mcid);
    }
}

int OpenUnit(TreeWalk* w, int kind, int level) {
    TaggedUnit u;
    u.kind = kind;
    u.level = level;
    w->units.push_back(std::move(u));
    return static_cast<int>(w->units.size()) - 1;
}

void WalkElement(FPDF_STRUCTELEMENT el, TreeWalk* w, int open, bool marker, bool in_link, int depth,
                 bool homeless = false);

// One element met while walking its parent. `open` is the unit the parent's content joins
// (kNoUnit when this element must open its own), `marker` whether that content is a list
// item's label, `in_link` whether it sits under a /Link. `*local` is the parent's implicit
// paragraph for direct/inline content (opened on demand, closed by any block-level element).
void VisitElement(FPDF_STRUCTELEMENT child, TreeWalk* w, int open, bool marker, bool in_link, int depth, int* local) {
    int heading_level = 0;
    const std::string type = ElementTypeAscii(child);
    const TagRole role = ClassifyTag(type, &heading_level);
    auto inline_target = [&]() {
        if (open != kNoUnit) return open;
        if (*local == kNoUnit) *local = OpenUnit(w, MEGAPDF_BLOCK_PARAGRAPH, 0);
        return *local;
    };
    switch (role) {
        case TagRole::Container: {
            const bool sect = type == "Sect";
            if (sect) w->sect_depth++;
            *local = kNoUnit;
            WalkElement(child, w, open, marker, in_link, depth + 1);
            if (sect) w->sect_depth--;
            break;
        }
        case TagRole::Inline:
        case TagRole::Link:
            WalkElement(child, w, inline_target(), marker, in_link || role == TagRole::Link, depth + 1);
            break;
        case TagRole::Heading: {
            *local = kNoUnit;
            if (open != kNoUnit) { WalkElement(child, w, open, marker, in_link, depth + 1); break; }
            const int level = (std::max)(1, (std::min)(kMaxHeadingLevel, heading_level > 0 ? heading_level : 1 + w->sect_depth));
            WalkElement(child, w, OpenUnit(w, MEGAPDF_BLOCK_HEADING, level), false, in_link, depth + 1);
            break;
        }
        case TagRole::Paragraph:
            *local = kNoUnit;
            if (open != kNoUnit) { WalkElement(child, w, open, marker, in_link, depth + 1); break; }
            WalkElement(child, w, OpenUnit(w, MEGAPDF_BLOCK_PARAGRAPH, 0), false, in_link, depth + 1);
            break;
        case TagRole::List:
            *local = kNoUnit;
            w->list_depth++;
            WalkElement(child, w, kNoUnit, false, in_link, depth + 1);
            w->list_depth--;
            break;
        case TagRole::ListItem:
            *local = kNoUnit;
            WalkElement(child, w, OpenUnit(w, MEGAPDF_BLOCK_LIST_ITEM, (std::max)(1, w->list_depth)), false, in_link,
                        depth + 1);
            break;
        case TagRole::Label: {
            const bool of_item = open != kNoUnit && w->units[static_cast<size_t>(open)].kind == MEGAPDF_BLOCK_LIST_ITEM;
            WalkElement(child, w, inline_target(), of_item, in_link, depth + 1);
            break;
        }
        case TagRole::Table: {
            *local = kNoUnit;
            const int saved_rows = w->rows_in_table;
            w->rows_in_table = 0;
            WalkElement(child, w, kNoUnit, false, in_link, depth + 1);
            w->rows_in_table = saved_rows;
            break;
        }
        case TagRole::TableRow: {
            *local = kNoUnit;
            w->rows_in_table++;
            const int row = OpenUnit(w, MEGAPDF_BLOCK_TABLE_ROW, w->rows_in_table);
            w->units[static_cast<size_t>(row)].continues = w->rows_in_table > 1;
            const int saved_cell = w->cell_open;
            w->cell_open = -1;
            WalkElement(child, w, row, false, in_link, depth + 1);
            w->cell_open = saved_cell;
            break;
        }
        case TagRole::TableCell:
        case TagRole::TableHeaderCell:
            *local = kNoUnit;
            if (open != kNoUnit && w->units[static_cast<size_t>(open)].kind == MEGAPDF_BLOCK_TABLE_ROW) {
                TaggedUnit& row = w->units[static_cast<size_t>(open)];
                row.cells.emplace_back();
                row.cell_header.push_back(role == TagRole::TableHeaderCell);
                w->cell_open = static_cast<int>(row.cells.size()) - 1;
                WalkElement(child, w, open, false, in_link, depth + 1);
            } else {
                // A cell outside a row: read it as a paragraph rather than lose it.
                WalkElement(child, w, open != kNoUnit ? open : OpenUnit(w, MEGAPDF_BLOCK_PARAGRAPH, 0), false, in_link,
                            depth + 1);
            }
            break;
        case TagRole::Figure: {
            *local = kNoUnit;
            const int fig = OpenUnit(w, MEGAPDF_BLOCK_FIGURE, 0);
            w->units[static_cast<size_t>(fig)].alt = ElementAltText(child);
            WalkElement(child, w, fig, false, in_link, depth + 1);
            break;
        }
        case TagRole::Artifact:
            *local = kNoUnit;
            WalkElement(child, w, OpenUnit(w, MEGAPDF_BLOCK_FURNITURE, 0), false, in_link, depth + 1);
            break;
        case TagRole::Unknown:
            // Inside a block, unknown content still belongs to that block; at block level its
            // own direct marked content has no known home and stays uncovered (`homeless`),
            // while any typed descendants are read normally.
            *local = kNoUnit;
            WalkElement(child, w, open, marker, in_link, depth + 1, /*homeless=*/open == kNoUnit);
            break;
    }
}

// Depth-first over `el`'s children in document order (marked-content references and child
// elements interleaved exactly as the /K array lists them).
void WalkElement(FPDF_STRUCTELEMENT el, TreeWalk* w, int open, bool marker, bool in_link, int depth, bool homeless) {
    if (el == nullptr || depth > kTaggedMaxDepth) return;
    const int n = FPDF_StructElement_CountChildren(el);
    int local = kNoUnit;   // an implicit paragraph for a container's own direct content
    for (int i = 0; i < n; i++) {
        const int mcid = FPDF_StructElement_GetChildMarkedContentID(el, i);
        if (mcid >= 0) {
            int target = open;
            if (target == kNoUnit && homeless) {
                AddMcid(w, kNoUnit, mcid, false);   // referenced (the duplicate rule sees it), but uncovered
                continue;
            }
            if (target == kNoUnit) {
                if (local == kNoUnit) local = OpenUnit(w, MEGAPDF_BLOCK_PARAGRAPH, 0);   // a container's direct content
                target = local;
            }
            AddMcid(w, target, mcid, marker);
            if (in_link) w->link_mcids.insert(mcid);
            continue;
        }
        FPDF_STRUCTELEMENT child = FPDF_StructElement_GetChildAtIndex(el, i);
        if (child == nullptr) continue;   // a kid that is not on this page, or not an element
        VisitElement(child, w, open, marker, in_link, depth, &local);
    }
}

// Lines in tree order (not BuildLines' geometric sort): a new line starts wherever a word's
// vertical centre leaves the current line's (BuildLines' own half-the-taller-height rule).
// Within a tagged element the tree's order is authoritative, so words are never re-sorted.
std::vector<Line> BuildLinesSequential(const std::vector<Word>& words) {
    std::vector<Line> lines;
    for (size_t i = 0; i < words.size(); i++) {
        const Word& w = words[i];
        bool same = false;
        if (!lines.empty()) {
            const Line& cur = lines.back();
            const double tol = (std::max)(cur.t - cur.b, WordHeight(w)) * kLineCentreOverlapFactor;
            same = std::fabs(LineCentre(cur) - WordCentre(w)) <= tol;
        }
        if (!same) {
            Line line;
            line.l = w.l; line.b = w.b; line.r = w.r; line.t = w.t;
            lines.push_back(std::move(line));
        }
        Line& cur = lines.back();
        cur.words.push_back(static_cast<int>(i));
        cur.l = (std::min)(cur.l, w.l); cur.b = (std::min)(cur.b, w.b);
        cur.r = (std::max)(cur.r, w.r); cur.t = (std::max)(cur.t, w.t);
    }
    return lines;
}

megapdf_rect UnionOfLines(const std::vector<Line>& lines) {
    if (lines.empty()) return megapdf_rect{0, 0, 0, 0};
    double l = 1e18, b = 1e18, r = -1e18, t = -1e18;
    for (const Line& gl : lines) {
        l = (std::min)(l, gl.l); b = (std::min)(b, gl.b); r = (std::max)(r, gl.r); t = (std::max)(t, gl.t);
    }
    return megapdf_rect{l, b, r, t};
}

// The characters (indices into pw.chars) behind a list of marked-content IDs, in tree order
// and, within one ID, in PDFium's own character order.
std::vector<int> CharsOfMcids(const std::unordered_map<int, std::vector<int>>& chars_by_mcid, const std::vector<int>& mcids) {
    std::vector<int> out;
    for (int mcid : mcids) {
        const auto it = chars_by_mcid.find(mcid);
        if (it != chars_by_mcid.end()) out.insert(out.end(), it->second.begin(), it->second.end());
    }
    return out;
}

// Pieces for a run of characters in tree order: words, sequential lines, then the shared
// hyphen/spacing rules. Returns the union bounds through `bounds`.
std::vector<Piece> TaggedPieces(const PageWork& pw, const std::vector<int>& indices, megapdf_rect* bounds) {
    const std::vector<Word> words = BuildWords(pw.chars, indices);
    const std::vector<Line> lines = BuildLinesSequential(words);
    std::vector<int> all(lines.size());
    for (size_t i = 0; i < all.size(); i++) all[i] = static_cast<int>(i);
    *bounds = UnionOfLines(lines);
    return BuildPieces(TextView{pw.chars, words, lines}, all, 0);
}

U16 MarkerText(const PageWork& pw, const std::vector<int>& indices) {
    const std::vector<Word> words = BuildWords(pw.chars, indices);
    std::vector<unsigned int> cps;
    for (size_t k = 0; k < words.size(); k++) {
        if (k > 0) cps.push_back(' ');
        const auto wc = WordCodepoints(pw.chars, words[k]);
        cps.insert(cps.end(), wc.begin(), wc.end());
    }
    return EncodeUtf16(cps);
}

BlockImpl TextBlockFromIndices(const PageWork& pw, const std::vector<int>& indices, int kind, int page_index) {
    BlockImpl b;
    b.info.kind = kind;
    b.info.page = page_index;
    b.info.object_index = -1;
    const auto pieces = TaggedPieces(pw, indices, &b.info.bounds);
    b.spans = SliceIntoSpans(pieces);
    b.text = ConcatSpanText(b.spans);
    return b;
}

// Image page objects by marked-content ID (a /Figure's content is usually one image object),
// plus the image objects no tree element and no /Artifact sequence claims.
struct TaggedImages {
    std::unordered_map<int, std::pair<int, megapdf_rect>> by_mcid;   // mcid -> (object index, crop bounds)
    std::vector<BlockImpl> unclaimed;                                  // FIGURE blocks (design §1.2's size rule)
};

TaggedImages ReadTaggedImages(const megapdf_page* page, int page_index, const PageFrame& frame) {
    TaggedImages out;
    FPDF_PAGE raw = PageHandle(page);
    const int count = FPDFPage_CountObjects(raw);
    for (int i = 0; i < count; i++) {
        FPDF_PAGEOBJECT obj = FPDFPage_GetObject(raw, i);
        if (obj == nullptr || FPDFPageObj_GetType(obj) != FPDF_PAGEOBJ_IMAGE) continue;
        megapdf_rect bounds{};
        if (megapdf_object_bounds(page, i, &bounds) != MEGAPDF_OK) continue;
        bounds = ToLayoutRect(frame, bounds);   // #472: reported turned, laid out in the text's frame
        const ObjectMarks marks = ReadObjectMarks(obj);
        if (marks.mcid >= 0) {
            if (out.by_mcid.find(marks.mcid) == out.by_mcid.end()) out.by_mcid[marks.mcid] = {i, bounds};
            continue;
        }
        if (marks.artifact) continue;
        if (!IsFigureSized(bounds)) continue;
        BlockImpl b;
        b.info.kind = MEGAPDF_BLOCK_FIGURE;
        b.info.page = page_index;
        b.info.bounds = bounds;
        b.info.object_index = i;
        b.image.count = 1;
        ReadImagePixelSize(raw, obj, &b.image);   // #671
        out.unclaimed.push_back(std::move(b));
    }
    return out;
}

// The tagged path for one page. Returns false — nothing built — when the page has no usable
// tree or the trust rule rejects it; the caller then runs the heuristic path. `*coverage`
// (0..1, the share of real characters the tree or an /Artifact sequence accounts for) is set
// whenever a tree was found at all, so a rejected page's cap can be applied.
bool BuildTaggedPage(const megapdf_page* page, PageWork* pw, int page_index, unsigned int flags, bool* tree_present,
                     double* coverage, PageResult* result) {
    *tree_present = false;
    *coverage = 0;
    FPDF_STRUCTTREE tree = FPDF_StructTree_GetForPage(PageHandle(page));
    if (tree == nullptr) return false;
    TreeWalk walk;
    const int top = FPDF_StructTree_CountChildren(tree);
    int local = kNoUnit;
    for (int i = 0; i < top; i++) {
        FPDF_STRUCTELEMENT el = FPDF_StructTree_GetChildAtIndex(tree, i);
        // The top-level elements (typically one /Document, but a page's tree may start
        // straight at a /P or /Sect) are visited exactly as a container's children would be.
        if (el != nullptr) VisitElement(el, &walk, kNoUnit, false, false, 0, &local);
    }
    FPDF_StructTree_Close(tree);
    if (top <= 0) return false;
    *tree_present = true;

    // Coverage: every real character with a known-typed home, or inside an /Artifact.
    std::unordered_map<int, std::vector<int>> chars_by_mcid;
    int covered = 0;
    std::vector<int> artifact_chars, uncovered_chars;
    for (size_t ci = 0; ci < pw->chars.size(); ci++) {
        Char& c = pw->chars[ci];
        if (c.mcid >= 0 && walk.owner.find(c.mcid) != walk.owner.end()) {
            chars_by_mcid[c.mcid].push_back(static_cast<int>(ci));
            if (walk.link_mcids.count(c.mcid) != 0) c.link = true;
            covered++;
        } else if (c.artifact) {
            artifact_chars.push_back(static_cast<int>(ci));
            covered++;
        } else if (pw->page_number_chars.count(static_cast<int>(ci)) != 0) {
            artifact_chars.push_back(static_cast<int>(ci));   // #837: furniture the producer did not mark
        } else {
            uncovered_chars.push_back(static_cast<int>(ci));
        }
    }
    const int total = static_cast<int>(pw->chars.size());
    if (total <= 0) return false;
    *coverage = static_cast<double>(covered) / total;
    if (walk.duplicate) return false;
    if (total < kTaggedMinCharsForRatio ? !uncovered_chars.empty() : *coverage < kTaggedMinCoverage) return false;
    if (chars_by_mcid.empty()) return false;

    const TaggedImages images = ReadTaggedImages(page, page_index, pw->frame);
    std::vector<BlockImpl> content;
    for (const TaggedUnit& u : walk.units) {
        switch (u.kind) {
            case MEGAPDF_BLOCK_HEADING:
            case MEGAPDF_BLOCK_PARAGRAPH:
            case MEGAPDF_BLOCK_FURNITURE: {
                const std::vector<int> idx = CharsOfMcids(chars_by_mcid, u.mcids);
                if (idx.empty()) break;
                BlockImpl b = TextBlockFromIndices(*pw, idx, u.kind, page_index);
                if (u.kind == MEGAPDF_BLOCK_HEADING) {
                    b.info.level = u.level;
                    b.level_fixed = true;
                }
                // #837: a page number tagged as text is furniture all the same.
                if (!pw->page_number_chars.empty() && std::all_of(idx.begin(), idx.end(), [&](int ci) {
                        return pw->page_number_chars.count(ci) != 0;
                    })) {
                    b.info.kind = MEGAPDF_BLOCK_FURNITURE;
                    b.info.level = 0;
                }
                if (b.info.kind != MEGAPDF_BLOCK_FURNITURE || (flags & MEGAPDF_STRUCTURE_KEEP_FURNITURE)) content.push_back(std::move(b));
                break;
            }
            case MEGAPDF_BLOCK_LIST_ITEM: {
                const std::vector<int> idx = CharsOfMcids(chars_by_mcid, u.mcids);
                const std::vector<int> marker_idx = CharsOfMcids(chars_by_mcid, u.marker_mcids);
                if (idx.empty() && marker_idx.empty()) break;
                BlockImpl b = TextBlockFromIndices(*pw, idx, MEGAPDF_BLOCK_LIST_ITEM, page_index);
                b.info.level = u.level;
                b.marker = MarkerText(*pw, marker_idx);
                if (idx.empty()) {
                    megapdf_rect mb{};
                    TaggedPieces(*pw, marker_idx, &mb);
                    b.info.bounds = mb;
                }
                content.push_back(std::move(b));
                break;
            }
            case MEGAPDF_BLOCK_TABLE_ROW: {
                BlockImpl b;
                b.info.kind = MEGAPDF_BLOCK_TABLE_ROW;
                b.info.page = page_index;
                b.info.object_index = -1;
                b.info.level = u.level;
                b.info.continues = u.continues ? 1 : 0;
                double l = 1e18, bb = 1e18, r = -1e18, t = -1e18;
                bool any_bounds = false, any_text = false;
                for (size_t k = 0; k < u.cells.size(); k++) {
                    const std::vector<int> idx = CharsOfMcids(chars_by_mcid, u.cells[k]);
                    megapdf_rect cb{};
                    std::vector<Piece> pieces = TaggedPieces(*pw, idx, &cb);
                    // Cells join with one space in the block's canonical text (a searchable,
                    // tokenizable row); the writers know a cell boundary from CELL_START.
                    if (k + 1 < u.cells.size() && !pieces.empty()) AppendSeparator(&pieces, ' ');
                    std::vector<SpanImpl> spans = SliceIntoSpans(pieces);
                    if (spans.empty()) {
                        SpanImpl empty;
                        empty.info.object_index = -1;
                        spans.push_back(std::move(empty));
                    } else {
                        any_text = true;
                    }
                    spans.front().info.flags |= MEGAPDF_SPAN_CELL_START;
                    if (u.cell_header[k]) spans.front().info.flags |= MEGAPDF_SPAN_CELL_HEADER;
                    if (!idx.empty()) {
                        any_bounds = true;
                        l = (std::min)(l, cb.left); bb = (std::min)(bb, cb.bottom);
                        r = (std::max)(r, cb.right); t = (std::max)(t, cb.top);
                    }
                    b.spans.insert(b.spans.end(), spans.begin(), spans.end());
                }
                if (!any_text) break;   // a row of empty cells
                b.info.bounds = any_bounds ? megapdf_rect{l, bb, r, t} : megapdf_rect{0, 0, 0, 0};
                b.text = ConcatSpanText(b.spans);
                content.push_back(std::move(b));
                break;
            }
            case MEGAPDF_BLOCK_FIGURE: {
                BlockImpl b;
                b.info.kind = MEGAPDF_BLOCK_FIGURE;
                b.info.page = page_index;
                b.info.object_index = -1;
                b.alt = u.alt;
                bool placed = false;
                for (int mcid : u.mcids) {
                    const auto it = images.by_mcid.find(mcid);
                    if (it == images.by_mcid.end()) continue;
                    b.info.object_index = it->second.first;
                    b.info.bounds = it->second.second;
                    placed = true;
                    break;
                }
                // #671: only a /Figure that really resolved to an image object can be described
                // as one. A /Figure over vector art, or one wrapping only text, keeps count 0 --
                // the writer has nothing true to say about it and leaves it out as before.
                if (placed) {
                    b.image.count = 1;
                    ReadImagePixelSize(PageHandle(page), FPDFPage_GetObject(PageHandle(page), b.info.object_index), &b.image);
                }
                const std::vector<int> idx = CharsOfMcids(chars_by_mcid, u.mcids);
                BlockImpl text;
                if (!idx.empty()) {
                    text = TextBlockFromIndices(*pw, idx, MEGAPDF_BLOCK_PARAGRAPH, page_index);
                    if (!placed) b.info.bounds = text.info.bounds;
                }
                if (placed || !idx.empty() || !u.alt.empty()) content.push_back(std::move(b));
                // A figure's own text (a chart's labels, a caption drawn inside it) is still
                // text: design §1 item 8, nothing is silently dropped.
                if (!idx.empty()) content.push_back(std::move(text));
                break;
            }
            default:
                break;
        }
    }
    if (content.empty()) return false;

    // Marked content the tree never referenced still becomes a block (design §1 item 8): one
    // trailing paragraph, geometrically ordered, the same shape as the heuristic path's
    // leftover text. /Artifact sequences are furniture: kept, one block per line, only with
    // MEGAPDF_STRUCTURE_KEEP_FURNITURE.
    if (!uncovered_chars.empty()) {
        const std::vector<Word> words = BuildWords(pw->chars, uncovered_chars);
        std::vector<Line> lines = BuildLines(words);
        std::vector<int> all(lines.size());
        for (size_t i = 0; i < all.size(); i++) all[i] = static_cast<int>(i);
        BlockImpl b;
        b.info.kind = MEGAPDF_BLOCK_PARAGRAPH;
        b.info.page = page_index;
        b.info.object_index = -1;
        b.info.bounds = UnionOfLines(lines);
        b.spans = SliceIntoSpans(BuildPieces(TextView{pw->chars, words, lines}, all, 0));
        b.text = ConcatSpanText(b.spans);
        content.push_back(std::move(b));
    }
    if (!artifact_chars.empty() && (flags & MEGAPDF_STRUCTURE_KEEP_FURNITURE)) {
        const std::vector<Word> words = BuildWords(pw->chars, artifact_chars);
        const std::vector<Line> lines = BuildLines(words);
        std::vector<BlockImpl> furniture;
        for (size_t li = 0; li < lines.size(); li++) {
            BlockImpl b;
            b.info.kind = MEGAPDF_BLOCK_FURNITURE;
            b.info.page = page_index;
            b.info.object_index = -1;
            b.info.bounds = megapdf_rect{lines[li].l, lines[li].b, lines[li].r, lines[li].t};
            const std::vector<int> one{static_cast<int>(li)};
            b.spans = SliceIntoSpans(BuildPieces(TextView{pw->chars, words, lines}, one, 0));
            b.text = ConcatSpanText(b.spans);
            furniture.push_back(std::move(b));
        }
        SpliceByPosition(&content, std::move(furniture));
    }

    std::vector<BlockImpl> unclaimed = images.unclaimed;
    SpliceByPosition(&content, std::move(unclaimed));
    SpliceByPosition(&content, BuildFields(page, page_index, flags, pw->frame));

    // Confidence on a tagged page is the tree's coverage: the one thing that can still be
    // wrong about a trusted tree is the text it left out.
    result->confidence = (std::max)(0, (std::min)(100, static_cast<int>(std::lround(*coverage * 100.0))));
    for (auto& b : content) {
        b.info.source = MEGAPDF_STRUCTURE_SOURCE_TAGGED;
        b.info.confidence = result->confidence;
    }
    result->blocks = std::move(content);
    return true;
}

// Global pass: heading levels (design §1.2 "Headings": "distinct heading sizes across the
// range, sorted descending, map to 1..6 (capped at 6); bold-at-body-size headings take the
// level after the smallest size-based one").
void AssignHeadingLevels(std::vector<BlockImpl>* blocks) {
    std::vector<double> sizes;
    bool any_bold_at_body = false;
    for (const auto& b : *blocks) {
        if (b.info.kind != MEGAPDF_BLOCK_HEADING || b.level_fixed) continue;
        if (b.heading_bold_at_body) { any_bold_at_body = true; continue; }
        sizes.push_back(b.heading_size);
    }
    std::sort(sizes.begin(), sizes.end(), std::greater<double>());
    sizes.erase(std::unique(sizes.begin(), sizes.end(), [](double a, double bb) { return std::fabs(a - bb) < 0.01; }),
               sizes.end());
    std::vector<std::pair<double, int>> level_of;   // size -> level, largest first
    for (size_t i = 0; i < sizes.size(); i++) level_of.emplace_back(sizes[i], (std::min)(static_cast<int>(i) + 1, kMaxHeadingLevel));
    const int bold_level = (std::min)(static_cast<int>(sizes.size()) + 1, kMaxHeadingLevel);
    for (auto& b : *blocks) {
        if (b.info.kind != MEGAPDF_BLOCK_HEADING || b.level_fixed) continue;
        if (b.heading_bold_at_body) {
            b.info.level = any_bold_at_body || !sizes.empty() ? bold_level : 1;
            continue;
        }
        int best_level = kMaxHeadingLevel;
        double best_dist = 1e18;
        for (const auto& e : level_of) {
            const double d = std::fabs(e.first - b.heading_size);
            if (d < best_dist) { best_dist = d; best_level = e.second; }
        }
        b.info.level = best_level;
    }
}

// Global pass: cross-region/page paragraph continuation (design §1.2 "Paragraphs" / §1 item
// 3). A documented simplification of the design's full rule: "next region's first line is
// not a heading, list item or indented first line" is covered by requiring both blocks to be
// PARAGRAPH kind (a heading or list item is a different kind and never matches); "does not
// end mid-sentence" stands in for the indent check, which would need per-block first-line
// geometry this whole-range pass no longer has once blocks are built page by page.
//
// #837: across a page the new block also has to start with a lower-case letter. A page that
// opens on a new sentence is common, and joining it to the last one is worse than not joining.
void AssignContinuation(std::vector<BlockImpl>* blocks) {
    for (size_t i = 1; i < blocks->size(); i++) {
        BlockImpl& prev = (*blocks)[i - 1];
        BlockImpl& cur = (*blocks)[i];
        if (prev.info.kind != MEGAPDF_BLOCK_PARAGRAPH || cur.info.kind != MEGAPDF_BLOCK_PARAGRAPH) continue;
        const bool new_region = prev.info.page != cur.info.page || cur.info.bounds.top >= prev.info.bounds.top;
        if (!new_region) continue;
        const unsigned int last_cp = prev.text.empty() ? 0 : prev.text.back();
        const bool ends_sentence = last_cp == '.' || last_cp == '!' || last_cp == '?' || last_cp == ':' || last_cp == ';';
        if (ends_sentence) continue;
        if (prev.info.page != cur.info.page && (cur.text.empty() || !IsLowerLetter(cur.text.front()))) continue;
        cur.info.continues = 1;
    }
}

void AssignSizeRatios(std::vector<BlockImpl>* blocks, double body_size) {
    if (body_size <= 0) return;
    for (auto& b : *blocks) {
        for (auto& s : b.spans) s.info.size_ratio = s.info.font_size / body_size;
    }
}

}  // namespace

// ---------------------------------------------------------------------------
// The handle and the public ABI.
// ---------------------------------------------------------------------------

struct megapdf_structure {
    std::vector<BlockImpl> blocks;
    double body_size = 12.0;
    std::map<int, int> page_confidence;   // document page index -> 0..100
    std::map<int, int> page_source;       // document page index -> MEGAPDF_STRUCTURE_SOURCE_*
};

namespace {

// The whole build, outside the ABI's error-reporting surface so megapdf_structure_load can
// take the core's mutex once around the entire call, matching every other snapshot-loading
// contract (megapdf_text_load, megapdf_form_fields_load, megapdf_stamps_load).
std::unique_ptr<megapdf_structure> BuildStructure(megapdf_document* document, int first_page, int page_count,
                                                   unsigned int flags, const megapdf_cancel* cancel) {
    auto result = std::make_unique<megapdf_structure>();

    std::vector<PageWork> pages(static_cast<size_t>(page_count));
    std::vector<megapdf_page*> loaded(static_cast<size_t>(page_count), nullptr);
    auto close_all = [&]() { for (auto* p : loaded) megapdf_close_page(p); };

    for (int k = 0; k < page_count; k++) {
        if (IsCancelled(cancel)) {
            close_all();
            SetLastError(static_cast<unsigned long>(MEGAPDF_ERR_CANCELLED), "structure load cancelled");
            return nullptr;
        }
        const int doc_page = first_page + k;
        megapdf_page* page = megapdf_load_page(document, doc_page);
        if (page == nullptr) { close_all(); return nullptr; }
        loaded[static_cast<size_t>(k)] = page;
        PageWork& pw = pages[static_cast<size_t>(k)];
        pw.page_index = doc_page;
        ReadChars(page, &pw);
        // #472: the frame ReadChars chose decides which way round the page is for layout.
        pw.width = pw.frame.w;
        pw.height = pw.frame.h;
        std::vector<int> normal_idx, rotated_idx;
        normal_idx.reserve(pw.chars.size());
        for (size_t ci = 0; ci < pw.chars.size(); ci++) {
            (pw.chars[ci].rotated ? rotated_idx : normal_idx).push_back(static_cast<int>(ci));
        }
        pw.words = BuildWords(pw.chars, normal_idx);
        pw.bracket_words = TakeBracketColumns(pw.chars, &pw.words);
        pw.leftover_words = BuildWords(pw.chars, rotated_idx);
        pw.lines = BuildLines(pw.words, &pw.chars);
    }

    // Furniture (design §1.2 "Furniture"): detected once across the whole range, then pulled
    // out of each page's line list; kept as blocks only with MEGAPDF_STRUCTURE_KEEP_FURNITURE.
    std::vector<std::vector<BlockImpl>> furniture_blocks(static_cast<size_t>(page_count));
    {
        const auto furniture = DetectFurniture(pages);
        std::vector<std::vector<bool>> is_furniture(static_cast<size_t>(page_count));
        for (int k = 0; k < page_count; k++) is_furniture[static_cast<size_t>(k)].assign(pages[static_cast<size_t>(k)].lines.size(), false);
        for (const auto& f : furniture) {
            const int local = f.page_index - first_page;
            if (local < 0 || local >= page_count) continue;
            auto& flags_for_page = is_furniture[static_cast<size_t>(local)];
            if (f.line_index < 0 || static_cast<size_t>(f.line_index) >= flags_for_page.size()) continue;
            flags_for_page[static_cast<size_t>(f.line_index)] = true;
        }
        for (int k = 0; k < page_count; k++) {
            PageWork& pw = pages[static_cast<size_t>(k)];
            std::vector<Line> kept;
            kept.reserve(pw.lines.size());
            for (size_t li = 0; li < pw.lines.size(); li++) {
                if (is_furniture[static_cast<size_t>(k)][li]) {
                    furniture_blocks[static_cast<size_t>(k)].push_back(BuildFurnitureBlock(pw.chars, pw.words, pw.lines[li], pw.page_index));
                } else {
                    kept.push_back(pw.lines[li]);
                }
            }
            pw.lines = std::move(kept);
            for (const Line& line : BuildLines(pw.bracket_words)) {   // #843
                furniture_blocks[static_cast<size_t>(k)].push_back(
                    BuildFurnitureBlock(pw.chars, pw.bracket_words, line, pw.page_index));
            }
        }
    }

    result->body_size = ComputeBodySize(pages);
    // #669: the letter-valued bullet signatures the document confirms, for pages too short of
    // evidence to confirm their own.
    const std::vector<DocumentMarker> document_markers = ComputeDocumentMarkers(pages, result->body_size);

    if (IsCancelled(cancel)) {
        close_all();
        SetLastError(static_cast<unsigned long>(MEGAPDF_ERR_CANCELLED), "structure load cancelled");
        return nullptr;
    }

    for (int k = 0; k < page_count; k++) {
        if (IsCancelled(cancel)) {
            close_all();
            SetLastError(static_cast<unsigned long>(MEGAPDF_ERR_CANCELLED), "structure load cancelled");
            return nullptr;
        }
        PageWork& pw = pages[static_cast<size_t>(k)];
        const megapdf_page* page = loaded[static_cast<size_t>(k)];
        PageResult pr;
        int source = MEGAPDF_STRUCTURE_SOURCE_HEURISTIC;
        bool tree_present = false;
        double coverage = 0;
        // #358: the tagged path first, unless HEURISTIC_ONLY; a page it declines (no tree, or
        // the trust rule) runs the heuristic path, with the confidence cap when a tree WAS
        // there — the tree said something about this page and was not believed.
        const bool tagged = (flags & MEGAPDF_STRUCTURE_HEURISTIC_ONLY) == 0 && !pw.chars.empty() &&
                            BuildTaggedPage(page, &pw, pw.page_index, flags, &tree_present, &coverage, &pr);
        if (tagged) {
            source = MEGAPDF_STRUCTURE_SOURCE_TAGGED;
        } else {
            pr = BuildPageContent(page, &pw, pw.page_index, result->body_size, flags, furniture_blocks[static_cast<size_t>(k)],
                                  &document_markers);
            if (tree_present) {
                pr.confidence = (std::min)(pr.confidence, kTaggedFallbackConfidenceCap);
                for (auto& b : pr.blocks) b.info.confidence = pr.confidence;
            }
        }
        result->page_confidence[pw.page_index] = pr.confidence;
        result->page_source[pw.page_index] = source;
        result->blocks.insert(result->blocks.end(), pr.blocks.begin(), pr.blocks.end());
    }

    // #472: every layout decision above was made in the page's own reading frame. Put that turn
    // back on now, once, so what the caller is handed is crop space exactly as megapdf_block
    // .bounds promises. A page laid out in crop space already (frame.turns == 0) is untouched.
    {
        std::unordered_map<int, const PageFrame*> frames;
        for (int k = 0; k < page_count; k++) frames.emplace(pages[static_cast<size_t>(k)].page_index,
                                                            &pages[static_cast<size_t>(k)].frame);
        for (BlockImpl& b : result->blocks) {
            const auto it = frames.find(b.info.page);
            if (it == frames.end() || it->second->turns == 0) continue;
            b.info.bounds = ToReportedRect(*it->second, b.info.bounds);
            for (SpanImpl& sp : b.spans) sp.info.bounds = ToReportedRect(*it->second, sp.info.bounds);
        }
    }

    close_all();

    AssignHeadingLevels(&result->blocks);
    AssignContinuation(&result->blocks);
    AssignSizeRatios(&result->blocks, result->body_size);
    return result;
}

}  // namespace

extern "C" {

MEGAPDF_API megapdf_structure* megapdf_structure_load(megapdf_document* document, int first_page, int page_count,
                                                       unsigned int flags, const megapdf_cancel* cancel) {
    if (document == nullptr || page_count <= 0 || first_page < 0) return nullptr;
    std::lock_guard<std::recursive_mutex> guard(Lock());
    const int total_pages = megapdf_page_count(document);
    if (first_page >= total_pages || page_count > total_pages - first_page) return nullptr;
    return BuildStructure(document, first_page, page_count, flags, cancel).release();
}

MEGAPDF_API void megapdf_structure_free(megapdf_structure* s) { delete s; }

MEGAPDF_API double megapdf_structure_body_size(const megapdf_structure* s) { return s ? s->body_size : 0.0; }

MEGAPDF_API int megapdf_structure_page_confidence(const megapdf_structure* s, int page) {
    if (s == nullptr) return MEGAPDF_ERR_ARGUMENT;
    const auto it = s->page_confidence.find(page);
    return it != s->page_confidence.end() ? it->second : MEGAPDF_ERR_ARGUMENT;
}

MEGAPDF_API int megapdf_structure_page_source(const megapdf_structure* s, int page) {
    if (s == nullptr) return MEGAPDF_ERR_ARGUMENT;
    const auto it = s->page_source.find(page);
    return it != s->page_source.end() ? it->second : MEGAPDF_ERR_ARGUMENT;
}

MEGAPDF_API size_t megapdf_block_count(const megapdf_structure* s) { return s ? s->blocks.size() : 0; }

MEGAPDF_API int megapdf_block_get(const megapdf_structure* s, size_t index, megapdf_block* out) {
    if (s == nullptr || out == nullptr || index >= s->blocks.size()) return MEGAPDF_ERR_ARGUMENT;
    *out = s->blocks[index].info;
    return MEGAPDF_OK;
}

MEGAPDF_API size_t megapdf_block_string(const megapdf_structure* s, size_t index, megapdf_block_field which,
                                        unsigned short* out, size_t capacity) {
    if (s == nullptr || index >= s->blocks.size()) return 0;
    const U16* str = nullptr;
    switch (which) {
        case MEGAPDF_BLOCK_TEXT: str = &s->blocks[index].text; break;
        case MEGAPDF_BLOCK_MARKER: str = &s->blocks[index].marker; break;
        case MEGAPDF_BLOCK_ALT: str = &s->blocks[index].alt; break;
        default: return 0;
    }
    if (out != nullptr) {
        const size_t n = (std::min)(str->size(), capacity);
        for (size_t i = 0; i < n; i++) out[i] = (*str)[i];
    }
    return str->size();
}

MEGAPDF_API int megapdf_block_image(const megapdf_structure* s, size_t index, megapdf_block_image_info* out) {
    if (s == nullptr || out == nullptr || index >= s->blocks.size()) return MEGAPDF_ERR_ARGUMENT;
    *out = s->blocks[index].image;
    return MEGAPDF_OK;
}

MEGAPDF_API size_t megapdf_block_span_count(const megapdf_structure* s, size_t index) {
    if (s == nullptr || index >= s->blocks.size()) return 0;
    return s->blocks[index].spans.size();
}

MEGAPDF_API int megapdf_block_span_get(const megapdf_structure* s, size_t index, size_t span, megapdf_span* out) {
    if (s == nullptr || out == nullptr || index >= s->blocks.size()) return MEGAPDF_ERR_ARGUMENT;
    const auto& spans = s->blocks[index].spans;
    if (span >= spans.size()) return MEGAPDF_ERR_ARGUMENT;
    *out = spans[span].info;
    return MEGAPDF_OK;
}

MEGAPDF_API size_t megapdf_block_span_string(const megapdf_structure* s, size_t index, size_t span,
                                             unsigned short* out, size_t capacity) {
    if (s == nullptr || index >= s->blocks.size()) return 0;
    const auto& spans = s->blocks[index].spans;
    if (span >= spans.size()) return 0;
    const U16& str = spans[span].text;
    if (out != nullptr) {
        const size_t n = (std::min)(str.size(), capacity);
        for (size_t i = 0; i < n; i++) out[i] = str[i];
    }
    return str.size();
}

MEGAPDF_API size_t megapdf_block_span_font(const megapdf_structure* s, size_t index, size_t span,
                                           unsigned short* out, size_t capacity) {
    if (s == nullptr || index >= s->blocks.size()) return 0;
    const auto& spans = s->blocks[index].spans;
    if (span >= spans.size()) return 0;
    const U16& str = spans[span].font;
    if (out != nullptr) {
        const size_t n = (std::min)(str.size(), capacity);
        for (size_t i = 0; i < n; i++) out[i] = str[i];
    }
    return str.size();
}

}  // extern "C"

// ---------------------------------------------------------------------------
// Contract 11, text selection (#710). The layout a selection walks, built from exactly the
// characters, words, lines and XY-cut reading order the heuristic path above builds blocks from,
// so a copy and a Markdown export can never disagree about what order a page reads in. What this
// deliberately does NOT take from contract 9: furniture removal (a running header is on the page
// and can be selected), hyphen-joining (a copy keeps what is drawn, see megapdf_core.h), and the
// tagged path (a selection is a gesture over what is seen, and the geometry is what is seen).
// megapdf_select.cpp owns the queries; see megapdf_core_internal.h for the shapes.
// ---------------------------------------------------------------------------

namespace megapdf_internal {

namespace {

// A ligature arrives from PDFium as several characters sharing one glyph's box: "fi" drawn as
// U+FB01 reads back as 'f' 'i' with identical boxes (measured on selection.pdf, both for a
// ToUnicode that maps the glyph to two characters and for one that maps it to U+FB02 itself --
// PDFium decomposes the presentation form). A caret between the two needs somewhere to be, so
// the box is split evenly along the advance, as a browser places a caret inside a ligature.
constexpr double kSameBoxTolerance = 0.01;   // points

bool SameBox(const SelectionChar& a, const SelectionChar& c) {
    return std::fabs(a.l - c.l) <= kSameBoxTolerance && std::fabs(a.r - c.r) <= kSameBoxTolerance &&
           std::fabs(a.b - c.b) <= kSameBoxTolerance && std::fabs(a.t - c.t) <= kSameBoxTolerance;
}

void SplitLigatures(std::vector<SelectionChar>* chars) {
    size_t i = 0;
    while (i < chars->size()) {
        size_t j = i + 1;
        while (j < chars->size() && (*chars)[j].word == (*chars)[i].word && SameBox((*chars)[i], (*chars)[j])) j++;
        const size_t n = j - i;
        if (n > 1) {
            const double l = (*chars)[i].l;
            const double step = ((*chars)[i].r - l) / static_cast<double>(n);
            for (size_t k = 0; k < n; k++) {
                (*chars)[i + k].l = l + step * static_cast<double>(k);
                (*chars)[i + k].r = l + step * static_cast<double>(k + 1);
            }
        }
        i = j;
    }
}

}  // namespace

bool BuildSelectionLayout(const megapdf_page* page, SelectionLayout* out) {
    try {
        PageWork pw;
        ReadChars(page, &pw);
        std::vector<int> normal_idx, rotated_idx;
        normal_idx.reserve(pw.chars.size());
        for (size_t ci = 0; ci < pw.chars.size(); ci++) {
            (pw.chars[ci].rotated ? rotated_idx : normal_idx).push_back(static_cast<int>(ci));
        }
        pw.words = BuildWords(pw.chars, normal_idx);
        pw.leftover_words = BuildWords(pw.chars, rotated_idx);
        pw.lines = BuildLines(pw.words, &pw.chars);

        bool too_many_columns = false;
        std::vector<double> column_width;
        std::vector<int> leaf_of;
        const std::vector<int> order = OrderLines(pw.lines, &too_many_columns, &column_width, &leaf_of);

        out->chars.clear();
        out->lines.clear();
        out->chars.reserve(pw.chars.size());
        out->turns = pw.frame.turns;
        out->frame_w = pw.frame.w;
        out->frame_h = pw.frame.h;
        int regions = 0;
        for (int leaf : leaf_of) regions = (std::max)(regions, leaf + 1);

        int word_number = 0;
        auto append_line = [&](const std::vector<Word>& words, const Line& line, int region) {
            SelectionLine sl;
            sl.first = static_cast<int>(out->chars.size());
            sl.region = region;
            const int line_number = static_cast<int>(out->lines.size());
            bool any = false;
            for (int wi : line.words) {
                for (int ci : words[static_cast<size_t>(wi)].chars) {
                    const Char& c = pw.chars[static_cast<size_t>(ci)];
                    SelectionChar sc;
                    sc.cp = c.unicode;
                    sc.l = (std::min)(c.loose_l, c.loose_r);
                    sc.r = (std::max)(c.loose_l, c.loose_r);
                    sc.b = (std::min)(c.loose_b, c.loose_t);
                    sc.t = (std::max)(c.loose_b, c.loose_t);
                    sc.word = word_number;
                    sc.line = line_number;
                    if (!any) { sl.l = sc.l; sl.b = sc.b; sl.r = sc.r; sl.t = sc.t; any = true; }
                    else {
                        sl.l = (std::min)(sl.l, sc.l); sl.b = (std::min)(sl.b, sc.b);
                        sl.r = (std::max)(sl.r, sc.r); sl.t = (std::max)(sl.t, sc.t);
                    }
                    out->chars.push_back(sc);
                }
                word_number++;
            }
            sl.end = static_cast<int>(out->chars.size());
            if (sl.end > sl.first) out->lines.push_back(sl);
        };

        for (int li : order) {
            const int leaf = static_cast<size_t>(li) < leaf_of.size() ? leaf_of[static_cast<size_t>(li)] : 0;
            append_line(pw.words, pw.lines[static_cast<size_t>(li)], (std::max)(0, leaf));
        }

        // Rotated text last, top to bottom, each line its own region -- the same place and order
        // contract 9's trailing paragraph gives it (BuildLeftoverParagraph).
        if (!pw.leftover_words.empty()) {
            std::vector<Line> leftover_lines = BuildLines(pw.leftover_words);
            std::stable_sort(leftover_lines.begin(), leftover_lines.end(), [](const Line& a, const Line& b) {
                if (a.t != b.t) return a.t > b.t;
                return a.l < b.l;
            });
            for (const Line& line : leftover_lines) append_line(pw.leftover_words, line, regions++);
        }
        out->regions = (std::max)(regions, out->lines.empty() ? 0 : 1);
        SplitLigatures(&out->chars);
        return true;
    } catch (const std::bad_alloc&) {
        return false;
    }
}

// #882: the page as rows of positioned words. Nothing is ordered, split into columns or set aside:
// where a word stands is the whole answer.
void BuildRowLayout(const megapdf_page* page, bool with_fields, bool all_fields, RowLayout* out) {
    PageWork pw;
    ReadChars(page, &pw);
    out->width = pw.frame.w;
    out->height = pw.frame.h;
    std::vector<int> normal_idx, rotated_idx;
    std::vector<double> advances;
    for (size_t ci = 0; ci < pw.chars.size(); ci++) {
        const Char& c = pw.chars[ci];
        (c.rotated ? rotated_idx : normal_idx).push_back(static_cast<int>(ci));
        const double advance = std::fabs(c.loose_r - c.loose_l);
        if (!c.rotated && advance > 0) advances.push_back(advance);
    }
    pw.words = BuildWords(pw.chars, normal_idx);
    pw.leftover_words = BuildWords(pw.chars, rotated_idx);
    out->has_text = !pw.words.empty() || !pw.leftover_words.empty();
    if (!out->has_text) {
        out->image = SummarisePageImages(page, pw.frame);
        return;
    }
    if (!advances.empty()) {
        std::nth_element(advances.begin(), advances.begin() + static_cast<std::ptrdiff_t>(advances.size() / 2), advances.end());
        out->cell = advances[advances.size() / 2];
    }

    for (const std::vector<size_t>& members : GroupRows(pw.words)) {
        LayoutRow row;
        double sum = 0;
        for (size_t k = 0; k < members.size(); k++) {
            const Word& w = pw.words[members[k]];
            LayoutItem item;
            item.left = w.l;
            item.text = WordCodepoints(pw.chars, w);
            if (k > 0) {
                const Word& before = pw.words[members[k - 1]];
                item.wide_gap = RowSplitsBetween(before, w, k == 1, &pw.chars);
                item.same_phrase = w.l - before.r <= kLayoutPhraseGapEm * Em((std::max)(before.font_size, w.font_size));
            }
            row.items.push_back(std::move(item));
            row.height = (std::max)(row.height, WordHeight(w));
            sum += WordCentre(w);
        }
        row.centre = sum / static_cast<double>(members.size());
        out->rows.push_back(std::move(row));
    }

    // A field goes on the row it is level with, or on one of its own. It never groups rows: a box for
    // several lines of text is as tall as all of them.
    if (with_fields) {
        for (const BlockImpl& field : BuildFields(page, 0, all_fields ? MEGAPDF_STRUCTURE_ALL_FIELDS : 0u, pw.frame)) {
            const megapdf_rect& box = field.info.bounds;
            const double centre = (box.top + box.bottom) / 2.0;
            LayoutItem item;
            item.left = box.left;
            item.wide_gap = true;
            item.is_field = true;
            item.field_bounds = ToReportedRect(pw.frame, box);
            item.field_name = field.marker;
            item.field_value = field.text;
            LayoutRow* level = nullptr;
            for (LayoutRow& row : out->rows) {
                const double off = std::fabs(row.centre - centre);
                if (off <= row.height * kLineCentreOverlapFactor &&
                    (level == nullptr || off < std::fabs(level->centre - centre))) {
                    level = &row;
                }
            }
            if (level == nullptr) {
                LayoutRow row;
                row.centre = centre;
                row.height = (std::min)(box.top - box.bottom, 2.0 * out->cell);
                out->rows.push_back(std::move(row));
                level = &out->rows.back();
            }
            auto at = std::upper_bound(level->items.begin(), level->items.end(), item.left,
                                       [](double left, const LayoutItem& other) { return left < other.left; });
            if (at != level->items.end()) {
                at->wide_gap = true;
                at->same_phrase = false;
            }
            level->items.insert(at, std::move(item));
        }
    }
    std::stable_sort(out->rows.begin(), out->rows.end(),
                     [](const LayoutRow& a, const LayoutRow& b) { return a.centre > b.centre; });

    // Text that does not read along the rows: one line for each run of words that follow each other,
    // in the order the document draws them.
    const Word* prev = nullptr;
    for (const Word& w : pw.leftover_words) {
        bool follows = false;
        if (prev != nullptr) {
            const double reach = kLineSplitFontSizeFactor * Em((std::max)(prev->font_size, w.font_size));
            const double gap_x = (std::max)(w.l - prev->r, prev->l - w.r), gap_y = (std::max)(w.b - prev->t, prev->b - w.t);
            const double thin_x = (std::min)(w.r - w.l, prev->r - prev->l), thin_y = (std::min)(w.t - w.b, prev->t - prev->b);
            follows = (-gap_x >= thin_x / 2 && gap_y >= 0 && gap_y <= reach) ||
                      (-gap_y >= thin_y / 2 && gap_x >= 0 && gap_x <= reach);
        }
        if (!follows) out->rotated.emplace_back();
        std::vector<unsigned int>& line = out->rotated.back();
        if (!line.empty()) line.push_back(' ');
        const auto cps = WordCodepoints(pw.chars, w);
        line.insert(line.end(), cps.begin(), cps.end());
        prev = &w;
    }
}

megapdf_rect SelectionToCrop(const SelectionLayout& layout, const megapdf_rect& r) {
    if (layout.turns == 0) return r;
    PageFrame f;
    f.turns = layout.turns;
    f.w = layout.frame_w;
    f.h = layout.frame_h;
    return ToReportedRect(f, r);
}

void CropToSelection(const SelectionLayout& layout, double x, double y, double* out_x, double* out_y) {
    if (layout.turns == 0) { *out_x = x; *out_y = y; return; }
    PageFrame f;
    f.turns = layout.turns;
    f.w = layout.frame_w;
    f.h = layout.frame_h;
    UnturnPoint(f, x, y, out_x, out_y);
}

}  // namespace megapdf_internal
