// The plain-text and Markdown writers (#142, #355, #357), the two consumers of contract 9
// (megapdf_structure_*, #353). `megapdf-cli extract` (core/cli/megapdf_cli.cpp) is a thin shell
// over megapdf_write_text(): it opens, calls this, and maps the return value and
// megapdf_last_error() to an exit code.
//
// The whole output is built into one in-memory buffer and handed to `write` once. Contract 9
// already materialises the whole page range's blocks in memory (megapdf_structure_load), so
// this adds no new order-of-magnitude cost, and it means a mid-stream abort never has to unwind
// partially-written state: either the callback gets the complete text, or (on cancellation) it
// gets nothing at all, matching megapdf_structure_load's own "cancelled means NULL, not partial"
// contract (#145).
//
// keep_lines is a best-effort feature, not an exact one, and this file's own comment on
// RenderBlockText()/RenderBlockMarkdown() below explains why: contract 9's megapdf_span is a
// same-*style* run (megapdf_structure.cpp's SliceIntoSpans slices on font/weight/style, not on
// line), so a plain paragraph in one face commonly comes back as ONE span spanning several
// visual lines, with no public accessor for where the lines inside it were. Both writers recover
// a break only where two consecutive spans' vertical centres do not overlap (BuildLines' own
// rule, reused at span granularity) -- which catches a heading followed by body text, a bold run
// on its own line, and similar style-driven breaks, but not a plain paragraph's internal
// wrapping. Good enough for what --keep-lines exists for (diffing against `pdftotext`'s coarse
// shape), not a promise that every original line comes back.
//
// The Markdown writer (design: the 2026-09-24 comment on #142, §3) renders contract 9's blocks
// and infers nothing itself, so the reflow view (#168) and this writer can never disagree about
// what a heading is. It always walks spans (unlike the plain-text writer's shortcut when
// !keep_lines), because span style (bold/italic/monospace) has to survive into the output even
// on a single unwrapped line.
#include "megapdf_core.h"
#include "megapdf_core_internal.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <new>
#include <string>
#include <utility>
#include <vector>

namespace {

using megapdf_internal::IsCancelled;
using megapdf_internal::SetLastError;

using U16 = std::vector<unsigned short>;

void AppendUtf8(std::string* out, unsigned int cp) {
    if (cp <= 0x7Fu) {
        out->push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFu) {
        out->push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out->push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
        out->push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out->push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out->push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
        out->push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out->push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out->push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out->push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

// UTF-16 (possibly with surrogate pairs; contract 9's strings can carry any code point) to
// UTF-8. Every megapdf_block_string()/megapdf_block_span_string() result is well-formed UTF-16
// (it comes from PDFium's own FPDFText_GetUnicode/ToUnicode path), so no repair pass is needed.
std::string Utf16ToUtf8(const U16& u) {
    std::string out;
    out.reserve(u.size());
    for (size_t i = 0; i < u.size(); i++) {
        unsigned int cp = u[i];
        if (cp >= 0xD800u && cp <= 0xDBFFu && i + 1 < u.size() && u[i + 1] >= 0xDC00u && u[i + 1] <= 0xDFFFu) {
            cp = 0x10000u + ((cp - 0xD800u) << 10) + (u[i + 1] - 0xDC00u);
            i++;
        }
        AppendUtf8(&out, cp);
    }
    return out;
}

// Decodes UTF-16 (with surrogate pairs) into code points, for marker classification below --
// this needs to inspect individual characters (is this a digit? a roman letter?), which is
// awkward over raw UTF-8 bytes.
std::vector<unsigned int> DecodeUtf16(const U16& u) {
    std::vector<unsigned int> cps;
    cps.reserve(u.size());
    for (size_t i = 0; i < u.size(); i++) {
        unsigned int cp = u[i];
        if (cp >= 0xD800u && cp <= 0xDBFFu && i + 1 < u.size() && u[i + 1] >= 0xDC00u && u[i + 1] <= 0xDFFFu) {
            cp = 0x10000u + ((cp - 0xD800u) << 10) + (u[i + 1] - 0xDC00u);
            i++;
        }
        cps.push_back(cp);
    }
    return cps;
}

U16 BlockString(const megapdf_structure* s, size_t i, megapdf_block_field which) {
    const size_t n = megapdf_block_string(s, i, which, nullptr, 0);
    U16 buf(n);
    if (n > 0) megapdf_block_string(s, i, which, buf.data(), n);
    return buf;
}

U16 SpanString(const megapdf_structure* s, size_t block, size_t span) {
    const size_t n = megapdf_block_span_string(s, block, span, nullptr, 0);
    U16 buf(n);
    if (n > 0) megapdf_block_span_string(s, block, span, buf.data(), n);
    return buf;
}

// A figure's alt text (#358) as one line: runs of whitespace -- including the line breaks a
// producer may put inside /Alt (the corpus has multi-line alt texts tens of kilobytes long,
// a chart's own data pasted in after its title) -- collapse to a single space, and the ends
// are trimmed. Both writers render a figure as one line, and in Markdown the `*[Figure: ...]*`
// emphasis cannot span a line break.
std::string AltTextLine(const U16& alt) {
    std::string out;
    bool pending_space = false;
    for (unsigned int cp : DecodeUtf16(alt)) {
        const bool ws = cp == ' ' || cp == '\t' || cp == '\r' || cp == '\n' || cp == 0x0B || cp == 0x0C ||
                        cp == 0x00A0 || cp == 0x2028 || cp == 0x2029 || (cp >= 0x2000 && cp <= 0x200B) ||
                        cp == 0x202F || cp == 0x205F || cp == 0x3000;
        if (ws) {
            pending_space = !out.empty();
            continue;
        }
        if (pending_space) out.push_back(' ');
        pending_space = false;
        AppendUtf8(&out, cp);
    }
    return out;
}

// #671: a length in points as centimetres to one decimal, formatted out of integer tenths
// rather than through "%.1f". Nothing here calls setlocale, but a host application is free to,
// and in a comma-decimal locale printf would write "10,6" into an export whose goldens are
// compared byte for byte. Tenths are tenths everywhere.
std::string CentimetresOneDecimal(double points) {
    constexpr double kPointsPerCm = 72.0 / 2.54;   // megapdf_structure.cpp's own constant
    long tenths = std::lround((points / kPointsPerCm) * 10.0);
    if (tenths < 0) tenths = 0;
    return std::to_string(tenths / 10) + "." + std::to_string(tenths % 10);
}

// #671: what an alt-less FIGURE block becomes. The point is that a caller is told a picture was
// there and is given enough to act -- pixels and placed size together say whether OCR is worth
// attempting and how prominent the thing is -- so the export is never silently missing content.
// Pixels are omitted when PDFium would not report them rather than printed as "0 x 0 px".
// Deliberately not CommonMark `![alt](path)`: no file is written beside the export, and a broken
// image link reads worse than a sentence.
std::string ImageNote(const megapdf_block& b, const megapdf_block_image_info& image) {
    std::string note = "[Image: ";
    if (image.pixel_width > 0 && image.pixel_height > 0) {
        note += std::to_string(image.pixel_width) + " \xC3\x97 " + std::to_string(image.pixel_height) + " px, ";
    }
    note += CentimetresOneDecimal(b.bounds.right - b.bounds.left) + " \xC3\x97 " +
            CentimetresOneDecimal(b.bounds.top - b.bounds.bottom) + " cm]";
    return note;
}

// #671: a textless page's note, which now says whether the page was scanned or simply empty --
// byte-identical output for those two was the whole complaint.
//
// #677: a lone image also carries the PAGE's size in centimetres. #671 left it off on the
// reasoning that the consumer already knows the page size, which holds for an application
// holding the document and not for whatever reads the exported text -- and the scanned page is
// exactly the case the note exists for. Pixels over centimetres is the effective resolution, and
// the figure note already speaks this grammar, so a parser learns one. It is the page's size, not
// the image's placed rectangle: for a full-page scan they are the same, and the exact DPI PDFium
// computes is on megapdf_block_image() for a caller that needs it rather than a quotient. Only
// for count == 1; with several images there is no single image a size could describe.
std::string PageImageNote(const megapdf_block& b, const megapdf_block_image_info& image) {
    std::string note = "[Page " + std::to_string(b.page + 1) + " has no text layer";
    if (image.count == 1) {
        note += ": 1 image";
        if (image.pixel_width > 0 && image.pixel_height > 0) {
            note += ", " + std::to_string(image.pixel_width) + " \xC3\x97 " + std::to_string(image.pixel_height) +
                    " px";
        }
        note += ", " + CentimetresOneDecimal(b.bounds.right - b.bounds.left) + " \xC3\x97 " +
                CentimetresOneDecimal(b.bounds.top - b.bounds.bottom) + " cm";
    } else if (image.count > 1) {
        note += ": " + std::to_string(image.count) + " images";
    }
    note += "]";
    return note;
}

megapdf_block_image_info BlockImage(const megapdf_structure* s, size_t index) {
    megapdf_block_image_info image{};
    megapdf_block_image(s, index, &image);
    return image;
}

// See this file's header comment: recovers a line break only at a span boundary whose vertical
// centres do not overlap (BuildLines'/megapdf_core.h's own half-the-taller-height rule).
std::string RenderBlockText(const megapdf_structure* s, size_t index, bool keep_lines) {
    const size_t span_count = megapdf_block_span_count(s, index);
    if (!keep_lines || span_count <= 1) {
        return Utf16ToUtf8(BlockString(s, index, MEGAPDF_BLOCK_TEXT));
    }
    std::string out;
    megapdf_span prev{};
    bool have_prev = false;
    for (size_t si = 0; si < span_count; si++) {
        megapdf_span cur{};
        if (megapdf_block_span_get(s, index, si, &cur) != MEGAPDF_OK) continue;
        const U16 text = SpanString(s, index, si);
        if (text.empty()) continue;
        if (have_prev) {
            const double prev_h = prev.bounds.top - prev.bounds.bottom;
            const double cur_h = cur.bounds.top - cur.bounds.bottom;
            const double prev_c = (prev.bounds.top + prev.bounds.bottom) / 2.0;
            const double cur_c = (cur.bounds.top + cur.bounds.bottom) / 2.0;
            const double tol = 0.5 * (std::max)(prev_h, cur_h);
            const bool same_line = std::fabs(prev_c - cur_c) <= tol;
            if (!same_line) out += "\n";
        }
        out += Utf16ToUtf8(text);
        prev = cur;
        have_prev = true;
    }
    return out;
}

// --------------------------------------------------------------------------
// Markdown (#357, design §3): escaping, span styling and marker classification.
// --------------------------------------------------------------------------

// Escapes `\`, `` ` ``, `*`, `_`, `[`, `]` unconditionally. When `at_line_start` is non-null and
// currently true, also escapes a leading `#`/`>` (design's blunt "at line start" rule -- not
// conditioned on what follows, matching the design text literally) and a leading `-` or digit
// ordinal (`\d+[.)]`) that CommonMark would otherwise read as a list marker, only when it is
// followed by whitespace or the end of the string (i.e. it would actually parse as one).
// `*at_line_start` is cleared after the first character consumed either way, so only position 0
// of a call is ever treated as a line start -- callers reset it to true themselves after any
// internal line break they insert. `escape_pipe` additionally escapes `|`, for table cell text
// (design's "and `|` inside a table cell").
void AppendEscaped(std::string* out, const std::string& text, bool* at_line_start, bool escape_pipe = false) {
    size_t i = 0;
    if (at_line_start != nullptr && *at_line_start && !text.empty()) {
        if (text[0] == '-' && (text.size() == 1 || text[1] == ' ' || text[1] == '\t')) {
            *out += "\\-";
            i = 1;
            *at_line_start = false;
        } else {
            size_t d = 0;
            while (d < text.size() && text[d] >= '0' && text[d] <= '9') d++;
            if (d > 0 && d < text.size() && (text[d] == '.' || text[d] == ')') &&
                (d + 1 == text.size() || text[d + 1] == ' ' || text[d + 1] == '\t')) {
                out->append(text, 0, d);
                out->push_back('\\');
                out->push_back(text[d]);
                i = d + 1;
                *at_line_start = false;
            }
        }
    }
    for (; i < text.size(); i++) {
        const char c = text[i];
        bool escape = (c == '\\' || c == '`' || c == '*' || c == '_' || c == '[' || c == ']');
        if (!escape && escape_pipe && c == '|') escape = true;
        if (!escape && at_line_start != nullptr && *at_line_start && (c == '#' || c == '>')) escape = true;
        if (escape) out->push_back('\\');
        out->push_back(c);
        if (at_line_start != nullptr) *at_line_start = false;
    }
}

std::string EscapePlainMd(const std::string& text) {
    std::string out;
    AppendEscaped(&out, text, nullptr);
    return out;
}

// A CommonMark code span: backtick-fenced with a fence one longer than the longest run of
// backticks already in `raw`, and surrounded by a single space on each side when `raw` starts or
// ends with a backtick or is all spaces (the spec's own padding rule -- otherwise a leading/
// trailing backtick in the content would merge into the fence).
std::string RenderCodeSpan(const std::string& raw) {
    size_t max_run = 0, cur = 0;
    for (char c : raw) {
        if (c == '`') {
            cur++;
            if (cur > max_run) max_run = cur;
        } else {
            cur = 0;
        }
    }
    const std::string fence(max_run + 1, '`');
    bool all_space = true;
    for (char c : raw) {
        if (c != ' ') {
            all_space = false;
            break;
        }
    }
    const bool pad = raw.front() == '`' || raw.back() == '`' || all_space;
    std::string out = fence;
    if (pad) out += ' ';
    out += raw;
    if (pad) out += ' ';
    out += fence;
    return out;
}

enum class MdStyle { Plain, Bold, Italic, BoldItalic, Mono };

// SPAN_CELL_START/SPAN_LINK are tagged-only (#358) and not rendered as Markdown decoration here
// (link targets are explicitly deferred -- design §3 "v1 vs deferred"). Monospace wins over
// bold/italic when a span somehow carries both: a CommonMark code span's content is literal (no
// nested emphasis), so there is no combined syntax to fall back on.
MdStyle EffectiveStyle(int flags) {
    if (flags & MEGAPDF_SPAN_MONOSPACE) return MdStyle::Mono;
    const bool bold = (flags & MEGAPDF_SPAN_BOLD) != 0;
    const bool italic = (flags & MEGAPDF_SPAN_ITALIC) != 0;
    if (bold && italic) return MdStyle::BoldItalic;
    if (bold) return MdStyle::Bold;
    if (italic) return MdStyle::Italic;
    return MdStyle::Plain;
}

const char* StyleMarker(MdStyle st) {
    switch (st) {
        case MdStyle::Bold: return "**";
        case MdStyle::Italic: return "*";
        case MdStyle::BoldItalic: return "***";
        default: return "";
    }
}

// --- Where a style marker may stand (#842). CommonMark reads `*` as emphasis only where it
// "flanks" text: no white space on its inner side, and no punctuation on its inner side when a
// letter or digit is on its outer side. Anywhere else the reader shows the asterisks. ---

// White space as CommonMark counts it: tab, line ends, and Unicode's space separators.
bool IsMdSpace(unsigned int cp) {
    return cp == '\t' || cp == '\n' || cp == '\f' || cp == '\r' || cp == ' ' || cp == 0xA0 || cp == 0x1680 ||
           (cp >= 0x2000 && cp <= 0x200A) || cp == 0x202F || cp == 0x205F || cp == 0x3000;
}

// Punctuation in every CommonMark version: ASCII's, and Unicode's P classes (the ranges a
// document is likely to have).
bool IsMdPunctuation(unsigned int cp) {
    if (cp < 0x80) return cp > ' ' && cp != 0x7F && !(cp >= '0' && cp <= '9') && !(cp >= 'A' && cp <= 'Z') &&
                          !(cp >= 'a' && cp <= 'z');
    return cp == 0xA1 || cp == 0xA7 || cp == 0xAB || cp == 0xB6 || cp == 0xB7 || cp == 0xBB || cp == 0xBF ||
           (cp >= 0x55A && cp <= 0x55F) || cp == 0x589 || cp == 0x58A || cp == 0x5BE || cp == 0x5C0 || cp == 0x5C3 ||
           cp == 0x5C6 || cp == 0x5F3 || cp == 0x5F4 || cp == 0x609 || cp == 0x60A || cp == 0x60C || cp == 0x60D ||
           cp == 0x61B || (cp >= 0x61D && cp <= 0x61F) || (cp >= 0x66A && cp <= 0x66D) || cp == 0x6D4 ||
           cp == 0x964 || cp == 0x965 || cp == 0x970 || (cp >= 0x2010 && cp <= 0x2027) || (cp >= 0x2030 && cp <= 0x205E && cp != 0x2044 && cp != 0x2052) ||
           (cp >= 0x3001 && cp <= 0x3003) || (cp >= 0x3008 && cp <= 0x3011) || (cp >= 0x3014 && cp <= 0x301F) ||
           (cp >= 0xFF01 && cp <= 0xFF0F && cp != 0xFF04 && cp != 0xFF0B) || cp == 0xFF1A || cp == 0xFF1B ||
           cp == 0xFF1F || cp == 0xFF20 || (cp >= 0xFF3B && cp <= 0xFF3D) || cp == 0xFF3F || cp == 0xFF5B ||
           cp == 0xFF5D || (cp >= 0xFF5F && cp <= 0xFF65);
}

// Symbols (Unicode's S classes): punctuation to CommonMark 0.31 and later, letters to earlier
// versions. A marker has to work for both, so the rule below takes the worse reading.
bool IsMdSymbol(unsigned int cp) {
    return (cp >= 0xA2 && cp <= 0xA9 && cp != 0xA7) || cp == 0xAC || (cp >= 0xAE && cp <= 0xB1) || cp == 0xB4 ||
           cp == 0xB8 || cp == 0xD7 || cp == 0xF7 || cp == 0x2044 || cp == 0x2052 || (cp >= 0x20A0 && cp <= 0x20CF) ||
           (cp >= 0x2100 && cp <= 0x214F) || (cp >= 0x2190 && cp <= 0x2BFF);
}

// The character that starts at `at` in UTF-8 text, and the one that ends before `end`.
unsigned int CodePointAt(const std::string& t, size_t at, size_t* length) {
    const unsigned char c = static_cast<unsigned char>(t[at]);
    const size_t n = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
    *length = (std::min)(n, t.size() - at);
    unsigned int cp = n == 1 ? c : c & (0x7Fu >> n);
    for (size_t i = 1; i < *length; i++) cp = (cp << 6) | (static_cast<unsigned char>(t[at + i]) & 0x3Fu);
    return cp;
}
unsigned int CodePointBefore(const std::string& t, size_t end, size_t* length) {
    size_t at = end - 1;
    while (at > 0 && end - at < 4 && (static_cast<unsigned char>(t[at]) & 0xC0) == 0x80) at--;
    return CodePointAt(t, at, length);
}

// Whether a marker with `inner` on its text side and `outer` on the other is read as one.
bool MarkerStands(unsigned int inner, unsigned int outer) {
    if (IsMdSpace(inner)) return false;
    if (!IsMdPunctuation(inner) && !IsMdSymbol(inner)) return true;
    return IsMdSpace(outer) || IsMdPunctuation(outer);
}

struct MdPiece {
    MdStyle style;
    std::string text;   // one span's, not escaped
};

// Writes one line's pieces. Neighbours of the same style share their markers. White space at the
// edge of a styled run goes outside them, or is dropped at the edge of the line, where it says
// nothing and four spaces would start a code block. A run that is only white space gets no
// markers, and neither does one whose markers would not be read: plain text is better than stray
// asterisks. Where a run lost its markers the text around it is escaped as one piece: "10" and a bold
// "." were kept apart by the markers, and without them they are a list marker.
void AppendStyledLine(std::string* out, std::vector<MdPiece> pieces, bool* at_line_start, bool escape_pipe = false) {
    const size_t n = pieces.size();
    std::vector<std::string> plain;
    bool lost_markers = false;
    auto flush_plain = [&]() {
        if (lost_markers) {
            std::string joined;
            for (const std::string& t : plain) joined += t;
            plain.assign(1, joined);
        }
        for (const std::string& t : plain) AppendEscaped(out, t, at_line_start, escape_pipe);
        plain.clear();
        lost_markers = false;
    };
    bool space_before = true;   // the start of the line counts as white space
    for (size_t first = 0, end = 0; first < n; first = end) {
        const MdStyle style = pieces[first].style;
        for (end = first + 1; end < n && pieces[end].style == style;) end++;

        if (style == MdStyle::Mono) {
            std::string code;
            for (size_t i = first; i < end; i++) code += pieces[i].text;
            flush_plain();
            *out += RenderCodeSpan(code);
            if (at_line_start != nullptr) *at_line_start = false;
            space_before = false;
            continue;
        }
        std::string lead, trail;
        const char* marker = "";
        if (style != MdStyle::Plain) {
            size_t a = first, b = end, length = 0;
            for (; a < b; a++) {
                std::string& t = pieces[a].text;
                size_t at = 0;
                while (at < t.size() && IsMdSpace(CodePointAt(t, at, &length))) at += length;
                lead.append(t, 0, at);
                t.erase(0, at);
                if (!t.empty()) break;
            }
            for (; b > a; b--) {
                std::string& t = pieces[b - 1].text;
                size_t at = t.size();
                while (at > 0 && IsMdSpace(CodePointBefore(t, at, &length))) at -= length;
                trail.insert(0, t, at, std::string::npos);
                t.erase(at);
                if (!t.empty()) break;
            }
            if (a < b) {
                // A code span shows its neighbour a backtick, and the ends of the line count as space.
                auto edge = [&](size_t i, bool last) -> unsigned int {
                    const MdPiece& p = pieces[i];
                    if (p.style == MdStyle::Mono) return '`';
                    return last ? CodePointBefore(p.text, p.text.size(), &length) : CodePointAt(p.text, 0, &length);
                };
                const unsigned int before = !lead.empty() || space_before ? ' ' : edge(first - 1, true);
                const unsigned int after = !trail.empty() || end == n ? ' ' : edge(end, false);
                if (MarkerStands(edge(a, false), before) && MarkerStands(edge(b - 1, true), after)) {
                    marker = StyleMarker(style);
                }
            }
            if (first == 0) lead.clear();
            if (end == n) trail.clear();
        }
        std::string text;
        for (size_t i = first; i < end; i++) text += pieces[i].text;
        plain.push_back(lead);
        if (*marker != '\0') {
            flush_plain();
            *out += marker;
            AppendEscaped(out, text, at_line_start, escape_pipe);
            *out += marker;
        } else {
            for (size_t i = first; i < end; i++) plain.push_back(pieces[i].text);
            if (style != MdStyle::Plain) lost_markers = true;
        }
        plain.push_back(trail);
        // A run trimmed to nothing leaves its space, or at the start of the line leaves the start.
        const std::string& last = trail.empty() ? (text.empty() ? lead : text) : trail;
        if (!last.empty()) {
            size_t length = 0;
            space_before = IsMdSpace(CodePointBefore(last, last.size(), &length));
        }
    }
    flush_plain();
}

// Renders a block's spans as Markdown: bold/italic/monospace decoration (adjacent spans with the
// same effective style merge, so styling never closes and reopens mid-run), each span's text
// escaped (AppendEscaped above), and -- when `keep_lines` recovers a line break (this file's
// header comment) -- any open style is closed before the break and reopened after, so a marker
// is never left spanning a line break (design §3, "never opened across a line break"). Every
// recovered line's first character is again eligible for the line-start escapes (a recovered
// break can start what CommonMark would read as a new block). `protect_first_line` controls
// whether position 0 of the whole block is itself eligible: true for a block that renders as its
// own line from column 0 (PARAGRAPH, FURNITURE), false for one that follows a marker on the same
// line (a LIST_ITEM's text, after "- " or "1. ").
std::string RenderBlockMarkdown(const megapdf_structure* s, size_t index, bool keep_lines, bool protect_first_line) {
    const size_t span_count = megapdf_block_span_count(s, index);
    std::string out;
    std::vector<MdPiece> line;
    bool at_line_start = protect_first_line;
    megapdf_span prev{};
    bool have_prev = false;

    for (size_t si = 0; si < span_count; si++) {
        megapdf_span cur{};
        if (megapdf_block_span_get(s, index, si, &cur) != MEGAPDF_OK) continue;
        const U16 text16 = SpanString(s, index, si);
        if (text16.empty()) continue;
        const std::string text = Utf16ToUtf8(text16);

        if (keep_lines && have_prev) {
            const double prev_h = prev.bounds.top - prev.bounds.bottom;
            const double cur_h = cur.bounds.top - cur.bounds.bottom;
            const double prev_c = (prev.bounds.top + prev.bounds.bottom) / 2.0;
            const double cur_c = (cur.bounds.top + cur.bounds.bottom) / 2.0;
            const double tol = 0.5 * (std::max)(prev_h, cur_h);
            const bool same_line = std::fabs(prev_c - cur_c) <= tol;
            if (!same_line) {
                AppendStyledLine(&out, std::move(line), &at_line_start);
                line.clear();
                out += "\n";
                at_line_start = true;
            }
        }

        line.push_back(MdPiece{EffectiveStyle(cur.flags), text});
        prev = cur;
        have_prev = true;
    }
    AppendStyledLine(&out, std::move(line), &at_line_start);
    return out;
}

// --------------------------------------------------------------------------
// Tables (#358): a tagged table is a run of TABLE_ROW blocks; contract 9 marks each cell's
// first span with MEGAPDF_SPAN_CELL_START (and MEGAPDF_SPAN_CELL_HEADER for a /TH). The block's
// canonical text joins cells with a single space, which is why a cell's last span is trimmed of
// trailing whitespace before it is rendered.
// --------------------------------------------------------------------------

struct Cell {
    size_t first_span = 0, end_span = 0;   // [first, end) within the block
    bool header = false;
};

std::vector<Cell> CellsOf(const megapdf_structure* s, size_t block) {
    std::vector<Cell> cells;
    const size_t n = megapdf_block_span_count(s, block);
    for (size_t si = 0; si < n; si++) {
        megapdf_span sp{};
        if (megapdf_block_span_get(s, block, si, &sp) != MEGAPDF_OK) continue;
        if ((sp.flags & MEGAPDF_SPAN_CELL_START) != 0 || cells.empty()) {
            Cell c;
            c.first_span = si;
            c.end_span = si + 1;
            c.header = (sp.flags & MEGAPDF_SPAN_CELL_HEADER) != 0;
            cells.push_back(c);
        } else {
            cells.back().end_span = si + 1;
        }
    }
    return cells;
}

std::string TrimRight(std::string s) {
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.pop_back();
    return s;
}

// A cell's spans as plain text (cells are one line: no keep_lines inside a table).
std::string RenderCellText(const megapdf_structure* s, size_t block, const Cell& cell) {
    std::string out;
    for (size_t si = cell.first_span; si < cell.end_span; si++) out += Utf16ToUtf8(SpanString(s, block, si));
    return TrimRight(out);
}

// A cell's spans as Markdown: the same bold/italic/monospace merging RenderBlockMarkdown does,
// `|` escaped, no line-start escapes (a cell never starts a line) and no line breaks.
std::string RenderCellMarkdown(const megapdf_structure* s, size_t block, const Cell& cell) {
    std::string out;
    std::vector<MdPiece> pieces;
    for (size_t si = cell.first_span; si < cell.end_span; si++) {
        megapdf_span cur{};
        if (megapdf_block_span_get(s, block, si, &cur) != MEGAPDF_OK) continue;
        std::string text = Utf16ToUtf8(SpanString(s, block, si));
        if (si + 1 == cell.end_span) text = TrimRight(text);
        if (text.empty()) continue;
        pieces.push_back(MdPiece{EffectiveStyle(cur.flags), std::move(text)});
    }
    AppendStyledLine(&out, std::move(pieces), nullptr, /*escape_pipe=*/true);
    return out;
}

// The rows of one table: block indices `rows` (all TABLE_ROW, consecutive in reading order,
// every row after the first marked `continues`). Markdown: a GFM pipe table when every row has
// the same cell count (header = the first row when all its cells were /TH, else an empty header
// row so no data row is promoted), otherwise one tab-joined line per row. Plain text: always
// tab-joined rows on consecutive lines.
std::string RenderTable(const megapdf_structure* s, const std::vector<size_t>& rows, bool is_markdown) {
    std::vector<std::vector<Cell>> cells;
    cells.reserve(rows.size());
    for (size_t bi : rows) cells.push_back(CellsOf(s, bi));
    std::string out;
    if (!is_markdown) {
        for (size_t r = 0; r < rows.size(); r++) {
            if (r > 0) out += "\n";
            for (size_t c = 0; c < cells[r].size(); c++) {
                if (c > 0) out += "\t";
                out += RenderCellText(s, rows[r], cells[r][c]);
            }
        }
        return out;
    }
    bool uniform = !cells.empty();
    for (const auto& row : cells) {
        if (row.size() != cells[0].size() || row.empty()) { uniform = false; break; }
    }
    if (!uniform) {
        for (size_t r = 0; r < rows.size(); r++) {
            if (r > 0) out += "\n";
            for (size_t c = 0; c < cells[r].size(); c++) {
                if (c > 0) out += "\t";
                out += RenderCellMarkdown(s, rows[r], cells[r][c]);
            }
        }
        return out;
    }
    const size_t columns = cells[0].size();
    bool first_is_header = true;
    for (const Cell& c : cells[0]) if (!c.header) { first_is_header = false; break; }
    auto row_line = [&](size_t r) {
        std::string line = "|";
        for (size_t c = 0; c < columns; c++) {
            line += " " + RenderCellMarkdown(s, rows[r], cells[r][c]) + " |";
        }
        return line;
    };
    std::string divider = "|";
    for (size_t c = 0; c < columns; c++) divider += " --- |";
    size_t first_body = 0;
    if (first_is_header) {
        out += row_line(0) + "\n";
        first_body = 1;
    } else {
        std::string empty = "|";
        for (size_t c = 0; c < columns; c++) empty += "  |";
        out += empty + "\n";
    }
    out += divider;
    for (size_t r = first_body; r < rows.size(); r++) out += "\n" + row_line(r);
    return out;
}

enum class MarkerKind { Glyph, Numeric, Alpha };

// The design's starting bullet set (§1.2 "Lists"), matched exactly so a marker this writer calls
// a glyph is the same one megapdf_structure.cpp's IsBulletCodepoint already decided was one.
bool IsBulletCp(unsigned int cp) {
    switch (cp) {
        case 0x2022: case 0x25E6: case 0x25AA: case 0x2013: case 0x2014: case 0x00B7:
        case '*': case '-':
        case 0xF0B7: case 0xF0A7:
            return true;
        default:
            return false;
    }
}
bool IsRomanCp(unsigned int cp) {
    const unsigned int lower = (cp >= 'A' && cp <= 'Z') ? cp + 32 : cp;
    return lower == 'i' || lower == 'v' || lower == 'x' || lower == 'l' || lower == 'c' || lower == 'd' ||
           lower == 'm';
}
bool IsDigitCp(unsigned int cp) { return cp >= '0' && cp <= '9'; }
bool IsLetterCp(unsigned int cp) { return (cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z'); }

// Mirrors megapdf_structure.cpp's IsListMarker (design §1.2) closely enough to tell a bullet
// glyph from a numeric or lettered/roman ordinal -- the three cases design §3 renders
// differently ("- text", "N. text", and "<marker> text" as a paragraph, #841). Not IsListMarker itself (a separate
// translation unit, and that function only answers "is this a marker at all", which contract 9
// has already decided by the time a LIST_ITEM block exists) -- just its category. An
// unrecognised shape (should not happen for a marker contract 9 produced) falls back to Glyph,
// so it still renders as a bullet rather than being dropped.
MarkerKind ClassifyMarker(const std::vector<unsigned int>& cps, long* number) {
    *number = 0;
    if (cps.empty()) return MarkerKind::Glyph;
    if (cps.size() == 1 && IsBulletCp(cps[0])) return MarkerKind::Glyph;
    if (cps.front() == '(' && cps.back() == ')' && cps.size() >= 3) {
        bool digits = true;
        long n = 0;
        for (size_t i = 1; i + 1 < cps.size(); i++) {
            if (!IsDigitCp(cps[i])) { digits = false; break; }
            n = n * 10 + static_cast<long>(cps[i] - '0');
        }
        if (digits) {
            *number = n;
            return MarkerKind::Numeric;
        }
    }
    const unsigned int last = cps.back();
    if (last == '.' || last == ')') {
        const size_t body_len = cps.size() - 1;
        if (body_len > 0) {
            bool all_digits = true, all_roman = true;
            long n = 0;
            for (size_t i = 0; i < body_len; i++) {
                if (IsDigitCp(cps[i])) {
                    n = n * 10 + static_cast<long>(cps[i] - '0');
                } else {
                    all_digits = false;
                }
                if (!IsRomanCp(cps[i])) all_roman = false;
            }
            if (all_digits) {
                *number = n;
                return MarkerKind::Numeric;
            }
            if (body_len == 1 && IsLetterCp(cps[0])) return MarkerKind::Alpha;
            if (all_roman) return MarkerKind::Alpha;
        }
    }
    return MarkerKind::Glyph;
}

// design §3: "none by default in Markdown (a blank line); --page-marker writes <!-- page N -->"
// -- unlike the plain-text writer, the default and MEGAPDF_PAGE_BREAK_NONE render identically in
// Markdown (neither a form feed nor "--- page N ---" belongs in CommonMark output).
void AppendPageSeparatorMarkdown(std::string* out, int page_break, int next_page1based) {
    if (page_break == MEGAPDF_PAGE_BREAK_MARKER) {
        *out += "\n<!-- page " + std::to_string(next_page1based) + " -->\n\n";
    } else {
        *out += "\n";
    }
}

void AppendPageSeparatorText(std::string* out, int page_break, int next_page1based) {
    switch (page_break) {
        case MEGAPDF_PAGE_BREAK_FORM_FEED: *out += "\f\n"; break;
        case MEGAPDF_PAGE_BREAK_MARKER: *out += "\n--- page " + std::to_string(next_page1based) + " ---\n\n"; break;
        case MEGAPDF_PAGE_BREAK_NONE: *out += "\n"; break;
        default: break;
    }
}

struct FieldInfo {
    megapdf_rect bounds{};
    int kind = MEGAPDF_FIELD_OTHER;
    int is_checked = 0;
};

// Contract 9's FIELD block carries the field's name (marker) and value/state (text) but not its
// kind (megapdf_block has no field-kind slot; #142's design comment does not add one). BuildFields
// (megapdf_structure.cpp) copies a field's bounds onto the block unchanged, so the field that
// produced a given FIELD block is found again by an exact bounds match against a fresh
// megapdf_form_fields_load() of the same page -- the same source contract 9 itself reads.
bool RectsEqual(const megapdf_rect& a, const megapdf_rect& b) {
    constexpr double kEps = 1e-6;
    return std::fabs(a.left - b.left) < kEps && std::fabs(a.bottom - b.bottom) < kEps &&
           std::fabs(a.right - b.right) < kEps && std::fabs(a.top - b.top) < kEps;
}

std::vector<FieldInfo> LoadFieldInfos(megapdf_document* document, int page_index) {
    std::vector<FieldInfo> out;
    megapdf_page* page = megapdf_load_page(document, page_index);
    if (page == nullptr) return out;
    megapdf_form_fields* fields = megapdf_form_fields_load(page);
    if (fields != nullptr) {
        const size_t n = megapdf_form_field_count(fields);
        for (size_t i = 0; i < n; i++) {
            megapdf_form_field f{};
            if (megapdf_form_field_get(fields, i, &f) != MEGAPDF_OK) continue;
            out.push_back(FieldInfo{f.bounds, f.kind, f.is_checked});
        }
        megapdf_form_fields_free(fields);
    }
    megapdf_close_page(page);
    return out;
}

const FieldInfo* FindField(const std::vector<FieldInfo>& fields, const megapdf_rect& bounds) {
    for (const FieldInfo& f : fields) {
        if (RectsEqual(f.bounds, bounds)) return &f;
    }
    return nullptr;
}

}  // namespace

// #683: text a device's recogniser read from scanned pages, handed to the writer through an opaque
// handle so megapdf_write_options (mirrored by hand in C#) does not grow. The structure pass never
// sees it (contract 9 is the document's own text); the writer substitutes it at render time for the
// PAGE_IMAGE block it replaces.
struct megapdf_recognised {
    struct Line {
        std::string utf8;
        double left = 0, bottom = 0, right = 0, top = 0;
    };
    std::map<int, std::vector<Line>> pages;
};

namespace {

// Trims ASCII whitespace, U+00A0 and U+3000 from both ends, and turns any line break or tab inside
// the text into a space (a break inside a line would end a block quote's line without its "> ").
std::string TrimRecognised(const std::string& in) {
    std::string t;
    t.reserve(in.size());
    for (char c : in) t.push_back((c == '\n' || c == '\r' || c == '\t' || c == '\v' || c == '\f') ? ' ' : c);
    auto is_space_at = [&](size_t i, size_t* width) {
        const unsigned char c = static_cast<unsigned char>(t[i]);
        if (c == ' ') { *width = 1; return true; }
        if (c == 0xC2 && i + 1 < t.size() && static_cast<unsigned char>(t[i + 1]) == 0xA0) { *width = 2; return true; }
        if (c == 0xE3 && i + 2 < t.size() && static_cast<unsigned char>(t[i + 1]) == 0x80 &&
            static_cast<unsigned char>(t[i + 2]) == 0x80) { *width = 3; return true; }
        return false;
    };
    size_t begin = 0;
    for (size_t w = 0; begin < t.size() && is_space_at(begin, &w);) begin += w;
    size_t end = t.size();
    while (end > begin) {
        if (t[end - 1] == ' ') { end--; continue; }
        if (end - begin >= 2 && static_cast<unsigned char>(t[end - 2]) == 0xC2 &&
            static_cast<unsigned char>(t[end - 1]) == 0xA0) { end -= 2; continue; }
        if (end - begin >= 3 && static_cast<unsigned char>(t[end - 3]) == 0xE3 &&
            static_cast<unsigned char>(t[end - 2]) == 0x80 && static_cast<unsigned char>(t[end - 1]) == 0x80) {
            end -= 3;
            continue;
        }
        break;
    }
    return t.substr(begin, end - begin);
}

// The recognition note, and the page's recognised lines grouped into paragraphs by a fixed
// geometric rule (design D8): a line starts a new paragraph when a gap of more than 0.8 x the
// median line height lies below the previous line, or when it sits more than half a line height
// above the previous line's top (a new column or region). The recogniser's own order is kept.
std::string RecognisedPage(int page, const std::vector<megapdf_recognised::Line>& lines, bool is_markdown,
                           bool keep_lines) {
    std::vector<double> heights;
    heights.reserve(lines.size());
    for (const auto& l : lines) heights.push_back(l.top - l.bottom);
    std::sort(heights.begin(), heights.end());
    double h = heights.empty() ? 1.0 : heights[heights.size() / 2];
    if (heights.size() % 2 == 0 && heights.size() >= 2) h = (heights[heights.size() / 2 - 1] + heights[heights.size() / 2]) / 2;
    if (!(h > 0)) h = 1.0;

    std::vector<std::vector<const std::string*>> paragraphs;
    for (size_t i = 0; i < lines.size(); i++) {
        bool fresh = i == 0;
        if (!fresh) {
            const auto& prev = lines[i - 1];
            const auto& cur = lines[i];
            fresh = (prev.bottom - cur.top > 0.8 * h) || (cur.top > prev.top + 0.5 * h);
        }
        if (fresh) paragraphs.emplace_back();
        paragraphs.back().push_back(&lines[i].utf8);
    }

    std::string note = "[Page " + std::to_string(page + 1) +
                       " is a scanned image, read by text recognition: the text may contain mistakes]";
    std::string out = is_markdown ? "*" + note + "*" : note;
    out += "\n\n";
    for (size_t p = 0; p < paragraphs.size(); p++) {
        if (p > 0) out += is_markdown ? "\n>\n" : "\n\n";
        // Physical lines of this paragraph: one joined line, or one per recognised line.
        std::vector<std::string> physical;
        if (keep_lines) {
            for (const std::string* l : paragraphs[p]) physical.push_back(*l);
        } else {
            std::string joined;
            for (const std::string* l : paragraphs[p]) {
                if (!joined.empty()) joined += " ";
                joined += *l;
            }
            physical.push_back(joined);
        }
        for (size_t k = 0; k < physical.size(); k++) {
            if (k > 0) out += "\n";
            if (is_markdown) {
                // Escaped as the start of a line, so a recognised "# 5" cannot become a heading
                // inside the quote, nor "1. x" a list.
                out += "> ";
                bool at_line_start = true;
                AppendEscaped(&out, physical[k], &at_line_start);
            } else {
                out += physical[k];
            }
        }
    }
    return out;
}

const std::vector<megapdf_recognised::Line>* RecognisedLines(const megapdf_recognised* recognised, int page) {
    if (recognised == nullptr) return nullptr;
    const auto it = recognised->pages.find(page);
    return it == recognised->pages.end() || it->second.empty() ? nullptr : &it->second;
}

// ---------------------------------------------------------------------------
// MEGAPDF_WRITE_LAYOUT (#882)
// ---------------------------------------------------------------------------

constexpr size_t kLayoutMaxColumns = 1000;       // no padding past this: a page can be any width
constexpr double kLayoutBlankLinePitch = 1.5;    // a gap over this many median row pitches is a blank line

// PDFium gives a character outside the basic plane as two characters, one for each half.
std::vector<unsigned int> JoinSurrogates(const std::vector<unsigned int>& text) {
    std::vector<unsigned int> out;
    out.reserve(text.size());
    for (unsigned int cp : text) {
        if (cp >= 0xDC00 && cp <= 0xDFFF && !out.empty() && out.back() >= 0xD800 && out.back() <= 0xDBFF) {
            out.back() = 0x10000 + ((out.back() - 0xD800) << 10) + (cp - 0xDC00);
        } else {
            out.push_back(cp);
        }
    }
    return out;
}

// One page: every row on a line, each word at its own column.
std::string LayoutPage(const megapdf_internal::RowLayout& layout, const std::vector<FieldInfo>& fields) {
    double page_left = 0;
    bool any = false;
    std::vector<double> pitches;
    for (size_t i = 0; i < layout.rows.size(); i++) {
        for (const auto& item : layout.rows[i].items) {
            page_left = any ? (std::min)(page_left, item.left) : item.left;
            any = true;
        }
        if (i > 0) pitches.push_back(layout.rows[i - 1].centre - layout.rows[i].centre);
    }
    std::vector<double> sorted = pitches;
    std::sort(sorted.begin(), sorted.end());
    const double pitch = sorted.empty() ? 0 : sorted[sorted.size() / 2];

    std::string out;
    for (size_t i = 0; i < layout.rows.size(); i++) {
        if (i > 0 && pitches[i - 1] > kLayoutBlankLinePitch * pitch) out += "\n";
        size_t column = 0;
        bool first = true;
        for (const auto& item : layout.rows[i].items) {
            std::vector<unsigned int> text = JoinSurrogates(item.text);
            if (item.is_field) {   // written as MEGAPDF_WRITE_TEXT writes it, on one line
                const FieldInfo* fi = FindField(fields, item.field_bounds);
                const auto name = DecodeUtf16(item.field_name), value = DecodeUtf16(item.field_value);
                if (fi != nullptr && (fi->kind == MEGAPDF_FIELD_CHECKBOX || fi->kind == MEGAPDF_FIELD_RADIO)) {
                    text = {'[', fi->is_checked ? static_cast<unsigned int>('x') : static_cast<unsigned int>(' '), ']', ' '};
                    text.insert(text.end(), name.begin(), name.end());
                } else {
                    text = name;
                    text.push_back(':');
                    text.push_back(' ');
                    text.insert(text.end(), value.begin(), value.end());
                }
                for (unsigned int& cp : text) if (cp < 0x20) cp = ' ';
                while (!text.empty() && text.back() == ' ') text.pop_back();
            }
            if (text.empty()) continue;
            size_t spaces = first ? 0 : (item.wide_gap ? 2 : 1);
            const double at = std::round((item.left - page_left) / layout.cell);
            if (!item.same_phrase && at <= static_cast<double>(kLayoutMaxColumns) && at > static_cast<double>(column + spaces)) {
                spaces = static_cast<size_t>(at) - column;
            }
            out.append(spaces, ' ');
            for (unsigned int cp : text) AppendUtf8(&out, cp);
            column += spaces + text.size();
            first = false;
        }
        out += "\n";
    }
    if (!layout.rotated.empty() && !out.empty()) out += "\n";
    for (const auto& line : layout.rotated) {
        for (unsigned int cp : JoinSurrogates(line)) AppendUtf8(&out, cp);
        out += "\n";
    }
    return out;
}

// The whole range into `out`. Returns the number of pages with text, or a negative megapdf_status.
int WriteLayout(megapdf_document* document, int first_page, int page_count, const megapdf_write_options& opt,
                const megapdf_recognised* recognised, std::vector<int>* pages_to_read, std::string* out,
                const megapdf_cancel* cancel) {
    std::lock_guard<std::recursive_mutex> guard(megapdf_internal::Lock());
    const int total = megapdf_page_count(document);
    if (first_page < 0 || first_page >= total || page_count > total - first_page) return MEGAPDF_ERR_ARGUMENT;
    int pages_with_text = 0;
    for (int page_index = first_page; page_index < first_page + page_count; page_index++) {
        if (IsCancelled(cancel)) return MEGAPDF_ERR_CANCELLED;
        megapdf_page* page = megapdf_load_page(document, page_index);
        if (page == nullptr) return MEGAPDF_ERR_ARGUMENT;
        megapdf_internal::RowLayout layout;
        try {
            megapdf_internal::BuildRowLayout(page, opt.fields != MEGAPDF_WRITE_FIELDS_NONE,
                                             opt.fields == MEGAPDF_WRITE_FIELDS_ALL, &layout);
        } catch (const std::bad_alloc&) {
            megapdf_close_page(page);
            return MEGAPDF_ERR_MEMORY;
        }
        megapdf_close_page(page);

        if (page_index > first_page) AppendPageSeparatorText(out, opt.page_break, page_index + 1);
        if (layout.has_text) {
            bool has_field = false;
            for (const auto& row : layout.rows) for (const auto& item : row.items) has_field = has_field || item.is_field;
            *out += LayoutPage(layout, has_field ? LoadFieldInfos(document, page_index) : std::vector<FieldInfo>());
            pages_with_text++;
            continue;
        }
        const std::vector<megapdf_recognised::Line>* read = RecognisedLines(recognised, page_index);
        if (layout.image.count >= 1 && read != nullptr) {
            *out += RecognisedPage(page_index, *read, /*is_markdown=*/false, /*keep_lines=*/true);
        } else {
            megapdf_block b{};
            b.page = page_index;
            b.bounds = megapdf_rect{0, 0, layout.width, layout.height};
            *out += PageImageNote(b, layout.image);
            if (layout.image.count >= 1) pages_to_read->push_back(page_index);
        }
        *out += "\n";
    }
    return pages_with_text;
}

}  // namespace

extern "C" {

MEGAPDF_API megapdf_recognised* megapdf_recognised_new(void) {
    return new (std::nothrow) megapdf_recognised();
}

MEGAPDF_API int megapdf_recognised_add_line(megapdf_recognised* recognised, int page_index,
                                            const unsigned short* text, size_t length, double left, double bottom,
                                            double right, double top) {
    if (recognised == nullptr || page_index < 0 || (text == nullptr && length > 0)) return MEGAPDF_ERR_ARGUMENT;
    try {
        std::string utf8 = TrimRecognised(Utf16ToUtf8(U16(text, text + length)));
        if (utf8.empty()) return MEGAPDF_OK;
        megapdf_recognised::Line line;
        line.utf8 = std::move(utf8);
        line.left = left;
        line.bottom = bottom;
        line.right = right;
        line.top = top;
        recognised->pages[page_index].push_back(std::move(line));
    } catch (const std::bad_alloc&) {
        return MEGAPDF_ERR_MEMORY;
    }
    return MEGAPDF_OK;
}

MEGAPDF_API void megapdf_recognised_free(megapdf_recognised* recognised) {
    delete recognised;
}

MEGAPDF_API int megapdf_write_text(megapdf_document* document, int first_page, int page_count, int format,
                                   const megapdf_write_options* options, megapdf_write_fn write, void* context,
                                   const megapdf_cancel* cancel) {
    return megapdf_write_text_recognised(document, first_page, page_count, format, options, nullptr, nullptr, 0,
                                         nullptr, write, context, cancel);
}

MEGAPDF_API int megapdf_write_text_recognised(megapdf_document* document, int first_page, int page_count,
                                              int format, const megapdf_write_options* options,
                                              const megapdf_recognised* recognised, int* out_pages_to_read,
                                              size_t capacity, size_t* out_pages_to_read_count,
                                              megapdf_write_fn write, void* context, const megapdf_cancel* cancel) {
    if (out_pages_to_read_count != nullptr) *out_pages_to_read_count = 0;
    std::vector<int> pages_to_read;
    if (document == nullptr || write == nullptr || page_count <= 0 ||
        (format != MEGAPDF_WRITE_TEXT && format != MEGAPDF_WRITE_MARKDOWN && format != MEGAPDF_WRITE_LAYOUT)) {
        return MEGAPDF_ERR_ARGUMENT;
    }
    const bool is_markdown = format == MEGAPDF_WRITE_MARKDOWN;
    megapdf_write_options opt{};
    if (options != nullptr) opt = *options;
    if (opt.page_break < MEGAPDF_PAGE_BREAK_FORM_FEED || opt.page_break > MEGAPDF_PAGE_BREAK_NONE ||
        opt.fields < MEGAPDF_WRITE_FIELDS_FILLED || opt.fields > MEGAPDF_WRITE_FIELDS_NONE) {
        return MEGAPDF_ERR_ARGUMENT;
    }
    const bool keep_lines = opt.keep_lines != 0;

    // One way out for every format: what was not read, then the text in one write.
    auto deliver = [&](const std::string& text, int result) -> int {
        if (out_pages_to_read_count != nullptr) *out_pages_to_read_count = pages_to_read.size();
        if (out_pages_to_read != nullptr) {
            for (size_t i = 0; i < pages_to_read.size() && i < capacity; i++) out_pages_to_read[i] = pages_to_read[i];
        }
        if (!text.empty() && !write(context, text.data(), text.size())) {
            SetLastError(0, "the write callback aborted the extraction");
            return MEGAPDF_ERR_PDFIUM;
        }
        return result;
    };

    if (format == MEGAPDF_WRITE_LAYOUT) {
        std::string text;
        const int result = WriteLayout(document, first_page, page_count, opt, recognised, &pages_to_read, &text, cancel);
        return result < 0 ? result : deliver(text, result);
    }

    unsigned int structure_flags = MEGAPDF_STRUCTURE_DEFAULT;
    if (opt.heuristic_only) structure_flags |= MEGAPDF_STRUCTURE_HEURISTIC_ONLY;
    if (opt.keep_furniture) structure_flags |= MEGAPDF_STRUCTURE_KEEP_FURNITURE;
    if (opt.fields == MEGAPDF_WRITE_FIELDS_ALL) structure_flags |= MEGAPDF_STRUCTURE_ALL_FIELDS;

    megapdf_structure* s = megapdf_structure_load(document, first_page, page_count, structure_flags, cancel);
    if (s == nullptr) {
        return IsCancelled(cancel) ? MEGAPDF_ERR_CANCELLED : MEGAPDF_ERR_ARGUMENT;
    }

    // Block indices bucketed by page, relative to first_page; blocks come back from contract 9
    // already in reading order, page by page, so this only needs one pass.
    const size_t n_blocks = megapdf_block_count(s);
    std::vector<std::vector<size_t>> by_page(static_cast<size_t>(page_count));
    for (size_t i = 0; i < n_blocks; i++) {
        megapdf_block b{};
        if (megapdf_block_get(s, i, &b) != MEGAPDF_OK) continue;
        const int rel = b.page - first_page;
        if (rel < 0 || rel >= page_count) continue;
        by_page[static_cast<size_t>(rel)].push_back(i);
    }

    std::string out;
    bool wrote_any = false;         // whether a block has already been flushed into `out`
    bool pending_open = false;      // a rendered block is buffered, waiting to see if it continues
    bool pending_is_paragraph = false;
    std::string pending_text;

    // #841, #904: the Markdown list items a deeper one can be nested in. An item is indented to
    // where its parent's text starts, and to nothing without a parent: four spaces under no list
    // are a code block, whatever level the page's own layout gives the item.
    struct OpenItem {
        int level;
        size_t text_column;
    };
    std::vector<OpenItem> open_items;

    auto flush_pending = [&]() {
        if (!pending_open) return;
        if (wrote_any) out += "\n";   // a blank line between blocks
        out += pending_text;
        out += "\n";
        wrote_any = true;
        pending_open = false;
        pending_is_paragraph = false;
        pending_text.clear();
    };

    int pages_with_text = 0;
    bool cancelled = false;
    for (int rel = 0; rel < page_count; rel++) {
        if (IsCancelled(cancel)) { cancelled = true; break; }
        const int page_index = first_page + rel;

        // #837: a sentence that runs over the page end is one paragraph, unless something is
        // printed between the pages. Markdown prints nothing there but a page marker.
        const bool prints_separator = is_markdown ? opt.page_break == MEGAPDF_PAGE_BREAK_MARKER
                                                  : opt.page_break != MEGAPDF_PAGE_BREAK_NONE;
        bool joins_last_page = false;
        if (rel > 0 && !prints_separator && pending_open && pending_is_paragraph &&
            !by_page[static_cast<size_t>(rel)].empty()) {
            megapdf_block next{};
            joins_last_page = megapdf_block_get(s, by_page[static_cast<size_t>(rel)].front(), &next) == MEGAPDF_OK &&
                              next.kind == MEGAPDF_BLOCK_PARAGRAPH && next.continues != 0;
        }
        if (rel > 0 && !joins_last_page) {
            flush_pending();
            if (opt.page_break == MEGAPDF_PAGE_BREAK_MARKER) open_items.clear();   // the marker ends the list
            if (is_markdown) AppendPageSeparatorMarkdown(&out, opt.page_break, page_index + 1);
            else AppendPageSeparatorText(&out, opt.page_break, page_index + 1);
            wrote_any = false;   // the separator already provides the gap before the next block
        }

        bool page_has_text = false;
        std::vector<FieldInfo> field_infos;
        bool field_infos_loaded = false;

        const std::vector<size_t>& page_blocks = by_page[static_cast<size_t>(rel)];
        for (size_t pi = 0; pi < page_blocks.size(); pi++) {
            const size_t bi = page_blocks[pi];
            megapdf_block b{};
            if (megapdf_block_get(s, bi, &b) != MEGAPDF_OK) continue;
            if (b.kind != MEGAPDF_BLOCK_PAGE_IMAGE) page_has_text = true;
            if (b.kind == MEGAPDF_BLOCK_FIELD && opt.fields == MEGAPDF_WRITE_FIELDS_NONE) continue;

            std::string line;
            bool skip = false;
            if (b.kind == MEGAPDF_BLOCK_TABLE_ROW) {
                // #358: the whole table at once -- this row and every following TABLE_ROW
                // block that continues it (contract 9 marks a table's second and later rows
                // `continues`), rendered by RenderTable in either format.
                std::vector<size_t> rows{bi};
                while (pi + 1 < page_blocks.size()) {
                    megapdf_block next{};
                    if (megapdf_block_get(s, page_blocks[pi + 1], &next) != MEGAPDF_OK) break;
                    if (next.kind != MEGAPDF_BLOCK_TABLE_ROW || next.continues == 0) break;
                    rows.push_back(page_blocks[pi + 1]);
                    pi++;
                }
                line = RenderTable(s, rows, is_markdown);
            } else if (is_markdown) {
                switch (b.kind) {
                    case MEGAPDF_BLOCK_HEADING: {
                        const int level = (std::min)(6, (std::max)(1, b.level));
                        line = std::string(static_cast<size_t>(level), '#') + " " +
                               EscapePlainMd(Utf16ToUtf8(BlockString(s, bi, MEGAPDF_BLOCK_TEXT)));
                        break;
                    }
                    case MEGAPDF_BLOCK_PARAGRAPH:
                    case MEGAPDF_BLOCK_FURNITURE:
                        line = RenderBlockMarkdown(s, bi, keep_lines, /*protect_first_line=*/true);
                        break;
                    case MEGAPDF_BLOCK_LIST_ITEM: {
                        const U16 marker16 = BlockString(s, bi, MEGAPDF_BLOCK_MARKER);
                        const std::string text = RenderBlockMarkdown(s, bi, keep_lines, /*protect_first_line=*/false);
                        long number = 0;
                        const MarkerKind kind = ClassifyMarker(DecodeUtf16(marker16), &number);
                        if (kind == MarkerKind::Alpha) {
                            // #841: Markdown has no lettered lists, so the item is a paragraph that
                            // starts with its own marker. A "1." in front would be a second number,
                            // and one the document does not have.
                            open_items.clear();
                            line = EscapePlainMd(Utf16ToUtf8(marker16)) + (text.empty() ? "" : " ") + text;
                            break;
                        }
                        const std::string md_marker =
                            kind == MarkerKind::Numeric ? std::to_string(number) + "." : std::string("-");
                        while (!open_items.empty() && open_items.back().level >= b.level) open_items.pop_back();
                        const size_t column = open_items.empty() ? 0 : open_items.back().text_column;
                        open_items.push_back(OpenItem{b.level, column + md_marker.size() + 1});
                        line = std::string(column, ' ') + md_marker + (text.empty() ? "" : " ") + text;
                        break;
                    }
                    case MEGAPDF_BLOCK_FIELD: {
                        if (!field_infos_loaded) {
                            field_infos_loaded = true;
                            field_infos = LoadFieldInfos(document, page_index);
                        }
                        const FieldInfo* fi = FindField(field_infos, b.bounds);
                        const std::string name = EscapePlainMd(Utf16ToUtf8(BlockString(s, bi, MEGAPDF_BLOCK_MARKER)));
                        const std::string value = EscapePlainMd(Utf16ToUtf8(BlockString(s, bi, MEGAPDF_BLOCK_TEXT)));
                        const bool checkish =
                            fi != nullptr && (fi->kind == MEGAPDF_FIELD_CHECKBOX || fi->kind == MEGAPDF_FIELD_RADIO);
                        line = checkish ? (std::string("- [") + (fi->is_checked ? "x" : " ") + "] " + name)
                                        : ("**" + name + ":** " + value);
                        break;
                    }
                    case MEGAPDF_BLOCK_FIGURE: {
                        // Alt text comes from a tagged page's /Figure (#358) and is the best
                        // thing to say when it exists. #671: a figure without it is no longer
                        // dropped -- it becomes a note about the picture itself.
                        const std::string alt = AltTextLine(BlockString(s, bi, MEGAPDF_BLOCK_ALT));
                        if (!alt.empty()) {
                            line = "*[Figure: " + EscapePlainMd(alt) + "]*";
                            break;
                        }
                        const megapdf_block_image_info image = BlockImage(s, bi);
                        if (image.count == 0) { skip = true; break; }
                        line = "*" + ImageNote(b, image) + "*";
                        break;
                    }
                    case MEGAPDF_BLOCK_PAGE_IMAGE: {
                        // #683: a scanned page (at least one image) the caller read is written as
                        // a recognition note and the text; one it did not is reported back.
                        const megapdf_block_image_info image = BlockImage(s, bi);
                        const std::vector<megapdf_recognised::Line>* read = RecognisedLines(recognised, b.page);
                        if (image.count >= 1 && read != nullptr) {
                            line = RecognisedPage(b.page, *read, /*is_markdown=*/true, keep_lines);
                        } else {
                            line = "*" + PageImageNote(b, image) + "*";
                            if (image.count >= 1) pages_to_read.push_back(b.page);
                        }
                        break;
                    }
                    default:
                        skip = true;
                        break;
                }
            } else {
                switch (b.kind) {
                    case MEGAPDF_BLOCK_HEADING:
                    case MEGAPDF_BLOCK_PARAGRAPH:
                    case MEGAPDF_BLOCK_FURNITURE:
                        line = RenderBlockText(s, bi, keep_lines);
                        break;
                    case MEGAPDF_BLOCK_LIST_ITEM: {
                        const std::string indent(static_cast<size_t>((std::max)(0, b.level - 1)) * 2, ' ');
                        const std::string marker = Utf16ToUtf8(BlockString(s, bi, MEGAPDF_BLOCK_MARKER));
                        const std::string text = RenderBlockText(s, bi, keep_lines);
                        line = indent + marker + ((marker.empty() || text.empty()) ? "" : " ") + text;
                        break;
                    }
                    case MEGAPDF_BLOCK_FIELD: {
                        if (!field_infos_loaded) {
                            field_infos_loaded = true;
                            field_infos = LoadFieldInfos(document, page_index);
                        }
                        const FieldInfo* fi = FindField(field_infos, b.bounds);
                        const std::string name = Utf16ToUtf8(BlockString(s, bi, MEGAPDF_BLOCK_MARKER));
                        const std::string value = Utf16ToUtf8(BlockString(s, bi, MEGAPDF_BLOCK_TEXT));
                        const bool checkish =
                            fi != nullptr && (fi->kind == MEGAPDF_FIELD_CHECKBOX || fi->kind == MEGAPDF_FIELD_RADIO);
                        line = checkish ? (std::string(fi->is_checked ? "[x] " : "[ ] ") + name) : (name + ": " + value);
                        break;
                    }
                    case MEGAPDF_BLOCK_FIGURE: {
                        // Alt text comes from a tagged page's /Figure (#358). "[Figure: alt]",
                        // the same bracketed shape as the PAGE_IMAGE and #671 [Image: ...] notes,
                        // so a reader (or tools/structure-check's fidelity measure) can tell a
                        // description of a picture from text that was on the page.
                        const std::string alt = AltTextLine(BlockString(s, bi, MEGAPDF_BLOCK_ALT));
                        if (!alt.empty()) {
                            line = "[Figure: " + alt + "]";
                            break;
                        }
                        const megapdf_block_image_info image = BlockImage(s, bi);
                        if (image.count == 0) { skip = true; break; }
                        line = ImageNote(b, image);
                        break;
                    }
                    case MEGAPDF_BLOCK_PAGE_IMAGE: {
                        const megapdf_block_image_info image = BlockImage(s, bi);
                        const std::vector<megapdf_recognised::Line>* read = RecognisedLines(recognised, b.page);
                        if (image.count >= 1 && read != nullptr) {
                            line = RecognisedPage(b.page, *read, /*is_markdown=*/false, keep_lines);
                        } else {
                            line = PageImageNote(b, image);
                            if (image.count >= 1) pages_to_read.push_back(b.page);
                        }
                        break;
                    }
                    default:
                        skip = true;
                        break;
                }
            }
            if (skip) continue;
            if (b.kind != MEGAPDF_BLOCK_LIST_ITEM) open_items.clear();

            const bool continuing_paragraph =
                b.kind == MEGAPDF_BLOCK_PARAGRAPH && b.continues != 0 && pending_open && pending_is_paragraph;
            if (continuing_paragraph) {
                pending_text += " ";
                pending_text += line;
            } else {
                flush_pending();
                pending_text = line;
                pending_open = true;
                pending_is_paragraph = b.kind == MEGAPDF_BLOCK_PARAGRAPH;
            }
        }
        if (page_has_text) pages_with_text++;
    }
    flush_pending();
    megapdf_structure_free(s);

    if (cancelled) return MEGAPDF_ERR_CANCELLED;
    return deliver(out, pages_with_text);
}

}  // extern "C"
