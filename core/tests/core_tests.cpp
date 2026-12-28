// Tests for the shared engine core, run where the code lives (#104, ADR-003).
//
// The per-platform suites remain the parity gate; this target exists so a
// divergence in `core/` fails on the same commit, on every CI OS, with an
// AddressSanitizer build on Linux, instead of three jobs later. Deliberately
// framework-free: a test is a function, a failure is a line on stderr and a
// non-zero exit.
//
// Usage: megapdf_core_tests <fixtures-dir> <schematic.pdf> <text_runs.txt>
//   fixtures-dir   output of tools/gen_test_fixtures.py
//   schematic.pdf  tests/MegaPDF.Core.Tests/Fixtures/microbit-v2-schematic.pdf (#98)
//   text_runs.txt  core/tests/expected/text_runs.txt — the desktop engine's text
//                  runs and lines for every fixture, captured before #106 moved
//                  that contract into the core (`MegaPDF.Stress dump-text`)

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <future>
#include <mutex>
#include <thread>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>
#include <cstdint>
#include <filesystem>
#include <tuple>

#if defined(_WIN32)
#include <process.h>
#ifndef NOMINMAX
#define NOMINMAX   // the tests call std::min and std::max
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN   // no <rpcndr.h>, whose `small` macro breaks a variable name here
#endif
#include <windows.h>   // ReplaceFileW (#147)
#else
#include <fcntl.h>
#include <unistd.h>
#include <sys/wait.h>   // WIFEXITED/WEXITSTATUS, for the megapdf-cli subprocess tests (#355)
#endif

#include "megapdf_core.h"
#include "megapdf_core_testing.h"
#include "megapdf_font_names.h"
#include "megapdf_letters.h"
// PDFium itself, as the oracle for what the core reads (#149). On Windows its headers include
// <windows.h>: keep out the min/max macros and the RPC headers' `small`.
#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#endif
#include "fpdf_edit.h"
#include "fpdf_save.h"   // FPDF_INCREMENTAL: the one save shape the core does not expose (#267)
#include "fpdf_signature.h"   // FPDF_GetSignatureCount as the oracle for #576's false positive
#include "fpdf_text.h"
#include "fpdfview.h"
// The #173 leak hunt, shared with tools/leakcheck so the suite and the corpus battery
// can never disagree about what counts as a leak.
#include "leakcheck.h"

// How many MegaPDF patches the linked PDFium carries (core/CMakeLists.txt reads VERSION).
#ifndef MEGAPDF_PDFIUM_PATCHES
#define MEGAPDF_PDFIUM_PATCHES 0
#endif

namespace {

int failures = 0;

void check(bool ok, const char* what, const std::string& detail = "") {
    if (ok) return;
    failures++;
    std::fprintf(stderr, "FAIL: %s%s%s\n", what, detail.empty() ? "" : " — ", detail.c_str());
}

void check(bool ok, const std::string& what, const std::string& detail = "") {
    check(ok, what.c_str(), detail);
}

// Not "near": that is a legacy macro in <windef.h>, which pdfium's headers pull in on Windows.
bool close_to(double a, double b, double tol = 0.5) { return std::fabs(a - b) <= tol; }

std::vector<unsigned char> read_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return std::vector<unsigned char>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// The core owns documents (#105): the test hands over bytes like a binding would.
struct Doc {
    megapdf_document* doc = nullptr;
    explicit Doc(const std::string& path, const char* password = nullptr) {
        auto bytes = read_file(path);
        doc = megapdf_open(bytes.data(), bytes.size(), password);
        // `bytes` dies here — the core must have copied them.
    }
    ~Doc() { megapdf_close(doc); }
};

struct Page {
    megapdf_page* page = nullptr;
    Page(megapdf_document* d, int i) { page = d ? megapdf_load_page(d, i) : nullptr; }
    ~Page() { megapdf_close_page(page); }
};

std::vector<megapdf_rect> squares(const megapdf_page* page) {
    const size_t n = megapdf_detect_checkbox_squares(page, nullptr, 0);
    std::vector<megapdf_rect> out(n);
    if (n > 0) megapdf_detect_checkbox_squares(page, out.data(), n);
    return out;
}

std::vector<unsigned short> utf16(const char* ascii) {
    std::vector<unsigned short> out;
    for (const char* c = ascii; *c; c++) out.push_back(static_cast<unsigned short>(static_cast<unsigned char>(*c)));
    out.push_back(0);
    return out;
}

struct Match {
    std::vector<megapdf_rect> rects;
};

// Decodes the packed stream the way each binding does.
std::vector<Match> search(const megapdf_page* page, const char* term) {
    auto t = utf16(term);
    const size_t n = megapdf_search_page(page, t.data(), nullptr, 0);
    std::vector<double> packed(n);
    if (n > 0) {
        const size_t again = megapdf_search_page(page, t.data(), packed.data(), n);
        check(again == n, "search fill returns the same total as the count pass",
              std::to_string(again) + " vs " + std::to_string(n));
    }
    std::vector<Match> matches;
    size_t i = 0;
    while (i < packed.size()) {
        const size_t rc = static_cast<size_t>(packed[i++]);
        Match m;
        for (size_t r = 0; r < rc && i + 4 <= packed.size(); r++, i += 4) {
            m.rects.push_back(megapdf_rect{packed[i], packed[i + 1], packed[i + 2], packed[i + 3]});
        }
        matches.push_back(m);
    }
    return matches;
}

// --------------------------------------------------------------------------

void test_null_handles() {
    check(megapdf_open(nullptr, 0, nullptr) == nullptr, "open of nothing returns NULL");
    check(megapdf_last_error_message() != nullptr, "error message is never NULL");
    check(megapdf_page_count(nullptr) == 0, "null document has 0 pages");
    check(megapdf_load_page(nullptr, 0) == nullptr, "null document loads no page");
    check(megapdf_page_width(nullptr) == 0.0 && megapdf_page_height(nullptr) == 0.0, "null page has no size");
    check(megapdf_detect_checkbox_squares(nullptr, nullptr, 0) == 0, "null page yields 0 candidates");
    double x = 1, y = 1;
    megapdf_page_crop_origin(nullptr, &x, &y);
    check(x == 0 && y == 0, "null page yields crop origin (0,0)");
    auto t = utf16("x");
    check(megapdf_search_page(nullptr, t.data(), nullptr, 0) == 0, "null page yields no matches");
    megapdf_close(nullptr);
    megapdf_close_page(nullptr);
}

void test_open_failures(const std::string& fixtures) {
    const unsigned char junk[] = "this is not a pdf at all";
    check(megapdf_open(junk, sizeof(junk), nullptr) == nullptr, "junk bytes do not open");
    check(megapdf_last_error() == 3 /* FPDF_ERR_FORMAT */, "junk reports FPDF_ERR_FORMAT", std::to_string(megapdf_last_error()));
    check(std::string(megapdf_last_error_message()).find("valid PDF") != std::string::npos, "junk has a message",
          megapdf_last_error_message());

    // #665: a PDF that stops early is a different answer from rubbish. Three shapes, because
    // the one that matters most to a caller is the one it can act on -- the declared length.
    {
        // A linearized file's own /L says it should be far longer than it is, which is the
        // reported case (two manuals cut off at exactly 1 MiB, /L declaring 2.4 and 6.9 MB).
        std::string lin = "%PDF-1.7\n1 0 obj\n<< /Linearized 1 /L 2424405 /H [ 1000 200 ] /O 5 "
                          "/E 90000 /N 20 /T 2400000 >>\nendobj\n";
        lin += std::string(600, 'x');   // a body that simply stops
        check(megapdf_open(lin.data(), lin.size(), nullptr) == nullptr, "a truncated linearized PDF does not open");
        check(megapdf_last_error() == MEGAPDF_OPEN_ERR_INCOMPLETE,
              "#665: a truncated linearized PDF reports MEGAPDF_OPEN_ERR_INCOMPLETE, not FPDF_ERR_FORMAT",
              std::to_string(megapdf_last_error()));
        const std::string msg = megapdf_last_error_message();
        check(msg.find("incomplete") != std::string::npos && msg.find("2.4 MB") != std::string::npos,
              "#665: the message names what is present and what the PDF's own index declares", msg);

        // The shape the reporter corrected us on (SlyWombat/CaseMaker#233): both truncated
        // manuals DO contain a %%EOF -- the linearization one, at byte 700 and 664 -- and it
        // is the TRAILING %%EOF that is missing. A "contains no %%EOF" test would call these
        // two complete. Only the last 4 KiB is searched, and the /L test fires before it
        // either way, but the early marker has to be in a test or that stays an accident.
        std::string early = "%PDF-1.7\n1 0 obj\n<< /Linearized 1 /L 2424405 /O 5 /E 90000 /N 20 /T 2400000 >>\nendobj\n";
        early += std::string(560, 'z');
        early += "\n%%EOF\n";                 // the first-page cross-reference's own marker
        early += std::string(4600, 'w');      // ...and then the file simply stops, 4.6 KiB later
        check(early.find("%%EOF") < 700, "#665 fixture: the early %%EOF really is near the start",
              std::to_string(early.find("%%EOF")));
        check(megapdf_open(early.data(), early.size(), nullptr) == nullptr,
              "a truncated PDF with only its linearization %%EOF does not open");
        check(megapdf_last_error() == MEGAPDF_OPEN_ERR_INCOMPLETE,
              "#665: an early %%EOF does not make a truncated file look complete",
              std::to_string(megapdf_last_error()));

        // No linearization dictionary, so the evidence is the missing %%EOF alone.
        std::string noeof = "%PDF-1.7\n1 0 obj\n<< /Type /Catalog >>\nendobj\n";
        noeof += std::string(600, 'y');
        check(megapdf_open(noeof.data(), noeof.size(), nullptr) == nullptr, "a PDF with no %%EOF does not open");
        check(megapdf_last_error() == MEGAPDF_OPEN_ERR_INCOMPLETE,
              "#665: a header with no end-of-file marker reports MEGAPDF_OPEN_ERR_INCOMPLETE",
              std::to_string(megapdf_last_error()));

        // The regression half: bytes that are not a PDF at all must still say so. Without
        // this, #665's fix would relabel every unreadable file as an interrupted download.
        const unsigned char rubbish[] = "\x7f\x45\x4c\x46 this is an ELF binary, not a PDF, and has no %%EOF";
        check(megapdf_open(rubbish, sizeof(rubbish), nullptr) == nullptr, "non-PDF bytes do not open");
        check(megapdf_last_error() == 3 /* FPDF_ERR_FORMAT */,
              "#665: bytes with no %PDF- header are still 'not a valid PDF', not 'incomplete'",
              std::to_string(megapdf_last_error()));
    }

    Doc d(fixtures + "/fixture.pdf");
    check(d.doc != nullptr, "fixture.pdf opens");
    check(megapdf_last_error() == 0, "a successful open clears the last error");
    if (d.doc) {
        check(megapdf_load_page(d.doc, 99) == nullptr, "out-of-range page index returns NULL");
        check(megapdf_load_page(d.doc, -1) == nullptr, "negative page index returns NULL");
    }
}

void test_document_and_geometry(const std::string& fixtures) {
    Doc d(fixtures + "/fixture.pdf");
    check(d.doc != nullptr, "fixture.pdf opens from bytes");
    if (!d.doc) return;
    check(megapdf_page_count(d.doc) == 2, "fixture.pdf has 2 pages", std::to_string(megapdf_page_count(d.doc)));


    Page p(d.doc, 0);
    check(p.page != nullptr, "page 1 loads");
    if (!p.page) return;
    check(close_to(megapdf_page_width(p.page), 612) && close_to(megapdf_page_height(p.page), 792),
          "fixture.pdf page is Letter", std::to_string(megapdf_page_width(p.page)) + "x" + std::to_string(megapdf_page_height(p.page)));

    // The #30 root cause: content is reported in MediaBox space while the CropBox is
    // what renders. cropped.pdf has CropBox [0 100 612 700]; the core must report the
    // origin it subtracts, and the CropBox size, not the MediaBox size.
    Doc c(fixtures + "/cropped.pdf");
    check(c.doc != nullptr, "cropped.pdf opens");
    if (!c.doc) return;
    Page cp(c.doc, 0);
    if (!cp.page) { check(false, "cropped.pdf page loads"); return; }
    double x = -1, y = -1;
    megapdf_page_crop_origin(cp.page, &x, &y);
    check(close_to(x, 0) && close_to(y, 100), "cropped.pdf crop origin is (0,100)", std::to_string(x) + "," + std::to_string(y));
    check(close_to(megapdf_page_width(cp.page), 612) && close_to(megapdf_page_height(cp.page), 600),
          "cropped.pdf size is the CropBox (612x600)", std::to_string(megapdf_page_height(cp.page)));

    x = y = -1;
    megapdf_page_crop_origin(p.page, &x, &y);
    check(close_to(x, 0) && close_to(y, 0), "fixture.pdf crop origin is (0,0)");
}

// #456/#457: a dynamic-XFA document reports MEGAPDF_DOC_DYNAMIC_XFA; a hybrid-XFA one (static
// content is the real, complete form; the XFA entry is a foreground layer, as on CRA's and
// Service Canada's fillable forms) and an ordinary AcroForm document must not. Fixtures:
// tools/gen_xfa_fixtures.py (dynamic-xfa.pdf, hybrid-xfa.pdf); forms.pdf is
// tools/gen_test_fixtures.py's plain AcroForm checkbox fixture, with no /XFA at all.
void test_dynamic_xfa(const std::string& fixtures) {
    check(megapdf_document_flags(nullptr) == 0, "document_flags: a null document is 0, not a crash");

    Doc dynamic(fixtures + "/dynamic-xfa.pdf");
    check(dynamic.doc != nullptr, "dynamic-xfa.pdf opens");
    if (dynamic.doc) {
        check(megapdf_page_count(dynamic.doc) == 1, "dynamic-xfa.pdf still reports a plausible page count",
              std::to_string(megapdf_page_count(dynamic.doc)));
        const unsigned int flags = megapdf_document_flags(dynamic.doc);
        check((flags & MEGAPDF_DOC_DYNAMIC_XFA) != 0, "dynamic-xfa.pdf sets MEGAPDF_DOC_DYNAMIC_XFA",
              std::to_string(flags));
        // Everything that does not depend on filling still works: the page opens, has size,
        // and its (placeholder) text is still there to view/search/extract -- only the "this
        // is the real form" expectation is false, which is exactly what the flag is for.
        Page p(dynamic.doc, 0);
        check(p.page != nullptr, "dynamic-xfa.pdf's page still loads");
        if (p.page) {
            check(megapdf_page_width(p.page) > 0 && megapdf_page_height(p.page) > 0,
                  "dynamic-xfa.pdf's page still has a size");
        }
    }

    Doc hybrid(fixtures + "/hybrid-xfa.pdf");
    check(hybrid.doc != nullptr, "hybrid-xfa.pdf opens");
    if (hybrid.doc) {
        const unsigned int flags = megapdf_document_flags(hybrid.doc);
        check((flags & MEGAPDF_DOC_DYNAMIC_XFA) == 0,
              "hybrid-xfa.pdf (real content, /XFA present) does NOT set MEGAPDF_DOC_DYNAMIC_XFA",
              std::to_string(flags));
    }

    Doc acroform(fixtures + "/forms.pdf");
    check(acroform.doc != nullptr, "forms.pdf opens");
    if (acroform.doc) {
        const unsigned int flags = megapdf_document_flags(acroform.doc);
        check(flags == 0, "forms.pdf (ordinary AcroForm, no /XFA) does not set MEGAPDF_DOC_DYNAMIC_XFA",
              std::to_string(flags));
    }

    // fixture.pdf has no form at all: FORMTYPE_NONE, same as an ordinary AcroForm for this test.
    Doc plain(fixtures + "/fixture.pdf");
    check(plain.doc != nullptr, "fixture.pdf opens");
    if (plain.doc) {
        check(megapdf_document_flags(plain.doc) == 0, "fixture.pdf (no form) does not set MEGAPDF_DOC_DYNAMIC_XFA");
    }
}

// #476/#481: MEGAPDF_DOC_SIGNED fires on a document that carries a /Sig, and NOT on an
// unsigned one; MEGAPDF_DOC_SIGNED_CERTIFICATION additionally fires only when that
// signature is a certification (/DocMDP) signature. Fixtures: tools/gen_signature_fixtures.py
// (signed-approval.pdf, signed-certified.pdf); fixture.pdf and forms.pdf (both unsigned,
// tools/gen_test_fixtures.py) stand in for "no signature at all" and "an ordinary AcroForm
// with no signature", the same pair test_dynamic_xfa already opens.
void test_signature_detection(const std::string& fixtures) {
    Doc approval(fixtures + "/signed-approval.pdf");
    check(approval.doc != nullptr, "signed-approval.pdf opens");
    if (approval.doc) {
        const unsigned int flags = megapdf_document_flags(approval.doc);
        check((flags & MEGAPDF_DOC_SIGNED) != 0, "signed-approval.pdf sets MEGAPDF_DOC_SIGNED",
              std::to_string(flags));
        check((flags & MEGAPDF_DOC_SIGNED_CERTIFICATION) == 0,
              "signed-approval.pdf (no /DocMDP) does NOT set MEGAPDF_DOC_SIGNED_CERTIFICATION",
              std::to_string(flags));
    }

    Doc certified(fixtures + "/signed-certified.pdf");
    check(certified.doc != nullptr, "signed-certified.pdf opens");
    if (certified.doc) {
        const unsigned int flags = megapdf_document_flags(certified.doc);
        check((flags & MEGAPDF_DOC_SIGNED) != 0, "signed-certified.pdf sets MEGAPDF_DOC_SIGNED",
              std::to_string(flags));
        check((flags & MEGAPDF_DOC_SIGNED_CERTIFICATION) != 0,
              "signed-certified.pdf (/DocMDP permission 1) sets MEGAPDF_DOC_SIGNED_CERTIFICATION",
              std::to_string(flags));
    }

    Doc plain(fixtures + "/fixture.pdf");
    check(plain.doc != nullptr, "fixture.pdf opens");
    if (plain.doc) {
        const unsigned int flags = megapdf_document_flags(plain.doc);
        check((flags & (MEGAPDF_DOC_SIGNED | MEGAPDF_DOC_SIGNED_CERTIFICATION)) == 0,
              "fixture.pdf (no signature) sets neither signature bit", std::to_string(flags));
    }

    Doc acroform(fixtures + "/forms.pdf");
    check(acroform.doc != nullptr, "forms.pdf opens");
    if (acroform.doc) {
        const unsigned int flags = megapdf_document_flags(acroform.doc);
        check((flags & (MEGAPDF_DOC_SIGNED | MEGAPDF_DOC_SIGNED_CERTIFICATION)) == 0,
              "forms.pdf (ordinary AcroForm, no signature) sets neither signature bit",
              std::to_string(flags));
    }

    // #476 §5b/#576: a signature *field* with no /V is not a signature, and the flag must
    // not fire on one -- otherwise the app asks whether to remove a signature the document
    // does not have. This is the one check in this function that was red before #576:
    // FPDF_GetSignatureCount() counts the empty field, so MEGAPDF_DOC_SIGNED was set.
    Doc unsigned_field(fixtures + "/signature-field-unsigned.pdf");
    check(unsigned_field.doc != nullptr, "signature-field-unsigned.pdf opens");
    if (unsigned_field.doc) {
        const unsigned int flags = megapdf_document_flags(unsigned_field.doc);
        check((flags & (MEGAPDF_DOC_SIGNED | MEGAPDF_DOC_SIGNED_CERTIFICATION)) == 0,
              "signature-field-unsigned.pdf (a /FT /Sig field with no /V) sets neither "
              "signature bit", std::to_string(flags));
        check(megapdf_signature_count(unsigned_field.doc) == 0,
              "signature-field-unsigned.pdf: megapdf_signature_count() is 0",
              std::to_string(megapdf_signature_count(unsigned_field.doc)));
        // And PDFium still counts it, which is what makes the fixture the right fixture: if
        // this ever stopped being true the fixture would be proving nothing. PDFium as the
        // oracle, opened independently of the core (#149).
        auto bytes = read_file(fixtures + "/signature-field-unsigned.pdf");
        FPDF_DOCUMENT raw = FPDF_LoadMemDocument(bytes.data(), static_cast<int>(bytes.size()), nullptr);
        check(raw != nullptr && FPDF_GetSignatureCount(raw) == 1,
              "signature-field-unsigned.pdf: PDFium itself still counts the empty field "
              "(so the fixture still exercises the false positive)",
              raw == nullptr ? "would not open" : std::to_string(FPDF_GetSignatureCount(raw)));
        FPDF_CloseDocument(raw);
    }
}

// Contract 6's write sink, defined with the save tests further down: a save is needed here
// too, and #576's tests read better beside the detection they extend than at the save tests.
int collect(void* ctx, const void* data, size_t size);

// #576: what the core can honestly say about a signature, and removing one on request.
//
// The naming half exists because a question about "the signature" has to name which
// signature or the person cannot tell what they are being asked to discard. What PDFium
// hands us is the signing time and the reason; the signer's name it does not (see the
// header). Measured against #476's 33 genuinely signed documents for #576: 33 of 33 carry
// both a /M and a /Reason, so this is the shape real documents have.
void test_signature_naming_and_removal(const std::string& fixtures) {
    // The /M of signed-reason.pdf is D:20260304152055-04'00' -- a real-world shape: a
    // signer's own local time with a stated offset, neither UTC nor the build machine's.
    Doc reason(fixtures + "/signed-reason.pdf");
    check(reason.doc != nullptr, "signed-reason.pdf opens");
    if (reason.doc) {
        check(megapdf_signature_count(reason.doc) == 1, "signed-reason.pdf: one signature",
              std::to_string(megapdf_signature_count(reason.doc)));
        megapdf_signature info{};
        check(megapdf_signature_info(reason.doc, 0, &info) == MEGAPDF_OK,
              "signed-reason.pdf: megapdf_signature_info() succeeds");
        check(info.year == 2026 && info.month == 3 && info.day == 4,
              "signed-reason.pdf: /M reads back as 4 March 2026",
              std::to_string(info.year) + "-" + std::to_string(info.month) + "-" + std::to_string(info.day));
        check(info.hour == 15 && info.minute == 20 && info.second == 55,
              "signed-reason.pdf: /M's time of day reads back as 15:20:55",
              std::to_string(info.hour) + ":" + std::to_string(info.minute) + ":" + std::to_string(info.second));
        // The signer's own stated offset, not a conversion: a signature says when its
        // signer thought they signed, and -04'00' is part of that statement.
        check(info.utc_offset_minutes == -240,
              "signed-reason.pdf: /M's UTC offset is -4 hours, unconverted",
              std::to_string(info.utc_offset_minutes));
        check(info.docmdp_permission == 0,
              "signed-reason.pdf: an approval signature, no /DocMDP permission",
              std::to_string(info.docmdp_permission));
        check(info.has_reason == 1, "signed-reason.pdf: has_reason is set");
        const size_t n = megapdf_signature_reason(reason.doc, 0, nullptr, 0);
        std::vector<unsigned short> text(n);
        check(megapdf_signature_reason(reason.doc, 0, text.data(), n) == n,
              "signed-reason.pdf: the reason fills the length it counted", std::to_string(n));
        std::string ascii;
        for (unsigned short u : text) ascii.push_back(u < 128 ? static_cast<char>(u) : '?');
        check(ascii.rfind("Example Corporation attests", 0) == 0,
              "signed-reason.pdf: the reason reads back as the signer wrote it", ascii.substr(0, 40));
        // Long reasons are the real case, not the exception: the shortest of the two that
        // #476's 33 documents carry is 86 characters and the other is 118. A dialog that
        // only ever saw a short one would not show what a person actually meets.
        check(n > 80, "signed-reason.pdf: the reason is as long as a real one",
              std::to_string(n));
    }

    // An approval signature with no /Reason: has_reason clear, and the counted length 0,
    // so an app can ask without a round trip that answers nothing.
    Doc approval(fixtures + "/signed-approval.pdf");
    if (approval.doc) {
        megapdf_signature info{};
        check(megapdf_signature_info(approval.doc, 0, &info) == MEGAPDF_OK,
              "signed-approval.pdf: megapdf_signature_info() succeeds");
        check(info.has_reason == 0, "signed-approval.pdf: no /Reason, has_reason clear");
        check(megapdf_signature_reason(approval.doc, 0, nullptr, 0) == 0,
              "signed-approval.pdf: the reason counts 0 code units");
        check(info.year == 2025 && info.month == 1 && info.day == 1,
              "signed-approval.pdf: /M reads back as 1 January 2025");
        check(info.utc_offset_minutes == 0, "signed-approval.pdf: +00'00' is a zero offset");
        check(megapdf_signature_info(approval.doc, 1, &info) == MEGAPDF_ERR_ARGUMENT,
              "an index past the last signature is MEGAPDF_ERR_ARGUMENT");
        check(megapdf_signature_info(approval.doc, -1, &info) == MEGAPDF_ERR_ARGUMENT,
              "a negative index is MEGAPDF_ERR_ARGUMENT");
    }
    check(megapdf_signature_count(nullptr) == -1, "megapdf_signature_count(NULL) is -1");
    check(megapdf_signatures_remove(nullptr) == -1, "megapdf_signatures_remove(NULL) is -1");
    check(megapdf_signature_reason(nullptr, 0, nullptr, 0) == 0,
          "megapdf_signature_reason(NULL) counts 0");
    {
        megapdf_signature info{};
        check(megapdf_signature_info(nullptr, 0, &info) == MEGAPDF_ERR_ARGUMENT,
              "megapdf_signature_info(NULL) is MEGAPDF_ERR_ARGUMENT");
        Doc d(fixtures + "/signed-approval.pdf");
        check(megapdf_signature_info(d.doc, 0, nullptr) == MEGAPDF_ERR_ARGUMENT,
              "megapdf_signature_info() with a NULL out is MEGAPDF_ERR_ARGUMENT");
    }

    // Removal, and then the half of #576 that matters most: the SAVED file must not report
    // as signed. Before #576 a save carried the dead signature dictionary into the output
    // and FPDF_GetSignatureCount() still counted it on 98 of 98 rewritten documents (#476
    // §5a), so reopening our own output warned about a signature already destroyed.
    for (const char* name : {"signed-approval.pdf", "signed-certified.pdf", "signed-reason.pdf"}) {
        const std::string path = fixtures + "/" + name;
        Doc d(path);
        if (d.doc == nullptr) { check(false, std::string("removal: ") + name + " opens"); continue; }
        check(megapdf_signatures_remove(d.doc) == 1,
              std::string("removal: ") + name + ": one signature removed");
        check(megapdf_signature_count(d.doc) == 0,
              std::string("removal: ") + name + ": no signature left in the open document");
        const unsigned int flags = megapdf_document_flags(d.doc);
        check((flags & (MEGAPDF_DOC_SIGNED | MEGAPDF_DOC_SIGNED_CERTIFICATION)) == 0,
              std::string("removal: ") + name + ": neither signature bit left",
              std::to_string(flags));
        check(megapdf_signatures_remove(d.doc) == 0,
              std::string("removal: ") + name + ": removing again removes nothing");

        std::vector<unsigned char> out;
        check(megapdf_save(d.doc, collect, &out) == MEGAPDF_OK,
              std::string("removal: ") + name + ": the document still saves");
        megapdf_document* saved = megapdf_open(out.data(), out.size(), nullptr);
        check(saved != nullptr, std::string("removal: ") + name + ": the saved file opens");
        if (saved != nullptr) {
            check(megapdf_page_count(saved) == 1,
                  std::string("removal: ") + name + ": the saved file keeps its page");
            check(megapdf_signature_count(saved) == 0,
                  std::string("removal: ") + name + ": the SAVED file carries no signature",
                  std::to_string(megapdf_signature_count(saved)));
            check((megapdf_document_flags(saved) & MEGAPDF_DOC_SIGNED) == 0,
                  std::string("removal: ") + name + ": the saved file does not report as signed");
            // The point of the two-call removal: FPDFPage_RemoveAnnot alone would leave the
            // field in /AcroForm /Fields and PDFium would still count it here.
            FPDF_DOCUMENT raw = FPDF_LoadMemDocument(out.data(), static_cast<int>(out.size()), nullptr);
            check(raw != nullptr && FPDF_GetSignatureCount(raw) == 0,
                  std::string("removal: ") + name + ": PDFium itself counts none in the saved file",
                  raw == nullptr ? "would not open" : std::to_string(FPDF_GetSignatureCount(raw)));
            FPDF_CloseDocument(raw);
            megapdf_close(saved);
        }
    }

    // Keeping the signature is still exactly what it was: nothing removes it by itself.
    {
        Doc d(fixtures + "/signed-certified.pdf");
        std::vector<unsigned char> out;
        check(megapdf_save(d.doc, collect, &out) == MEGAPDF_OK, "a save with the signature kept succeeds");
        megapdf_document* saved = megapdf_open(out.data(), out.size(), nullptr);
        check(saved != nullptr && megapdf_signature_count(saved) == 1,
              "a save that was not asked to remove the signature keeps it (and it is still dead: #476)");
        megapdf_close(saved);
    }

    // Nothing to remove is not a failure, and nothing else is disturbed.
    {
        Doc d(fixtures + "/forms.pdf");
        check(megapdf_signatures_remove(d.doc) == 0,
              "removing signatures from an unsigned AcroForm removes nothing");
        Page p(d.doc, 0);
        megapdf_form_fields* fields = megapdf_form_fields_load(p.page);
        check(fields != nullptr && megapdf_form_field_count(fields) > 0,
              "an unsigned document's own form fields are untouched by the attempt",
              std::to_string(fields != nullptr ? megapdf_form_field_count(fields) : 0));
        megapdf_form_fields_free(fields);
    }
    // And the empty signature field: there is no signature, so there is nothing to remove.
    // The field itself is the author's and stays -- a document prepared for signing is still
    // a document prepared for signing.
    {
        Doc d(fixtures + "/signature-field-unsigned.pdf");
        check(megapdf_signatures_remove(d.doc) == 0,
              "an empty signature field is not a signature, so nothing is removed");
    }
}

// #476/#481, the real-document half of the same check: run megapdf_document_flags() over
// every document in a directory of genuinely signed real-world PDFs, not just the synthetic
// fixtures above. Off by default (a corpus is not committed to the repository, ADR the same
// as #147's large-file fixtures above): set MEGAPDF_SIGNED_CORPUS to a directory of PDFs
// (on kdocker3: ~/pdf-public/govinfo-signed/*/pdf, #476's 33 genuinely-signed GPO documents,
// independently verified with poppler's pdfsig) to run it. Every document under that
// directory is expected to set MEGAPDF_DOC_SIGNED -- that population is signed by
// construction -- and this also reports, without asserting a particular split (a
// homogeneous single-signer corpus of 33 is evidence, not a spec), how many additionally
// carry MEGAPDF_DOC_SIGNED_CERTIFICATION.
void test_signature_detection_corpus() {
    const char* dir = std::getenv("MEGAPDF_SIGNED_CORPUS");
    if (dir == nullptr || *dir == 0) {
        std::printf("signature detection (real corpus): skipped -- set MEGAPDF_SIGNED_CORPUS to a "
                    "directory of genuinely-signed PDFs (on kdocker3: ~/pdf-public/govinfo-signed/*/pdf) "
                    "to run it (#476, #481)\n");
        return;
    }
    std::error_code ec;
    int total = 0, signed_count = 0, certified_count = 0, unopened = 0;
    int with_date = 0, with_reason = 0, removed_total = 0, saved_clean = 0;   // #576
    for (const auto& entry : std::filesystem::recursive_directory_iterator(dir, ec)) {
        if (ec || !entry.is_regular_file()) continue;
        if (entry.path().extension() != ".pdf") continue;
        total++;
        Doc d(entry.path().string());
        if (d.doc == nullptr) {
            unopened++;
            std::printf("signature detection (real corpus): FAIL to open %s\n", entry.path().string().c_str());
            continue;
        }
        const unsigned int flags = megapdf_document_flags(d.doc);
        if (flags & MEGAPDF_DOC_SIGNED) signed_count++;
        if (flags & MEGAPDF_DOC_SIGNED_CERTIFICATION) certified_count++;
        if (!(flags & MEGAPDF_DOC_SIGNED)) {
            check(false, "signature detection (real corpus): did not set MEGAPDF_DOC_SIGNED",
                  entry.path().string());
        }
        // #576, over the same real population. Three things the fixtures cannot prove:
        // that the date and reason the question names are actually there on real
        // documents, that the removal reaches a real signature's widget, and that our own
        // saved output then stops reporting as signed -- which is the defect this issue
        // was opened on, measured at 98 of 98 before the fix.
        megapdf_signature info{};
        if (megapdf_signature_info(d.doc, 0, &info) == MEGAPDF_OK) {
            if (info.year != 0) with_date++;
            if (info.has_reason) with_reason++;
        }
        const int removed = megapdf_signatures_remove(d.doc);
        if (removed < 1) {
            check(false, "signature removal (real corpus): no signature was reachable to remove",
                  entry.path().string());
            continue;
        }
        removed_total += removed;
        if (megapdf_signature_count(d.doc) != 0) {
            check(false, "signature removal (real corpus): a signature survived the removal",
                  entry.path().string());
            continue;
        }
        std::vector<unsigned char> out;
        if (megapdf_save(d.doc, collect, &out) != MEGAPDF_OK) {
            check(false, "signature removal (real corpus): the document would not save after removal",
                  entry.path().string());
            continue;
        }
        megapdf_document* saved = megapdf_open(out.data(), out.size(), nullptr);
        const int saved_signatures = saved != nullptr ? megapdf_signature_count(saved) : -1;
        megapdf_close(saved);
        if (saved_signatures == 0) {
            saved_clean++;
        } else {
            check(false, "signature removal (real corpus): the SAVED file still reports as signed",
                  entry.path().string() + " -> " + std::to_string(saved_signatures));
        }
    }
    check(total > 0, "signature detection (real corpus): MEGAPDF_SIGNED_CORPUS held at least one .pdf", dir);
    check(unopened == 0, "signature detection (real corpus): every document opened",
          std::to_string(unopened));
    std::printf("signature detection (real corpus): %d/%d set MEGAPDF_DOC_SIGNED, %d of those also "
                "MEGAPDF_DOC_SIGNED_CERTIFICATION (%s)\n",
                signed_count, total, certified_count, dir);
    std::printf("signature naming (real corpus, #576): %d/%d record a signing date, %d/%d a reason\n",
                with_date, signed_count, with_reason, signed_count);
    std::printf("signature removal (real corpus, #576): %d removed over %d documents, %d saved files "
                "report no signature\n", removed_total, signed_count, saved_clean);
}

// Pages still open when the document closes are closed by the core, and a page
// closed explicitly is removed from the document's list (ASan catches a double free).
void test_lifecycle(const std::string& fixtures) {
    auto bytes = read_file(fixtures + "/fixture.pdf");
    megapdf_document* d = megapdf_open(bytes.data(), bytes.size(), nullptr);
    check(d != nullptr, "lifecycle: opens");
    if (!d) return;
    megapdf_page* a = megapdf_load_page(d, 0);
    megapdf_page* b = megapdf_load_page(d, 1);
    megapdf_page* a2 = megapdf_load_page(d, 0);   // the same index twice is two handles
    check(a && b && a2 && a != a2, "lifecycle: three page handles");
    megapdf_close_page(a);
    megapdf_close(d);                              // releases b and a2, leaving their handles valid
    // Both orders are correct now (#551): the handles the document released are still the
    // caller's to close, and closing them is harmless rather than a use-after-free.
    megapdf_close_page(b);
    megapdf_close_page(a2);
    // Reopen to prove the library survives a close-with-open-pages.
    Doc again(fixtures + "/fixture.pdf");
    check(again.doc != nullptr && megapdf_page_count(again.doc) == 2, "lifecycle: reopen after close works");
}

// The dead-handle contract (#551), the defect being #549: megapdf_close() used to free every
// page handle, detached object and removed page still outstanding, so a caller that closed one
// of them afterwards read freed memory. On glibc that is an immediate segfault inside
// FPDF_ClosePage; on Android's hardened allocator the chunk is quarantined and the process dies
// a dozen documents later, which is how it was first seen and why the trap site was not the bug
// site. Every assertion below is also an AddressSanitizer assertion — a wrong answer fails the
// check, a use-after-free fails the process — and the Linux leg of core-tests.yml runs ASan.
void test_dead_handles(const std::string& fixtures) {
    auto bytes = read_file(fixtures + "/fixture.pdf");
    auto open = [&bytes] { return megapdf_open(bytes.data(), bytes.size(), nullptr); };
    // Not the Doc/Page helpers anywhere here: these tests close by hand, in the order under test.

    // 1. A late close of a page. The sequence from #549's tombstone, and the one Android
    //    cannot avoid producing: the document's close runs first, the page's close after.
    {
        megapdf_document* d = open();
        megapdf_page* p = megapdf_load_page(d, 0);
        megapdf_page* q = megapdf_load_page(d, 1);
        check(d != nullptr && p != nullptr && q != nullptr, "#551 a document and two pages open");
        megapdf_close(d);
        megapdf_close_page(p);     // the use-after-free of #549
        megapdf_close_page(q);     // and again, to prove the first did not corrupt the second
    }

    // 2. A late *use* of a page, which must be loud rather than quiet. The whole point of
    //    keeping the shell alive is that a stale call lands somewhere that can refuse it.
    {
        megapdf_document* d = open();
        megapdf_page* p = megapdf_load_page(d, 0);
        if (p == nullptr) { check(false, "#551 a page opens for the late-use test"); return; }
        const double was_width = megapdf_page_width(p);
        check(was_width > 0, "#551 the page has a size while its document is open");
        megapdf_close(d);

        auto closed = [](const char* what) {
            const bool ok = megapdf_last_error() == MEGAPDF_LAST_ERR_CLOSED;
            check(ok, std::string("#551 ") + what + ": megapdf_last_error() says the document is closed",
                  std::to_string(megapdf_last_error()));
        };
        // The render. A dead page must not silently draw nothing.
        std::vector<unsigned char> px(8 * 8 * 4, 0x11);
        check(megapdf_render(p, px.data(), 8, 8, 8 * 4, 0) == MEGAPDF_ERR_CLOSED, "#551 a render on a dead page fails");
        closed("render");
        check(px[0] == 0x11, "#551 the refused render left the caller's buffer alone");

        // Geometry, which answered out of its own cached fields and so could have gone on
        // answering plausibly for ever.
        check(megapdf_page_width(p) == 0.0 && megapdf_page_height(p) == 0.0, "#551 a dead page has no size");
        closed("page_width/height");
        double cx = 7, cy = 7;
        megapdf_page_crop_origin(p, &cx, &cy);
        check(cx == 0 && cy == 0, "#551 a dead page has no crop origin");
        closed("page_crop_origin");
        check(megapdf_page_user_unit(p) == 1.0, "#551 a dead page's /UserUnit is the neutral 1.0");
        closed("page_user_unit");
        check(megapdf_page_index(p) == MEGAPDF_ERR_CLOSED, "#551 a dead page has no index — and not -1, which means deleted");
        closed("page_index");

        // Reads.
        check(megapdf_page_object_count(p) == MEGAPDF_ERR_CLOSED, "#551 a dead page draws no objects, loudly");
        check(megapdf_object_type(p, 0) == MEGAPDF_ERR_CLOSED, "#551 object_type refuses a dead page");
        megapdf_rect r{};
        check(megapdf_object_bounds(p, 0, &r) == MEGAPDF_ERR_CLOSED, "#551 object_bounds refuses a dead page");
        check(megapdf_text_load(p, 0) == nullptr, "#551 text_load refuses a dead page");
        closed("text_load");
        check(megapdf_form_fields_load(p) == nullptr, "#551 form_fields_load refuses a dead page");
        check(megapdf_stamps_load(p) == nullptr, "#551 stamps_load refuses a dead page");
        auto term = utf16("fixture");
        check(megapdf_search_page(p, term.data(), nullptr, 0) == 0, "#551 search refuses a dead page");
        closed("search_page");
        check(megapdf_detect_checkbox_squares(p, nullptr, 0) == 0, "#551 checkbox detection refuses a dead page");
        megapdf_layout_verdict v{};
        check(megapdf_page_regeneration_verdict(p, &v) == MEGAPDF_ERR_CLOSED, "#551 the page check refuses a dead page");
        check(megapdf_page_regeneration_verdict_cached(p, &v) == MEGAPDF_ERR_CLOSED, "#551 the cached page check too");
        check(megapdf_text_editable(p, 0) == MEGAPDF_ERR_CLOSED, "#551 text_editable refuses a dead page");

        // Writes, which must change nothing because there is nothing left to change.
        const megapdf_rect area{100, 500, 200, 540};
        int index = -1;
        check(megapdf_add_whiteout(p, &area, &index) == MEGAPDF_ERR_CLOSED, "#551 a whiteout cannot be added to a dead page");
        check(megapdf_whiteouts(p, nullptr, 0) == 0, "#551 a dead page lists no whiteouts");
        auto id = utf16("dead");
        auto text = utf16("x");
        check(megapdf_add_text_box(p, -1, text.data(), "Helvetica", 12, 72, 400, id.data(), &index) == MEGAPDF_ERR_CLOSED,
              "#551 a text box cannot be added to a dead page");
        check(megapdf_find_text_box(p, id.data()) == MEGAPDF_ERR_CLOSED, "#551 find_text_box refuses a dead page");
        check(megapdf_remove_text_box(p, id.data()) == MEGAPDF_ERR_CLOSED,
              "#551 remove_text_box refuses a dead page rather than reporting the box already gone");
        check(megapdf_move_text_box(p, 0, 1, 1) == MEGAPDF_ERR_CLOSED, "#551 move_text_box refuses a dead page");
        check(megapdf_insert_text_run(p, 0, text.data(), "Helvetica", 12, 72, 400) == MEGAPDF_ERR_CLOSED,
              "#551 insert_text_run refuses a dead page");
        int outcome = -1;
        megapdf_detached* replaced = nullptr;
        check(megapdf_set_text(p, 0, text.data(), 0, &outcome, &replaced) == MEGAPDF_ERR_CLOSED,
              "#551 set_text refuses a dead page");
        check(replaced == nullptr, "#551 a refused set_text hands back no undo handle");
        check(megapdf_remove_annotation(p, 0) == MEGAPDF_ERR_CLOSED, "#551 remove_annotation refuses a dead page");
        check(megapdf_remove_stamp(p, id.data()) == MEGAPDF_ERR_CLOSED, "#551 remove_stamp refuses a dead page");
        check(megapdf_form_click(p, 10, 10) == MEGAPDF_ERR_CLOSED, "#551 form_click refuses a dead page");
        check(megapdf_form_set_text(p, 10, 10, text.data()) == MEGAPDF_ERR_CLOSED, "#551 form_set_text refuses a dead page");
        check(megapdf_redaction_mark(p, &area, nullptr) == MEGAPDF_ERR_CLOSED, "#551 a redaction mark cannot be made on a dead page");
        check(megapdf_redaction_marks(p, nullptr, 0) == 0, "#551 a dead page carries no redaction marks");
        check(megapdf_redaction_remove_mark(p, 1) == MEGAPDF_ERR_CLOSED, "#551 redaction_remove_mark refuses a dead page");
        check(megapdf_detach_object(p, 0) == nullptr, "#551 nothing can be detached from a dead page");
        closed("detach_object");
        const int one = 0;
        check(megapdf_detach_text_runs(p, &one, 1) == nullptr, "#551 no text runs can be detached from a dead page");

        megapdf_close_page(p);
    }

    // 3. A late discard of a detached object. Bindings keep these on an undo stack for as long
    //    as the document is open, so a discard after the close is the ordinary case, not a slip.
    {
        megapdf_document* d = open();
        megapdf_page* p = megapdf_load_page(d, 0);
        if (p == nullptr) { check(false, "#551 a page opens for the detached-object test"); return; }
        const megapdf_rect area{100, 500, 200, 540};
        int index = -1;
        check(megapdf_add_whiteout(p, &area, &index) == MEGAPDF_OK, "#551 a whiteout is added to detach");
        megapdf_detached* x = megapdf_detach_object(p, index);
        check(x != nullptr && megapdf_detached_count(x) == 1, "#551 the whiteout is detached and held");
        megapdf_close(d);
        // The handle is dead, not freed: it answers, and it answers that it is closed.
        check(megapdf_detached_count(x) == 0, "#551 a dead detached handle holds nothing");
        check(megapdf_last_error() == MEGAPDF_LAST_ERR_CLOSED, "#551 and says the document is closed");
        megapdf_detached_part part{};
        check(megapdf_detached_get(x, 0, &part) == MEGAPDF_ERR_CLOSED, "#551 detached_get refuses a dead handle");
        check(megapdf_restore_detached(p, x) == MEGAPDF_ERR_CLOSED, "#551 a dead detached handle cannot be restored");
        check(megapdf_restore_object(p, x, index) == MEGAPDF_ERR_CLOSED, "#551 nor restored as a single object");
        megapdf_discard_detached(x);   // the use-after-free this case exists for
        megapdf_close_page(p);
    }

    // 4. A late discard of a removed page — the same handle shape as 3, kept for a page-tools
    //    undo (#174), and held for just as long.
    {
        megapdf_document* d = open();
        megapdf_removed_page* removed = nullptr;
        check(megapdf_page_delete(d, 1, &removed) == MEGAPDF_OK && removed != nullptr,
              "#551 a page is deleted and kept for an undo", megapdf_last_error_message());
        megapdf_close(d);
        megapdf_document* other = open();
        check(megapdf_page_restore(other, removed, 0) == MEGAPDF_ERR_CLOSED,
              "#551 a dead removed page cannot be put back — and the answer is CLOSED, not 'another document'");
        check(megapdf_last_error() == MEGAPDF_LAST_ERR_CLOSED, "#551 and it says why");
        megapdf_close(other);
        megapdf_discard_removed_page(removed);   // the use-after-free this case exists for
    }

    // 5. The contract's promise is "in any order", so the old order must still be exactly right:
    //    every handle closed first, then the document, with nothing left for the close to do.
    {
        megapdf_document* d = open();
        megapdf_page* p = megapdf_load_page(d, 0);
        const megapdf_rect area{100, 500, 200, 540};
        int index = -1;
        megapdf_add_whiteout(p, &area, &index);
        megapdf_detached* x = megapdf_detach_object(p, index);
        megapdf_removed_page* removed = nullptr;
        megapdf_page_delete(d, 1, &removed);
        check(p != nullptr && x != nullptr && removed != nullptr, "#551 a page, a detached object and a removed page");
        megapdf_close_page(p);
        megapdf_discard_detached(x);
        megapdf_discard_removed_page(removed);
        megapdf_close(d);
        // And the library still works afterwards, as test_lifecycle asserts for its own order.
        megapdf_document* again = open();
        check(again != nullptr && megapdf_page_count(again) == 2, "#551 the library survives both orders");
        megapdf_close(again);
    }
}

// SDD §6.2 contract 2 on the shared fixture: page 1 of fixture.pdf draws exactly
// one 12x12 pt stroked square at (72,600). The Android, iOS and desktop suites
// assert this same rect against their bindings; here it is asserted against the
// implementation itself.
void test_fixture_square(const std::string& fixtures) {
    Doc d(fixtures + "/fixture.pdf");
    if (!d.doc) { check(false, "fixture.pdf opens"); return; }
    Page p(d.doc, 0);
    if (!p.page) { check(false, "fixture.pdf page 1 loads"); return; }

    auto s = squares(p.page);
    check(s.size() == 1, "fixture.pdf page 1 has one drawn-checkbox candidate", "got " + std::to_string(s.size()));
    if (s.size() == 1) {
        check(close_to(s[0].left, 72, 1.0) && close_to(s[0].bottom, 600, 1.0) && close_to(s[0].right, 84, 1.0) && close_to(s[0].top, 612, 1.0),
              "square is at (72,600)-(84,612) in crop space, within the 1 pt stroke",
              std::to_string(s[0].left) + "," + std::to_string(s[0].bottom) + "-" + std::to_string(s[0].right) + "," + std::to_string(s[0].top));
    }

    // Count-then-fill semantics: capacity 0 reports, a short buffer fills what fits.
    check(megapdf_detect_checkbox_squares(p.page, nullptr, 0) == 1, "capacity 0 returns the count");
    megapdf_rect one{};
    check(megapdf_detect_checkbox_squares(p.page, &one, 1) == 1 && close_to(one.left, 72, 1.0), "capacity 1 fills one",
          std::to_string(one.left));

    Page p2(d.doc, 1);
    check(p2.page != nullptr && squares(p2.page).empty(), "fixture.pdf page 2 has no candidates");

    Doc c(fixtures + "/cropped.pdf");
    Page cp(c.doc, 0);
    check(cp.page != nullptr && squares(cp.page).empty(), "cropped.pdf has no drawn squares");
}

// Contract 1 search (#26/#28): the same assertions SearchTests, SearchCropBoxTests,
// TextSearchTest and SearchParityTests make through the bindings.
void test_search(const std::string& fixtures) {
    Doc d(fixtures + "/fixture.pdf");
    if (!d.doc) { check(false, "fixture.pdf opens for search"); return; }
    Page p1(d.doc, 0);
    Page p2(d.doc, 1);
    if (!p1.page || !p2.page) { check(false, "fixture pages load for search"); return; }

    // Page 1 says "MegaPDF engine fixture - page 1" (and a caption line), page 2 just "Page 2".
    auto fixture1 = search(p1.page, "fixture");
    check(fixture1.size() == 1, "'fixture' hits once on page 1", std::to_string(fixture1.size()));
    if (fixture1.size() == 1) {
        check(fixture1[0].rects.size() == 1, "single-line match has one rect");
        if (!fixture1[0].rects.empty()) {
            const auto& r = fixture1[0].rects[0];
            check(r.right > r.left && r.top > r.bottom && r.left > 0 && r.bottom > 0 && r.right < 612 && r.top < 792,
                  "match rect is inside the page",
                  std::to_string(r.left) + "," + std::to_string(r.bottom) + "-" + std::to_string(r.right) + "," + std::to_string(r.top));
        }
    }
    check(search(p2.page, "fixture").empty(), "'fixture' does not hit on page 2");
    check(search(p1.page, "FIXTURE").size() == 1, "search is case-insensitive");
    check(search(p1.page, "page 1").size() == 1 && search(p2.page, "page 1").empty(), "search distinguishes pages");
    check(search(p2.page, "page 2").size() == 1, "'page 2' hits once on page 2");
    check(search(p1.page, "the").size() == 1, "'the' hits the caption once on page 1", std::to_string(search(p1.page, "the").size()));
    check(search(p1.page, "zzzz").empty(), "no false hits");
    check(search(p1.page, "").empty(), "empty term yields nothing");

    // Partial buffer: a capacity smaller than the total still returns the total
    // and fills only what fits.
    auto t = utf16("fixture");
    double two[2] = {-1, -1};
    const size_t total = megapdf_search_page(p1.page, t.data(), two, 2);
    check(total == 5, "one single-rect match packs as 5 doubles", std::to_string(total));
    check(two[0] == 1 && two[1] != -1, "short buffer receives the first two doubles");

    // cropped.pdf: CropBox [0 100 612 700]; "Hello MegaPDF" has its baseline at y=650 in
    // MediaBox space, so in crop space it is 550 — 50 pt below the crop top, which is
    // what SearchCropBoxTests asserts through the desktop binding.
    Doc c(fixtures + "/cropped.pdf");
    Page cp(c.doc, 0);
    if (!cp.page) { check(false, "cropped.pdf page loads for search"); return; }
    auto crop = search(cp.page, "megapdf");
    check(crop.size() == 1, "'megapdf' hits once on cropped.pdf", std::to_string(crop.size()));
    if (crop.size() == 1 && !crop[0].rects.empty()) {
        const auto& r = crop[0].rects[0];
        check(r.bottom > 540 && r.bottom < 560 && r.top < 600 && r.left > 100 && r.left < 300,
              "cropped.pdf match is reported in crop space (bottom ≈ 550)",
              std::to_string(r.left) + "," + std::to_string(r.bottom) + "-" + std::to_string(r.right) + "," + std::to_string(r.top));
    }
}

// The #98 canary: the micro:bit schematic once searched differently through the
// desktop engine than through Ghostscript. Every platform asserts 4/6/2 hits for
// "the" and none for "Seaman"; the core is where that number now comes from.
void test_schematic(const std::string& schematic) {
    Doc d(schematic);
    check(d.doc != nullptr, "micro:bit schematic opens");
    if (!d.doc) return;
    check(megapdf_page_count(d.doc) == 3, "schematic has 3 pages");
    const size_t expected[3] = {4, 6, 2};
    for (int i = 0; i < 3; i++) {
        Page p(d.doc, i);
        check(p.page != nullptr, "schematic page loads");
        if (!p.page) continue;
        (void)squares(p.page);   // must not crash or read out of bounds (ASan)
        const auto hits = search(p.page, "the");
        check(hits.size() == expected[i], "schematic 'the' hit count matches the canary",
              "page " + std::to_string(i + 1) + ": " + std::to_string(hits.size()) + " vs " + std::to_string(expected[i]));
        check(search(p.page, "Seaman").empty(), "schematic has no 'Seaman'");
    }
}

// --------------------------------------------------------------------------
// Contract 2 (#106): the core's text runs and visual lines must be what the
// desktop engine produced before the port, for every fixture. The expectation
// file is `MegaPDF.Stress dump-text` output: per page a header, then one `run`
// line per run in object order and one `line` per visual line, coordinates in
// crop space, strings as hex UTF-16 code units.
//
// The policy — which objects are runs, their text, size and marks, which runs
// share a line and in what order — is compared exactly on every OS. The fixtures
// use non-embedded base-14 fonts, so PDFium substitutes a system face: on Windows
// (where the expectation was captured) that is Arial and the family name and
// glyph boxes match exactly; elsewhere the family differs and the boxes move by a
// fraction of a point, so those two compare loosely (1.5 pt — a wrong crop origin
// is off by 100).
#if defined(_WIN32)
constexpr bool kSameFontsAsExpectation = true;
#else
constexpr bool kSameFontsAsExpectation = false;
#endif
constexpr double kBoundsTolerance = kSameFontsAsExpectation ? 0.002 : 1.5;

using U16 = std::vector<unsigned short>;

U16 unhex(const std::string& h) {
    U16 out;
    if (h == "-") return out;   // the dump's spelling of an empty string
    for (size_t i = 0; i + 4 <= h.size(); i += 4) out.push_back(static_cast<unsigned short>(std::strtoul(h.substr(i, 4).c_str(), nullptr, 16)));
    return out;
}

std::string show(const U16& s) {
    std::string out;
    for (unsigned short c : s) out += (c < 0x80 && c >= 0x20) ? static_cast<char>(c) : '?';
    return out;
}

struct ExpectedRun { int object_index; megapdf_rect bounds; double size; U16 font, box_id, box_font, text; };
struct ExpectedLine { megapdf_rect bounds; std::vector<size_t> runs; };
struct ExpectedPage { std::string file; int index; double width, height; std::vector<ExpectedRun> runs; std::vector<ExpectedLine> lines; };

std::vector<ExpectedPage> parse_expected(const std::string& path) {
    std::vector<ExpectedPage> pages;
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        std::istringstream ss(line);
        std::string kind;
        ss >> kind;
        if (kind == "page") {
            ExpectedPage p;
            size_t nr, nl;
            ss >> p.file >> p.index >> p.width >> p.height >> nr >> nl;
            pages.push_back(p);
        } else if (kind == "run" && !pages.empty()) {
            ExpectedRun r;
            size_t i;
            std::string font, id, bf, text;
            ss >> i >> r.object_index >> r.bounds.left >> r.bounds.bottom >> r.bounds.right >> r.bounds.top >> r.size >> font >> id >> bf >> text;
            r.font = unhex(font); r.box_id = unhex(id); r.box_font = unhex(bf); r.text = unhex(text);
            pages.back().runs.push_back(r);
        } else if (kind == "line" && !pages.empty()) {
            ExpectedLine l;
            size_t j;
            std::string runs;
            ss >> j >> l.bounds.left >> l.bounds.bottom >> l.bounds.right >> l.bounds.top >> runs;
            std::istringstream rs(runs);
            std::string tok;
            while (std::getline(rs, tok, ',')) l.runs.push_back(std::strtoul(tok.c_str(), nullptr, 10));
            pages.back().lines.push_back(l);
        }
    }
    return pages;
}

bool rect_close(const megapdf_rect& a, const megapdf_rect& b, double tol = kBoundsTolerance) {
    return close_to(a.left, b.left, tol) && close_to(a.bottom, b.bottom, tol) && close_to(a.right, b.right, tol) && close_to(a.top, b.top, tol);
}

std::string rect_str(const megapdf_rect& r) {
    char buf[128];
    std::snprintf(buf, sizeof buf, "%.3f %.3f %.3f %.3f", r.left, r.bottom, r.right, r.top);
    return buf;
}

U16 run_string(const megapdf_text* t, size_t i, megapdf_text_field f) {
    const size_t n = megapdf_text_run_string(t, i, f, nullptr, 0);
    U16 out(n);
    if (n > 0) megapdf_text_run_string(t, i, f, out.data(), n);
    return out;
}

void test_text_runs(const std::string& fixtures, const std::string& schematic, const std::string& expected_path) {
    auto pages = parse_expected(expected_path);
    check(!pages.empty(), "text expectation file parses", expected_path);
    std::map<std::string, megapdf_document*> docs;
    for (const auto& ep : pages) {
        const std::string tag = ep.file + " page " + std::to_string(ep.index + 1);
        if (docs.find(ep.file) == docs.end()) {
            const std::string path = ep.file == "microbit-v2-schematic.pdf" ? schematic : fixtures + "/" + ep.file;
            auto bytes = read_file(path);
            docs[ep.file] = megapdf_open(bytes.data(), bytes.size(), nullptr);
        }
        megapdf_document* d = docs[ep.file];
        if (!d) { check(false, "text fixture opens", tag); continue; }
        Page p(d, ep.index);
        if (!p.page) { check(false, "text fixture page loads", tag); continue; }
        check(close_to(megapdf_page_width(p.page), ep.width, 0.002) && close_to(megapdf_page_height(p.page), ep.height, 0.002), "page size matches", tag);

        megapdf_text* t = megapdf_text_load(p.page, MEGAPDF_TEXT_ALL);
        if (!t) { check(false, "text loads", tag); continue; }

        const size_t nr = megapdf_text_run_count(t);
        check(nr == ep.runs.size(), "run count matches the desktop engine", tag + ": " + std::to_string(nr) + " vs " + std::to_string(ep.runs.size()));
        int reported = 0;
        for (size_t i = 0; i < nr && i < ep.runs.size(); i++) {
            megapdf_text_run r{};
            check(megapdf_text_run_get(t, i, &r) == MEGAPDF_OK, "run reads", tag);
            const auto& e = ep.runs[i];
            const U16 font = run_string(t, i, MEGAPDF_TEXT_RUN_FONT);
            const bool font_ok = kSameFontsAsExpectation ? font == e.font : font.empty() == e.font.empty();
            // The dump lists a box's face as the desktop engine resolved it — "Helvetica"
            // when the box carries no `font` param — so every box has a non-empty face
            // there, and the core's "" for a missing param maps to that default.
            static const U16 kDefaultFace = {'H', 'e', 'l', 'v', 'e', 't', 'i', 'c', 'a'};
            U16 box_font = run_string(t, i, MEGAPDF_TEXT_RUN_BOX_FONT);
            if (r.is_text_box && box_font.empty()) box_font = kDefaultFace;
            const bool same = r.object_index == e.object_index && rect_close(r.bounds, e.bounds) && close_to(r.font_size, e.size, 0.002) &&
                              run_string(t, i, MEGAPDF_TEXT_RUN_TEXT) == e.text && font_ok &&
                              run_string(t, i, MEGAPDF_TEXT_RUN_BOX_ID) == e.box_id && box_font == e.box_font &&
                              (r.is_text_box == 1) == !e.box_font.empty();
            if (!same && reported++ < 3) {
                check(false, "run matches the desktop engine",
                      tag + " run " + std::to_string(i) + ": got obj " + std::to_string(r.object_index) + " [" + rect_str(r.bounds) + "] " +
                          std::to_string(r.font_size) + " '" + show(run_string(t, i, MEGAPDF_TEXT_RUN_FONT)) + "' '" + show(run_string(t, i, MEGAPDF_TEXT_RUN_TEXT)) +
                          "' box=" + std::to_string(r.is_text_box) + "; expected obj " + std::to_string(e.object_index) + " [" + rect_str(e.bounds) + "] " +
                          std::to_string(e.size) + " '" + show(e.font) + "' '" + show(e.text) + "' id='" + show(e.box_id) + "'");
            } else if (!same) {
                failures++;
            }
        }

        std::vector<ExpectedLine> got;
        const size_t nl = megapdf_text_line_count(t);
        for (size_t j = 0; j < nl; j++) {
            ExpectedLine l;
            megapdf_text_line_get(t, j, &l.bounds);
            const size_t n = megapdf_text_line_runs(t, j, nullptr, 0);
            l.runs.resize(n);
            if (n > 0) megapdf_text_line_runs(t, j, l.runs.data(), n);
            got.push_back(l);
        }
        // Lines match by membership. The desktop engine sorted both its lines and
        // the runs within a baseline group with .NET's introsort, which is unstable
        // above 16 elements, so runs with the same left edge (the schematic draws
        // some labels four times over) came out in arbitrary order there; the core
        // keeps them in object order. Off Windows, substituted fonts can also swap
        // near-equal edges. The core's own left-to-right order is checked below.
        auto key = [](std::vector<size_t> runs) {
            std::sort(runs.begin(), runs.end());
            return runs;
        };
        std::map<std::vector<size_t>, megapdf_rect> got_by_runs;
        for (const auto& l : got) got_by_runs[key(l.runs)] = l.bounds;
        check(got.size() == ep.lines.size(), "line count matches the desktop engine", tag + ": " + std::to_string(got.size()) + " vs " + std::to_string(ep.lines.size()));
        reported = 0;
        for (const auto& w : ep.lines) {
            auto it = got_by_runs.find(key(w.runs));
            const bool same = it != got_by_runs.end() && rect_close(it->second, w.bounds);
            if (!same && reported++ < 3) {
                std::string wr;
                for (size_t k : w.runs) {
                    megapdf_text_run r{};
                    megapdf_text_run_get(t, k, &r);
                    char buf[64];
                    std::snprintf(buf, sizeof buf, "%zu@%.6f,", k, r.bounds.left);
                    wr += buf;
                }
                std::string same_set;
                auto sorted = w.runs;
                std::sort(sorted.begin(), sorted.end());
                for (const auto& l : got) {
                    auto g = l.runs;
                    std::sort(g.begin(), g.end());
                    if (g == sorted) { same_set = " (core has that set in order "; for (size_t k : l.runs) same_set += std::to_string(k) + ","; same_set += ")"; }
                }
                check(false, "line matches the desktop engine",
                      tag + ": expected a line of runs " + wr + " at [" + rect_str(w.bounds) + "]" +
                          (it == got_by_runs.end() ? " — no such line" + same_set : " — got [" + rect_str(it->second) + "]"));
            } else if (!same) {
                failures++;
            }
        }
        // The core's own order: lines top to bottom, runs within a line left to right.
        for (size_t j = 1; j < nl; j++) {
            megapdf_rect a{}, b{};
            megapdf_text_line_get(t, j - 1, &a);
            megapdf_text_line_get(t, j, &b);
            if (b.top > a.top + 1e-9) { check(false, "lines are ordered top to bottom", tag); break; }
        }
        for (const auto& l : got) {
            for (size_t k = 1; k < l.runs.size(); k++) {
                megapdf_text_run a{}, b{};
                megapdf_text_run_get(t, l.runs[k - 1], &a);
                megapdf_text_run_get(t, l.runs[k], &b);
                if (b.bounds.left < a.bounds.left) { check(false, "runs within a line are ordered left to right", tag); break; }
                if (b.bounds.left == a.bounds.left && l.runs[k] < l.runs[k - 1]) { check(false, "tied runs keep object order", tag); break; }
            }
        }
        megapdf_text_free(t);
    }
    // A boxes-only load lists just the marked objects, with the same run data.
    {
        Page tp(docs["textbox.pdf"], 0);
        megapdf_text* all = megapdf_text_load(tp.page, MEGAPDF_TEXT_ALL);
        megapdf_text* boxes = megapdf_text_load(tp.page, MEGAPDF_TEXT_BOXES_ONLY);
        size_t marked = 0;
        for (size_t i = 0; i < megapdf_text_run_count(all); i++) {
            megapdf_text_run r{};
            megapdf_text_run_get(all, i, &r);
            if (r.is_text_box) marked++;
        }
        check(marked == 4 && megapdf_text_run_count(boxes) == 4, "textbox.pdf has four marked boxes either way",
              std::to_string(marked) + " / " + std::to_string(megapdf_text_run_count(boxes)));
        megapdf_text_run first{};
        check(megapdf_text_run_get(boxes, 0, &first) == MEGAPDF_OK && first.is_text_box == 1 && first.object_index == 1, "boxes-only run 0 is object 1");
        check(show(run_string(boxes, 0, MEGAPDF_TEXT_RUN_BOX_ID)) == "text:fixture-1", "boxes-only run 0 carries its id",
              show(run_string(boxes, 0, MEGAPDF_TEXT_RUN_BOX_ID)));
        megapdf_text_free(all);
        megapdf_text_free(boxes);
    }
    for (auto& kv : docs) megapdf_close(kv.second);

    // Bad handles and indices.
    check(megapdf_text_load(nullptr, MEGAPDF_TEXT_ALL) == nullptr, "text of a null page is NULL");
    check(megapdf_text_run_count(nullptr) == 0 && megapdf_text_line_count(nullptr) == 0, "null text has no runs or lines");
    megapdf_text_run r{};
    check(megapdf_text_run_get(nullptr, 0, &r) == MEGAPDF_ERR_ARGUMENT, "run_get rejects a null handle");
    megapdf_text_free(nullptr);
}

// --------------------------------------------------------------------------
// Contract 3 (#107): AcroForm fields, read and driven through the core's form
// environment. forms.pdf has one checkbox widget (agree, [100 600 115 615]);
// formtext.pdf one text field (fullname). AcroFormTests, Android's
// CheckboxTest and iOS's CheckboxTests assert the same through the bindings.

U16 field_string(const megapdf_form_fields* f, size_t i, megapdf_field_string which) {
    const size_t n = megapdf_form_field_string(f, i, which, nullptr, 0);
    U16 out(n);
    if (n > 0) megapdf_form_field_string(f, i, which, out.data(), n);
    return out;
}

void test_form_fields(const std::string& fixtures) {
    // Checkbox: list, click to check, click to uncheck.
    {
        Doc d(fixtures + "/forms.pdf");
        if (!d.doc) { check(false, "forms.pdf opens"); return; }
        Page p(d.doc, 0);
        if (!p.page) { check(false, "forms.pdf page loads"); return; }
        megapdf_form_fields* f = megapdf_form_fields_load(p.page);
        check(f != nullptr && megapdf_form_field_count(f) == 1, "forms.pdf has one field", std::to_string(megapdf_form_field_count(f)));
        megapdf_form_field field{};
        check(megapdf_form_field_get(f, 0, &field) == MEGAPDF_OK, "field reads");
        check(field.kind == MEGAPDF_FIELD_CHECKBOX && field.is_checked == 0, "forms.pdf field is an unchecked checkbox",
              std::to_string(field.kind) + "/" + std::to_string(field.is_checked));
        check(close_to(field.bounds.left, 100) && close_to(field.bounds.bottom, 600) && close_to(field.bounds.top, 615), "checkbox bounds are (100,600)-(115,615) in crop space",
              rect_str(field.bounds));
        check(show(field_string(f, 0, MEGAPDF_FIELD_NAME)) == "agree", "checkbox name is agree", show(field_string(f, 0, MEGAPDF_FIELD_NAME)));
        megapdf_form_fields_free(f);

        const double cx = (field.bounds.left + field.bounds.right) / 2, cy = (field.bounds.bottom + field.bounds.top) / 2;
        check(megapdf_form_click(p.page, cx, cy) == MEGAPDF_OK, "click returns OK");
        f = megapdf_form_fields_load(p.page);
        megapdf_form_field_get(f, 0, &field);
        check(field.is_checked == 1, "a click checks the box");
        megapdf_form_fields_free(f);
        megapdf_form_click(p.page, cx, cy);
        f = megapdf_form_fields_load(p.page);
        megapdf_form_field_get(f, 0, &field);
        check(field.is_checked == 0, "a second click unchecks it");
        megapdf_form_fields_free(f);
        check(megapdf_form_click(p.page, 500, 400) == MEGAPDF_OK, "a click on nothing is harmless");
    }
    // Text field: list, set a value, read it back.
    {
        Doc d(fixtures + "/formtext.pdf");
        if (!d.doc) { check(false, "formtext.pdf opens"); return; }
        Page p(d.doc, 0);
        if (!p.page) { check(false, "formtext.pdf page loads"); return; }
        megapdf_form_fields* f = megapdf_form_fields_load(p.page);
        check(f != nullptr && megapdf_form_field_count(f) == 1, "formtext.pdf has one field", std::to_string(megapdf_form_field_count(f)));
        megapdf_form_field field{};
        megapdf_form_field_get(f, 0, &field);
        check(field.kind == MEGAPDF_FIELD_TEXT, "formtext.pdf field is a text field", std::to_string(field.kind));
        check(show(field_string(f, 0, MEGAPDF_FIELD_NAME)) == "fullname", "text field name is fullname", show(field_string(f, 0, MEGAPDF_FIELD_NAME)));
        check(field_string(f, 0, MEGAPDF_FIELD_VALUE).empty(), "text field starts empty", show(field_string(f, 0, MEGAPDF_FIELD_VALUE)));
        megapdf_form_fields_free(f);

        auto value = utf16("Ada Lovelace");
        const double cx = (field.bounds.left + field.bounds.right) / 2, cy = (field.bounds.bottom + field.bounds.top) / 2;
        check(megapdf_form_set_text(p.page, cx, cy, value.data()) == MEGAPDF_OK, "set_text returns OK");
        megapdf_form_commit(d.doc);
        f = megapdf_form_fields_load(p.page);
        check(show(field_string(f, 0, MEGAPDF_FIELD_VALUE)) == "Ada Lovelace", "the value reads back", show(field_string(f, 0, MEGAPDF_FIELD_VALUE)));
        megapdf_form_fields_free(f);
    }
    // A page without widgets, and bad handles.
    {
        Doc d(fixtures + "/fixture.pdf");
        Page p(d.doc, 0);
        megapdf_form_fields* f = megapdf_form_fields_load(p.page);
        check(f != nullptr && megapdf_form_field_count(f) == 0, "fixture.pdf has no fields");
        megapdf_form_fields_free(f);
    }
    check(megapdf_form_fields_load(nullptr) == nullptr, "fields of a null page is NULL");
    check(megapdf_form_field_count(nullptr) == 0, "null fields count 0");
    megapdf_form_field out{};
    check(megapdf_form_field_get(nullptr, 0, &out) == MEGAPDF_ERR_ARGUMENT, "field_get rejects a null handle");
    check(megapdf_form_click(nullptr, 0, 0) == MEGAPDF_ERR_ARGUMENT, "click rejects a null page");
    check(megapdf_form_set_text(nullptr, 0, 0, nullptr) == MEGAPDF_ERR_ARGUMENT, "set_text rejects a null page");
    megapdf_form_commit(nullptr);
    megapdf_form_fields_free(nullptr);
}

// #712: the flags accessor. formflow.pdf (tools/gen_test_fixtures.py) has "first" and "last"
// single-line, a multi-line "notes", a checkbox "agree" and, on page 2, "second".
void test_form_field_flags(const std::string& fixtures) {
    Doc d(fixtures + "/formflow.pdf");
    if (!d.doc) { check(false, "formflow.pdf opens"); return; }
    Page p(d.doc, 0);
    if (!p.page) { check(false, "formflow.pdf page 1 loads"); return; }
    megapdf_form_fields* f = megapdf_form_fields_load(p.page);
    check(f != nullptr && megapdf_form_field_count(f) == 4, "formflow.pdf page 1 has four widgets",
          std::to_string(megapdf_form_field_count(f)));
    if (f == nullptr || megapdf_form_field_count(f) != 4) { megapdf_form_fields_free(f); return; }
    const char* names[] = {"first", "last", "notes", "agree"};
    for (size_t i = 0; i < 4; i++)
        check(show(field_string(f, i, MEGAPDF_FIELD_NAME)) == names[i],
              std::string("widget order: ") + names[i] + " is index " + std::to_string(i),
              show(field_string(f, i, MEGAPDF_FIELD_NAME)));
    check((megapdf_form_field_flags(f, 0) & MEGAPDF_FIELD_FLAG_MULTILINE) == 0, "#712 a single-line field is not multi-line");
    check((megapdf_form_field_flags(f, 1) & MEGAPDF_FIELD_FLAG_MULTILINE) == 0, "#712 the second single-line field is not multi-line");
    check((megapdf_form_field_flags(f, 2) & MEGAPDF_FIELD_FLAG_MULTILINE) != 0, "#712 the notes field reports multi-line",
          std::to_string(megapdf_form_field_flags(f, 2)));
    check((megapdf_form_field_flags(f, 2) & (MEGAPDF_FIELD_FLAG_COMB | MEGAPDF_FIELD_FLAG_MASKED | MEGAPDF_FIELD_FLAG_READONLY)) == 0,
          "#712 notes is not comb, masked or read-only");
    check(megapdf_form_field_flags(f, 3) == 0, "#712 a checkbox carries no text flags");
    check(megapdf_form_field_max_length(f, 2) == 0, "#712 no /MaxLen reads as 0");
    check(megapdf_form_field_flags(f, 99) == 0 && megapdf_form_field_flags(nullptr, 0) == 0, "#712 flags: bad index and null handle read 0");
    check(megapdf_form_field_max_length(f, 99) == 0 && megapdf_form_field_max_length(nullptr, 0) == 0, "#712 max length: bad index and null handle read 0");

    // The printed labels are text, not widgets: the fields are all the page's widgets.
    megapdf_form_field notes{};
    megapdf_form_field_get(f, 2, &notes);
    megapdf_form_fields_free(f);

    // A line break survives set_text into the multi-line field and reads back.
    auto value = utf16("line one\r\nline two");
    const double cx = (notes.bounds.left + notes.bounds.right) / 2, cy = (notes.bounds.bottom + notes.bounds.top) / 2;
    check(megapdf_form_set_text(p.page, cx, cy, value.data()) == MEGAPDF_OK, "#712 set_text into the multi-line field returns OK");
    megapdf_form_commit(d.doc);
    f = megapdf_form_fields_load(p.page);
    const U16 raw = field_string(f, 2, MEGAPDF_FIELD_VALUE);
    const std::string got = show(raw);   // show() prints a control character as '?'
    bool has_break = false;
    for (auto u : raw) if (u == 0x0D || u == 0x0A) has_break = true;
    check(got.find("line one") != std::string::npos && got.find("line two") != std::string::npos && has_break,
          "#712 the multi-line value keeps its break", got);
    megapdf_form_fields_free(f);

    // Page 2's field is single-line and a different page: fields do not leak across pages.
    Page p2(d.doc, 1);
    f = megapdf_form_fields_load(p2.page);
    check(f != nullptr && megapdf_form_field_count(f) == 1 && show(field_string(f, 0, MEGAPDF_FIELD_NAME)) == "second",
          "#712 formflow.pdf page 2 has the one field \"second\"");
    check(megapdf_form_field_flags(f, 0) == 0, "#712 page 2's field has no flags");
    megapdf_form_fields_free(f);
}

// --------------------------------------------------------------------------
// Contract 4 (#108): stamps and MegaPDF_Id marks. stamped.pdf carries a
// signature stamp (sig:interop-1, [100 500 190 560]) and a mark
// (mark:interop-2, [72 600 84 612]) written by the fixture generator; the
// interop contract is that every platform reads them back the same way.

struct StampList {
    std::vector<megapdf_stamp> stamps;
    std::vector<std::string> ids;
};

StampList stamps_of(const megapdf_page* page) {
    StampList out;
    megapdf_stamps* s = megapdf_stamps_load(page);
    for (size_t i = 0; i < megapdf_stamp_count(s); i++) {
        megapdf_stamp st{};
        megapdf_stamp_get(s, i, &st);
        out.stamps.push_back(st);
        const size_t n = megapdf_stamp_id(s, i, nullptr, 0);
        U16 id(n);
        if (n > 0) megapdf_stamp_id(s, i, id.data(), n);
        out.ids.push_back(show(id));
    }
    megapdf_stamps_free(s);
    return out;
}

void test_stamps(const std::string& fixtures) {
    // Reading stamps another platform wrote.
    {
        Doc d(fixtures + "/stamped.pdf");
        if (!d.doc) { check(false, "stamped.pdf opens"); return; }
        Page p(d.doc, 0);
        if (!p.page) { check(false, "stamped.pdf page loads"); return; }
        auto list = stamps_of(p.page);
        check(list.ids.size() == 2, "stamped.pdf has two MegaPDF stamps", std::to_string(list.ids.size()));
        if (list.ids.size() == 2) {
            check(list.ids[0] == "sig:interop-1" && list.ids[1] == "mark:interop-2", "stamp ids read back", list.ids[0] + ", " + list.ids[1]);
            check(close_to(list.stamps[0].bounds.left, 100) && close_to(list.stamps[0].bounds.top, 560), "signature bounds read back", rect_str(list.stamps[0].bounds));
            check(list.stamps[0].annot_index == 0 && list.stamps[1].annot_index == 1, "annotation indices are reported");
        }
    }
    // Check marks in every style over the fixture's square, then removal by id.
    {
        Doc d(fixtures + "/fixture.pdf");
        Page p(d.doc, 0);
        if (!p.page) { check(false, "fixture.pdf page loads for stamps"); return; }
        const megapdf_rect square{72, 600, 84, 612};
        auto cross = utf16("mark:cross"), tick = utf16("mark:check"), box = utf16("mark:square");
        check(megapdf_add_check_mark(p.page, &square, MEGAPDF_MARK_CROSS, cross.data()) == MEGAPDF_OK, "cross mark added");
        check(megapdf_add_check_mark(p.page, &square, MEGAPDF_MARK_CHECK, tick.data()) == MEGAPDF_OK, "check mark added");
        check(megapdf_add_check_mark(p.page, &square, MEGAPDF_MARK_FILLED_SQUARE, box.data()) == MEGAPDF_OK, "filled-square mark added");
        auto list = stamps_of(p.page);
        check(list.ids.size() == 3, "three marks listed", std::to_string(list.ids.size()));
        if (list.ids.size() == 3) {
            check(list.ids[0] == "mark:cross" && list.ids[2] == "mark:square", "mark ids in order", list.ids[0] + "," + list.ids[1] + "," + list.ids[2]);
            // Inset 10% of the 12 pt square: (73.2, 601.2)-(82.8, 610.8).
            check(close_to(list.stamps[0].bounds.left, 73.2, 0.05) && close_to(list.stamps[0].bounds.bottom, 601.2, 0.05) &&
                      close_to(list.stamps[0].bounds.right, 82.8, 0.05) && close_to(list.stamps[0].bounds.top, 610.8, 0.05),
                  "mark sits 10% inside the square", rect_str(list.stamps[0].bounds));
        }
        check(megapdf_remove_stamp(p.page, tick.data()) == MEGAPDF_OK, "remove by id");
        list = stamps_of(p.page);
        check(list.ids.size() == 2 && list.ids[1] == "mark:square", "the right mark was removed", std::to_string(list.ids.size()));
        check(megapdf_remove_stamp(p.page, tick.data()) == MEGAPDF_ERR_ARGUMENT, "removing a missing id is an argument error");
        check(megapdf_stamp_image_load(p.page, 0) == nullptr, "a mark has no image");
        check(megapdf_remove_annotation(p.page, 0) == MEGAPDF_OK, "remove by index");
        check(stamps_of(p.page).ids.size() == 1, "one mark left");
        check(megapdf_add_check_mark(p.page, &square, MEGAPDF_MARK_CROSS, nullptr) == MEGAPDF_ERR_ARGUMENT, "a mark needs an id");
    }
    // An image stamp: place, read back at native size with alpha, move under the same id.
    {
        Doc d(fixtures + "/fixture.pdf");
        Page p(d.doc, 1);
        if (!p.page) { check(false, "fixture.pdf page 2 loads for stamps"); return; }
        const int w = 8, h = 4;
        std::vector<unsigned char> bgra(static_cast<size_t>(w) * h * 4, 0);
        for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
            unsigned char* px = &bgra[(static_cast<size_t>(y) * w + x) * 4];
            const bool ink = x >= w / 2;          // right half opaque blue, left half transparent
            px[0] = ink ? 0xFF : 0; px[1] = 0; px[2] = 0; px[3] = ink ? 0xFF : 0;
        }
        const megapdf_rect bounds{100, 400, 280, 460};
        auto id = utf16("sig:test-1");
        check(megapdf_add_image_stamp(p.page, bgra.data(), w, h, &bounds, id.data()) == MEGAPDF_OK, "image stamp added");
        auto list = stamps_of(p.page);
        check(list.ids.size() == 1 && list.ids[0] == "sig:test-1", "signature listed");
        if (list.ids.size() == 1) {
            check(close_to(list.stamps[0].bounds.left, 100) && close_to(list.stamps[0].bounds.bottom, 400) &&
                      close_to(list.stamps[0].bounds.right, 280) && close_to(list.stamps[0].bounds.top, 460),
                  "signature placed at its bounds", rect_str(list.stamps[0].bounds));
            megapdf_image* img = megapdf_stamp_image_load(p.page, list.stamps[0].annot_index);
            check(img != nullptr, "signature image reads back");
            if (img) {
                check(megapdf_image_width(img) == w && megapdf_image_height(img) == h, "image comes back at native pixel size",
                      std::to_string(megapdf_image_width(img)) + "x" + std::to_string(megapdf_image_height(img)));
                const size_t bytes = megapdf_image_pixels(img, nullptr, 0);
                std::vector<unsigned char> back(bytes);
                megapdf_image_pixels(img, back.data(), bytes);
                check(bytes == bgra.size(), "pixel buffer size matches", std::to_string(bytes));
                if (bytes == bgra.size()) {
                    check(back[3] == 0, "transparent pixel stays transparent", std::to_string(back[3]));
                    const size_t br = (static_cast<size_t>(h - 1) * w + (w - 1)) * 4;
                    check(back[br] > 0xA0 && back[br + 3] == 0xFF, "opaque blue pixel stays opaque blue",
                          std::to_string(back[br]) + "/" + std::to_string(back[br + 3]));
                }
                megapdf_image_free(img);
            }
        }
        const megapdf_rect moved{300, 100, 420, 140};
        check(megapdf_move_image_stamp(p.page, id.data(), &moved) == MEGAPDF_OK, "move returns OK");
        list = stamps_of(p.page);
        check(list.ids.size() == 1 && list.ids[0] == "sig:test-1", "moved stamp keeps its id", std::to_string(list.ids.size()));
        if (list.ids.size() == 1) {
            check(close_to(list.stamps[0].bounds.left, 300) && close_to(list.stamps[0].bounds.top, 140), "moved stamp is at the new bounds", rect_str(list.stamps[0].bounds));
            megapdf_image* img = megapdf_stamp_image_load(p.page, list.stamps[0].annot_index);
            check(img && megapdf_image_width(img) == w && megapdf_image_height(img) == h, "a move keeps native resolution");
            megapdf_image_free(img);
        }
        auto missing = utf16("sig:nope");
        check(megapdf_move_image_stamp(p.page, missing.data(), &moved) == MEGAPDF_ERR_ARGUMENT, "moving a missing id is an argument error");
        check(megapdf_add_image_stamp(p.page, bgra.data(), 0, h, &bounds, id.data()) == MEGAPDF_ERR_ARGUMENT, "a zero-width image is rejected");
    }
    // Crop space: a stamp on cropped.pdf lands where the UI asked, in crop coordinates.
    {
        Doc d(fixtures + "/cropped.pdf");
        Page p(d.doc, 0);
        if (!p.page) { check(false, "cropped.pdf page loads for stamps"); return; }
        const megapdf_rect square{50, 50, 62, 62};
        auto id = utf16("mark:crop");
        megapdf_add_check_mark(p.page, &square, MEGAPDF_MARK_CROSS, id.data());
        auto list = stamps_of(p.page);
        check(list.ids.size() == 1 && close_to(list.stamps[0].bounds.bottom, 51.2, 0.05), "mark on a cropped page reads back in crop space",
              list.ids.empty() ? "none" : rect_str(list.stamps[0].bounds));
    }
    check(megapdf_stamps_load(nullptr) == nullptr, "stamps of a null page is NULL");
    check(megapdf_stamp_count(nullptr) == 0, "null stamps count 0");
    check(megapdf_stamp_image_load(nullptr, 0) == nullptr, "image of a null page is NULL");
    check(megapdf_image_pixels(nullptr, nullptr, 0) == 0, "null image has no pixels");
    check(megapdf_remove_annotation(nullptr, 0) == MEGAPDF_ERR_ARGUMENT, "remove rejects a null page");
    megapdf_stamps_free(nullptr);
    megapdf_image_free(nullptr);
}

// --------------------------------------------------------------------------
// Contract 5 (#109): whiteouts, text boxes and detached objects.

int FPDFPage_CountObjects_via_bounds_probe(const megapdf_page* page) {
    int n = 0;
    megapdf_rect r{};
    while (megapdf_object_bounds(page, n, &r) == MEGAPDF_OK) n++;
    return n;
}

std::vector<megapdf_object_rect> whiteouts_of(const megapdf_page* page) {
    const size_t n = megapdf_whiteouts(page, nullptr, 0);
    std::vector<megapdf_object_rect> out(n);
    if (n > 0) megapdf_whiteouts(page, out.data(), n);
    return out;
}

struct Box { int object_index; std::string id; std::string font; double size; megapdf_rect bounds; std::string text; };

std::vector<Box> boxes_of(const megapdf_page* page) {
    std::vector<Box> out;
    megapdf_text* t = megapdf_text_load(page, MEGAPDF_TEXT_BOXES_ONLY);
    for (size_t i = 0; i < megapdf_text_run_count(t); i++) {
        megapdf_text_run r{};
        megapdf_text_run_get(t, i, &r);
        out.push_back(Box{r.object_index, show(run_string(t, i, MEGAPDF_TEXT_RUN_BOX_ID)), show(run_string(t, i, MEGAPDF_TEXT_RUN_BOX_FONT)),
                          r.font_size, r.bounds, show(run_string(t, i, MEGAPDF_TEXT_RUN_TEXT))});
    }
    megapdf_text_free(t);
    return out;
}

void test_whiteouts_and_text_boxes(const std::string& fixtures) {
    // Whiteouts, and detach/restore/discard around them.
    megapdf_detached* held_across_the_close = nullptr;   // declared out here so it outlives the Doc
    {
        Doc d(fixtures + "/fixture.pdf");
        Page p(d.doc, 0);
        if (!p.page) { check(false, "fixture.pdf page loads for whiteouts"); return; }
        check(whiteouts_of(p.page).empty(), "no whiteouts to start");
        const int before = FPDFPage_CountObjects_via_bounds_probe(p.page);
        const megapdf_rect area{100, 500, 200, 540};
        int index = -1;
        check(megapdf_add_whiteout(p.page, &area, &index) == MEGAPDF_OK, "whiteout added");
        check(index == before, "whiteout is appended at the end", std::to_string(index) + " vs " + std::to_string(before));
        auto w = whiteouts_of(p.page);
        check(w.size() == 1 && w[0].object_index == index && rect_close(w[0].bounds, area, 0.01), "whiteout listed with its bounds",
              w.empty() ? "none" : rect_str(w[0].bounds));

        megapdf_detached* held = megapdf_detach_object(p.page, index);
        check(held != nullptr, "whiteout detaches");
        check(whiteouts_of(p.page).empty(), "detached whiteout is off the page");
        check(megapdf_restore_object(p.page, held, index) == MEGAPDF_OK, "whiteout restores");
        w = whiteouts_of(p.page);
        check(w.size() == 1 && rect_close(w[0].bounds, area, 0.01), "restored whiteout is back where it was");

        held = megapdf_detach_object(p.page, index);
        megapdf_discard_detached(held);
        check(whiteouts_of(p.page).empty(), "discarded whiteout stays gone");
        check(megapdf_detach_object(p.page, 9999) == nullptr, "detaching a missing index fails cleanly");
        check(megapdf_detach_object(nullptr, 0) == nullptr && megapdf_restore_object(p.page, nullptr, 0) == MEGAPDF_ERR_ARGUMENT, "null detached handles are rejected");
        megapdf_discard_detached(nullptr);

        // A detached object still held when the document closes: the core destroys the objects
        // it holds and leaves the handle valid, so the discard below is still owed (#551 — it
        // used to free the handle here, which made that discard a use-after-free, #549).
        megapdf_add_whiteout(p.page, &area, &index);
        held_across_the_close = megapdf_detach_object(p.page, index);
        check(held_across_the_close != nullptr, "second whiteout detaches for the close test");
    }
    check(megapdf_detached_count(held_across_the_close) == 0, "a detached handle outlives its document holding nothing");
    megapdf_discard_detached(held_across_the_close);
    // Text boxes: add, list, find, move, restyle, remove.
    {
        Doc d(fixtures + "/fixture.pdf");
        Page p(d.doc, 1);
        if (!p.page) { check(false, "fixture.pdf page 2 loads for text boxes"); return; }
        auto hello = utf16("Hello box"), id = utf16("text:core-1");
        int index = -1;
        check(megapdf_add_text_box(p.page, -1, hello.data(), "Helvetica", 12, 100, 300, id.data(), &index) == MEGAPDF_OK, "text box added");
        auto boxes = boxes_of(p.page);
        check(boxes.size() == 1, "one text box listed", std::to_string(boxes.size()));
        if (boxes.size() == 1) {
            check(boxes[0].object_index == index && boxes[0].id == "text:core-1" && boxes[0].font == "Helvetica" && close_to(boxes[0].size, 12) &&
                      boxes[0].text == "Hello box",
                  "box carries id, face, size and text", boxes[0].id + "/" + boxes[0].font + "/" + boxes[0].text);
            check(close_to(boxes[0].bounds.left, 100, 1.0) && boxes[0].bounds.bottom < 300 && boxes[0].bounds.bottom > 295 && boxes[0].bounds.top > 300,
                  "baseline sits on the requested point", rect_str(boxes[0].bounds));
        }
        check(megapdf_find_text_box(p.page, id.data()) == index, "find by id");
        check(megapdf_object_type(p.page, index) == 1 && megapdf_object_type(p.page, 9999) == -1 && megapdf_object_type(nullptr, 0) == -1,
              "object type answers text for the box and -1 for a bad index");
        auto nope = utf16("text:nope");
        check(megapdf_find_text_box(p.page, nope.data()) == -1, "find of a missing id is -1");

        check(megapdf_move_text_box(p.page, index, 150, 400) == MEGAPDF_OK, "move returns OK");
        megapdf_rect b{};
        check(megapdf_object_bounds(p.page, index, &b) == MEGAPDF_OK && close_to(b.left, 150, 0.01) && close_to(b.bottom, 400, 0.01),
              "moved box has its bottom-left on the target", rect_str(b));

        // Restyle (#45): detach the old object, insert the new one at the same index
        // anchored on the old bottom-left, same id — grows upward, keeps the corner.
        megapdf_detached* old = megapdf_detach_object(p.page, index);
        check(old != nullptr, "old box detaches for restyle");
        check(megapdf_restyle_text_box(p.page, index, hello.data(), "Times-Roman", 18, b.left, b.bottom, id.data()) == MEGAPDF_OK, "restyle returns OK");
        boxes = boxes_of(p.page);
        check(boxes.size() == 1 && boxes[0].id == "text:core-1" && boxes[0].font == "Times-Roman" && close_to(boxes[0].size, 18), "restyled box keeps its id and records the new face");
        if (boxes.size() == 1) {
            check(close_to(boxes[0].bounds.left, b.left, 0.05) && close_to(boxes[0].bounds.bottom, b.bottom, 0.05) && boxes[0].bounds.top > b.top,
                  "restyled box keeps its corner and grows upward", rect_str(boxes[0].bounds) + " vs " + rect_str(b));
        }
        // Undo: detach the restyled one, restore the original.
        megapdf_detached* restyled = megapdf_detach_object(p.page, index);
        check(megapdf_restore_object(p.page, old, index) == MEGAPDF_OK, "original restores after restyle");
        boxes = boxes_of(p.page);
        check(boxes.size() == 1 && boxes[0].font == "Helvetica" && close_to(boxes[0].size, 12) && close_to(boxes[0].bounds.bottom, b.bottom, 0.05),
              "restored original is byte-identical in what it reports");
        megapdf_discard_detached(restyled);

        check(megapdf_remove_text_box(p.page, id.data()) == MEGAPDF_OK, "remove by id");
        check(boxes_of(p.page).empty(), "box is gone");
        check(megapdf_remove_text_box(p.page, id.data()) == MEGAPDF_OK, "removing an already-gone box is fine");
        check(megapdf_add_text_box(p.page, -1, hello.data(), "Comic Sans", 12, 100, 300, id.data(), &index) == MEGAPDF_ERR_ARGUMENT, "a face outside the three is rejected");
        auto empty = utf16("");
        check(megapdf_add_text_box(p.page, -1, empty.data(), "Helvetica", 12, 100, 300, id.data(), &index) == MEGAPDF_ERR_ARGUMENT, "empty text is rejected");
    }
    // Legacy boxes with no id answer to the derived handle, uniquely.
    {
        Doc d(fixtures + "/textbox.pdf");
        Page p(d.doc, 0);
        if (!p.page) { check(false, "textbox.pdf page loads"); return; }
        auto boxes = boxes_of(p.page);
        int untagged = -1, untagged2 = -1;
        for (const auto& bx : boxes) if (bx.id.empty()) { if (untagged < 0) untagged = bx.object_index; else untagged2 = bx.object_index; }
        check(untagged >= 0 && untagged2 >= 0, "textbox.pdf has two legacy boxes");
        auto handle = utf16(("text:untagged#" + std::to_string(untagged)).c_str());
        check(megapdf_find_text_box(p.page, handle.data()) == untagged, "the derived handle finds the legacy box");
        check(megapdf_remove_text_box(p.page, handle.data()) == MEGAPDF_OK, "legacy box removed by its handle");
        auto after = boxes_of(p.page);
        check(after.size() == boxes.size() - 1, "exactly one box was removed", std::to_string(after.size()));
        auto tagged = utf16("text:fixture-1");
        check(megapdf_find_text_box(p.page, tagged.data()) >= 0, "the tagged box is still there");
    }
    // Crop space: text lands where asked on the cropped page.
    {
        Doc d(fixtures + "/cropped.pdf");
        Page p(d.doc, 0);
        if (!p.page) { check(false, "cropped.pdf page loads for text boxes"); return; }
        auto text = utf16("Cropped"), id = utf16("text:crop");
        int index = -1;
        megapdf_add_text_box(p.page, -1, text.data(), "Courier", 10, 40, 60, id.data(), &index);
        auto boxes = boxes_of(p.page);
        check(boxes.size() == 1 && close_to(boxes[0].bounds.left, 40, 1.0) && boxes[0].bounds.bottom < 60 && boxes[0].bounds.top > 60,
              "text box on a cropped page reads back in crop space", boxes.empty() ? "none" : rect_str(boxes[0].bounds));
    }
    check(megapdf_add_whiteout(nullptr, nullptr, nullptr) == MEGAPDF_ERR_ARGUMENT, "whiteout rejects null");
    check(megapdf_whiteouts(nullptr, nullptr, 0) == 0, "whiteouts of null is 0");
    check(megapdf_find_text_box(nullptr, nullptr) == -1, "find on null is -1");
}

// --------------------------------------------------------------------------
// Contract 6 (#110): save, flatten and images.

int collect(void* ctx, const void* data, size_t size) {
    auto* out = static_cast<std::vector<unsigned char>*>(ctx);
    out->insert(out->end(), static_cast<const unsigned char*>(data), static_cast<const unsigned char*>(data) + size);
    return 1;
}

int refuse(void*, const void*, size_t) { return 0; }

// #126: with MEGAPDF_SAVED_DIR set, a document a test saves is also written to
// <dir>/<test>-<n>.pdf, so CI can run qpdf --check over what the core writes; reopening
// it in PDFium only proves PDFium can read its own output. Unset, this does nothing.
void keep_saved(const char* test, const std::vector<unsigned char>& bytes) {
    static const char* dir = std::getenv("MEGAPDF_SAVED_DIR");
    if (dir == nullptr || *dir == 0 || bytes.empty()) return;
    static std::map<std::string, int> counts;
    const std::string path = std::string(dir) + "/" + test + "-" + std::to_string(++counts[test]) + ".pdf";
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    out.close();
    check(out.good(), "a saved document is kept for the qpdf check", path);
}

// A one-page PDF drawing a raw RGB image of `px` × `px` at `pt` × `pt` points.
std::vector<unsigned char> image_pdf(int px, double pt) {
    std::string pdf = "%PDF-1.4\n";
    std::vector<size_t> offsets;
    auto add = [&](const std::string& body) { offsets.push_back(pdf.size()); pdf += std::to_string(offsets.size()) + " 0 obj\n" + body + "\nendobj\n"; };
    add("<< /Type /Catalog /Pages 2 0 R >>");
    add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Resources << /XObject << /Im1 4 0 R >> >> /Contents 5 0 R >>");
    std::string pixels(static_cast<size_t>(px) * px * 3, '\0');
    for (size_t i = 0; i < pixels.size(); i += 3) { pixels[i] = static_cast<char>(40); pixels[i + 1] = static_cast<char>(80); pixels[i + 2] = static_cast<char>(200); }
    add("<< /Type /XObject /Subtype /Image /Width " + std::to_string(px) + " /Height " + std::to_string(px) +
        " /ColorSpace /DeviceRGB /BitsPerComponent 8 /Length " + std::to_string(pixels.size()) + " >>\nstream\n" + pixels + "\nendstream");
    char content[128];
    std::snprintf(content, sizeof content, "q %.0f 0 0 %.0f 100 600 cm /Im1 Do Q", pt, pt);
    add("<< /Length " + std::to_string(std::strlen(content)) + " >>\nstream\n" + content + "\nendstream");
    const size_t xref = pdf.size();
    pdf += "xref\n0 " + std::to_string(offsets.size() + 1) + "\n0000000000 65535 f \n";
    for (size_t off : offsets) { char line[32]; std::snprintf(line, sizeof line, "%010zu 00000 n \n", off); pdf += line; }
    pdf += "trailer\n<< /Size " + std::to_string(offsets.size() + 1) + " /Root 1 0 R >>\nstartxref\n" + std::to_string(xref) + "\n%%EOF\n";
    return std::vector<unsigned char>(pdf.begin(), pdf.end());
}

// #593: `pages` pages, each drawing `per_page` raw RGB images of `px` × `px` at `pt` × `pt`
// points, every image its own XObject (so each is stored at px × px × 3 bytes).
std::vector<unsigned char> images_pdf(int pages, int px, double pt, int per_page = 1) {
    std::string pdf = "%PDF-1.4\n";
    std::vector<size_t> offsets;
    auto add = [&](const std::string& body) { offsets.push_back(pdf.size()); pdf += std::to_string(offsets.size()) + " 0 obj\n" + body + "\nendobj\n"; };
    const int stride = 2 + per_page;   // page, its images, its content
    auto page_obj = [&](int k) { return 3 + k * stride; };
    add("<< /Type /Catalog /Pages 2 0 R >>");
    std::string kids;
    for (int k = 0; k < pages; k++) kids += std::to_string(page_obj(k)) + " 0 R ";
    add("<< /Type /Pages /Kids [" + kids + "] /Count " + std::to_string(pages) + " >>");
    std::string pixels(static_cast<size_t>(px) * px * 3, '\0');
    for (size_t i = 0; i < pixels.size(); i += 3) { pixels[i] = static_cast<char>(40); pixels[i + 1] = static_cast<char>(80); pixels[i + 2] = static_cast<char>(200); }
    for (int k = 0; k < pages; k++) {
        std::string xobjects;
        std::string content;
        for (int i = 0; i < per_page; i++) {
            xobjects += "/Im" + std::to_string(i + 1) + " " + std::to_string(page_obj(k) + 1 + i) + " 0 R ";
            char draw[128];
            std::snprintf(draw, sizeof draw, "q %.0f 0 0 %.0f %d 600 cm /Im%d Do Q ", pt, pt, 100 + i * 150, i + 1);
            content += draw;
        }
        add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Resources << /XObject << " + xobjects + ">> >> /Contents " +
            std::to_string(page_obj(k) + 1 + per_page) + " 0 R >>");
        for (int i = 0; i < per_page; i++) {
            add("<< /Type /XObject /Subtype /Image /Width " + std::to_string(px) + " /Height " + std::to_string(px) +
                " /ColorSpace /DeviceRGB /BitsPerComponent 8 /Length " + std::to_string(pixels.size()) + " >>\nstream\n" + pixels + "\nendstream");
        }
        add("<< /Length " + std::to_string(content.size()) + " >>\nstream\n" + content + "\nendstream");
    }
    const size_t xref = pdf.size();
    pdf += "xref\n0 " + std::to_string(offsets.size() + 1) + "\n0000000000 65535 f \n";
    for (size_t off : offsets) { char line[32]; std::snprintf(line, sizeof line, "%010zu 00000 n \n", off); pdf += line; }
    pdf += "trailer\n<< /Size " + std::to_string(offsets.size() + 1) + " /Root 1 0 R >>\nstartxref\n" + std::to_string(xref) + "\n%%EOF\n";
    return std::vector<unsigned char>(pdf.begin(), pdf.end());
}

// A real 8×8 JPEG, so the replace path exercises PDFium's DCT loader.
const unsigned char kTinyJpeg[] = {
    0xff, 0xd8, 0xff, 0xe0, 0x00, 0x10, 0x4a, 0x46, 0x49, 0x46, 0x00, 0x01, 0x01, 0x00, 0x00, 0x01,
    0x00, 0x01, 0x00, 0x00, 0xff, 0xdb, 0x00, 0x43, 0x00, 0x10, 0x0b, 0x0c, 0x0e, 0x0c, 0x0a, 0x10,
    0x0e, 0x0d, 0x0e, 0x12, 0x11, 0x10, 0x13, 0x18, 0x28, 0x1a, 0x18, 0x16, 0x16, 0x18, 0x31, 0x23,
    0x25, 0x1d, 0x28, 0x3a, 0x33, 0x3d, 0x3c, 0x39, 0x33, 0x38, 0x37, 0x40, 0x48, 0x5c, 0x4e, 0x40,
    0x44, 0x57, 0x45, 0x37, 0x38, 0x50, 0x6d, 0x51, 0x57, 0x5f, 0x62, 0x67, 0x68, 0x67, 0x3e, 0x4d,
    0x71, 0x79, 0x70, 0x64, 0x78, 0x5c, 0x65, 0x67, 0x63, 0xff, 0xdb, 0x00, 0x43, 0x01, 0x11, 0x12,
    0x12, 0x18, 0x15, 0x18, 0x2f, 0x1a, 0x1a, 0x2f, 0x63, 0x42, 0x38, 0x42, 0x63, 0x63, 0x63, 0x63,
    0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63,
    0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63,
    0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0xff, 0xc0,
    0x00, 0x11, 0x08, 0x00, 0x08, 0x00, 0x08, 0x03, 0x01, 0x22, 0x00, 0x02, 0x11, 0x01, 0x03, 0x11,
    0x01, 0xff, 0xc4, 0x00, 0x1f, 0x00, 0x00, 0x01, 0x05, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09,
    0x0a, 0x0b, 0xff, 0xc4, 0x00, 0xb5, 0x10, 0x00, 0x02, 0x01, 0x03, 0x03, 0x02, 0x04, 0x03, 0x05,
    0x05, 0x04, 0x04, 0x00, 0x00, 0x01, 0x7d, 0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21,
    0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07, 0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xa1, 0x08, 0x23,
    0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0, 0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0a, 0x16, 0x17,
    0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a,
    0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a,
    0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a,
    0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99,
    0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7,
    0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5,
    0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1,
    0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa, 0xff, 0xc4, 0x00, 0x1f, 0x01, 0x00, 0x03,
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
    0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0xff, 0xc4, 0x00, 0xb5, 0x11, 0x00,
    0x02, 0x01, 0x02, 0x04, 0x04, 0x03, 0x04, 0x07, 0x05, 0x04, 0x04, 0x00, 0x01, 0x02, 0x77, 0x00,
    0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71, 0x13,
    0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0, 0x15,
    0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26, 0x27,
    0x28, 0x29, 0x2a, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49,
    0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69,
    0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88,
    0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6,
    0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4,
    0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe2,
    0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9,
    0xfa, 0xff, 0xda, 0x00, 0x0c, 0x03, 0x01, 0x00, 0x02, 0x11, 0x03, 0x11, 0x00, 0x3f, 0x00, 0xc8,
    0xa2, 0x8a, 0x2b, 0xe8, 0x0e, 0x13, 0xff, 0xd9
};

int fake_encode(void* ctx, const unsigned char*, int w, int h, double quality, unsigned char** out, size_t* len) {
    auto* calls = static_cast<std::vector<std::string>*>(ctx);
    calls->push_back(std::to_string(w) + "x" + std::to_string(h) + "@" + std::to_string(quality));
    *out = const_cast<unsigned char*>(kTinyJpeg);
    *len = sizeof kTinyJpeg;
    return 1;
}

void test_save_flatten_images(const std::string& fixtures) {
    // Save: bytes come back through the callback and reopen; an edit survives.
    {
        Doc d(fixtures + "/fixture.pdf");
        if (!d.doc) { check(false, "fixture.pdf opens for save"); return; }
        std::vector<unsigned char> out;
        check(megapdf_save(d.doc, collect, &out) == MEGAPDF_OK, "save returns OK");
        keep_saved("save", out);
        check(out.size() > 4 && std::string(out.begin(), out.begin() + 4) == "%PDF", "saved bytes are a PDF", std::to_string(out.size()));
        megapdf_document* again = megapdf_open(out.data(), out.size(), nullptr);
        check(again != nullptr && megapdf_page_count(again) == 2, "saved document reopens with 2 pages");
        megapdf_close(again);

        Page p(d.doc, 0);
        const megapdf_rect area{100, 500, 200, 540};
        int index = -1;
        megapdf_add_whiteout(p.page, &area, &index);
        out.clear();
        check(megapdf_save(d.doc, collect, &out) == MEGAPDF_OK, "save after an edit returns OK");
        keep_saved("save", out);
        again = megapdf_open(out.data(), out.size(), nullptr);
        if (again) {
            Page rp(again, 0);
            check(rp.page && whiteouts_of(rp.page).size() == 1, "the whiteout survives save and reopen");
        } else {
            check(false, "edited document reopens");
        }
        megapdf_close(again);
        check(megapdf_save(d.doc, refuse, nullptr) == MEGAPDF_ERR_PDFIUM, "a refusing callback fails the save");
        check(megapdf_save(nullptr, collect, &out) == MEGAPDF_ERR_ARGUMENT && megapdf_save(d.doc, nullptr, nullptr) == MEGAPDF_ERR_ARGUMENT, "save rejects nulls");
    }
    // Flatten: stamps and fields bake into content; the text is still there.
    {
        Doc d(fixtures + "/stamped.pdf");
        Page p(d.doc, 0);
        if (!p.page) { check(false, "stamped.pdf page loads for flatten"); return; }
        check(stamps_of(p.page).ids.size() == 2, "two stamps before flatten");
        check(megapdf_flatten_all(d.doc) == MEGAPDF_OK, "flatten returns OK");
        // Flattening replaces the page's object tree; look through a fresh page handle.
        Page after(d.doc, 0);
        check(after.page && stamps_of(after.page).ids.empty(), "no stamp annotations after flatten", std::to_string(stamps_of(after.page).ids.size()));
        check(after.page && search(after.page, "interop").size() == 1, "the page text is still there after flatten");
        std::vector<unsigned char> out;
        check(megapdf_save(d.doc, collect, &out) == MEGAPDF_OK, "flattened document saves");
        keep_saved("flatten", out);
        megapdf_document* again = megapdf_open(out.data(), out.size(), nullptr);
        if (again) { Page rp(again, 0); check(rp.page && stamps_of(rp.page).ids.empty(), "flattened save has no stamps on reopen"); }
        megapdf_close(again);
    }
    // Flatten for print (#682): what would reach paper is baked in, and nothing else.
    {
        // Three solid-block stamps on a blank page: Print (F 4), shown on screen only (F 0),
        // and Hidden (F 2).
        std::string pdf = "%PDF-1.4\n";
        std::vector<size_t> offsets;
        auto add = [&](const std::string& body) { offsets.push_back(pdf.size()); pdf += std::to_string(offsets.size()) + " 0 obj\n" + body + "\nendobj\n"; };
        const std::string ap = "0.13 0.19 0.56 rg 0 0 90 60 re f";
        add("<< /Type /Catalog /Pages 2 0 R >>");
        add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
        add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Annots [4 0 R 5 0 R 6 0 R] >>");
        add("<< /Type /Annot /Subtype /Stamp /Rect [100 500 190 560] /F 4 /MegaPDF_Id (sig:print) /AP << /N 7 0 R >> >>");
        add("<< /Type /Annot /Subtype /Stamp /Rect [300 500 390 560] /F 0 /MegaPDF_Id (sig:screen) /AP << /N 7 0 R >> >>");
        add("<< /Type /Annot /Subtype /Stamp /Rect [100 300 190 360] /F 2 /MegaPDF_Id (sig:hidden) /AP << /N 7 0 R >> >>");
        add("<< /Type /XObject /Subtype /Form /BBox [0 0 90 60] /Length " + std::to_string(ap.size()) + " >>\nstream\n" + ap + "\nendstream");
        const size_t xref = pdf.size();
        pdf += "xref\n0 " + std::to_string(offsets.size() + 1) + "\n0000000000 65535 f \n";
        for (size_t off : offsets) { char line[32]; std::snprintf(line, sizeof line, "%010zu 00000 n \n", off); pdf += line; }
        pdf += "trailer\n<< /Size " + std::to_string(offsets.size() + 1) + " /Root 1 0 R >>\nstartxref\n" + std::to_string(xref) + "\n%%EOF\n";
        const std::vector<unsigned char> bytes(pdf.begin(), pdf.end());

        constexpr int W = 612, H = 792;
        auto render = [&](megapdf_document* doc) {
            std::vector<unsigned char> px(static_cast<size_t>(W) * H * 4);
            Page pg(doc, 0);
            if (!pg.page || megapdf_render(pg.page, px.data(), W, H, W * 4, MEGAPDF_RENDER_BGRA) != MEGAPDF_OK) px.clear();
            return px;
        };
        // Blue ground-truth test: a block pixel is not white.
        auto inked = [&](const std::vector<unsigned char>& px, double x, double y) {
            if (px.empty()) return false;
            const size_t at = (static_cast<size_t>(H - 1 - static_cast<int>(y)) * W + static_cast<size_t>(x)) * 4;
            return px[at] < 200;  // B channel of a blue block is 0x8f; white is 0xff
        };
        megapdf_document* orig = megapdf_open(bytes.data(), bytes.size(), nullptr);
        megapdf_document* flat = megapdf_open(bytes.data(), bytes.size(), nullptr);
        megapdf_document* display = megapdf_open(bytes.data(), bytes.size(), nullptr);
        if (!orig || !flat || !display) {
            check(false, "#682 the three-stamp page opens");
        } else {
            const auto before = render(orig);
            check(inked(before, 145, 530) && inked(before, 345, 530) && !inked(before, 145, 330),
                  "#682 on screen the Print and the F 0 stamp show and the hidden one does not");
            check(megapdf_flatten_all_for_print(flat) == MEGAPDF_OK, "#682 flatten for print returns OK");
            const auto after = render(flat);
            check(inked(after, 145, 530), "#682 the stamp with the Print flag is baked into the page");
            check(!inked(after, 345, 530), "#682 a stamp without the Print flag is not baked in (it would not print)");
            check(!inked(after, 145, 330), "#682 a hidden stamp is not baked in");
            {
                Page pg(flat, 0);
                check(pg.page && stamps_of(pg.page).ids.empty(), "#682 no stamp annotations are left after flatten for print");
            }
            // The existing function is unchanged: it bakes in what is visible, the F 0 stamp included.
            check(megapdf_flatten_all(display) == MEGAPDF_OK, "#682 flatten_all still returns OK");
            const auto shown = render(display);
            check(inked(shown, 145, 530) && inked(shown, 345, 530) && !inked(shown, 145, 330),
                  "#682 megapdf_flatten_all still flattens to the screen view");
            // The document it was not called on keeps its annotations.
            Page pg(orig, 0);
            check(pg.page && stamps_of(pg.page).ids.size() == 3, "#682 the unflattened document keeps its three stamps");
        }
        megapdf_close(orig);
        megapdf_close(flat);
        megapdf_close(display);
        check(megapdf_flatten_all_for_print(nullptr) == MEGAPDF_ERR_ARGUMENT, "#682 flatten for print rejects null");
    }
    {
        Doc d(fixtures + "/forms.pdf");
        Page p(d.doc, 0);
        megapdf_form_fields* f = megapdf_form_fields_load(p.page);
        check(megapdf_form_field_count(f) == 1, "one field before flatten");
        megapdf_form_fields_free(f);
        check(megapdf_flatten_all(d.doc) == MEGAPDF_OK, "forms.pdf flattens");
        Page after(d.doc, 0);
        f = megapdf_form_fields_load(after.page);
        check(megapdf_form_field_count(f) == 0, "no fields after flatten", std::to_string(megapdf_form_field_count(f)));
        megapdf_form_fields_free(f);
    }
    // Images: list, render at a size, replace with a JPEG, and the shrink rules.
    {
        auto bytes = image_pdf(64, 20);   // 64 px drawn at 20 pt: oversized (target 42 px), 12,288 bytes stored
        megapdf_document* d = megapdf_open(bytes.data(), bytes.size(), nullptr);
        check(d != nullptr, "image pdf opens");
        if (!d) return;
        megapdf_images* imgs = megapdf_images_load(d);
        check(megapdf_image_count(imgs) == 1, "one image listed", std::to_string(megapdf_image_count(imgs)));
        megapdf_image_info info{};
        megapdf_image_get(imgs, 0, &info);
        check(info.page_index == 0 && info.pixel_width == 64 && info.pixel_height == 64 && close_to(info.display_width, 20) &&
                  close_to(info.display_height, 20) && info.stored_bytes == 64 * 64 * 3,
              "image info reports pixel, display and stored sizes",
              std::to_string(info.pixel_width) + " " + std::to_string(info.display_width) + " " + std::to_string(info.stored_bytes));
        megapdf_images_free(imgs);

        megapdf_image* rendered = megapdf_render_image(d, 0, info.object_index, 16, 12);
        check(rendered && megapdf_image_width(rendered) == 16 && megapdf_image_height(rendered) == 12, "image renders at the requested size");
        if (rendered) {
            std::vector<unsigned char> px(megapdf_image_pixels(rendered, nullptr, 0));
            megapdf_image_pixels(rendered, px.data(), px.size());
            check(px.size() == 16 * 12 * 4 && px[0] > 150 && px[2] < 100, "rendered pixels are the blue the image holds", std::to_string(px[0]) + "," + std::to_string(px[1]) + "," + std::to_string(px[2]));
        }
        megapdf_image_free(rendered);
        check(megapdf_render_image(d, 0, 9999, 8, 8) == nullptr, "rendering a non-image fails cleanly");

        std::vector<std::string> calls;
        int replaced = -1;
        check(megapdf_shrink_images(d, fake_encode, nullptr, &calls, &replaced) == MEGAPDF_OK, "shrink returns OK");
        check(replaced == 1, "the oversized image was replaced", std::to_string(replaced));
        check(calls.size() == 1 && calls[0] == "42x42@0.750000", "encoder asked for 150 dpi of the placed size at quality 0.75", calls.empty() ? "no calls" : calls[0]);
        imgs = megapdf_images_load(d);
        megapdf_image_get(imgs, 0, &info);
        check(megapdf_image_count(imgs) == 1 && info.pixel_width == 8 && info.pixel_height == 8 && info.stored_bytes == static_cast<long long>(sizeof kTinyJpeg),
              "the image now holds the JPEG", std::to_string(info.pixel_width) + " " + std::to_string(info.stored_bytes));
        megapdf_images_free(imgs);
        // Shrinking again finds nothing worth doing: 632 bytes is under the 8 KB floor.
        calls.clear();
        megapdf_shrink_images(d, fake_encode, nullptr, &calls, &replaced);
        check(replaced == 0 && calls.empty(), "a second shrink leaves the small JPEG alone");
        std::vector<unsigned char> out;
        check(megapdf_save(d, collect, &out) == MEGAPDF_OK && out.size() < bytes.size(), "the shrunk document saves smaller",
              std::to_string(out.size()) + " vs " + std::to_string(bytes.size()));
        keep_saved("shrink-images", out);
        megapdf_close(d);

        // Not worth touching: right-sized and small.
        auto small = image_pdf(32, 216);   // 32 px over 3 inches: not oversized, 3 KB stored
        d = megapdf_open(small.data(), small.size(), nullptr);
        calls.clear();
        megapdf_shrink_images(d, fake_encode, nullptr, &calls, &replaced);
        check(replaced == 0 && calls.empty(), "a small right-sized image is skipped");
        check(megapdf_replace_image_jpeg(d, 0, 9999, kTinyJpeg, sizeof kTinyJpeg) == MEGAPDF_ERR_ARGUMENT, "replacing a non-image is an argument error");
        megapdf_close(d);
    }
    check(megapdf_flatten_all(nullptr) == MEGAPDF_ERR_ARGUMENT, "flatten rejects null");
    check(megapdf_images_load(nullptr) == nullptr && megapdf_image_count(nullptr) == 0, "images of null");
    check(megapdf_shrink_images(nullptr, fake_encode, nullptr, nullptr, nullptr) == MEGAPDF_ERR_ARGUMENT, "shrink rejects null");
}

// --------------------------------------------------------------------------
// Contract 7 (#111): render policy. The size assertions are RenderLimitsTests
// (#93/#94) moved here; the corpus banner (33,408 × 22,408 at 300% on a 2× display)
// and the 66,944 × 9,528 strip are the documents that produced them.

void test_render() {
    int w = 0, h = 0;
    megapdf_render_size(4896, 6336, &w, &h);
    check(w == 4896 && h == 6336 && !megapdf_render_is_capped(4896, 6336), "ordinary pages are not touched", std::to_string(w) + "x" + std::to_string(h));
    megapdf_render_size(0, 0, &w, &h);
    check(w == 1 && h == 1, "a zero request becomes 1x1");

    megapdf_render_size(33408, 22408, &w, &h);
    check(megapdf_render_is_capped(33408, 22408) == 1, "the corpus banner is capped");
    check(static_cast<long long>(w) * h <= MEGAPDF_RENDER_MAX_PIXELS && w <= MEGAPDF_RENDER_MAX_SIDE && h <= MEGAPDF_RENDER_MAX_SIDE,
          "the banner comes down to the megapixel budget", std::to_string(w) + "x" + std::to_string(h));
    check(close_to(static_cast<double>(w) / h, 33408.0 / 22408.0, 0.005), "the banner keeps its aspect ratio");

    megapdf_render_size(66944, 9528, &w, &h);
    check(megapdf_render_is_capped(66944, 9528) == 1 && w <= MEGAPDF_RENDER_MAX_SIDE && h <= MEGAPDF_RENDER_MAX_SIDE &&
              static_cast<long long>(w) * h <= MEGAPDF_RENDER_MAX_PIXELS && w >= 14000,
          "a very wide strip is bound by the side limit", std::to_string(w) + "x" + std::to_string(h));
    check(close_to(static_cast<double>(w) / h, 66944.0 / 9528.0, 0.005), "the strip keeps its aspect ratio");

    int w2 = 0, h2 = 0, w3 = 0, h3 = 0;
    megapdf_render_size(33408 * 2.0 / 3.0, 22408 * 2.0 / 3.0, &w2, &h2);
    megapdf_render_size(33408, 22408, &w3, &h3);
    check(std::abs(w2 - w3) <= 1 && std::abs(h2 - h3) <= 1, "the capped size is the same for every zoom past the cap");
}

void test_render_page(const std::string& fixtures) {
    Doc d(fixtures + "/forms.pdf");
    Page p(d.doc, 0);
    if (!p.page) { check(false, "forms.pdf page loads for render"); return; }
    const int w = 153, h = 198;   // a quarter of Letter
    std::vector<unsigned char> bgra(static_cast<size_t>(w) * h * 4, 0);
    check(megapdf_render(p.page, bgra.data(), w, h, w * 4, MEGAPDF_RENDER_BGRA) == MEGAPDF_OK, "render returns OK");
    size_t white = 0, ink = 0;
    for (size_t i = 0; i < bgra.size(); i += 4) {
        if (bgra[i] == 0xFF && bgra[i + 1] == 0xFF && bgra[i + 2] == 0xFF) white++; else ink++;
        if (bgra[i + 3] != 0xFF) { check(false, "rendered pixels are opaque"); break; }
    }
    check(white > ink && ink > 50, "the page renders as mostly white with some ink", std::to_string(ink) + " ink pixels");

    // The checkbox widget draws through the form environment: click it, and the
    // region around its centre gains ink.
    megapdf_form_fields* f = megapdf_form_fields_load(p.page);
    megapdf_form_field field{};
    megapdf_form_field_get(f, 0, &field);
    megapdf_form_fields_free(f);
    auto ink_in_box = [&](const std::vector<unsigned char>& px) {
        size_t n = 0;
        const int x0 = static_cast<int>(field.bounds.left / 612.0 * w), x1 = static_cast<int>(field.bounds.right / 612.0 * w);
        const int y0 = static_cast<int>((792.0 - field.bounds.top) / 792.0 * h), y1 = static_cast<int>((792.0 - field.bounds.bottom) / 792.0 * h);
        for (int y = y0; y <= y1 && y < h; y++) for (int x = x0; x <= x1 && x < w; x++) {
            const unsigned char* q = &px[(static_cast<size_t>(y) * w + x) * 4];
            if (q[0] < 0x80 && q[1] < 0x80 && q[2] < 0x80) n++;
        }
        return n;
    };
    const size_t before = ink_in_box(bgra);
    megapdf_form_click(p.page, (field.bounds.left + field.bounds.right) / 2, (field.bounds.bottom + field.bounds.top) / 2);
    std::vector<unsigned char> after(bgra.size(), 0);
    megapdf_render(p.page, after.data(), w, h, w * 4, MEGAPDF_RENDER_BGRA);
    check(ink_in_box(after) > before, "a checked box draws its check through the form environment",
          std::to_string(before) + " -> " + std::to_string(ink_in_box(after)));

    // RGBA swaps the channel order; the white ground is white either way, and a
    // blue-ish pixel moves channels.
    std::vector<unsigned char> rgba(bgra.size(), 0);
    check(megapdf_render(p.page, rgba.data(), w, h, w * 4, MEGAPDF_RENDER_RGBA) == MEGAPDF_OK, "RGBA render returns OK");
    bool swapped_ok = true;
    for (size_t i = 0; i < bgra.size(); i += 4) {
        if (after[i] != rgba[i + 2] || after[i + 2] != rgba[i] || after[i + 1] != rgba[i + 1]) { swapped_ok = false; break; }
    }
    check(swapped_ok, "RGBA is BGRA with red and blue exchanged");

    // Refusals are status codes.
    check(megapdf_render(p.page, bgra.data(), 0, 10, 40, 0) == MEGAPDF_ERR_ARGUMENT, "a zero-width render is an argument error");
    check(megapdf_render(p.page, bgra.data(), 20000, 20000, 80000, 0) == MEGAPDF_ERR_ARGUMENT, "a raster past the clamp is refused, not attempted");
    check(megapdf_render(p.page, bgra.data(), w, h, w * 2, 0) == MEGAPDF_ERR_ARGUMENT, "a stride too small is an argument error");
    check(megapdf_render(nullptr, bgra.data(), w, h, w * 4, 0) == MEGAPDF_ERR_ARGUMENT && megapdf_render(p.page, nullptr, w, h, w * 4, 0) == MEGAPDF_ERR_ARGUMENT,
          "render rejects nulls");
}

// --------------------------------------------------------------------------
// Contract 7 (#509): the page tints, MEGAPDF_RENDER_SEPIA and MEGAPDF_RENDER_NIGHT.
//
// Pixel assertions, not goldens (docs/reading-mode-plan.md section 3 item 1 says so
// explicitly): what these flags promise is an arithmetic relation between an input colour
// and an output colour, and a golden file would pin a whole raster without ever saying
// which relation it was pinning. pagecolours.pdf is built for this in
// tools/gen_test_fixtures.py: rendered at 612x792 it is 1 pt to 1 px, every region is a
// flat known colour, and device y is 792 - pdf y.
//
// What these would catch if the post-pass were dropped from megapdf_render entirely --
// deleted, #ifdef'd out, lost in a merge, or left behind when the flag bits were
// renumbered: every assertion below that compares a tinted pixel against the plain one
// fails, because an untinted render returns the plain page for all three flag values.
// Concretely, the first four to go would be the white pixel (255,255,255 instead of the
// paper #F4ECD8 under sepia and #1A1A1A under night), the glyph pixel (still black under
// night instead of light), the black bar (still black under night), and the image pixel
// (unchanged instead of inverted). The suite cannot pass with the pass missing; nor can
// it pass with the pass present but applied before FPDF_FFLDraw, which is what the
// checkbox assertion at the end is for.

// Every pixel this fixture is built around, as device coordinates of a 1:1 612x792 render.
struct TintProbe { int x, y; };
constexpr int kTintW = 612, kTintH = 792;
constexpr TintProbe kBlackBar{172, 72};    // pdf (72,700)-(272,740), a solid 0,0,0 fill
constexpr TintProbe kWhiteGap{560, 40};    // bare page: nothing is drawn in that corner
constexpr TintProbe kBlueImage{172, 432};  // a 1x1 #1E5AC8 image over pdf (72,300)-(272,420)
constexpr TintProbe kPaleImage{400, 432};  // a 1x1 #F0F0F0 image over pdf (300,300)-(500,420)
constexpr TintProbe kBluePath{172, 612};   // the same colour again, as a vector fill

struct Rgb {
    int r = 0, g = 0, b = 0;
    bool operator==(const Rgb& o) const { return r == o.r && g == o.g && b == o.b; }
    std::string str() const { return std::to_string(r) + "," + std::to_string(g) + "," + std::to_string(b); }
};

// A BGRA render's pixel as r,g,b. The fourth byte is alpha and no tint may touch it.
Rgb pixel_at(const std::vector<unsigned char>& px, int x, int y) {
    const unsigned char* q = &px[(static_cast<size_t>(y) * kTintW + x) * 4];
    return Rgb{q[2], q[1], q[0]};
}

// Rec. 709, the weighting the night pass inverts; the tests judge "lighter" and "darker"
// by the same measure the implementation moves.
double luma(const Rgb& c) { return 0.2126 * c.r + 0.7152 * c.g + 0.0722 * c.b; }

void test_render_tints(const std::string& fixtures) {
    Doc d(fixtures + "/pagecolours.pdf");
    Page p(d.doc, 0);
    if (!p.page) { check(false, "pagecolours.pdf page loads"); return; }

    const size_t bytes = static_cast<size_t>(kTintW) * kTintH * 4;
    std::vector<unsigned char> plain(bytes, 0), sepia(bytes, 0), night(bytes, 0);
    const bool rendered =
        megapdf_render(p.page, plain.data(), kTintW, kTintH, kTintW * 4, MEGAPDF_RENDER_BGRA) == MEGAPDF_OK &&
        megapdf_render(p.page, sepia.data(), kTintW, kTintH, kTintW * 4,
                       MEGAPDF_RENDER_BGRA | MEGAPDF_RENDER_SEPIA) == MEGAPDF_OK &&
        megapdf_render(p.page, night.data(), kTintW, kTintH, kTintW * 4,
                       MEGAPDF_RENDER_BGRA | MEGAPDF_RENDER_NIGHT) == MEGAPDF_OK;
    check(rendered, "the fixture renders plain, sepia and night");
    if (!rendered) return;

    auto at = [&](const std::vector<unsigned char>& px, const TintProbe& probe) { return pixel_at(px, probe.x, probe.y); };

    // The fixture is only worth anything if it is the page it claims to be: if PDFium ever
    // draws it differently these coordinates stop meaning what the assertions below read
    // them as, and that must fail here rather than as a confusing tint failure.
    check(at(plain, kBlackBar) == (Rgb{0, 0, 0}), "plain: the black bar is pure black", at(plain, kBlackBar).str());
    check(at(plain, kWhiteGap) == (Rgb{255, 255, 255}), "plain: the ground is pure white", at(plain, kWhiteGap).str());
    check(at(plain, kBlueImage) == (Rgb{0x1E, 0x5A, 0xC8}), "plain: the image is the blue it carries", at(plain, kBlueImage).str());
    check(at(plain, kPaleImage) == (Rgb{0xF0, 0xF0, 0xF0}), "plain: the pale image is #F0F0F0", at(plain, kPaleImage).str());

    // ---- Sepia: white warms to paper, black stays black, contrast survives. ----

    check(at(sepia, kWhiteGap) == (Rgb{0xF4, 0xEC, 0xD8}), "sepia: white becomes the paper white #F4ECD8",
          at(sepia, kWhiteGap).str());
    check(at(sepia, kBlackBar) == (Rgb{0, 0, 0}), "sepia: black stays black", at(sepia, kBlackBar).str());
    // The paper is warm, not merely darker: red survives more than green, green more than blue.
    const Rgb paper = at(sepia, kWhiteGap);
    check(paper.r > paper.g && paper.g > paper.b, "sepia: the paper is warm, r > g > b", paper.str());

    // Contrast usable: ink on that paper must still be far enough from it to read. The
    // measure is WCAG's contrast ratio over sRGB relative luminance, which is the number a
    // reading mode is actually judged on -- 4.5:1 is AA for body text and 7:1 is AAA, and a
    // page colour that only just cleared AA would not be worth shipping.
    auto relative_luminance = [](const Rgb& c) {
        auto channel = [](int v) {
            const double s = v / 255.0;
            return s <= 0.03928 ? s / 12.92 : std::pow((s + 0.055) / 1.055, 2.4);
        };
        return 0.2126 * channel(c.r) + 0.7152 * channel(c.g) + 0.0722 * channel(c.b);
    };
    auto contrast = [&](const Rgb& a, const Rgb& b) {
        const double la = relative_luminance(a), lb = relative_luminance(b);
        return (std::max(la, lb) + 0.05) / (std::min(la, lb) + 0.05);
    };
    const double sepia_contrast = contrast(at(sepia, kBlackBar), at(sepia, kWhiteGap));
    check(sepia_contrast > 7.0, "sepia: ink on paper clears WCAG AAA (7:1) for body text",
          std::to_string(sepia_contrast) + ":1");
    // And nothing inverted on the way: sepia darkens, it never makes a dark thing light.
    check(luma(at(sepia, kBlackBar)) < luma(at(sepia, kBlueImage)) &&
              luma(at(sepia, kBlueImage)) < luma(at(sepia, kPaleImage)) &&
              luma(at(sepia, kPaleImage)) < luma(at(sepia, kWhiteGap)),
          "sepia: the page's light-to-dark ordering is unchanged");

    // ---- Night: luminance inverted, hue kept. ----

    check(at(night, kWhiteGap) == (Rgb{0x1A, 0x1A, 0x1A}), "night: white becomes #1A1A1A", at(night, kWhiteGap).str());
    const Rgb night_black = at(night, kBlackBar);
    check(night_black.r == night_black.g && night_black.g == night_black.b && night_black.r > 200,
          "night: black becomes a light grey", night_black.str());
    check(contrast(night_black, at(night, kWhiteGap)) > 7.0, "night: light ink on dark page clears 7:1",
          std::to_string(contrast(night_black, at(night, kWhiteGap))) + ":1");

    // Hue kept, not a flat invert. A flat 255-c invert of #1E5AC8 is #E1A537, an orange whose
    // red channel leads; the blue channel must still be the one that leads.
    const Rgb night_blue = at(night, kBlueImage);
    check(night_blue.b > night_blue.g && night_blue.g > night_blue.r,
          "night: the blue keeps its hue -- b > g > r, where a flat invert would give an orange",
          night_blue.str());
    check(!(night_blue == (Rgb{255 - 0x1E, 255 - 0x5A, 255 - 0xC8})),
          "night: the blue is not the flat RGB complement", night_blue.str());

    // The #168 decision, asserted so that changing it is deliberate: night inverts pictures
    // too. The pale image is a photograph's highlight and must come out dark -- a negative.
    // If someone later implements "leave images alone", this is the test that will say so.
    const Rgb night_pale = at(night, kPaleImage);
    check(luma(night_pale) < 64.0,
          "night: an image inverts too -- a #F0F0F0 photo highlight comes out dark (#168's accepted trade-off)",
          night_pale.str());
    check(!(night_pale == at(plain, kPaleImage)), "night: the image pixel is not left alone", night_pale.str());

    // And the reason that trade-off exists at all: a post-pass cannot tell a picture from a
    // path. The same colour drawn both ways comes out the same both ways, in every mode.
    check(at(plain, kBluePath) == at(plain, kBlueImage) && at(sepia, kBluePath) == at(sepia, kBlueImage) &&
              at(night, kBluePath) == at(night, kBlueImage),
          "a path and an image of one colour tint identically -- what FPDF_COLORSCHEME was rejected over");

    // ---- A real glyph: black text on white reads as light on dark. ----
    //
    // Found, not hard-coded: the darkest pixel of the 36 pt line, so this is a glyph
    // interior whatever PDFium's hinting does to the outline on this platform.
    int gx = 0, gy = 0, darkest = 1 << 20;
    for (int y = 130; y < 185; y++) {
        for (int x = 72; x < 420; x++) {
            const Rgb c = pixel_at(plain, x, y);
            if (c.r + c.g + c.b < darkest) { darkest = c.r + c.g + c.b; gx = x; gy = y; }
        }
    }
    const Rgb plain_glyph = pixel_at(plain, gx, gy);
    check(plain_glyph == (Rgb{0, 0, 0}), "the text band has a solid black glyph pixel",
          plain_glyph.str() + " at " + std::to_string(gx) + "," + std::to_string(gy));
    // Its background, a few rows above the line, is the white the glyph sits on.
    const Rgb plain_ground = pixel_at(plain, gx, 125);
    check(plain_ground == (Rgb{255, 255, 255}), "the text sits on white", plain_ground.str());

    const Rgb night_glyph = pixel_at(night, gx, gy), night_ground = pixel_at(night, gx, 125);
    check(luma(night_glyph) > luma(night_ground) + 100.0,
          "night: the black glyph is now lighter than the page it sits on -- light-on-dark",
          night_glyph.str() + " on " + night_ground.str());
    check(contrast(night_glyph, night_ground) > 7.0, "night: the inverted glyph still clears 7:1",
          std::to_string(contrast(night_glyph, night_ground)) + ":1");

    const Rgb sepia_glyph = pixel_at(sepia, gx, gy), sepia_ground = pixel_at(sepia, gx, 125);
    check(luma(sepia_glyph) < luma(sepia_ground), "sepia: the glyph is still darker than its page");
    check(contrast(sepia_glyph, sepia_ground) > 7.0, "sepia: the glyph on paper still clears 7:1",
          std::to_string(contrast(sepia_glyph, sepia_ground)) + ":1");

    // ---- The pass is a post-pass over the caller's buffer, in the caller's terms. ----

    // Alpha is not a colour channel: opaque before, opaque after.
    bool opaque = true;
    for (size_t i = 3; i < bytes && opaque; i += 4) opaque = night[i] == 0xFF && sepia[i] == 0xFF;
    check(opaque, "the tints leave alpha alone");

    // RGBA (Android's buffers) tints identically -- the luma weighting is per colour, not
    // per byte offset, so getting the channel order wrong here would weight red as blue.
    std::vector<unsigned char> night_rgba(bytes, 0);
    check(megapdf_render(p.page, night_rgba.data(), kTintW, kTintH, kTintW * 4,
                         MEGAPDF_RENDER_RGBA | MEGAPDF_RENDER_NIGHT) == MEGAPDF_OK,
          "night renders into an RGBA buffer");
    bool swapped_ok = true;
    for (size_t i = 0; i < bytes; i += 4) {
        if (night[i] != night_rgba[i + 2] || night[i + 2] != night_rgba[i] || night[i + 1] != night_rgba[i + 1] ||
            night[i + 3] != night_rgba[i + 3]) { swapped_ok = false; break; }
    }
    check(swapped_ok, "night in RGBA is night in BGRA with red and blue exchanged");

    // A row's padding past width * 4 is the caller's, and a post-pass must not walk into it.
    const int padded = kTintW * 4 + 64;
    std::vector<unsigned char> wide(static_cast<size_t>(padded) * kTintH, 0xAB);
    check(megapdf_render(p.page, wide.data(), kTintW, kTintH, padded,
                         MEGAPDF_RENDER_BGRA | MEGAPDF_RENDER_NIGHT) == MEGAPDF_OK,
          "night renders into a buffer with a padded stride");
    bool padding_kept = true, rows_match = true;
    for (int y = 0; y < kTintH; y++) {
        const unsigned char* row = &wide[static_cast<size_t>(y) * padded];
        if (std::memcmp(row, &night[static_cast<size_t>(y) * kTintW * 4], kTintW * 4) != 0) rows_match = false;
        for (int i = kTintW * 4; i < padded; i++) if (row[i] != 0xAB) padding_kept = false;
    }
    check(rows_match, "a padded stride tints to the same pixels");
    check(padding_kept, "the tint does not write into the row padding");

    // Both tints at once is the caller ORing two radio buttons together, and is refused
    // rather than silently resolved. The buffer is not touched on the way out.
    std::vector<unsigned char> untouched(bytes, 0x5A);
    check(megapdf_render(p.page, untouched.data(), kTintW, kTintH, kTintW * 4,
                         MEGAPDF_RENDER_SEPIA | MEGAPDF_RENDER_NIGHT) == MEGAPDF_ERR_ARGUMENT,
          "sepia and night together are an argument error");
    check(std::count(untouched.begin(), untouched.end(), 0x5A) == static_cast<std::ptrdiff_t>(bytes),
          "the refused render left the buffer alone");

    // The tint is a way of looking at the page, never a change to it: the plain render after
    // three tinted ones is the plain render from before them.
    std::vector<unsigned char> again(bytes, 0);
    megapdf_render(p.page, again.data(), kTintW, kTintH, kTintW * 4, MEGAPDF_RENDER_BGRA);
    check(again == plain, "a tinted render changes nothing for the next plain one");
}

// The tint goes after FPDF_FFLDraw, so a live form-field value is tinted with the rest of
// the page. This is the assertion that FPDF_COLORSCHEME could not have satisfied -- it has
// no FPDF_FFLDraw variant, so the check in a checked box would have stayed daylight-dark
// over a night page. forms.pdf, because it has the widget; test_render_page above already
// establishes that clicking the box puts ink in it.
void test_render_tint_over_form_fields(const std::string& fixtures) {
    Doc d(fixtures + "/forms.pdf");
    Page p(d.doc, 0);
    if (!p.page) { check(false, "forms.pdf page loads for the tint test"); return; }
    megapdf_form_fields* f = megapdf_form_fields_load(p.page);
    megapdf_form_field field{};
    megapdf_form_field_get(f, 0, &field);
    megapdf_form_fields_free(f);
    megapdf_form_click(p.page, (field.bounds.left + field.bounds.right) / 2,
                       (field.bounds.bottom + field.bounds.top) / 2);

    // The same 1:1 612x792 raster the tint tests use, so pixel_at's row stride is right.
    const int w = kTintW, h = kTintH;
    const size_t bytes = static_cast<size_t>(w) * h * 4;
    std::vector<unsigned char> plain(bytes, 0), night(bytes, 0);
    megapdf_render(p.page, plain.data(), w, h, w * 4, MEGAPDF_RENDER_BGRA);
    megapdf_render(p.page, night.data(), w, h, w * 4, MEGAPDF_RENDER_BGRA | MEGAPDF_RENDER_NIGHT);

    // The widget's box, in device pixels, and the darkest pixel the drawn check puts in it.
    const int x0 = static_cast<int>(field.bounds.left), x1 = static_cast<int>(field.bounds.right);
    const int y0 = static_cast<int>(792.0 - field.bounds.top), y1 = static_cast<int>(792.0 - field.bounds.bottom);
    int cx = 0, cy = 0, darkest = 1 << 20;
    for (int y = y0; y <= y1 && y < h; y++) {
        for (int x = x0; x <= x1 && x < w; x++) {
            const unsigned char* q = &plain[(static_cast<size_t>(y) * w + x) * 4];
            const int sum = q[0] + q[1] + q[2];
            if (sum < darkest) { darkest = sum; cx = x; cy = y; }
        }
    }
    check(darkest < 3 * 0x40, "the checked box draws dark ink through the form environment",
          std::to_string(darkest));
    const Rgb tinted = pixel_at(night, cx, cy);
    check(luma(tinted) > 150.0,
          "night: the form field's own ink is tinted with the page, not left in daylight colours "
          "(FPDF_FFLDraw runs before the post-pass)", tinted.str());
}

// Contract 7 (#514, docs/reading-mode-plan.md section 3 item 2): megapdf_render_clip renders ONE
// REGION of a page, scaled to fill the caller's buffer.
//
// pagecolours.pdf again, for the same reason the tint tests use it: at 612x792 it is 1 pt to 1 px
// and every region is a flat known colour at a known place, so a clip can be checked against the
// colour it must contain AND against the whole-page render's own pixels. Pixel assertions, not a
// golden: what this call promises is a mapping from a crop-space rectangle to a buffer, and the
// two ways that mapping goes wrong are a wrong offset (the clip shows the wrong part of the page)
// and a wrong scale (it shows the right part at the wrong magnification). Both are visible in a
// flat-colour fixture and neither would be named by a golden raster.
//
// What these catch if the placement arithmetic is wrong: the y flip is the one to worry about,
// because crop space counts up from the bottom and PDFium places the page's raster from the top.
// Getting it backwards puts the black bar's clip 648 px away from the bar, over bare page -- the
// "the bar's own clip is black" assertion fails outright rather than drifting.
void test_render_clip(const std::string& fixtures) {
    Doc d(fixtures + "/pagecolours.pdf");
    Page p(d.doc, 0);
    if (!p.page) { check(false, "pagecolours.pdf page loads for the clip test"); return; }

    const size_t whole_bytes = static_cast<size_t>(kTintW) * kTintH * 4;
    std::vector<unsigned char> whole(whole_bytes, 0);
    check(megapdf_render(p.page, whole.data(), kTintW, kTintH, kTintW * 4, MEGAPDF_RENDER_BGRA) == MEGAPDF_OK,
          "clip: the whole page renders first, to compare against");

    // The fixture's black bar: pdf (72,700)-(272,740), 200 x 40 pt. At 1:1 the clip's buffer is
    // 200 x 40 px and its top-left pixel is the whole render's (72, 792-740) = (72, 52).
    const megapdf_rect bar{72, 700, 272, 740};
    const int cw = 200, ch = 40;
    std::vector<unsigned char> clip(static_cast<size_t>(cw) * ch * 4, 0);
    check(megapdf_render_clip(p.page, &bar, clip.data(), cw, ch, cw * 4, MEGAPDF_RENDER_BGRA) == MEGAPDF_OK,
          "clip: a 200x40 pt window renders into a 200x40 buffer");
    auto clip_px = [&](const std::vector<unsigned char>& px, int w, int x, int y) {
        const unsigned char* q = &px[(static_cast<size_t>(y) * w + x) * 4];
        return Rgb{q[2], q[1], q[0]};
    };
    check(clip_px(clip, cw, cw / 2, ch / 2) == (Rgb{0, 0, 0}),
          "clip: the bar's own clip is black, so the window is where the rectangle said",
          clip_px(clip, cw, cw / 2, ch / 2).str());

    // And the same pixels the whole render has there. An integer translation of the device space,
    // so this is byte-for-byte, not approximate -- but judged as a worst-channel difference so a
    // failure says how far off it is rather than only that it differs.
    int worst = 0;
    for (int y = 0; y < ch; y++) {
        for (int x = 0; x < cw; x++) {
            const Rgb a = clip_px(clip, cw, x, y);
            const Rgb b = pixel_at(whole, 72 + x, 52 + y);
            worst = (std::max)(worst, (std::max)({std::abs(a.r - b.r), std::abs(a.g - b.g), std::abs(a.b - b.b)}));
        }
    }
    check(worst <= 1, "clip: at 1:1 the window is the whole render's own pixels for that rectangle",
          "worst channel difference " + std::to_string(worst));

    // Scale: the same 1 x 1 px blue image (pdf (72,300)-(272,420)) through a 20x zoom. A clip that
    // ignored the scale would fill the buffer with the page's top-left corner instead.
    const megapdf_rect blue{100, 340, 110, 350};
    const int zw = 200, zh = 200;
    std::vector<unsigned char> zoom(static_cast<size_t>(zw) * zh * 4, 0);
    check(megapdf_render_clip(p.page, &blue, zoom.data(), zw, zh, zw * 4, MEGAPDF_RENDER_BGRA) == MEGAPDF_OK,
          "clip: a 10x10 pt window renders into a 200x200 buffer (20x)");
    check(clip_px(zoom, zw, zw / 2, zh / 2) == (Rgb{0x1E, 0x5A, 0xC8}),
          "clip: a 20x zoom into the blue image is still the blue it carries",
          clip_px(zoom, zw, zw / 2, zh / 2).str());

    // A rectangle off the page edge is legal and is not clamped: the uncovered part stays the
    // white ground, which is what a block whose bounds touch the edge should look like.
    const megapdf_rect over{572, 762, 652, 842};   // 40 pt of page, 40 pt past both edges
    const int ow = 80, oh = 80;
    std::vector<unsigned char> off(static_cast<size_t>(ow) * oh * 4, 0);
    check(megapdf_render_clip(p.page, &over, off.data(), ow, oh, ow * 4, MEGAPDF_RENDER_BGRA) == MEGAPDF_OK,
          "clip: a rectangle reaching past the page edge is accepted");
    check(clip_px(off, ow, ow - 4, 4) == (Rgb{255, 255, 255}),
          "clip: the part no page covers is the white ground", clip_px(off, ow, ow - 4, 4).str());

    // The tint is the same post-pass, over the clip's own buffer.
    std::vector<unsigned char> night(static_cast<size_t>(cw) * ch * 4, 0);
    check(megapdf_render_clip(p.page, &bar, night.data(), cw, ch, cw * 4,
                              MEGAPDF_RENDER_BGRA | MEGAPDF_RENDER_NIGHT) == MEGAPDF_OK,
          "clip: night renders");
    check(luma(clip_px(night, cw, cw / 2, ch / 2)) > 150.0,
          "clip: night inverts the clip the same way it inverts a whole page",
          clip_px(night, cw, cw / 2, ch / 2).str());

    // Argument errors, each its own reason.
    std::vector<unsigned char> small(static_cast<size_t>(16) * 16 * 4, 0);
    check(megapdf_render_clip(nullptr, &bar, small.data(), 16, 16, 64, MEGAPDF_RENDER_BGRA) == MEGAPDF_ERR_ARGUMENT,
          "clip: a null page is refused");
    check(megapdf_render_clip(p.page, nullptr, small.data(), 16, 16, 64, MEGAPDF_RENDER_BGRA) == MEGAPDF_ERR_ARGUMENT,
          "clip: a null rectangle is refused");
    check(megapdf_render_clip(p.page, &bar, nullptr, 16, 16, 64, MEGAPDF_RENDER_BGRA) == MEGAPDF_ERR_ARGUMENT,
          "clip: a null buffer is refused");
    check(megapdf_render_clip(p.page, &bar, small.data(), 16, 16, 32, MEGAPDF_RENDER_BGRA) == MEGAPDF_ERR_ARGUMENT,
          "clip: a stride under width x 4 is refused");
    const megapdf_rect empty{72, 700, 72, 740};
    check(megapdf_render_clip(p.page, &empty, small.data(), 16, 16, 64, MEGAPDF_RENDER_BGRA) == MEGAPDF_ERR_ARGUMENT,
          "clip: an empty rectangle is refused");
    const megapdf_rect inverted{272, 740, 72, 700};
    check(megapdf_render_clip(p.page, &inverted, small.data(), 16, 16, 64, MEGAPDF_RENDER_BGRA) == MEGAPDF_ERR_ARGUMENT,
          "clip: an inverted rectangle is refused");
    check(megapdf_render_clip(p.page, &bar, small.data(), 16, 16, 64,
                              MEGAPDF_RENDER_SEPIA | MEGAPDF_RENDER_NIGHT) == MEGAPDF_ERR_ARGUMENT,
          "clip: both tints at once is refused, exactly as megapdf_render refuses it");
    // A rectangle so small that filling the buffer would need a page raster past the implied-side
    // limit: 0.0001 pt into 16 px is 160,000x, and 612 pt of page at that scale is 97 million px.
    const megapdf_rect hair{100, 340, 100.0001, 340.0001};
    check(megapdf_render_clip(p.page, &hair, small.data(), 16, 16, 64, MEGAPDF_RENDER_BGRA) == MEGAPDF_ERR_ARGUMENT,
          "clip: a rectangle asking for a page scale past the implied-side limit is refused");
}

// --------------------------------------------------------------------------
// Phase 3 (#112): body-text editing. FontSubstitutionTests and TextEditSpikeTests
// make the same assertions through the desktop binding.

std::string mapped(const char* name) {
    char buf[64];
    const size_t n = megapdf_map_to_standard_font(name, buf, sizeof buf);
    return std::string(buf, n);
}

// A one-page PDF whose only text is drawn in the non-embedded Symbol font. Symbol's
// built-in encoding has no Latin letters, so no in-place edit can write Latin
// text in it: FPDFText_SetText still "succeeds", and what reads back is Greek.
std::vector<unsigned char> symbol_font_pdf() {
    std::string pdf = "%PDF-1.4\n";
    std::vector<size_t> offsets;
    auto add = [&](const std::string& body) { offsets.push_back(pdf.size()); pdf += std::to_string(offsets.size()) + " 0 obj\n" + body + "\nendobj\n"; };
    add("<< /Type /Catalog /Pages 2 0 R >>");
    add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Resources << /Font << /F1 4 0 R >> >> /Contents 5 0 R >>");
    add("<< /Type /Font /Subtype /Type1 /BaseFont /Symbol >>");
    const std::string content = "BT /F1 24 Tf 72 700 Td (abgd) Tj ET";
    add("<< /Length " + std::to_string(content.size()) + " >>\nstream\n" + content + "\nendstream");
    const size_t xref = pdf.size();
    pdf += "xref\n0 " + std::to_string(offsets.size() + 1) + "\n0000000000 65535 f \n";
    for (size_t off : offsets) { char line[32]; std::snprintf(line, sizeof line, "%010zu 00000 n \n", off); pdf += line; }
    pdf += "trailer\n<< /Size " + std::to_string(offsets.size() + 1) + " /Root 1 0 R >>\nstartxref\n" + std::to_string(xref) + "\n%%EOF\n";
    return std::vector<unsigned char>(pdf.begin(), pdf.end());
}

// Two text objects on one baseline in non-embedded Helvetica. PDFium reads the
// first back with a generated trailing space (the separator before "World"), so a
// read-back check that ignores generation would reject a perfectly good edit.
std::vector<unsigned char> two_run_line_pdf() {
    std::string pdf = "%PDF-1.4\n";
    std::vector<size_t> offsets;
    auto add = [&](const std::string& body) { offsets.push_back(pdf.size()); pdf += std::to_string(offsets.size()) + " 0 obj\n" + body + "\nendobj\n"; };
    add("<< /Type /Catalog /Pages 2 0 R >>");
    add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Resources << /Font << /F1 4 0 R >> >> /Contents 5 0 R >>");
    add("<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>");
    const std::string content = "BT /F1 12 Tf 72 700 Td (Hello) Tj ET BT /F1 12 Tf 120 700 Td (World) Tj ET";
    add("<< /Length " + std::to_string(content.size()) + " >>\nstream\n" + content + "\nendstream");
    const size_t xref = pdf.size();
    pdf += "xref\n0 " + std::to_string(offsets.size() + 1) + "\n0000000000 65535 f \n";
    for (size_t off : offsets) { char line[32]; std::snprintf(line, sizeof line, "%010zu 00000 n \n", off); pdf += line; }
    pdf += "trailer\n<< /Size " + std::to_string(offsets.size() + 1) + " /Root 1 0 R >>\nstartxref\n" + std::to_string(xref) + "\n%%EOF\n";
    return std::vector<unsigned char>(pdf.begin(), pdf.end());
}

// Two lines in Helvetica under a character spacing of 2 pt. PDFium's content writer has
// no syntax for Tc, so rewriting this stream would pull every letter together (#118).
std::vector<unsigned char> spaced_text_pdf() {
    std::string pdf = "%PDF-1.4\n";
    std::vector<size_t> offsets;
    auto add = [&](const std::string& body) { offsets.push_back(pdf.size()); pdf += std::to_string(offsets.size()) + " 0 obj\n" + body + "\nendobj\n"; };
    add("<< /Type /Catalog /Pages 2 0 R >>");
    add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Resources << /Font << /F1 4 0 R >> >> /Contents 5 0 R >>");
    add("<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>");
    const std::string content = "BT /F1 18 Tf 4 Tc 72 700 Td (Spaced heading) Tj ET BT /F1 18 Tf 72 660 Td (Second spaced line) Tj ET";
    add("<< /Length " + std::to_string(content.size()) + " >>\nstream\n" + content + "\nendstream");
    const size_t xref = pdf.size();
    pdf += "xref\n0 " + std::to_string(offsets.size() + 1) + "\n0000000000 65535 f \n";
    for (size_t off : offsets) { char line[32]; std::snprintf(line, sizeof line, "%010zu 00000 n \n", off); pdf += line; }
    pdf += "trailer\n<< /Size " + std::to_string(offsets.size() + 1) + " /Root 1 0 R >>\nstartxref\n" + std::to_string(xref) + "\n%%EOF\n";
    return std::vector<unsigned char>(pdf.begin(), pdf.end());
}

void test_text_editing(const std::string& fixtures) {
    // #118: a page PDFium cannot rewrite faithfully refuses edits and deletions, and is left untouched.
    // Stock PDFium only: the spacing patch (#121) makes this page editable, and
    // test_rewrite_fidelity holds the refusal cases for every patch level.
    if (MEGAPDF_PDFIUM_PATCHES < 1) {
        auto bytes = spaced_text_pdf();
        megapdf_document* d = megapdf_open(bytes.data(), bytes.size(), nullptr);
        check(d != nullptr, "spaced-text pdf opens");
        if (d) {
            Page p(d, 0);
            megapdf_text* t = megapdf_text_load(p.page, MEGAPDF_TEXT_ALL);
            check(megapdf_text_run_count(t) == 2, "spaced page has two runs", std::to_string(megapdf_text_run_count(t)));
            megapdf_text_run first{};
            megapdf_text_run_get(t, 0, &first);
            const U16 text_before = run_string(t, 0, MEGAPDF_TEXT_RUN_TEXT);
            megapdf_text_free(t);
            check(megapdf_text_editable(p.page, first.object_index) == 0, "a page whose character spacing a rewrite would lose is not editable");
            auto howdy = utf16("Howdy");
            int outcome = -1;
            megapdf_detached* original = reinterpret_cast<megapdf_detached*>(1);
            check(megapdf_set_text(p.page, first.object_index, howdy.data(), 0, &outcome, &original) == MEGAPDF_ERR_LAYOUT && original == nullptr,
                  "the edit is refused with MEGAPDF_ERR_LAYOUT");
            check(megapdf_detach_object(p.page, first.object_index) == nullptr, "deleting that body text is refused too");
            t = megapdf_text_load(p.page, MEGAPDF_TEXT_ALL);
            megapdf_text_run after{};
            megapdf_text_run_get(t, 0, &after);
            check(megapdf_text_run_count(t) == 2 && run_string(t, 0, MEGAPDF_TEXT_RUN_TEXT) == text_before && rect_close(after.bounds, first.bounds, 0.01),
                  "the refused page is untouched");
            megapdf_text_free(t);
            check(megapdf_text_editable(nullptr, 0) == MEGAPDF_ERR_ARGUMENT && megapdf_text_editable(p.page, 9999) == MEGAPDF_ERR_ARGUMENT,
                  "editable rejects a bad page or index");
        }
        megapdf_close(d);
    }
    {
        auto bytes = two_run_line_pdf();
        megapdf_document* d = megapdf_open(bytes.data(), bytes.size(), nullptr);
        if (d) {
            Page p(d, 0);
            megapdf_text* t = megapdf_text_load(p.page, MEGAPDF_TEXT_ALL);
            megapdf_text_run r{};
            megapdf_text_run_get(t, 0, &r);
            megapdf_text_free(t);
            check(megapdf_text_editable(p.page, r.object_index) == 1, "a page PDFium rewrites faithfully is editable");
        }
        megapdf_close(d);
    }

    // Undo of a substituted edit restores the original run byte-identical: the core
    // hands back the replaced object instead of destroying it. Undo of an in-place
    // edit sets the old text on the same object with no substitution.
    {
        auto bytes = symbol_font_pdf();
        megapdf_document* d = megapdf_open(bytes.data(), bytes.size(), nullptr);
        if (d) {
            Page p(d, 0);
            megapdf_text* t = megapdf_text_load(p.page, MEGAPDF_TEXT_ALL);
            megapdf_text_run r{};
            megapdf_text_run_get(t, 0, &r);
            const U16 text_before = run_string(t, 0, MEGAPDF_TEXT_RUN_TEXT);
            const U16 font_before = run_string(t, 0, MEGAPDF_TEXT_RUN_FONT);
            megapdf_text_free(t);

            auto latin = utf16("Hello");
            int outcome = -1;
            megapdf_detached* replaced = nullptr;
            check(megapdf_set_text(p.page, r.object_index, latin.data(), 0, &outcome, &replaced) == MEGAPDF_OK &&
                      outcome == MEGAPDF_EDIT_SUBSTITUTED && replaced != nullptr,
                  "a substituted edit hands back the replaced original");

            // Revert: take the substitute off, put the original back at its index.
            megapdf_detached* substitute = megapdf_detach_object(p.page, r.object_index);
            check(substitute != nullptr, "the substitute detaches");
            megapdf_discard_detached(substitute);
            check(megapdf_restore_object(p.page, replaced, r.object_index) == MEGAPDF_OK, "the original restores");
            t = megapdf_text_load(p.page, MEGAPDF_TEXT_ALL);
            megapdf_text_run after{};
            megapdf_text_run_get(t, 0, &after);
            check(megapdf_text_run_count(t) == 1 && run_string(t, 0, MEGAPDF_TEXT_RUN_TEXT) == text_before &&
                      run_string(t, 0, MEGAPDF_TEXT_RUN_FONT) == font_before && after.object_index == r.object_index,
                  "undo restores the original run's text, font and index",
                  show(run_string(t, 0, MEGAPDF_TEXT_RUN_TEXT)) + " / " + show(run_string(t, 0, MEGAPDF_TEXT_RUN_FONT)));
            megapdf_text_free(t);

            // Without a place to hand it, the replaced original is freed (ASan watches).
            megapdf_set_text(p.page, r.object_index, latin.data(), 0, &outcome, nullptr);
            check(outcome == MEGAPDF_EDIT_SUBSTITUTED, "a second substitution without out_replaced still works");
        }
        megapdf_close(d);
    }
    {
        auto bytes = two_run_line_pdf();
        megapdf_document* d = megapdf_open(bytes.data(), bytes.size(), nullptr);
        if (d) {
            Page p(d, 0);
            megapdf_text* t = megapdf_text_load(p.page, MEGAPDF_TEXT_ALL);
            megapdf_text_run r{};
            megapdf_text_run_get(t, 0, &r);
            megapdf_text_free(t);
            auto howdy = utf16("Howdy"), hello = utf16("Hello");
            int outcome = -1;
            megapdf_detached* replaced = nullptr;
            megapdf_set_text(p.page, r.object_index, howdy.data(), 0, &outcome, &replaced);
            check(outcome == MEGAPDF_EDIT_IN_PLACE && replaced != nullptr, "an in-place edit also hands back the untouched original");
            megapdf_detached* edited = megapdf_detach_object(p.page, r.object_index);
            check(edited != nullptr, "the edited run detaches for undo");
            megapdf_discard_detached(edited);
            check(megapdf_restore_object(p.page, replaced, r.object_index) == MEGAPDF_OK, "the original restores after an in-place edit");
            t = megapdf_text_load(p.page, MEGAPDF_TEXT_ALL);
            std::string back = show(run_string(t, 0, MEGAPDF_TEXT_RUN_TEXT));
            megapdf_text_run restored{};
            megapdf_text_run_get(t, 0, &restored);
            megapdf_text_free(t);
            while (!back.empty() && back.back() == ' ') back.pop_back();
            check(back == "Hello" && restored.object_index == r.object_index, "undoing an in-place edit reads back the original text at its index", back);
            (void)hello;
            check(megapdf_set_text(p.page, r.object_index, howdy.data(), 4, &outcome, nullptr) == MEGAPDF_ERR_ARGUMENT,
                  "an unknown flag is an argument error");
        }
        megapdf_close(d);
    }

    // #116 part 2: a generated separator space after the run is not the edit failing.
    {
        auto bytes = two_run_line_pdf();
        megapdf_document* d = megapdf_open(bytes.data(), bytes.size(), nullptr);
        check(d != nullptr, "two-run pdf opens");
        if (d) {
            Page p(d, 0);
            megapdf_text* t = p.page ? megapdf_text_load(p.page, MEGAPDF_TEXT_ALL) : nullptr;
            check(t && megapdf_text_run_count(t) == 2, "two-run page has two runs");
            megapdf_text_run first{};
            megapdf_text_run_get(t, 0, &first);
            const std::string before = show(run_string(t, 0, MEGAPDF_TEXT_RUN_TEXT));
            megapdf_text_free(t);
            auto howdy = utf16("Howdy");
            int outcome = -1;
            check(megapdf_set_text(p.page, first.object_index, howdy.data(), 0, &outcome, nullptr) == MEGAPDF_OK, "two-run edit returns OK");
            check(outcome == MEGAPDF_EDIT_IN_PLACE, "a standard-font run followed by another run is edited in place",
                  "outcome " + std::to_string(outcome) + ", original read back as '" + before + "'");
            t = megapdf_text_load(p.page, MEGAPDF_TEXT_ALL);
            std::string after = show(run_string(t, 0, MEGAPDF_TEXT_RUN_TEXT));
            megapdf_text_free(t);
            while (!after.empty() && after.back() == ' ') after.pop_back();
            check(after == "Howdy", "the edited run reads back as the new text, separator aside", after);
        }
        megapdf_close(d);
    }

    // The corpus defect: a font that cannot carry the new text must not be edited
    // in place and reported as a success. Tier 1 has to prove the text took, or
    // fall back to tier 2 — never garbled, dropped or letter-spaced text.
    {
        auto bytes = symbol_font_pdf();
        megapdf_document* d = megapdf_open(bytes.data(), bytes.size(), nullptr);
        check(d != nullptr, "symbol-font pdf opens");
        if (d) {
            Page p(d, 0);
            megapdf_text* t = p.page ? megapdf_text_load(p.page, MEGAPDF_TEXT_ALL) : nullptr;
            check(t && megapdf_text_run_count(t) == 1, "symbol-font page has one run");
            megapdf_text_run r{};
            megapdf_text_run_get(t, 0, &r);
            megapdf_text_free(t);
            auto latin = utf16("Hello");
            int outcome = -1;
            check(megapdf_set_text(p.page, r.object_index, latin.data(), 0, &outcome, nullptr) == MEGAPDF_OK, "the edit returns OK");
            check(outcome == MEGAPDF_EDIT_SUBSTITUTED, "a font that cannot encode the text is substituted, not edited in place",
                  std::to_string(outcome));
            t = megapdf_text_load(p.page, MEGAPDF_TEXT_ALL);
            check(megapdf_text_run_count(t) == 1 && show(run_string(t, 0, MEGAPDF_TEXT_RUN_TEXT)) == "Hello",
                  "the new text reads back exactly", t ? show(run_string(t, 0, MEGAPDF_TEXT_RUN_TEXT)) : "no text");
            megapdf_text_free(t);
        }
        megapdf_close(d);
    }

    check(megapdf_is_subset_font_name("ABCDEF+SegoeUI") == 1 && megapdf_is_subset_font_name("BCDFGH+Times-Roman") == 1, "subset prefixes are detected");
    check(megapdf_is_subset_font_name("Helvetica") == 0 && megapdf_is_subset_font_name("Arial-BoldMT") == 0 && megapdf_is_subset_font_name("abcdef+lower") == 0 &&
              megapdf_is_subset_font_name(nullptr) == 0,
          "non-subset names are not");
    const char* cases[][2] = {{"SegoeUI", "Helvetica"}, {"Arial-BoldMT", "Helvetica-Bold"}, {"Calibri-Italic", "Helvetica-Oblique"},
                              {"TimesNewRomanPSMT", "Times-Roman"}, {"Times-BoldItalic", "Times-BoldItalic"}, {"Georgia", "Helvetica"},
                              {"LiberationSerif-Bold", "Times-Bold"}, {"CourierNewPSMT", "Courier"}, {"Consolas-Bold", "Helvetica-Bold"},
                              {"RobotoMono-Italic", "Courier-Oblique"}};
    for (const auto& c : cases) check(mapped(c[0]) == c[1], "closest standard face", std::string(c[0]) + " -> " + mapped(c[0]));
    check(megapdf_map_to_standard_font("Whatever", nullptr, 0) == 9, "map reports the length without a buffer");

    // Tier 1: a standard font covers anything.
    {
        Doc d(fixtures + "/fixture.pdf");
        Page p(d.doc, 0);
        if (!p.page) { check(false, "fixture.pdf page loads for editing"); return; }
        auto text = utf16("Symbols beyond original: XYZQ!?");
        int outcome = -1;
        check(megapdf_set_text(p.page, 0, text.data(), 0, &outcome, nullptr) == MEGAPDF_OK && outcome == MEGAPDF_EDIT_IN_PLACE, "a standard-font edit stays tier 1",
              std::to_string(outcome));
        megapdf_text* t = megapdf_text_load(p.page, MEGAPDF_TEXT_ALL);
        check(show(run_string(t, 0, MEGAPDF_TEXT_RUN_TEXT)) == "Symbols beyond original: XYZQ!?", "the new text reads back", show(run_string(t, 0, MEGAPDF_TEXT_RUN_TEXT)));
        megapdf_text_free(t);

        // Forced substitution keeps the index, the position and the colour.
        megapdf_text_run before{};
        t = megapdf_text_load(p.page, MEGAPDF_TEXT_ALL);
        megapdf_text_run_get(t, 0, &before);
        const size_t runs_before = megapdf_text_run_count(t);
        megapdf_text_free(t);
        auto swapped = utf16("Swapped to a standard face");
        check(megapdf_set_text(p.page, before.object_index, swapped.data(), 1, &outcome, nullptr) == MEGAPDF_OK && outcome == MEGAPDF_EDIT_SUBSTITUTED,
              "forced substitution reports tier 2", std::to_string(outcome));
        t = megapdf_text_load(p.page, MEGAPDF_TEXT_ALL);
        megapdf_text_run after{};
        megapdf_text_run_get(t, 0, &after);
        check(megapdf_text_run_count(t) == runs_before && after.object_index == before.object_index, "substitution preserves the object index");
        check(show(run_string(t, 0, MEGAPDF_TEXT_RUN_TEXT)) == "Swapped to a standard face", "substituted text reads back");
        check(close_to(after.bounds.left, before.bounds.left, 5) && close_to(after.bounds.bottom, before.bounds.bottom, 10), "the replacement keeps the original's position",
              rect_str(after.bounds) + " vs " + rect_str(before.bounds));
        megapdf_text_free(t);

        // Errors are status codes.
        auto empty = utf16("");
        check(megapdf_set_text(p.page, 0, empty.data(), 0, &outcome, nullptr) == MEGAPDF_ERR_ARGUMENT, "empty text is an argument error");
        int path_index = -1;
        for (int i = 0; megapdf_object_type(p.page, i) >= 0; i++) if (megapdf_object_type(p.page, i) == 2) { path_index = i; break; }
        check(path_index >= 0 && megapdf_set_text(p.page, path_index, text.data(), 0, &outcome, nullptr) == MEGAPDF_ERR_ARGUMENT, "editing a path is an argument error");
        check(megapdf_set_text(nullptr, 0, text.data(), 0, &outcome, nullptr) == MEGAPDF_ERR_ARGUMENT, "set_text rejects a null page");

        // Crash-recovery replay: a run inserted at an index in the face closest to the journalled name.
        auto inserted = utf16("Replayed");
        check(megapdf_insert_text_run(p.page, 0, inserted.data(), "Arial-BoldMT", 14, 100, 500) == MEGAPDF_OK, "insert_text_run returns OK");
        t = megapdf_text_load(p.page, MEGAPDF_TEXT_ALL);
        megapdf_text_run r0{};
        megapdf_text_run_get(t, 0, &r0);
        check(r0.object_index == 0 && show(run_string(t, 0, MEGAPDF_TEXT_RUN_TEXT)) == "Replayed" && close_to(r0.font_size, 14) &&
                  close_to(r0.bounds.left, 100, 2) && r0.bounds.bottom < 500 && r0.bounds.top > 500,
              "the replayed run sits at index 0 on its baseline", rect_str(r0.bounds));
        check(!run_string(t, 0, MEGAPDF_TEXT_RUN_FONT).empty() && r0.is_text_box == 0, "the replayed run is body text in a real face");
        megapdf_text_free(t);
        std::vector<unsigned char> edited;
        check(megapdf_save(d.doc, collect, &edited) == MEGAPDF_OK, "the edited fixture saves");
        keep_saved("text-editing", edited);
    }
    // A substituted text box keeps its identity (#45); a legacy untagged box stays untagged.
    {
        Doc d(fixtures + "/textbox.pdf");
        Page p(d.doc, 0);
        if (!p.page) { check(false, "textbox.pdf page loads for editing"); return; }
        auto tagged = utf16("text:fixture-1");
        const int tagged_index = megapdf_find_text_box(p.page, tagged.data());
        check(tagged_index >= 0, "the tagged fixture box is found");
        auto retyped = utf16("Retyped box");
        int outcome = -1;
        std::string face_before;
        for (const auto& b : boxes_of(p.page)) if (b.object_index == tagged_index) face_before = b.font;
        check(megapdf_set_text(p.page, tagged_index, retyped.data(), 1, &outcome, nullptr) == MEGAPDF_OK && outcome == MEGAPDF_EDIT_SUBSTITUTED, "the tagged box substitutes");
        check(megapdf_find_text_box(p.page, tagged.data()) == tagged_index, "the substituted box keeps its id at its index");
        auto boxes = boxes_of(p.page);
        bool found = false;
        for (const auto& b : boxes) if (b.object_index == tagged_index) { found = true; check(b.text == "Retyped box" && b.font == face_before, "the substituted box keeps its face param", b.font + " vs " + face_before); }
        check(found, "the substituted box is still a text box");

        int legacy = -1;
        for (const auto& b : boxes) if (b.id.empty()) { legacy = b.object_index; break; }
        check(legacy >= 0, "a legacy box exists");
        check(megapdf_set_text(p.page, legacy, retyped.data(), 1, &outcome, nullptr) == MEGAPDF_OK, "the legacy box substitutes");
        bool still_untagged = false;
        for (const auto& b : boxes_of(p.page)) if (b.object_index == legacy) still_untagged = b.id.empty();
        check(still_untagged, "a legacy box gains no fabricated id");
        std::vector<unsigned char> edited;
        check(megapdf_save(d.doc, collect, &edited) == MEGAPDF_OK, "the retyped text boxes save");
        keep_saved("text-editing", edited);
    }
}


// --------------------------------------------------------------------------
// #173: redaction. Every fixture from tools/gen_redaction_fixtures.py is marked,
// applied, saved and then hunted through by the same leak checker the corpus battery
// runs (tools/leakcheck/leakcheck.h), so the suite and the battery can never disagree
// about what counts as a leak.
// --------------------------------------------------------------------------

// What a fixture is expected to do. A refusal is as much a contract as a clean pass:
// apply fails closed, and the reason it gives is what the UI shows.
struct RedactionCase {
    const char* fixture;
    // The areas to mark, crop space, "page:left,bottom,right,top". Empty means "wherever
    // the canary is drawn", found with the core's own search.
    std::vector<std::tuple<int, double, double, double, double>> areas;
    int expect_reason;        // 0 for a clean apply, else MEGAPDF_REDACT_*
    const char* note;
};

std::vector<leakcheck::Area> redaction_areas_from_search(megapdf_document* doc, const char* canary) {
    std::vector<leakcheck::Area> out;
    auto term = utf16(canary);
    for (int p = 0; p < megapdf_page_count(doc); p++) {
        Page page(doc, p);
        if (page.page == nullptr) continue;
        const size_t n = megapdf_search_page(page.page, term.data(), nullptr, 0);
        std::vector<double> packed(n);
        if (n > 0) megapdf_search_page(page.page, term.data(), packed.data(), n);
        size_t i = 0;
        while (i < packed.size()) {
            const size_t rects = static_cast<size_t>(packed[i++]);
            for (size_t r = 0; r < rects && i + 4 <= packed.size(); r++, i += 4) {
                out.push_back(leakcheck::Area{p, packed[i], packed[i + 1], packed[i + 2], packed[i + 3]});
            }
        }
        const int objects = megapdf_page_object_count(page.page);
        for (int o = 0; o < objects; o++) {
            if (megapdf_object_type(page.page, o) != FPDF_PAGEOBJ_IMAGE) continue;
            megapdf_rect b{};
            if (megapdf_object_bounds(page.page, o, &b) == MEGAPDF_OK) {
                out.push_back(leakcheck::Area{p, b.left, b.bottom, b.right, b.top});
            }
        }
    }
    return out;
}

void test_redaction_marks(const char* dir) {
    const std::string path = std::string(dir) + "/text-partial-run.pdf";
    Doc doc(path);
    check(doc.doc != nullptr, "#173 fixtures are present", path);
    if (doc.doc == nullptr) return;
    Page page(doc.doc, 0);

    check(megapdf_redaction_mark_count(doc.doc) == 0, "a fresh document has no redaction marks");
    megapdf_rect area{100, 690, 200, 720};
    int first = 0, second = 0;
    check(megapdf_redaction_mark(page.page, &area, &first) == MEGAPDF_OK, "a mark is placed");
    megapdf_rect other{210, 690, 260, 720};
    check(megapdf_redaction_mark(page.page, &other, &second) == MEGAPDF_OK, "a second mark is placed");
    check(first != second && first > 0 && second > 0, "marks get their own ids");
    check(megapdf_redaction_mark_count(doc.doc) == 2, "the document counts both marks");

    megapdf_redaction_area got[4]{};
    check(megapdf_redaction_marks(page.page, got, 4) == 2, "the page lists both marks");
    check(close_to(got[0].bounds.left, 100, 0.01) && close_to(got[1].bounds.left, 210, 0.01),
          "the marks come back as they were given");

    // An empty rectangle is not a mark.
    megapdf_rect empty{100, 700, 100, 700};
    check(megapdf_redaction_mark(page.page, &empty, nullptr) == MEGAPDF_ERR_ARGUMENT,
          "a rectangle with no width or height is refused");

    megapdf_rect moved{120, 695, 180, 715};
    check(megapdf_redaction_move_mark(page.page, first, &moved) == MEGAPDF_OK, "a mark moves");
    check(megapdf_redaction_move_mark(page.page, 9999, &moved) == MEGAPDF_ERR_ARGUMENT,
          "moving a mark that is not there is refused");
    check(megapdf_redaction_remove_mark(page.page, first) == MEGAPDF_OK, "a mark is removed");
    check(megapdf_redaction_remove_mark(page.page, first) == MEGAPDF_OK,
          "removing a mark that is already gone counts as success, so an undo cannot fail");
    check(megapdf_redaction_mark_count(doc.doc) == 1, "one mark is left");

    // Marks are the core's own: saving a document that carries them must not write them,
    // which is the Acrobat failure #173 names.
    std::vector<unsigned char> saved;
    auto write = [](void* ctx, const void* data, size_t size) {
        auto* out = static_cast<std::vector<unsigned char>*>(ctx);
        const auto* p = static_cast<const unsigned char*>(data);
        out->insert(out->end(), p, p + size);
        return 1;
    };
    check(megapdf_save(doc.doc, write, &saved) == MEGAPDF_OK, "a document with marks still saves");
    keep_saved("redaction-marks", saved);
    {
        megapdf_document* again = megapdf_open(saved.data(), saved.size(), nullptr);
        check(again != nullptr, "the saved document reopens");
        check(megapdf_redaction_mark_count(again) == 0,
              "a saved document carries no marks — an unapplied mark can never ship");
        megapdf_close(again);
    }

    megapdf_redaction_clear(doc.doc);
    check(megapdf_redaction_mark_count(doc.doc) == 0, "clearing drops every mark");

    // Text selection marks whole glyphs.
    megapdf_rect selection{130, 698, 180, 712};
    int ids[8]{};
    const size_t made = megapdf_redaction_mark_text(page.page, &selection, ids, 8);
    check(made >= 1, "a text selection makes at least one mark");
    if (made >= 1) {
        megapdf_redaction_area marks[8]{};
        megapdf_redaction_marks(page.page, marks, 8);
        check(marks[0].bounds.left <= 130.0 && marks[0].bounds.right >= 180.0,
              "a selection mark grows to the glyphs it touches");
    }
    megapdf_redaction_clear(doc.doc);
}

void test_redaction_fixtures(const char* dir) {
    // The canary every fixture hides, and the KEEP word that must survive beside it.
    const char* canary = "CANARY-42-XYZ";
    const std::vector<RedactionCase> cases = {
        {"text-partial-run", {}, 0, "a run covered in the middle is rewritten around the area"},
        {"text-run-boundary", {}, 0, "a word split across two text objects"},
        {"text-rotated", {}, 0, "rotated text, whose glyph boxes reach well past their ink"},
        {"text-actualtext", {}, 0, "an /ActualText span"},
        {"text-doubled", {}, 0, "the #136 hidden copy drawn for fake bold"},
        // #825: areas are on the page as displayed. The checker once turned them a second time.
        {"page-rotate-90", {}, 0, "a page turned a quarter"},
        {"page-rotate-180", {}, 0, "a page turned upside down"},
        {"page-rotate-270", {}, 0, "a page turned three quarters"},
        {"page-rotate-crop-unit", {}, 0, "a turned page with a CropBox origin and /UserUnit 2"},
        // #824: PDFium reads a hyphen at a line end as U+0002. Taken as it stood, the word
        // hunted for in the outline matched nothing, and a hyphen that stays had no glyph.
        {"hyphen-removed", {{0, 127, 692, 400, 718}}, 0, "a line-end hyphen inside the area, its word in a bookmark"},
        {"hyphen-kept", {}, 0, "a line-end hyphen that stays, in the run the area cuts"},
        // #894: the area is where a person sees the word, 600 points up the page shown, though
        // the word is 700 up in the file. The origin of the page is the box PDFium draws.
        {"page-box-media", {{0, 125, 594, 268, 616}}, 0, "a MediaBox at 0,100 and no CropBox"},
        {"page-box-inherited", {{0, 125, 594, 268, 616}}, 0, "a CropBox inherited from the page tree"},
        {"page-box-oversize-crop", {{0, 125, 594, 268, 616}}, 0, "a CropBox larger than the MediaBox"},
        {"image-flate", {}, 0, "Flate pixels"},
        {"image-jpeg", {}, 0, "a baseline JPEG, re-encoded as Flate"},
        {"image-ccitt", {}, 0, "a CCITT Group 4 scan"},
        {"image-jbig2", {}, 0, "a JBIG2 generic region"},
        {"image-inline", {}, 0, "an inline image"},
        {"image-shared", {}, 0, "one image drawn on two pages"},
        {"image-smask", {}, 0, "an image with a soft mask"},
        {"link", {}, 0, "a link annotation whose URI carries the canary"},
        {"vector-canary", {{0, 98, 684, 256, 702}}, 0, "the canary drawn as filled paths, with no text at all"},
#if MEGAPDF_PDFIUM_PATCHES >= 28
        // A rule and a filled band crossing the edge of the area: clipped to the page minus
        // the area rather than removed whole, which would take what they draw outside with
        // them (PDFium patch 0026).
        {"vector-straddle", {{0, 100, 650, 300, 700}}, 0, "a path crossing the edge of the area"},
        // #823: entries that name each other as /Next. Apply, and the leak checker after it,
        // followed them for ever; what guards this is that the test ends.
        {"outline-next-loop", {}, 0, "two outline entries, each the other's /Next"},
        {"outline-next-loop-canary", {}, 0, "the same, with the canary in a title"},
        {"outline-child-loop", {}, 0, "an outline entry whose /First is its own parent"},
        // #893: the area takes the spaces either side of the word; the bookmark has none.
        {"bookmark", {{0, 122, 692, 271, 718}}, 0, "a bookmark carrying the canary, under an area drawn a little wide"},
        // /Info and the XMP packet (patch 0027).
        {"metadata", {}, 0, "the canary in the document information and in XMP"},
        // The field's value leaves the AcroForm tree with its widget (patch 0028).
        {"form-field", {{0, 120, 688, 280, 712}}, 0, "an AcroForm field whose value is the canary"},
#endif
        // An embedded file whose bytes carry the word (#822 checked that its data goes too).
        {"attachment", {}, 0, "an attached file that carries the canary"},
        {"attachment", {{0, 122, 692, 271, 718}}, 0, "the same, under an area drawn a little wide (#893)"},
        // Left behind in the source by whatever wrote it. PDFium saves only what is referred to.
        {"orphan", {}, 0, "a compressed stream nothing refers to"},
#if MEGAPDF_PDFIUM_PATCHES >= 35
        // #822: the form's second copy of itself, as XML (patch 0035).
        {"xfa-hybrid-array", {}, 0, "a hybrid XFA form, its packets in an array"},
        {"xfa-hybrid-stream", {}, 0, "a hybrid XFA form, its packets in one stream"},
#else
        {"xfa-hybrid-array", {}, MEGAPDF_REDACT_XFA_FORM, "an XFA form this PDFium cannot clean"},
#endif
        // Not a gap in the design: PDFium's writer does not write back an edit made inside
        // a form XObject at all, and giving a form a stream of its own is an upstream change
        // rather than a patch (tools/pdfium/README.md). Refusing is the contract.
        {"form-xobject", {{0, 150, 655, 350, 695}}, MEGAPDF_REDACT_SHARED_FORM,
         "a form XObject reaching into the area"},
    };

    for (const RedactionCase& one : cases) {
        const std::string path = std::string(dir) + "/" + one.fixture + ".pdf";
        const std::string what = std::string("#173 ") + one.fixture;
        Doc doc(path);
        if (doc.doc == nullptr) {
            check(false, what + ": the fixture opens", path);
            continue;
        }
        std::vector<leakcheck::Area> areas;
        if (one.areas.empty()) {
            areas = redaction_areas_from_search(doc.doc, canary);
        } else {
            for (const auto& a : one.areas) {
                areas.push_back(leakcheck::Area{std::get<0>(a), std::get<1>(a), std::get<2>(a), std::get<3>(a),
                                                std::get<4>(a)});
            }
        }
        check(!areas.empty(), what + ": there is something to redact");
        for (const leakcheck::Area& a : areas) {
            Page page(doc.doc, a.page_index);
            megapdf_rect r{a.left, a.bottom, a.right, a.top};
            megapdf_redaction_mark(page.page, &r, nullptr);
        }

        megapdf_redaction_report* report = nullptr;
        const int rc = megapdf_redact_apply(doc.doc, nullptr, &report);
        if (one.expect_reason != 0) {
            check(rc == MEGAPDF_ERR_REDACT, what + ": apply refuses", one.note);
            megapdf_redaction_refusal refusal{};
            check(megapdf_redaction_refusals(report, &refusal, 1) >= 1 && refusal.reason == one.expect_reason,
                  what + ": the refusal names the reason", std::to_string(refusal.reason));
            megapdf_redaction_report_free(report);
            continue;
        }
        check(rc == MEGAPDF_OK, what + ": apply succeeds", megapdf_last_error_message());
        if (rc != MEGAPDF_OK) {
            if (report != nullptr) {
                std::vector<char> msg(megapdf_redaction_refusal_message(report, 0, nullptr, 0) + 1, 0);
                megapdf_redaction_refusal_message(report, 0, msg.data(), msg.size());
                std::fprintf(stderr, "       refusal: %s\n", msg.data());
                megapdf_redaction_report_free(report);
            }
            continue;
        }
        check(megapdf_redaction_mark_count(doc.doc) == 0, what + ": applying drops the marks");
        check(megapdf_redaction_poisoned(doc.doc) == 0, what + ": a completed redaction does not poison the document");

        // Where the page may look different: the mark grown to whatever straddling glyph
        // came off with it.
        const size_t applied_count = megapdf_redaction_applied_areas(report, nullptr, 0);
        std::vector<megapdf_redaction_applied> applied(applied_count);
        if (applied_count > 0) megapdf_redaction_applied_areas(report, applied.data(), applied_count);
        for (leakcheck::Area& a : areas) {
            for (const megapdf_redaction_applied& one_area : applied) {
                if (one_area.page_index != a.page_index) continue;
                a.affected_left = one_area.affected.left;
                a.affected_bottom = one_area.affected.bottom;
                a.affected_right = one_area.affected.right;
                a.affected_top = one_area.affected.top;
            }
        }
        megapdf_redaction_report_free(report);

        std::vector<unsigned char> saved;
        auto write = [](void* ctx, const void* data, size_t size) {
            auto* out = static_cast<std::vector<unsigned char>*>(ctx);
            const auto* p = static_cast<const unsigned char*>(data);
            out->insert(out->end(), p, p + size);
            return 1;
        };
        check(megapdf_save(doc.doc, write, &saved) == MEGAPDF_OK, what + ": the redacted document saves");
        keep_saved("redaction", saved);

        // The leak hunt runs on files, so the saved bytes go to a scratch path.
        const std::filesystem::path scratch =
            std::filesystem::temp_directory_path() / (std::string("megapdf-173-") + one.fixture + ".pdf");
        {
            std::ofstream out(scratch, std::ios::binary);
            out.write(reinterpret_cast<const char*>(saved.data()), static_cast<std::streamsize>(saved.size()));
        }
        bool qpdf_ran = false;
        leakcheck::PixelResult pixels;
        const std::vector<leakcheck::Finding> findings =
            leakcheck::Check(scratch.string(), path, canary, areas, 0x000000, &qpdf_ran, &pixels);
        for (const leakcheck::Finding& f : findings) {
            check(false, what + ": nothing of the canary is left", f.where + " — " + f.detail);
        }
        if (findings.empty()) {
            check(pixels.inside > 0, what + ": the areas have pixels to judge");
        }
        std::filesystem::remove(scratch);
    }
}

// #822: what a redaction does with XFA, the form's second copy of itself, beyond the word
// being gone (test_redaction_fixtures has that).
void test_redaction_xfa(const char* dir) {
    auto redact = [&](Doc& doc, const megapdf_redact_options* options, megapdf_redaction_counts* counts,
                      megapdf_redaction_refusal* refusal) {
        {
            // The canary where it is drawn; the dynamic form has none, so its first line.
            auto areas = redaction_areas_from_search(doc.doc, "CANARY-42-XYZ");
            if (areas.empty()) areas.push_back(leakcheck::Area{0, 72, 690, 200, 720});
            Page page(doc.doc, 0);
            megapdf_rect r{areas[0].left, areas[0].bottom, areas[0].right, areas[0].top};
            megapdf_redaction_mark(page.page, &r, nullptr);
        }
        megapdf_redaction_report* report = nullptr;
        const int rc = megapdf_redact_apply(doc.doc, options, &report);
        megapdf_redaction_report_counts(report, counts);
        if (refusal != nullptr) megapdf_redaction_refusals(report, refusal, 1);
        megapdf_redaction_report_free(report);
        return rc;
    };
    auto contains = [](const std::vector<unsigned char>& bytes, const std::string& s) {
        return std::search(bytes.begin(), bytes.end(), s.begin(), s.end()) != bytes.end();
    };
    // A dynamic form is nothing but its XFA: refused, with the document as it was.
    {
        Doc doc(std::string(dir) + "/dynamic-xfa.pdf");
        check(doc.doc != nullptr, "#822 dynamic-xfa.pdf opens");
        if (doc.doc == nullptr) return;
        megapdf_redaction_counts counts{};
        megapdf_redaction_refusal refusal{};
        check(redact(doc, nullptr, &counts, &refusal) == MEGAPDF_ERR_REDACT && refusal.reason == MEGAPDF_REDACT_XFA_FORM,
              "#822 a dynamic XFA form is refused, and the reason says so", std::to_string(refusal.reason));
        check(megapdf_redaction_mark_count(doc.doc) == 1 && megapdf_redaction_poisoned(doc.doc) == 0,
              "#822 the refusal leaves the marks and does not poison the document");
        std::vector<unsigned char> saved;
        check(megapdf_save(doc.doc, collect, &saved) == MEGAPDF_OK && contains(saved, "/XFA"),
              "#822 the refused form still has its XFA");
        check((megapdf_document_flags(doc.doc) & MEGAPDF_DOC_DYNAMIC_XFA) != 0, "#822 and is still a dynamic form");
    }
    // An ordinary document has none to remove, and the attachment is counted.
    {
        Doc doc(std::string(dir) + "/attachment.pdf");
        megapdf_redaction_counts counts{};
        check(redact(doc, nullptr, &counts, nullptr) == MEGAPDF_OK && counts.xfa_forms == 0 && counts.attachments == 1,
              "#822 no XFA counts as none, and the attached file is counted");
    }
#if MEGAPDF_PDFIUM_PATCHES >= 35
    for (const char* name : {"xfa-hybrid-array", "xfa-hybrid-stream"}) {
        const std::string what = std::string("#822 ") + name;
        Doc doc(std::string(dir) + "/" + name + ".pdf");
        check(doc.doc != nullptr, what + " opens");
        if (doc.doc == nullptr) continue;
        // The XML is the form, not a description of it: keeping metadata does not keep it.
        megapdf_redact_options options{};
        options.keep_metadata = 1;
        megapdf_redaction_counts counts{};
        check(redact(doc, &options, &counts, nullptr) == MEGAPDF_OK && counts.xfa_forms == 1,
              what + ": the XFA is removed and counted", std::to_string(counts.xfa_forms));
        std::vector<unsigned char> saved;
        check(megapdf_save(doc.doc, collect, &saved) == MEGAPDF_OK, what + " saves");
        check(!contains(saved, "/XFA"), what + ": the saved file has no /XFA");
        std::vector<leakcheck::Finding> left;
        leakcheck::CheckInflatedStreams(saved, "xfa.org", &left);
        check(left.empty(), what + ": none of the packets is left in the file");
        check(contains(saved, "(other)") && contains(saved, "(before)"), what + ": the ordinary field and its value stay");
    }
#endif
    // The checker sees what qpdf does not show it: a stream nothing refers to.
    {
        const std::string path = std::string(dir) + "/orphan.pdf";
        std::vector<leakcheck::Finding> qpdf, raw;
        leakcheck::CheckInflatedStreams(leakcheck::ReadFile(path), "left behind: CANARY-42-XYZ", &raw);
        check(raw.size() == 1, "#822 the leak checker finds text in a stream nothing refers to");
    }
}

// Apply fails closed: a document it refuses is not touched, and one it cannot finish can
// never be saved.
void test_redaction_fails_closed(const char* dir) {
    const std::string path = std::string(dir) + "/form-xobject.pdf";
    Doc doc(path);
    if (doc.doc == nullptr) {
        check(false, "#173 form-xobject opens", path);
        return;
    }
    // A form XObject reaches into this area. PDFium does not write back an edit made
    // inside a form, so the redaction refuses rather than leave the content behind.
    {
        Page page(doc.doc, 0);
        megapdf_rect r{150, 655, 350, 695};
        megapdf_redaction_mark(page.page, &r, nullptr);
    }
    megapdf_redaction_report* report = nullptr;
    const int rc = megapdf_redact_apply(doc.doc, nullptr, &report);
    check(rc == MEGAPDF_ERR_REDACT, "#173 a form XObject in the area is refused rather than half removed");
    megapdf_redaction_counts counts{};
    megapdf_redaction_report_counts(report, &counts);
    check(counts.characters == 0 && counts.text_runs == 0 && counts.paths == 0,
          "#173 a refused apply reports removing nothing");
    megapdf_redaction_refusal refusal{};
    check(megapdf_redaction_refusals(report, &refusal, 1) == 1 && refusal.page_index == 0,
          "#173 the refusal names the page");
    std::vector<char> msg(megapdf_redaction_refusal_message(report, 0, nullptr, 0) + 1, 0);
    check(megapdf_redaction_refusal_message(report, 0, msg.data(), msg.size()) > 1,
          "#173 the refusal explains itself");
    megapdf_redaction_report_free(report);

    check(megapdf_redaction_mark_count(doc.doc) == 1, "#173 a refused apply leaves the marks in place");
    check(megapdf_redaction_poisoned(doc.doc) == 0, "#173 a refusal does not poison the document");
    // And the page is untouched: it has every object it had, drawing what it drew. (The
    // canary is inside the form XObject, which is not a text object, so the text layer is
    // not where to look; the object count and the page's own text are.)
    {
        Doc untouched(path);
        Page before(untouched.doc, 0);
        Page page(doc.doc, 0);
        check(megapdf_page_object_count(page.page) == megapdf_page_object_count(before.page),
              "#173 a refused apply leaves every object on the page");
        megapdf_text* text = megapdf_text_load(page.page, MEGAPDF_TEXT_ALL);
        bool found = false;
        for (size_t i = 0; i < megapdf_text_run_count(text); i++) {
            const size_t n = megapdf_text_run_string(text, i, MEGAPDF_TEXT_RUN_TEXT, nullptr, 0);
            std::vector<unsigned short> u(n + 1, 0);
            megapdf_text_run_string(text, i, MEGAPDF_TEXT_RUN_TEXT, u.data(), u.size());
            std::string ascii;
            for (size_t k = 0; k < n; k++) ascii += u[k] < 0x80 ? static_cast<char>(u[k]) : '?';
            if (ascii.find("KEEP") != std::string::npos) found = true;
        }
        megapdf_text_free(text);
        check(found, "#173 a refused apply leaves the document's text exactly as it was");
    }
}

// Undo cannot put redacted content back: apply frees every detached handle the document
// holds, because those keep removed objects alive for exactly that (contract 5).
void test_redaction_clears_undo(const char* dir) {
    const std::string path = std::string(dir) + "/text-partial-run.pdf";
    Doc doc(path);
    if (doc.doc == nullptr) return;
    megapdf_detached* detached = nullptr;
    {
        Page page(doc.doc, 0);
        // Add a text box and detach it, so the document holds an undo handle.
        auto id = utf16("redaction-undo");
        auto text = utf16("undo me");
        int index = -1;
        check(megapdf_add_text_box(page.page, -1, text.data(), "Helvetica", 12, 72, 400, id.data(), &index) ==
                  MEGAPDF_OK,
              "#173 a text box is added before the redaction");
        detached = megapdf_detach_object(page.page, index);
        check(detached != nullptr, "#173 the box is detached, so the document holds an undo handle");
        megapdf_rect r{100, 690, 200, 720};
        megapdf_redaction_mark(page.page, &r, nullptr);
    }
    megapdf_redaction_report* report = nullptr;
    const int rc = megapdf_redact_apply(doc.doc, nullptr, &report);
    check(rc == MEGAPDF_OK, "#173 apply succeeds with an undo handle outstanding", megapdf_last_error_message());
    megapdf_redaction_report_free(report);
    {
        Page page(doc.doc, 0);
        check(megapdf_restore_detached(page.page, detached) == MEGAPDF_ERR_REDACT,
              "#173 an undo handle from before the redaction can no longer be restored");
        megapdf_discard_detached(detached);
    }
}

}  // namespace

// --------------------------------------------------------------------------
// #119: what rewriting a page must keep. Any body-text edit makes PDFium regenerate
// the whole content stream, so each case is one page whose first line is retyped
// longer, then saved and reopened: every other line must keep its text and place.
// `fixed_by` is the MegaPDF PDFium patch (tools/pdfium/patches) that makes the case
// editable; 0 means stock PDFium already keeps it. Below that level the guard must
// refuse the edit and leave the page exactly as it was.

// Objects 1-5 are the catalog, page tree, page, /F1 and the content stream; `extra_fonts`
// adds entries to the page's /Font dictionary, and `extra_objects` become objects 6, 7, ...
std::vector<unsigned char> one_page_pdf(const std::string& content, const std::string& font_dict,
                                        const std::string& extra_resources = "", const std::string& extra_fonts = "",
                                        const std::vector<std::string>& extra_objects = {},
                                        const std::string& page_extra = "", const std::string& contents = "5 0 R") {
    std::string pdf = "%PDF-1.4\n";
    std::vector<size_t> offsets;
    auto add = [&](const std::string& body) { offsets.push_back(pdf.size()); pdf += std::to_string(offsets.size()) + " 0 obj\n" + body + "\nendobj\n"; };
    add("<< /Type /Catalog /Pages 2 0 R >>");
    add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    add("<< /Type /Page /Parent 2 0 R " + page_extra + " /MediaBox [0 0 612 792] /Resources << /Font << /F1 4 0 R " + extra_fonts + " >> " +
        extra_resources + " >> /Contents " + contents + " >>");
    add(font_dict);
    add("<< /Length " + std::to_string(content.size()) + " >>\nstream\n" + content + "\nendstream");
    for (const std::string& object : extra_objects) add(object);
    const size_t xref = pdf.size();
    pdf += "xref\n0 " + std::to_string(offsets.size() + 1) + "\n0000000000 65535 f \n";
    for (size_t off : offsets) { char line[32]; std::snprintf(line, sizeof line, "%010zu 00000 n \n", off); pdf += line; }
    pdf += "trailer\n<< /Size " + std::to_string(offsets.size() + 1) + " /Root 1 0 R >>\nstartxref\n" + std::to_string(xref) + "\n%%EOF\n";
    return std::vector<unsigned char>(pdf.begin(), pdf.end());
}

// The page the layout-guard tests use for a refusal, on every platform (#118, #128): a form XObject
// whose text sets no font, so it draws in the font, size and colour set before its "Do". PDFium's
// writer writes each object's own state and never the text state a form inherits, so regenerating
// the page loses the form's text. (Text used as a clip, 7 Tr, was this page until patch 0018.)
const char* const kFormInheritingTextPage = "BT /F1 24 Tf 72 700 Td (Spaced report) Tj ET q /F1 72 Tf 0 0 1 rg /Fm1 Do Q";
const char* const kFormInheritingTextResources = "/XObject << /Fm1 6 0 R >>";
std::string form_inheriting_text_object() {
    return "<< /Type /XObject /Subtype /Form /BBox [0 0 612 792] /Resources << /Font << /F1 4 0 R >> >> /Length 24 >>\n"
           "stream\nBT 72 480 Td (FORM) Tj ET\nendstream";
}

struct RunShot {
    int object_index;
    megapdf_rect bounds;
    U16 text;   // authored text, trailing separators trimmed
};

std::vector<RunShot> run_shots(const megapdf_page* page) {
    std::vector<RunShot> out;
    megapdf_text* t = megapdf_text_load(page, MEGAPDF_TEXT_ALL);
    for (size_t i = 0; i < megapdf_text_run_count(t); i++) {
        megapdf_text_run r{};
        megapdf_text_run_get(t, i, &r);
        U16 text = run_string(t, i, MEGAPDF_TEXT_RUN_TEXT);
        while (!text.empty() && (text.back() == 0 || text.back() == ' ' || text.back() == '\r' || text.back() == '\n')) text.pop_back();
        out.push_back(RunShot{r.object_index, r.bounds, text});
    }
    megapdf_text_free(t);
    return out;
}

void test_rewrite_fidelity() {
    const int patches = MEGAPDF_PDFIUM_PATCHES;
    const std::string helvetica = "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>";
    struct Case {
        const char* name;
        std::string content;
        int fixed_by;
        std::string resources = "";   // extra entries for the page's /Resources
        std::string fonts = "";       // extra entries for its /Font dictionary
        std::vector<std::string> objects = {};   // objects 6, 7, ...
        std::string contents = "5 0 R";          // the page's /Contents
    };
    auto stream_object = [](const std::string& body) {
        return "<< /Length " + std::to_string(body.size()) + " >>\nstream\n" + body + "\nendstream";
    };
    const std::string checker_image = [] {
        std::string pixels;
        for (int y = 0; y < 16; y++)
            for (int x = 0; x < 16; x++) pixels += static_cast<char>(((x + y) & 1) ? 255 : 0);
        return "<< /Type /XObject /Subtype /Image /Width 16 /Height 16 /ColorSpace /DeviceGray /BitsPerComponent 8 /Length 256 >>\nstream\n" +
               pixels + "\nendstream";
    }();
    const std::string type3_glyph = "<< /Length 38 >>\nstream\n1000 0 0 0 750 750 d1 0 0 750 750 re f\nendstream";
    const std::string monospaced_widths = [] {
        std::string widths;
        for (int i = 32; i <= 126; i++) widths += " 600";
        return widths;
    }();
    const std::vector<Case> cases = {
        {"plain text", "BT /F1 18 Tf 72 700 Td (Plain heading) Tj ET BT /F1 12 Tf 72 660 Td (Body line under it) Tj ET", 0},
        {"kerned TJ", "BT /F1 18 Tf 72 700 Td [(Ke) -120 (rned) 250 (heading)] TJ ET BT /F1 12 Tf 72 660 Td [(Body) -300 (kerned)] TJ ET", 0},
        {"character spacing, inherited by the next line",
         "BT /F1 18 Tf 4 Tc 72 700 Td (Spaced heading) Tj ET BT /F1 12 Tf 72 660 Td (Inherits the spacing) Tj ET", 1},
        {"word spacing", "BT /F1 18 Tf 10 Tw 72 700 Td (Word spaced heading) Tj ET BT /F1 12 Tf 72 660 Td (Body with several words) Tj ET", 1},
        {"character and word spacing",
         "BT /F1 18 Tf 2 Tc 6 Tw 72 700 Td (Both kinds of spacing) Tj ET BT /F1 12 Tf 72 660 Td (Body with both kinds) Tj ET", 1},
        {"negative character spacing", "BT /F1 18 Tf -0.8 Tc 72 700 Td (Tight heading) Tj ET BT /F1 12 Tf 72 660 Td (Tight body line) Tj ET", 1},
        {"spacing reset for the next line",
         "BT /F1 18 Tf 3 Tc 72 700 Td (Spaced heading) Tj ET BT /F1 12 Tf 0 Tc 72 660 Td (Unspaced body) Tj ET", 1},
        {"spacing only on the untouched line",
         "BT /F1 18 Tf 72 700 Td (Plain heading) Tj ET BT /F1 12 Tf 2 Tc 5 Tw 72 660 Td (Spaced body line below) Tj ET", 1},
        {"kerned TJ under character spacing",
         "BT /F1 18 Tf 1.5 Tc 72 700 Td [(Ke) -120 (rned) 250 (heading)] TJ ET BT /F1 12 Tf 72 660 Td [(Body) -300 (kerned)] TJ ET", 1},
        {"horizontal scaling with character spacing",
         "BT /F1 18 Tf 80 Tz 2 Tc 72 700 Td (Scaled spaced heading) Tj ET BT /F1 12 Tf 72 660 Td (Body inherits both) Tj ET", 1},
        // Colour: the stock writer keeps only DeviceRGB and DeviceGray; every other
        // colour space fell back to black (#122).
        {"gray text colour", "BT /F1 18 Tf 72 700 Td (Plain heading) Tj ET 0.4 g BT /F1 12 Tf 72 660 Td (Gray body line) Tj ET", 0},
        {"CMYK text colour", "BT /F1 18 Tf 72 700 Td (Plain heading) Tj ET 0.1 0.9 0.2 0 k BT /F1 12 Tf 72 660 Td (Magenta body line) Tj ET", 2},
        {"CMYK outlined text",
         "BT /F1 18 Tf 72 700 Td (Plain heading) Tj ET 0 0.8 0.8 0 K 1 w BT /F1 16 Tf 1 Tr 72 660 Td (Outlined body line) Tj ET", 2},
        {"CMYK box beside the text",
         "BT /F1 18 Tf 72 700 Td (Plain heading) Tj ET 0.7 0.1 0 0 k 72 600 200 30 re f 0 g BT /F1 12 Tf 72 560 Td (Body under a box) Tj ET", 2},
        {"spot (Separation) colour",
         "BT /F1 18 Tf 72 700 Td (Plain heading) Tj ET /CS1 cs 1 scn BT /F1 12 Tf 72 660 Td (Spot coloured body) Tj ET", 2,
         "/ColorSpace << /CS1 [/Separation /Spot /DeviceCMYK << /FunctionType 2 /Domain [0 1] /C0 [0 0 0 0] /C1 [0 1 0.2 0] /N 1 >>] >>"},
        {"indexed colour",
         "BT /F1 18 Tf 72 700 Td (Plain heading) Tj ET /CS1 cs 1 sc BT /F1 12 Tf 72 660 Td (Indexed colour body) Tj ET", 2,
         "/ColorSpace << /CS1 [/Indexed /DeviceRGB 1 <FF000000A040>] >>"},
        {"CalRGB colour",
         "BT /F1 18 Tf 72 700 Td (Plain heading) Tj ET /CS1 cs 0.2 0.6 0.9 sc BT /F1 12 Tf 72 660 Td (Calibrated body) Tj ET", 2,
         "/ColorSpace << /CS1 [/CalRGB << /WhitePoint [0.9505 1 1.089] /Gamma [2.2 2.2 2.2] >>] >>"},
        {"Lab colour",
         "BT /F1 18 Tf 72 700 Td (Plain heading) Tj ET /CS1 cs 50 60 -40 sc BT /F1 12 Tf 72 660 Td (Lab coloured body) Tj ET", 2,
         "/ColorSpace << /CS1 [/Lab << /WhitePoint [0.9505 1 1.089] /Range [-100 100 -100 100] >>] >>"},
        // Fonts: Type3 text was dropped from a rewritten stream, after an unbalanced
        // q BT (#123); and two different fonts sharing a BaseFont were merged into
        // whichever the writer met first.
        {"Type3 text on the untouched line",
         "BT /F1 18 Tf 72 700 Td (Plain heading) Tj ET BT /F2 14 Tf 72 660 Td (aaaa) Tj ET BT /F1 12 Tf 72 620 Td (After the Type3 line) Tj ET", 3,
         "", "/F2 6 0 R",
         {"<< /Type /Font /Subtype /Type3 /FontBBox [0 0 750 750] /FontMatrix [0.001 0 0 0.001 0 0] /CharProcs << /a 7 0 R >> "
          "/Encoding << /Type /Encoding /Differences [97 /a] >> /FirstChar 97 /LastChar 97 /Widths [1000] /Resources << >> >>",
          type3_glyph}},
        {"two fonts sharing a BaseFont",
         "BT /F1 18 Tf 72 700 Td (Plain heading) Tj ET BT /F2 14 Tf 72 660 Td (ABBA) Tj ET", 3,
         "", "/F2 6 0 R",
         {"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding << /Type /Encoding /BaseEncoding /WinAnsiEncoding "
          "/Differences [65 /Z 66 /Y] >> >>"}},
        // Objects the stock writer dropped or never wrote: inline images and shading
        // (sh) objects (#124). Forms and clipping are written by stock PDFium.
        {"inline image beside the text",
         "BT /F1 18 Tf 72 700 Td (Plain heading) Tj ET q 100 0 0 50 72 580 cm BI /W 2 /H 2 /BPC 8 /CS /RGB /F /AHx ID "
         "FF000000FF000000FFFFFF00> EI Q BT /F1 12 Tf 72 540 Td (Body under an image) Tj ET", 4},
        {"shading (sh) under a clip",
         "BT /F1 18 Tf 72 700 Td (Plain heading) Tj ET q 72 570 330 40 re W n /Sh1 sh Q BT /F1 12 Tf 72 540 Td (Body under a gradient) Tj ET", 4,
         "/Shading << /Sh1 << /ShadingType 2 /ColorSpace /DeviceRGB /Coords [72 580 400 580] "
         "/Function << /FunctionType 2 /Domain [0 1] /C0 [1 1 0] /C1 [0 0.5 1] /N 1 >> >> >>"},
        {"form XObject beside the text",
         "BT /F1 18 Tf 72 700 Td (Plain heading) Tj ET q 1 0 0 1 72 580 cm /Fm1 Do Q BT /F1 12 Tf 72 540 Td (Body under a form) Tj ET", 0,
         "/XObject << /Fm1 6 0 R >>", "",
         {"<< /Type /XObject /Subtype /Form /BBox [0 0 100 100] /Length 24 >>\nstream\n0 0 1 rg 0 0 100 50 re f\nendstream"}},
        {"clipped body text",
         "BT /F1 18 Tf 72 700 Td (Plain heading) Tj ET q 72 650 90 30 re W n BT /F1 14 Tf 72 660 Td (Clipped body line runs past its clip) Tj ET Q", 0},
        // Several content streams (#125). PDFium regenerated only the stream holding the
        // edit, inside its own q/Q; a text block or saved state that straddled a stream
        // boundary lost what the untouched neighbour depended on, and objects vanished.
        {"four self-contained content streams",
         "BT /F1 18 Tf 72 700 Td (Plain heading) Tj ET", 0, "", "",
         {stream_object("BT /F1 12 Tf 72 660 Td (Second stream line) Tj ET"), stream_object("BT /F1 12 Tf 72 630 Td (Third stream line) Tj ET"),
          stream_object("0 0 1 rg 72 580 200 20 re f")},
         "[5 0 R 6 0 R 7 0 R 8 0 R]"},
        {"text block split across two content streams",
         "BT /F1 18 Tf 72 700 Td (Plain heading) Tj ET BT /F1 12 Tf 72 660 Td", 5, "", "",
         {stream_object("(Body split across two streams) Tj ET")},
         "[5 0 R 6 0 R]"},
        {"saved state split across two content streams",
         "BT /F1 18 Tf 72 700 Td (Plain heading) Tj ET q 1 0 0 1 0 -40 cm", 5, "", "",
         {stream_object("BT /F1 12 Tf 72 660 Td (Body in a shifted state) Tj ET Q BT /F1 12 Tf 72 600 Td (After the restore) Tj ET")},
         "[5 0 R 6 0 R]"},
        // A transform left open across streams that does not commute with the next one (#125).
        // After a regenerated stream PDFium restored the CTM as prev^-1 * ctm rather than
        // ctm * prev^-1, so the streams after it drew in the wrong place; once patch 5
        // regenerated every stream it hit any page whose producer leaves a flip or scale open.
        // The edited heading sits in the middle stream; translations alone commute and hid it.
        {"scale then translation left open across content streams",
         "q 0.5 0 0 0.5 0 0 cm", 7, "", "",
         {stream_object("q 1 0 0 1 100 400 cm BT /F1 18 Tf 72 700 Td (Plain heading) Tj ET"),
          stream_object("BT /F1 12 Tf 72 600 Td (Body after both transforms) Tj ET Q Q")},
         "[5 0 R 6 0 R 7 0 R]"},
        // An open path shaped like a rectangle (#125). The writer wrote any four-cornered path
        // as "re", which is closed, so a stroked three-sided box gained its fourth side.
        {"stroked open three-sided box",
         "BT /F1 18 Tf 72 700 Td (Plain heading) Tj ET q 4 w 0 0 1 RG 72 500 m 72 560 l 272 560 l 272 500 l S Q", 8},
        // Images drawn inside a q ... cm that one stream opens and the next closes (#125). The
        // writer threaded the CTM between regenerated streams through float inverses of large
        // image matrices, and the drift resampled the images.
        {"images whose saved state straddles content streams",
         "BT /F1 18 Tf 72 700 Td (Plain heading) Tj ET q 431.52 0 0 -186.24 90 666 cm /Im1 Do", 9, "/XObject << /Im1 6 0 R >>", "",
         {checker_image,
          stream_object("Q q 112.32 0 0 -46.56 409.68 136.56 cm /Im1 Do"),
          stream_object("Q BT /F1 12 Tf 72 420 Td (Body under the images) Tj ET")},
         "[5 0 R 7 0 R 8 0 R]"},
        // Graphics state (#125): the writer knew only alpha and blend mode, so soft masks
        // and the other ExtGState entries were dropped, and the miter limit was never written.
        {"soft mask over a box",
         "BT /F1 18 Tf 72 700 Td (Plain heading) Tj ET q /GS1 gs 0 0 1 rg 72 560 200 60 re f Q BT /F1 12 Tf 72 520 Td (Body under a masked box) Tj ET", 6,
         "/ExtGState << /GS1 << /SMask << /S /Luminosity /G 6 0 R >> >> >>", "",
         {"<< /Type /XObject /Subtype /Form /BBox [0 0 612 792] /Group << /S /Transparency /CS /DeviceGray >> /Length 22 >>\nstream\n1 g 72 560 100 60 re f\nendstream"}},
        // Soft masks set under a flipped, scaled CTM (#140). PDFium fixes a mask's matrix to the CTM
        // at its "gs"; the writer replayed the ExtGState before the object's "cm", at the identity,
        // so once the page was parsed again the mask covered another part of it. The mask lets
        // through only x < 200 pt; replayed at the identity it let through the whole box or line.
        {"soft mask over a box under a flipped, scaled CTM",
         "BT /F1 18 Tf 72 700 Td (Plain heading) Tj ET q 0.5 0 0 -0.5 0 792 cm /GS1 gs 0 0 1 rg 144 344 400 120 re f Q "
         "BT /F1 12 Tf 72 520 Td (Body under a masked box) Tj ET", 13,
         "/ExtGState << /GS1 << /SMask << /S /Luminosity /G 6 0 R >> >> >>", "",
         {"<< /Type /XObject /Subtype /Form /BBox [0 0 1224 1584] /Group << /S /Transparency /CS /DeviceGray >> /Length 21 >>\nstream\n1 g 0 0 400 1584 re f\nendstream"}},
        {"soft mask over text under a flipped, scaled CTM",
         "BT /F1 18 Tf 72 700 Td (Plain heading) Tj ET q 0.5 0 0 -0.5 0 792 cm /GS1 gs "
         "BT /F1 48 Tf 1 0 0 -1 144 464 Tm (Masked body words here) Tj ET Q BT /F1 12 Tf 72 500 Td (Body after it) Tj ET", 13,
         "/ExtGState << /GS1 << /SMask << /S /Luminosity /G 6 0 R >> >> >>", "",
         {"<< /Type /XObject /Subtype /Form /BBox [0 0 1224 1584] /Group << /S /Transparency /CS /DeviceGray >> /Length 21 >>\nstream\n1 g 0 0 400 1584 re f\nendstream"}},
        // A font written straight into the page's resources with its own /Widths (#141). The writer
        // rebuilt a direct font dictionary from its base font and encoding alone, so every run in it
        // came back at the standard font's advances.
        {"font dictionary written directly in the resources, with its own widths",
         "BT /F2 18 Tf 72 700 Td (Plain heading) Tj ET BT /F2 12 Tf 72 660 Td (Body in the same direct font) Tj ET", 14,
         "", "/F2 << /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding /FirstChar 32 /LastChar 126 /Widths [" +
                 monospaced_widths + " ] >>"},
        // A form XObject with no /Resources of its own draws with the page's (#125). The writer kept
        // only the resources the page's own objects name, so the image or font that only the form's
        // content names was removed, and the form drew nothing, or its text in a substitute font.
        {"form XObject without resources, drawing an image named by the page",
         "BT /F1 18 Tf 72 700 Td (Plain heading) Tj ET q /Fm1 Do Q BT /F1 12 Tf 72 540 Td (Body under a form) Tj ET", 15,
         "/XObject << /Fm1 6 0 R /Im1 7 0 R >>", "",
         {"<< /Type /XObject /Subtype /Form /BBox [0 0 612 792] /Length 33 >>\nstream\nq 200 0 0 100 72 580 cm /Im1 Do Q\nendstream",
          checker_image}},
        {"form XObject without resources, drawing text in a font named by the page",
         "BT /F1 18 Tf 72 700 Td (Plain heading) Tj ET q /Fm1 Do Q BT /F1 12 Tf 72 540 Td (Body under a form) Tj ET", 15,
         "/XObject << /Fm1 6 0 R >>", "/F2 7 0 R",
         {"<< /Type /XObject /Subtype /Form /BBox [0 0 612 792] /Length 40 >>\nstream\nBT /F2 20 Tf 72 600 Td (MMMM WWWW) Tj ET\nendstream",
          "<< /Type /Font /Subtype /Type1 /BaseFont /Courier /Encoding /WinAnsiEncoding >>"}},
        // Text stroked under a scaled CTM (#125). PDFium folds the CTM into the text matrix and keeps
        // it apart for the stroke; the writer wrote the text matrix alone, so the line width applied
        // in page space and the outline came back ten or more times thicker.
        {"outlined text under a scaled CTM",
         "BT /F1 18 Tf 72 700 Td (Plain heading) Tj ET q 0.1 0 0 0.1 0 0 cm 2 Tr 12 w BT /F1 240 Tf 720 6000 Td (Outlined body) Tj ET Q "
         "BT /F1 12 Tf 72 540 Td (Body after it) Tj ET", 16},
        {"stroked text under a flipped, scaled CTM",
         "BT /F1 18 Tf 72 700 Td (Plain heading) Tj ET q 0.5 0 0 -0.5 0 792 cm 1 Tr 4 w "
         "BT /F1 48 Tf 1 0 0 -1 144 400 Tm (Stroked flipped body) Tj ET Q BT /F1 12 Tf 72 500 Td (Body after it) Tj ET", 16},
        // A tiling pattern set through a [/Pattern base] colour space (#125). The writer dropped any
        // pattern whose space was an array, so what it filled painted solid black; an uncoloured
        // pattern (PaintType 2) also needs its components written in the base space.
        {"coloured tiling pattern through a [/Pattern /DeviceRGB] space",
         "BT /F1 18 Tf 72 700 Td (Plain heading) Tj ET q /CS1 cs /P1 scn 72 560 300 60 re f Q "
         "BT /F1 12 Tf 72 520 Td (Body under a patterned box) Tj ET", 17,
         "/ColorSpace << /CS1 [/Pattern /DeviceRGB] >> /Pattern << /P1 6 0 R >>", "",
         {"<< /Type /Pattern /PatternType 1 /PaintType 1 /TilingType 1 /BBox [0 0 20 20] /XStep 20 /YStep 20 /Resources << >> "
          "/Length 23 >>\nstream\n1 0 0 rg 0 0 10 10 re f\nendstream"}},
        {"uncoloured tiling pattern with its colour in the base space",
         "BT /F1 18 Tf 72 700 Td (Plain heading) Tj ET q /CS1 cs 0 0.4 1 /P1 scn 72 560 300 60 re f Q "
         "BT /F1 12 Tf 72 520 Td (Body under a patterned box) Tj ET", 17,
         "/ColorSpace << /CS1 [/Pattern /DeviceRGB] >> /Pattern << /P1 6 0 R >>", "",
         {"<< /Type /Pattern /PatternType 1 /PaintType 2 /TilingType 1 /BBox [0 0 20 20] /XStep 20 /YStep 20 /Resources << >> "
          "/Length 14 >>\nstream\n0 0 10 10 re f\nendstream"}},
        // Glyphs as a clip (7 Tr) over what is drawn after them (#125). The writer wrote only path
        // clips, and the clipping text as its own object inside q ... Q, so the clip ended there and
        // the box drawn through the word filled its whole rectangle.
        {"box drawn through a glyph clip",
         "BT /F1 18 Tf 72 700 Td (Plain heading) Tj ET q BT /F1 96 Tf 7 Tr 72 560 Td (MASK) Tj ET 0 0 1 rg 72 540 400 140 re f Q "
         "BT /F1 12 Tf 72 500 Td (Body under a clipped box) Tj ET", 18},
        // A gray colour set before a form that sets its own colour by one component (#125). The writer
        // wrote DeviceGray as RGB, so the colour space the form inherits changed with it, and the
        // form's "0.5 SC" was read in RGB: its gray line came back black.
        {"gray stroke colour before a form that sets a colour by its component alone",
         "BT /F1 18 Tf 72 700 Td (Plain heading) Tj ET q 0 G /Fm1 Do Q BT /F1 12 Tf 72 520 Td (Body under a form) Tj ET", 19,
         "/XObject << /Fm1 6 0 R >>", "",
         {"<< /Type /XObject /Subtype /Form /BBox [0 0 612 792] /Length 31 >>\nstream\n6 w 0.5 SC 72 560 m 400 560 l S\nendstream"}},
        // The miter limit (patch 6 writes "M") is not a case here: PDFium's rasteriser draws a
        // stroked corner identically whatever the limit or join, so the render-based guard
        // cannot see it lost. Its survival belongs to an operator-level check (#126).
        {"gradient pattern on text",
         "BT /F1 18 Tf 72 700 Td (Plain heading) Tj ET /Pattern cs /P1 scn BT /F1 24 Tf 72 640 Td (Gradient body line) Tj ET", 2,
         "/Pattern << /P1 << /PatternType 2 /Shading << /ShadingType 2 /ColorSpace /DeviceRGB /Coords [72 0 400 0] "
         "/Function << /FunctionType 2 /Domain [0 1] /C0 [1 0 0] /C1 [0 0 1] /N 1 >> >> >> >>"},
    };

    const auto replacement = utf16("A much longer replacement for the heading");
    U16 replacement_text(replacement.begin(), replacement.end() - 1);
    for (const Case& c : cases) {
        const std::string name = c.name;
        auto bytes = one_page_pdf(c.content, helvetica, c.resources, c.fonts, c.objects, "", c.contents);
        megapdf_document* d = megapdf_open(bytes.data(), bytes.size(), nullptr);
        check(d != nullptr, name + ": opens");
        if (!d) continue;
        {
            Page p(d, 0);
            megapdf_text* t = megapdf_text_load(p.page, MEGAPDF_TEXT_ALL);
            size_t first_run = 0;
            const bool has_line = megapdf_text_line_count(t) > 0 && megapdf_text_line_runs(t, 0, &first_run, 1) > 0;
            megapdf_text_run target{};
            if (has_line) megapdf_text_run_get(t, first_run, &target);
            megapdf_text_free(t);
            check(has_line, name + ": has a first line");
            const std::vector<RunShot> before = run_shots(p.page);
            const bool expect_editable = patches >= c.fixed_by;
            const int editable = megapdf_text_editable(p.page, target.object_index);
            check(editable == (expect_editable ? 1 : 0), name + ": editable with " + std::to_string(patches) + " patch(es)",
                  std::to_string(editable));
            megapdf_layout_verdict why{};
            const int reason = megapdf_text_editable_reason(p.page, target.object_index, &why);
            check(reason == editable && why.editable == editable && (why.cause == MEGAPDF_LAYOUT_OK) == (editable == 1),
                  name + ": the layout verdict agrees (#128)", "cause " + std::to_string(why.cause));

            int outcome = -1;
            const int status = megapdf_set_text(p.page, target.object_index, replacement.data(), 0, &outcome, nullptr);
            if (!expect_editable) {
                check(status == MEGAPDF_ERR_LAYOUT, name + ": refused while unpatched", std::to_string(status));
                const std::vector<RunShot> after = run_shots(p.page);
                bool untouched = after.size() == before.size();
                for (size_t i = 0; untouched && i < before.size(); i++)
                    untouched = after[i].text == before[i].text && rect_close(after[i].bounds, before[i].bounds, 0.01);
                check(untouched, name + ": a refused page is untouched");
            } else {
                check(status == MEGAPDF_OK, name + ": the edit goes through", std::to_string(status));
                std::vector<unsigned char> saved;
                check(megapdf_save(d, collect, &saved) == MEGAPDF_OK, name + ": saves");
                keep_saved("rewrite-fidelity", saved);
                megapdf_document* again = megapdf_open(saved.data(), saved.size(), nullptr);
                check(again != nullptr, name + ": the saved file reopens");
                if (again) {
                    Page q(again, 0);
                    const std::vector<RunShot> reopened = run_shots(q.page);
                    bool edited_found = false;
                    for (const RunShot& r : reopened) edited_found = edited_found || r.text == replacement_text;
                    check(edited_found, name + ": the new text reads back after reopening");
                    for (const RunShot& b : before) {
                        if (b.object_index == target.object_index || b.text.empty()) continue;
                        double best = 1e9;
                        for (const RunShot& r : reopened) {
                            if (r.text != b.text) continue;
                            const double moved = std::max({std::fabs(r.bounds.left - b.bounds.left), std::fabs(r.bounds.bottom - b.bounds.bottom),
                                                           std::fabs(r.bounds.right - b.bounds.right), std::fabs(r.bounds.top - b.bounds.top)});
                            best = std::min(best, moved);
                        }
                        check(best <= 0.5, name + ": an untouched line keeps its text and place", best > 1e8 ? "text changed" : std::to_string(best) + " pt");
                    }
                }
                megapdf_close(again);
            }
        }
        megapdf_close(d);
    }
}

// --------------------------------------------------------------------------
// #126: the edits people actually make, beyond fixing a spelling mistake. These are
// plain pages every PDFium level can rewrite; what is under test is the edit itself:
// what it accepts, what reads back, where it lands, what undo restores.

U16 u16(const char* utf8) {
    U16 out;
    const unsigned char* c = reinterpret_cast<const unsigned char*>(utf8);
    while (*c) {
        uint32_t cp;
        if (*c < 0x80) { cp = *c++; }
        else if ((*c >> 5) == 0x6) { cp = ((c[0] & 0x1Fu) << 6) | (c[1] & 0x3Fu); c += 2; }
        else if ((*c >> 4) == 0xE) { cp = ((c[0] & 0x0Fu) << 12) | ((c[1] & 0x3Fu) << 6) | (c[2] & 0x3Fu); c += 3; }
        else { cp = ((c[0] & 0x07u) << 18) | ((c[1] & 0x3Fu) << 12) | ((c[2] & 0x3Fu) << 6) | (c[3] & 0x3Fu); c += 4; }
        if (cp >= 0x10000) {
            cp -= 0x10000;
            out.push_back(static_cast<unsigned short>(0xD800 + (cp >> 10)));
            out.push_back(static_cast<unsigned short>(0xDC00 + (cp & 0x3FF)));
        } else {
            out.push_back(static_cast<unsigned short>(cp));
        }
    }
    out.push_back(0);
    return out;
}

U16 without_nul(const U16& z) { return z.empty() ? z : U16(z.begin(), z.end() - 1); }

struct OpenDoc {
    std::vector<unsigned char> bytes;
    megapdf_document* doc = nullptr;
    explicit OpenDoc(std::vector<unsigned char> b) : bytes(std::move(b)) { doc = megapdf_open(bytes.data(), bytes.size(), nullptr); }
    ~OpenDoc() { megapdf_close(doc); }
    OpenDoc(const OpenDoc&) = delete;
    OpenDoc& operator=(const OpenDoc&) = delete;
};

// #593: megapdf_shrink_images_cancellable. The rules are megapdf_shrink_images()'s (tested in
// test_save_flatten_images, which now runs through this function as a wrapper); here, progress,
// the cancel flag, the lock let go during the encode, a close mid-run, and the stale-index guard.
struct ShrinkProbe {
    int encodes = 0;
    int releases = 0;
    std::vector<std::pair<int, int>> progress;
    std::function<void(int)> on_encode;            // given the encode's 1-based number
    std::function<void(int, int)> on_progress;
    std::function<void()> on_release;
};

int probe_encode(void* ctx, const unsigned char*, int, int, double, unsigned char** out, size_t* len) {
    auto* probe = static_cast<ShrinkProbe*>(ctx);
    probe->encodes++;
    if (probe->on_encode) probe->on_encode(probe->encodes);
    *out = const_cast<unsigned char*>(kTinyJpeg);
    *len = sizeof kTinyJpeg;
    return 1;
}

void probe_release(void* ctx, unsigned char*) {
    auto* probe = static_cast<ShrinkProbe*>(ctx);
    probe->releases++;
    if (probe->on_release) probe->on_release();
}

void probe_progress(void* ctx, int done, int total) {
    auto* probe = static_cast<ShrinkProbe*>(ctx);
    probe->progress.emplace_back(done, total);
    if (probe->on_progress) probe->on_progress(done, total);
}

std::string pairs(const std::vector<std::pair<int, int>>& v) {
    std::string s;
    for (const auto& p : v) s += "(" + std::to_string(p.first) + "," + std::to_string(p.second) + ")";
    return s;
}

void test_shrink_progress_and_cancel() {
    // 64 px drawn at 20 pt: oversized (target 42 px) and 12,288 bytes stored, so every image is
    // re-encoded, and the 632-byte JPEG is far under 90% of it.
    const auto three = images_pdf(3, 64, 20);

    // (a) Progress before the first image and after each one; both counts filled.
    {
        OpenDoc d(three);
        ShrinkProbe probe;
        int counts[MEGAPDF_SHRINK_COUNTS] = {-1, -1};
        const int status = megapdf_shrink_images_cancellable(d.doc, probe_encode, probe_release, probe_progress, &probe, nullptr,
                                                             counts, MEGAPDF_SHRINK_COUNTS);
        const std::vector<std::pair<int, int>> expected{{0, 3}, {1, 3}, {2, 3}, {3, 3}};
        check(status == MEGAPDF_OK, "shrink (#593): a three-image run returns OK", std::to_string(status));
        check(probe.progress == expected, "shrink (#593): progress is (0,3) then one call per image", pairs(probe.progress));
        check(counts[MEGAPDF_SHRINK_CONSIDERED] == 3 && counts[MEGAPDF_SHRINK_REPLACED] == 3, "shrink (#593): considered 3, replaced 3",
              std::to_string(counts[0]) + " " + std::to_string(counts[1]));
        check(probe.encodes == 3 && probe.releases == 3, "shrink (#593): every encoded buffer is released",
              std::to_string(probe.encodes) + " " + std::to_string(probe.releases));
    }

    // (b) A flag raised during the second progress call (after the first image) stops the run.
    {
        OpenDoc d(three);
        ShrinkProbe probe;
        megapdf_cancel* cancel = megapdf_cancel_new();
        probe.on_progress = [&](int done, int) { if (done == 1) megapdf_cancel_raise(cancel); };
        int counts[MEGAPDF_SHRINK_COUNTS] = {-1, -1};
        const int status = megapdf_shrink_images_cancellable(d.doc, probe_encode, probe_release, probe_progress, &probe, cancel,
                                                             counts, MEGAPDF_SHRINK_COUNTS);
        check(status == MEGAPDF_ERR_CANCELLED, "shrink (#593): a raised flag returns CANCELLED", std::to_string(status));
        check(counts[MEGAPDF_SHRINK_CONSIDERED] == 1 && probe.encodes == 1, "shrink (#593): it stops before the second image",
              std::to_string(counts[0]) + " considered, " + std::to_string(probe.encodes) + " encodes");
        megapdf_cancel_free(cancel);
    }

    // (c) The lock is let go during the encode: a call on another document completes meanwhile.
    // With the lock held for the whole run it could not return until the shrink did. The future
    // lives outside the encode, so against a whole-run lock this fails rather than deadlocks.
    {
        OpenDoc d(images_pdf(1, 64, 20));
        OpenDoc other(images_pdf(2, 16, 20));
        ShrinkProbe probe;
        std::future<int> pages;
        bool completed = false;
        probe.on_encode = [&](int) {
            pages = std::async(std::launch::async, [&] { return megapdf_page_count(other.doc); });
            completed = pages.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
        };
        const int status = megapdf_shrink_images_cancellable(d.doc, probe_encode, probe_release, nullptr, &probe, nullptr, nullptr, 0);
        check(status == MEGAPDF_OK && completed && pages.valid() && pages.get() == 2,
              "shrink (#593): another document's call completes while the encode runs", std::to_string(status));
    }

    // (d) Its document closed during the encode: the close waits for the run, which then stops,
    // and nothing is used after it is freed (ASan on Linux).
    {
        std::vector<unsigned char> copy = three;
        megapdf_document* doc = megapdf_open(copy.data(), copy.size(), nullptr);
        ShrinkProbe probe;
        std::atomic<bool> started{false};
        std::atomic<bool> closed{false};
        bool closed_during_encode = true;
        bool closed_at_release = true;
        probe.on_release = [&] { closed_at_release = closed.load(); };
        std::thread close_thread;
        probe.on_encode = [&](int n) {
            if (n != 1) return;
            close_thread = std::thread([&] {
                started = true;
                megapdf_close(doc);
                closed = true;
            });
            for (int i = 0; i < 200 && !started; i++) std::this_thread::sleep_for(std::chrono::milliseconds(10));
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            closed_during_encode = closed.load();
        };
        int counts[MEGAPDF_SHRINK_COUNTS] = {-1, -1};
        const int status = megapdf_shrink_images_cancellable(doc, probe_encode, probe_release, probe_progress, &probe, nullptr,
                                                             counts, MEGAPDF_SHRINK_COUNTS);
        if (close_thread.joinable()) close_thread.join();
        check(status == MEGAPDF_ERR_CANCELLED, "shrink (#593): closing its document mid-run stops it", std::to_string(status));
        // The release on the stopping path runs after the run saw the close and before it
        // returned: the close must still be waiting then.
        check(!closed_during_encode && !closed_at_release && closed.load(),
              "shrink (#593): the close waits until the run has stopped");
        check(counts[MEGAPDF_SHRINK_CONSIDERED] == 1 && counts[MEGAPDF_SHRINK_REPLACED] == 0 && probe.releases == 1,
              "shrink (#593): a run stopped after an encode replaces nothing and still releases the buffer",
              std::to_string(counts[0]) + " " + std::to_string(counts[1]) + " " + std::to_string(probe.releases));
    }

    // (e) Every page regenerated during the first encode: the list's object indices may name other
    // objects now, so nothing is replaced, and the run still ends OK.
    {
        OpenDoc d(three);
        ShrinkProbe probe;
        int flattened = MEGAPDF_ERR_ARGUMENT;
        probe.on_encode = [&](int n) { if (n == 1) flattened = megapdf_flatten_all(d.doc); };
        int counts[MEGAPDF_SHRINK_COUNTS] = {-1, -1};
        const int status = megapdf_shrink_images_cancellable(d.doc, probe_encode, probe_release, probe_progress, &probe, nullptr,
                                                             counts, MEGAPDF_SHRINK_COUNTS);
        check(flattened == MEGAPDF_OK && status == MEGAPDF_OK && counts[MEGAPDF_SHRINK_REPLACED] == 0 &&
                  counts[MEGAPDF_SHRINK_CONSIDERED] == 3 && probe.encodes == 1 && probe.releases == 1,
              "shrink (#593): pages changed mid-run are skipped, not written at stale indices",
              std::to_string(status) + " " + std::to_string(counts[0]) + " " + std::to_string(counts[1]) + " " + std::to_string(probe.encodes));
    }

    // (g) Two pictures on one page: our own replacement of the first regenerates the page, which
    // must not make the second look changed by someone else.
    {
        OpenDoc d(images_pdf(1, 64, 20, 2));
        ShrinkProbe probe;
        int counts[MEGAPDF_SHRINK_COUNTS] = {-1, -1};
        const int status = megapdf_shrink_images_cancellable(d.doc, probe_encode, probe_release, nullptr, &probe, nullptr,
                                                             counts, MEGAPDF_SHRINK_COUNTS);
        check(status == MEGAPDF_OK && counts[MEGAPDF_SHRINK_CONSIDERED] == 2 && counts[MEGAPDF_SHRINK_REPLACED] == 2,
              "shrink (#593): both pictures on one page are replaced",
              std::to_string(status) + " " + std::to_string(counts[0]) + " " + std::to_string(counts[1]));
    }

    // Arguments and the slot contract: only min(count_slots, MEGAPDF_SHRINK_COUNTS) slots are
    // written, and they are zeroed even when the call is refused.
    {
        int counts[3] = {7, 7, 7};
        check(megapdf_shrink_images_cancellable(nullptr, probe_encode, nullptr, nullptr, nullptr, nullptr, counts, 3) == MEGAPDF_ERR_ARGUMENT &&
                  counts[0] == 0 && counts[1] == 0 && counts[2] == 7,
              "shrink (#593): a null document is refused, the known slots zeroed, the rest untouched");
        OpenDoc d(three);
        check(megapdf_shrink_images_cancellable(d.doc, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, 0) == MEGAPDF_ERR_ARGUMENT,
              "shrink (#593): a null encoder is refused");
        ShrinkProbe probe;
        int one[2] = {-1, 7};
        megapdf_shrink_images_cancellable(d.doc, probe_encode, probe_release, nullptr, &probe, nullptr, one, 1);
        check(one[0] == 3 && one[1] == 7, "shrink (#593): one slot asked for, one slot written",
              std::to_string(one[0]) + " " + std::to_string(one[1]));
    }
}

int first_line_object(const megapdf_page* page, size_t line = 0) {
    megapdf_text* t = megapdf_text_load(page, MEGAPDF_TEXT_ALL);
    int index = -1;
    size_t run = 0;
    if (megapdf_text_line_count(t) > line && megapdf_text_line_runs(t, line, &run, 1) > 0) {
        megapdf_text_run r{};
        megapdf_text_run_get(t, run, &r);
        index = r.object_index;
    }
    megapdf_text_free(t);
    return index;
}

int index_of_text(const megapdf_page* page, const char* text) {
    const U16 want = without_nul(u16(text));
    for (const RunShot& r : run_shots(page)) if (r.text == want) return r.object_index;
    return -1;
}

U16 text_of(const megapdf_page* page, int object_index) {
    for (const RunShot& r : run_shots(page)) if (r.object_index == object_index) return r.text;
    return {};
}

double font_size_of(const megapdf_page* page, int object_index) {
    megapdf_text* t = megapdf_text_load(page, MEGAPDF_TEXT_ALL);
    double size = -1;
    for (size_t i = 0; i < megapdf_text_run_count(t); i++) {
        megapdf_text_run r{};
        megapdf_text_run_get(t, i, &r);
        if (r.object_index == object_index) size = r.font_size;
    }
    megapdf_text_free(t);
    return size;
}

std::vector<unsigned char> save_bytes(megapdf_document* d, const char* test = "edit-scenarios") {
    std::vector<unsigned char> out;
    megapdf_save(d, collect, &out);
    keep_saved(test, out);
    return out;
}

std::vector<unsigned char> render_page(const megapdf_page* page) {
    std::vector<unsigned char> px(612 * 792 * 4, 0);
    megapdf_render(page, px.data(), 612, 792, 612 * 4, MEGAPDF_RENDER_BGRA);
    return px;
}

bool same_runs(const std::vector<RunShot>& a, const std::vector<RunShot>& b, double tol) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); i++)
        if (a[i].text != b[i].text || !rect_close(a[i].bounds, b[i].bounds, tol)) return false;
    return true;
}

void test_edit_scenarios() {
    const std::string helvetica = "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>";
    const std::string two_lines = "BT /F1 18 Tf 72 700 Td (Plain heading) Tj ET BT /F1 12 Tf 72 660 Td (Body line under it) Tj ET";

    // Accents, French punctuation, symbols, money and dates all exist in WinAnsi: each
    // stays in the run's own font and reads back exactly.
    for (const char* text : {"Reçu : « déjà payé » l’été", "€1 234,56 © 2026 – “reçu”", "$1,234.56 due 2026-09-13",
                             "13 sept. 2026, 14 h 05"}) {
        OpenDoc d(one_page_pdf(two_lines, helvetica));
        Page p(d.doc, 0);
        const int idx = first_line_object(p.page);
        const U16 want = u16(text);
        int outcome = -1;
        check(megapdf_set_text(p.page, idx, want.data(), 0, &outcome, nullptr) == MEGAPDF_OK, std::string("retype: ") + text);
        check(outcome == MEGAPDF_EDIT_IN_PLACE, std::string("stays in the run's own font: ") + text, std::to_string(outcome));
        check(text_of(p.page, idx) == without_nul(want), std::string("reads back exactly: ") + text);
    }

    // #824: a line that ends in a hyphen. PDFium reports that hyphen as U+0002, so the text an
    // app offers for editing carried a control character, and a line typed to end in a hyphen
    // did not read back as what was typed.
    {
        const std::string wrapped = "BT /F1 12 Tf 72 700 Td (Cut at the well-) Tj ET BT /F1 12 Tf 72 686 Td (known place) Tj ET";
        OpenDoc d(one_page_pdf(wrapped, helvetica));
        Page p(d.doc, 0);
        const int idx = first_line_object(p.page);
        const U16 offered = text_of(p.page, idx);
        check(offered == without_nul(u16("Cut at the well-")), "#824 a line-end hyphen reads as a hyphen");
        U16 edited = without_nul(u16("Stop"));
        edited.insert(edited.end(), offered.begin() + (offered.size() >= 3 ? 3 : 0), offered.end());
        const U16 want = edited;
        edited.push_back(0);
        int outcome = -1;
        const int status = megapdf_set_text(p.page, idx, edited.data(), 0, &outcome, nullptr);
        check(status == MEGAPDF_OK && outcome == MEGAPDF_EDIT_IN_PLACE, "#824 editing such a line keeps its own font",
              "status " + std::to_string(status) + " outcome " + std::to_string(outcome));
        check(text_of(p.page, idx) == want, "#824 the edited line reads back, hyphen and all");
    }
    {
        OpenDoc d(one_page_pdf(two_lines, helvetica));
        Page p(d.doc, 0);
        const int idx = first_line_object(p.page);
        const U16 want = u16("A heading cut off-");
        int outcome = -1;
        const int status = megapdf_set_text(p.page, idx, want.data(), 0, &outcome, nullptr);
        check(status == MEGAPDF_OK && outcome == MEGAPDF_EDIT_IN_PLACE, "#824 a line typed to end in a hyphen keeps its own font",
              "status " + std::to_string(status) + " outcome " + std::to_string(outcome));
        check(text_of(p.page, idx) == without_nul(want), "#824 and reads back as typed");
    }

    // Text no available face can draw is refused, and the page is left as it was (#130).
    for (const char* text : {"Invoice 請求書", "Paid ✅", "Thanks 😀"}) {
        OpenDoc d(one_page_pdf(two_lines, helvetica));
        Page p(d.doc, 0);
        const int idx = first_line_object(p.page);
        const auto before = run_shots(p.page);
        const U16 want = u16(text);
        int outcome = -1;
        const int status = megapdf_set_text(p.page, idx, want.data(), 0, &outcome, nullptr);
        check(status == MEGAPDF_ERR_NO_FONT, std::string("refused, not a single glyph missing: ") + text, "status " + std::to_string(status));
        check(same_runs(before, run_shots(p.page), 0.01), std::string("and the page is untouched: ") + text);
    }
    {
        OpenDoc d(one_page_pdf(two_lines, helvetica));
        Page p(d.doc, 0);
        const int idx = first_line_object(p.page);
        const auto before = run_shots(p.page);
        const U16 cjk = u16("日本語の見出し");
        int outcome = -1;
        megapdf_detached* original = nullptr;
        const int status = megapdf_set_text(p.page, idx, cjk.data(), 0, &outcome, &original);
        check(status == MEGAPDF_ERR_NO_FONT, "text no standard face can draw is refused",
              "status " + std::to_string(status) + " outcome " + std::to_string(outcome));
        if (status == MEGAPDF_OK) megapdf_discard_detached(original);
        check(same_runs(before, run_shots(p.page), 0.01), "a refused edit leaves the page untouched");
    }

    // Empty text is an argument error, not a deletion.
    {
        OpenDoc d(one_page_pdf(two_lines, helvetica));
        Page p(d.doc, 0);
        const U16 empty = {0};
        int outcome = -1;
        check(megapdf_set_text(p.page, first_line_object(p.page), empty.data(), 0, &outcome, nullptr) == MEGAPDF_ERR_ARGUMENT,
              "empty text is refused as an argument error");
    }

    // Much longer, then down to one word: each edit replaces the run at its own index.
    {
        OpenDoc d(one_page_pdf(two_lines, helvetica));
        Page p(d.doc, 0);
        const int idx = first_line_object(p.page);
        const auto before = run_shots(p.page);
        const U16 longer = u16("A heading that has grown to several times the length it had before the edit");
        const U16 shorter = u16("Short");
        int outcome = -1;
        check(megapdf_set_text(p.page, idx, longer.data(), 0, &outcome, nullptr) == MEGAPDF_OK, "lengthen a line a lot");
        megapdf_rect grown{};
        for (const RunShot& r : run_shots(p.page)) if (r.object_index == idx) grown = r.bounds;
        // Bounds are glyph boxes, so the left edge moves by the difference in the first
        // letters' side bearings ("P" to "A"), not by where the line starts.
        check(grown.right > before[0].bounds.right + 100 && std::fabs(grown.left - before[0].bounds.left) <= 2.0,
              "the longer line grows to the right from the same start",
              "left " + std::to_string(before[0].bounds.left) + " -> " + std::to_string(grown.left) + ", right " +
                  std::to_string(before[0].bounds.right) + " -> " + std::to_string(grown.right));
        check(megapdf_set_text(p.page, idx, shorter.data(), 0, &outcome, nullptr) == MEGAPDF_OK, "then shorten it to one word");
        check(text_of(p.page, idx) == without_nul(shorter) && run_shots(p.page).size() == before.size(),
              "the last edit reads back and no run was added or lost");
    }

    // Two edits to one line, undone in reverse order, end exactly where it started.
    {
        OpenDoc d(one_page_pdf(two_lines, helvetica));
        Page p(d.doc, 0);
        const int idx = first_line_object(p.page);
        const auto before = run_shots(p.page);
        const U16 first = u16("First revision"), second = u16("Second revision");
        megapdf_detached* r1 = nullptr;
        megapdf_detached* r2 = nullptr;
        int outcome = -1;
        check(megapdf_set_text(p.page, idx, first.data(), 0, &outcome, &r1) == MEGAPDF_OK && r1, "first edit hands back the original");
        check(megapdf_set_text(p.page, idx, second.data(), 0, &outcome, &r2) == MEGAPDF_OK && r2, "second edit hands back the first revision");
        megapdf_discard_detached(megapdf_detach_object(p.page, idx));
        check(megapdf_restore_object(p.page, r2, idx) == MEGAPDF_OK && text_of(p.page, idx) == without_nul(first), "undo the second edit");
        megapdf_discard_detached(megapdf_detach_object(p.page, idx));
        check(megapdf_restore_object(p.page, r1, idx) == MEGAPDF_OK, "undo the first edit");
        check(same_runs(before, run_shots(p.page), 0.01), "two undos put the page back exactly");
    }

    // Two lines edited, only the heading undone: the body keeps its edit.
    {
        OpenDoc d(one_page_pdf(two_lines, helvetica));
        Page p(d.doc, 0);
        const int head = first_line_object(p.page, 0), body = first_line_object(p.page, 1);
        const U16 head_text = text_of(p.page, head);
        const U16 new_head = u16("New heading"), new_body = u16("New body line");
        megapdf_detached* r_head = nullptr;
        megapdf_detached* r_body = nullptr;
        int outcome = -1;
        check(megapdf_set_text(p.page, head, new_head.data(), 0, &outcome, &r_head) == MEGAPDF_OK, "edit the heading");
        check(megapdf_set_text(p.page, body, new_body.data(), 0, &outcome, &r_body) == MEGAPDF_OK, "edit the body");
        megapdf_discard_detached(megapdf_detach_object(p.page, head));
        check(megapdf_restore_object(p.page, r_head, head) == MEGAPDF_OK, "undo only the heading");
        check(text_of(p.page, head) == head_text && text_of(p.page, body) == without_nul(new_body),
              "the heading is back and the body keeps its edit");
        megapdf_discard_detached(r_body);
    }

    // Deleting one word of a two-run line, then undoing it.
    {
        OpenDoc d(two_run_line_pdf());
        Page p(d.doc, 0);
        const auto before = run_shots(p.page);
        check(before.size() == 2, "two-run line has two runs", std::to_string(before.size()));
        if (before.size() == 2) {
            megapdf_detached* word = megapdf_detach_object(p.page, before[1].object_index);
            check(word != nullptr && run_shots(p.page).size() == 1, "the second word comes off");
            check(word && megapdf_restore_object(p.page, word, before[1].object_index) == MEGAPDF_OK, "and goes back");
            check(same_runs(before, run_shots(p.page), 0.01), "the line is exactly as it was");
        }
    }

    // Edit, save, reopen, edit again: every generation reads back and the body survives.
    {
        std::vector<unsigned char> bytes = one_page_pdf(two_lines, helvetica);
        for (const char* text : {"Second generation heading", "Third generation heading"}) {
            {
                OpenDoc d(bytes);
                Page p(d.doc, 0);
                const U16 want = u16(text);
                int outcome = -1;
                check(megapdf_set_text(p.page, first_line_object(p.page), want.data(), 0, &outcome, nullptr) == MEGAPDF_OK,
                      std::string("edit generation: ") + text);
                bytes = save_bytes(d.doc);
            }
            OpenDoc again(bytes);
            Page q(again.doc, 0);
            check(index_of_text(q.page, text) >= 0 && index_of_text(q.page, "Body line under it") >= 0,
                  std::string("after reopening, the edit and the body are both there: ") + text);
        }
    }

    // A rotated page, rotated text and skewed (faux-italic) text: the edit lands where the
    // line was, reads back exactly, and the rest stays put.
    const std::string rotated_text =
        "BT /F1 18 Tf 0.7071 0.7071 -0.7071 0.7071 150 450 Tm (Rotated heading) Tj ET BT /F1 12 Tf 72 700 Td (Body line under it) Tj ET";
    const std::string skewed_text = "BT /F1 18 Tf 1 0 0.3 1 72 600 Tm (Skewed heading) Tj ET BT /F1 12 Tf 72 700 Td (Body line under it) Tj ET";
    for (const auto& [name, content, page_extra, target] : {
             std::tuple<const char*, std::string, std::string, const char*>{"rotated page", two_lines, "/Rotate 90", "Plain heading"},
             std::tuple<const char*, std::string, std::string, const char*>{"rotated text", rotated_text, "", "Rotated heading"},
             std::tuple<const char*, std::string, std::string, const char*>{"skewed text", skewed_text, "", "Skewed heading"}}) {
        OpenDoc d(one_page_pdf(content, helvetica, "", "", {}, page_extra));
        Page p(d.doc, 0);
        const int idx = index_of_text(p.page, target);
        check(idx >= 0, std::string(name) + ": the line is found");
        if (idx < 0) continue;
        megapdf_rect was{};
        megapdf_rect body_was{};
        for (const RunShot& r : run_shots(p.page)) {
            if (r.object_index == idx) was = r.bounds;
            else body_was = r.bounds;
        }
        const U16 want = u16("Edited line");
        int outcome = -1;
        check(megapdf_set_text(p.page, idx, want.data(), 0, &outcome, nullptr) == MEGAPDF_OK, std::string(name) + ": edits");
        auto bytes = save_bytes(d.doc);
        OpenDoc again(bytes);
        Page q(again.doc, 0);
        bool read_back = false, landed = false, body_kept = false;
        for (const RunShot& r : run_shots(q.page)) {
            if (r.text == without_nul(want)) {
                read_back = true;
                landed = r.bounds.left < was.right && was.left < r.bounds.right && r.bounds.bottom < was.top && was.bottom < r.bounds.top;
            } else if (rect_close(r.bounds, body_was, 0.5)) {
                body_kept = true;
            }
        }
        check(read_back, std::string(name) + ": the edit reads back exactly after reopening");
        check(landed, std::string(name) + ": the edit overlaps where the line was");
        check(body_kept, std::string(name) + ": the other line keeps its place");
    }

    // Invisible OCR text over a scan (render mode 3): correcting it must not paint it.
    {
        OpenDoc d(one_page_pdf("0.85 g 72 500 468 250 re f 0 g BT 3 Tr /F1 14 Tf 90 700 Td (Scanned invoice words) Tj ET", helvetica));
        Page p(d.doc, 0);
        const auto before_px = render_page(p.page);
        const int idx = index_of_text(p.page, "Scanned invoice words");
        const U16 want = u16("Corrected invoice words");
        int outcome = -1;
        check(idx >= 0 && megapdf_set_text(p.page, idx, want.data(), 0, &outcome, nullptr) == MEGAPDF_OK, "OCR text layer: edits");
        const auto after_px = render_page(p.page);
        size_t differing = 0;
        for (size_t i = 0; i < before_px.size(); i += 4)
            if (std::abs(before_px[i] - after_px[i]) + std::abs(before_px[i + 1] - after_px[i + 1]) + std::abs(before_px[i + 2] - after_px[i + 2]) > 60)
                differing++;
        check(differing == 0, "OCR text layer: the corrected text stays invisible", std::to_string(differing) + " pixels");
        check(index_of_text(p.page, "Corrected invoice words") >= 0, "OCR text layer: and is still there to search and copy");
    }

    // A substituted font keeps the line's size and starting point.
    {
        OpenDoc d(symbol_font_pdf());
        Page p(d.doc, 0);
        const auto before = run_shots(p.page);
        const int idx = before.empty() ? -1 : before[0].object_index;
        const double size = font_size_of(p.page, idx);
        const U16 hello = u16("Hello");
        int outcome = -1;
        check(idx >= 0 && megapdf_set_text(p.page, idx, hello.data(), 0, &outcome, nullptr) == MEGAPDF_OK && outcome == MEGAPDF_EDIT_SUBSTITUTED,
              "a Symbol-font line takes Latin text through a substitute");
        megapdf_rect now{};
        for (const RunShot& r : run_shots(p.page)) if (r.object_index == idx) now = r.bounds;
        check(std::fabs(font_size_of(p.page, idx) - size) < 0.01, "the substitute keeps the font size");
        // Glyph boxes again: a Symbol alpha and a Helvetica H have different side bearings.
        check(!before.empty() && std::fabs(now.left - before[0].bounds.left) <= 2.0, "the substitute starts where the line started",
              before.empty() ? "" : "left " + std::to_string(before[0].bounds.left) + " -> " + std::to_string(now.left));
    }
}

// The first text run on page 1, ASCII only (enough to see the document decrypted).
std::string first_run_text(megapdf_document* d) {
    Page p(d, 0);
    if (!p.page) return "";
    megapdf_text* t = megapdf_text_load(p.page, MEGAPDF_TEXT_ALL);
    const size_t n = megapdf_text_run_string(t, 0, MEGAPDF_TEXT_RUN_TEXT, nullptr, 0);
    std::vector<unsigned short> s(n);
    if (n) megapdf_text_run_string(t, 0, MEGAPDF_TEXT_RUN_TEXT, s.data(), n);
    megapdf_text_free(t);
    std::string out;
    for (unsigned short c : s)
        if (c) out += c < 128 ? static_cast<char>(c) : '?';
    return out;
}

// #131: every standard security handler the apps open, what an open may do, and copies
// written with new security or none. Fixtures: tools/gen_security_fixtures.sh.
void test_security(const std::string& fixtures) {
    const std::string dir = MEGAPDF_SECURITY_FIXTURES;
    struct Encrypted { const char* file; int revision; const char* user; const char* owner; };
    const Encrypted matrix[] = {
        {"rc4-40.pdf", 2, "u-rc4-40", "o-rc4-40"},
        {"rc4-128.pdf", 3, "u-rc4-128", "o-rc4-128"},
        {"aes-128.pdf", 4, "u-aes-128", "o-aes-128"},
        {"aes-256.pdf", 6, "u-aes-256", "o-aes-256"},
        {"nonascii-aes-256.pdf", 6, "cl\xC3\xA9-\xC3\xA9t\xC3\xA9", "o-nonascii"},
        {"nonascii-rc4-128.pdf", 3, "cl\xC3\xA9", "o-nonascii-rc4"},
        {"metadata-clear.pdf", 6, "u-meta", "o-meta"},
    };
    for (const Encrypted& f : matrix) {
        const std::string name = f.file;
        const auto bytes = read_file(dir + "/" + f.file);
        megapdf_document* bare = megapdf_open(bytes.data(), bytes.size(), nullptr);
        check(bare == nullptr && megapdf_last_error() == 4 /* FPDF_ERR_PASSWORD */, name + ": needs a password");
        megapdf_close(bare);
        megapdf_document* wrong = megapdf_open(bytes.data(), bytes.size(), "not-it");
        check(wrong == nullptr, name + ": a wrong password is refused");
        megapdf_close(wrong);

        megapdf_document* as_user = megapdf_open(bytes.data(), bytes.size(), f.user);
        check(as_user != nullptr, name + ": the user password opens it", megapdf_last_error_message());
        if (as_user) {
            megapdf_security s{};
            check(megapdf_security_info(as_user, &s) == MEGAPDF_OK && s.encrypted == 1 && s.revision == f.revision,
                  name + ": reports its revision", std::to_string(s.revision));
            check(first_run_text(as_user).find("MegaPDF") != std::string::npos, name + ": its text reads",
                  first_run_text(as_user));
            megapdf_close(as_user);
        }
        megapdf_document* as_owner = megapdf_open(bytes.data(), bytes.size(), f.owner);
        megapdf_security s{};
        check(as_owner != nullptr && megapdf_security_info(as_owner, &s) == MEGAPDF_OK && s.full_access == 1 &&
                  s.permissions == MEGAPDF_PERMIT_ALL,
              name + ": the owner password opens it with full access", std::to_string(s.permissions));
        megapdf_close(as_owner);
    }

    // Restricted, with no user password: opens freely, may do nothing, and only the owner
    // may change or remove its security.
    {
        const auto bytes = read_file(dir + "/owner-only.pdf");
        megapdf_document* d = megapdf_open(bytes.data(), bytes.size(), nullptr);
        check(d != nullptr, "owner-only.pdf opens without a password");
        if (d) {
            megapdf_security s{};
            check(megapdf_security_info(d, &s) == MEGAPDF_OK && s.encrypted == 1 && s.full_access == 0,
                  "owner-only.pdf: a plain open is restricted");
            const unsigned int forbidden = MEGAPDF_PERMIT_PRINT | MEGAPDF_PERMIT_MODIFY | MEGAPDF_PERMIT_COPY |
                                            MEGAPDF_PERMIT_ANNOTATE | MEGAPDF_PERMIT_FILL_FORMS;
            check((s.permissions & forbidden) == 0,
                  "owner-only.pdf: no printing, modifying, copying, annotating or form filling",
                  std::to_string(s.permissions));
            std::vector<unsigned char> out;
            check(megapdf_save_without_security(d, collect, &out) == MEGAPDF_ERR_RESTRICTED,
                  "owner-only.pdf: removing its security needs the owner password");
            check(megapdf_save_with_security(d, "x", "y", MEGAPDF_PERMIT_ALL, collect, &out) == MEGAPDF_ERR_RESTRICTED,
                  "owner-only.pdf: so does changing it");

            // #558 (ADR-004 decision 11): the modify bit is advisory, so the person may choose
            // to go on past it — and that choice reaches the advisory bits only. Setting or
            // removing security is not advisory: without the owner password there is no
            // credential to write a copy with, so those two stay refused.
            check(megapdf_security_override(d, 1) == MEGAPDF_OK, "owner-only.pdf: the person chose to continue");
            check(megapdf_save_without_security(d, collect, &out) == MEGAPDF_ERR_RESTRICTED,
                  "owner-only.pdf: the override does not remove its security");
            check(megapdf_save_with_security(d, "x", "y", MEGAPDF_PERMIT_ALL, collect, &out) == MEGAPDF_ERR_RESTRICTED,
                  "owner-only.pdf: nor change it — that is not an advisory bit");
            {
                megapdf_security after{};
                megapdf_security_info(d, &after);
                check(after.permissions == s.permissions && after.full_access == 0,
                      "owner-only.pdf: and the document still reports what its author asked");
            }
            {
                Page p(d, 0);
                const megapdf_rect area{100, 100, 200, 120};
                int mark = 0;
                check(megapdf_redaction_mark(p.page, &area, &mark) == MEGAPDF_OK, "owner-only.pdf: an area is marked");
                megapdf_redaction_report* report = nullptr;
                // Not MEGAPDF_OK: what is under test is the permission gate yielding, not what
                // this particular area holds — a mark over blank space is still a redaction the
                // engine is entitled to have its own opinion about.
                check(megapdf_redact_apply(d, nullptr, &report) != MEGAPDF_ERR_RESTRICTED,
                      "owner-only.pdf: redaction is no longer refused on permissions", megapdf_last_error_message());
                megapdf_redaction_report_free(report);
            }
            megapdf_close(d);
        }
        megapdf_document* owner = megapdf_open(bytes.data(), bytes.size(), "o-restricted");
        check(owner != nullptr, "owner-only.pdf: the owner password opens it");
        if (owner) {
            std::vector<unsigned char> plain;
            check(megapdf_save_without_security(owner, collect, &plain) == MEGAPDF_OK,
                  "owner-only.pdf: the owner removes its security");
            keep_saved("security", plain);
            megapdf_document* open = megapdf_open(plain.data(), plain.size(), nullptr);
            megapdf_security s{};
            check(open != nullptr && megapdf_security_info(open, &s) == MEGAPDF_OK && s.encrypted == 0 &&
                      s.full_access == 1,
                  "the copy without security opens with full access");
            megapdf_close(open);
            megapdf_close(owner);
        }
    }

    // New security on an unprotected document, then changed by its owner.
    {
        const auto bytes = read_file(fixtures + "/fixture.pdf");
        megapdf_document* d = megapdf_open(bytes.data(), bytes.size(), nullptr);
        megapdf_security s{};
        check(d != nullptr && megapdf_security_info(d, &s) == MEGAPDF_OK && s.encrypted == 0 && s.revision == -1 &&
                  s.full_access == 1,
              "fixture.pdf has no security and full access");
        std::vector<unsigned char> locked;
        check(d != nullptr && megapdf_save_with_security(d, "new-user", "new-owner", MEGAPDF_PERMIT_PRINT, collect,
                                                         &locked) == MEGAPDF_OK,
              "a copy saves with new security");
        keep_saved("security", locked);
        megapdf_close(d);

        megapdf_document* bare = megapdf_open(locked.data(), locked.size(), nullptr);
        check(bare == nullptr, "the copy needs a password");
        megapdf_close(bare);
        megapdf_document* u = megapdf_open(locked.data(), locked.size(), "new-user");
        check(u != nullptr && megapdf_security_info(u, &s) == MEGAPDF_OK && s.revision == 6 && s.full_access == 0 &&
                  s.permissions == MEGAPDF_PERMIT_PRINT,
              "the new user password opens it, permitted only to print", std::to_string(s.permissions));
        if (u) {
            check(first_run_text(u).find("MegaPDF") != std::string::npos, "the copy's text reads");
            std::vector<unsigned char> x;
            check(megapdf_save_without_security(u, collect, &x) == MEGAPDF_ERR_RESTRICTED,
                  "a user open cannot remove the new security");
            megapdf_close(u);
        }
        megapdf_document* o = megapdf_open(locked.data(), locked.size(), "new-owner");
        check(o != nullptr && megapdf_security_info(o, &s) == MEGAPDF_OK && s.full_access == 1,
              "the new owner password opens it with full access");
        if (o) {
            std::vector<unsigned char> changed;
            check(megapdf_save_with_security(o, "changed", nullptr, MEGAPDF_PERMIT_ALL, collect, &changed) ==
                      MEGAPDF_OK,
                  "the owner changes the password");
            keep_saved("security", changed);
            megapdf_document* stale = megapdf_open(changed.data(), changed.size(), "new-user");
            check(stale == nullptr, "the old password no longer opens the changed copy");
            megapdf_close(stale);
            megapdf_document* c = megapdf_open(changed.data(), changed.size(), "changed");
            check(c != nullptr && megapdf_security_info(c, &s) == MEGAPDF_OK && s.full_access == 1,
                  "the changed password opens it, as owner when no owner password was given");
            megapdf_close(c);
            megapdf_close(o);
        }
    }
    megapdf_security none{};
    check(megapdf_security_info(nullptr, &none) == MEGAPDF_ERR_ARGUMENT, "security info needs a document");
}

// #130: a heading in an embedded TrueType subset holding only the glyphs of "Hello World"
// (tools/gen_subset_font_fixture.py). Text the subset can draw stays in its own font. A
// letter it lacks reads back as typed but would draw .notdef, so the edit must go to the
// standard substitute. PDFium reports the font's BaseFont without its subset tag, so the
// subset-name test never caught this; only the glyph check does.
void test_subset_font_glyphs() {
    const auto bytes = read_file(std::string(MEGAPDF_REPO_FIXTURES) + "/subset-font.pdf");
    struct Case { const char* text; int outcome; const char* why; };
    const Case cases[] = {
        {"Hello Word", MEGAPDF_EDIT_IN_PLACE, "letters the subset holds stay in its font"},
        {"World Hello", MEGAPDF_EDIT_IN_PLACE, "reordered letters the subset holds stay in its font"},
        {"Hex World", MEGAPDF_EDIT_SUBSTITUTED, "an x the subset lacks goes to the substitute"},
        {"Hello Old", MEGAPDF_EDIT_SUBSTITUTED, "a capital O the subset lacks goes to the substitute"},
    };
    for (const Case& c : cases) {
        megapdf_document* d = megapdf_open(bytes.data(), bytes.size(), nullptr);
        check(d != nullptr, "subset-font.pdf opens");
        if (!d) return;
        {
            Page p(d, 0);
            megapdf_text* t = megapdf_text_load(p.page, MEGAPDF_TEXT_ALL);
            size_t run = 0;
            const bool has_line = megapdf_text_line_count(t) > 0 && megapdf_text_line_runs(t, 0, &run, 1) > 0;
            megapdf_text_run r{};
            if (has_line) megapdf_text_run_get(t, run, &r);
            megapdf_text_free(t);
            check(has_line, "subset-font.pdf has its heading");
            std::vector<unsigned short> text;
            for (const char* s = c.text; *s; s++) text.push_back(static_cast<unsigned char>(*s));
            text.push_back(0);
            int outcome = -1;
            const int status = has_line ? megapdf_set_text(p.page, r.object_index, text.data(), 0, &outcome, nullptr) : -99;
            check(status == MEGAPDF_OK && outcome == c.outcome, std::string("subset font, \"") + c.text + "\": " + c.why,
                  "status " + std::to_string(status) + ", outcome " + std::to_string(outcome));
            std::vector<unsigned char> saved;
            check(megapdf_save(d, collect, &saved) == MEGAPDF_OK, std::string("subset font, \"") + c.text + "\": saves");
            keep_saved("subset-font", saved);
        }
        megapdf_close(d);
    }
}

// #132: a protected document saves still protected, and megapdf_open_like() reads the
// copy back with the credentials the document was opened with. Every platform's save
// check reopened the copy without them, so every protected save failed.
// #147/#148: a document opened from its file is read on demand through the handle the core
// keeps, so the file must stay usable (renamed over, deleted) while it is open, the error
// paths must say what went wrong, and a descriptor handed over is always closed.
void test_open_from_file(const std::string& fixtures) {
    namespace fs = std::filesystem;
    std::error_code ec;
#if defined(_WIN32)
    const long long pid = static_cast<long long>(_getpid());
#else
    const long long pid = static_cast<long long>(getpid());
#endif
    const fs::path dir = fs::temp_directory_path(ec) / ("megapdf-core-open-file-" + std::to_string(pid));
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    check(!ec, "open from file: a scratch folder", ec.message());
    auto write = [](const fs::path& path, const std::vector<unsigned char>& bytes) {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    };
    auto utf8 = [](const fs::path& path) { return path.u8string(); };
    const auto plain = read_file(fixtures + "/fixture.pdf");
    const auto other = read_file(fixtures + "/cropped.pdf");
    // A non-ASCII name: the core takes UTF-8 on every platform and widens it itself on Windows.
    const fs::path doc = dir / fs::u8path("document \xC3\xA9.pdf");

    write(doc, plain);
    megapdf_document* d = megapdf_open_file(utf8(doc).c_str(), nullptr);
    check(d != nullptr, "open from file: fixture.pdf opens from its file", megapdf_last_error_message());
    check(megapdf_last_error() == 0, "open from file: a successful open clears the last error");
    if (d) {
        check(megapdf_page_count(d) == 2, "open from file: 2 pages");
        {
            Page p(d, 0);
            check(p.page != nullptr && search(p.page, "fixture").size() == 1, "open from file: page 1 loads and searches");
        }

        // The atomic-replace save swaps another file in under the open document, and a sync
        // client may delete it: the open document keeps reading the bytes it was opened on.
        const fs::path staged = dir / "staged.pdf";
        write(staged, other);
#if defined(_WIN32)
        // What .NET's File.Replace does for the desktop save: MoveFileEx cannot replace a file
        // another handle has open, even one shared for delete, but ReplaceFile can.
        const bool replaced_ok = ReplaceFileW(doc.wstring().c_str(), staged.wstring().c_str(), nullptr,
                                              REPLACEFILE_IGNORE_MERGE_ERRORS, nullptr, nullptr) != 0;
        check(replaced_ok, "open from file: the file can be replaced while it is open", std::to_string(GetLastError()));
#else
        fs::rename(staged, doc, ec);
        check(!ec, "open from file: the file can be replaced while it is open", ec.message());
#endif
        {
            Page p2(d, 1);
            check(p2.page != nullptr && !search(p2.page, "Page").empty(),
                  "open from file: after the replace, the document still reads what it was opened on");
        }
        std::vector<unsigned char> saved;
        check(megapdf_save(d, collect, &saved) == MEGAPDF_OK, "open from file: saves after the replace");
        megapdf_document* back = megapdf_open(saved.data(), saved.size(), nullptr);
        check(back != nullptr && megapdf_page_count(back) == 2, "open from file: the save is the original document");
        megapdf_close(back);

        megapdf_document* replaced = megapdf_open_file(utf8(doc).c_str(), nullptr);
        check(replaced != nullptr && megapdf_page_count(replaced) == 1, "open from file: reopening reads the replacement");
        megapdf_close(replaced);

        fs::remove(doc, ec);
        check(!ec, "open from file: the file can be deleted while it is open", ec.message());
        {
            Page p1(d, 0);
            check(p1.page != nullptr, "open from file: pages still load after the file is deleted");
        }
        megapdf_close(d);
    }

    check(megapdf_open_file(nullptr, nullptr) == nullptr && megapdf_last_error() == 2 /* FPDF_ERR_FILE */,
          "open from file: no path reports FPDF_ERR_FILE");
    check(megapdf_open_file("", nullptr) == nullptr && megapdf_last_error() == 2, "open from file: an empty path reports FPDF_ERR_FILE");
    check(megapdf_open_file(utf8(dir / "missing.pdf").c_str(), nullptr) == nullptr && megapdf_last_error() == 2,
          "open from file: a missing file reports FPDF_ERR_FILE", std::to_string(megapdf_last_error()));
    check(megapdf_open_file(utf8(dir).c_str(), nullptr) == nullptr && megapdf_last_error() == 2,
          "open from file: a folder reports FPDF_ERR_FILE", std::to_string(megapdf_last_error()));
    const fs::path empty = dir / "empty.pdf";
    write(empty, {});
    check(megapdf_open_file(utf8(empty).c_str(), nullptr) == nullptr && megapdf_last_error() == 2,
          "open from file: an empty file reports FPDF_ERR_FILE", std::to_string(megapdf_last_error()));
    const fs::path junk = dir / "junk.pdf";
    const std::string junk_text = "this is not a pdf at all";
    write(junk, std::vector<unsigned char>(junk_text.begin(), junk_text.end()));
    check(megapdf_open_file(utf8(junk).c_str(), nullptr) == nullptr && megapdf_last_error() == 3 /* FPDF_ERR_FORMAT */,
          "open from file: junk reports FPDF_ERR_FORMAT", std::to_string(megapdf_last_error()));

    // Past the size limit (4 GiB, and Windows only, in real life) the open is refused with its own code.
    const fs::path limited = dir / "limited.pdf";
    write(limited, plain);
    megapdf_testing_set_max_file_bytes(plain.size() - 1);
    check(megapdf_open_file(utf8(limited).c_str(), nullptr) == nullptr && megapdf_last_error() == MEGAPDF_OPEN_ERR_TOO_LARGE,
          "open from file: past the size limit reports MEGAPDF_OPEN_ERR_TOO_LARGE", std::to_string(megapdf_last_error()));
    megapdf_testing_set_max_file_bytes(plain.size());
    megapdf_document* at_limit = megapdf_open_file(utf8(limited).c_str(), nullptr);
    check(at_limit != nullptr, "open from file: a file exactly at the limit opens");
    megapdf_close(at_limit);
    megapdf_testing_set_max_file_bytes(0);

    // Credentials carry over to a file-backed reopen (#132): the saved copy is still protected.
    const auto locked_bytes = read_file(fixtures + "/encrypted.pdf");
    const char* unlock = "u123";   // tools/gen_test_fixtures.py
    const fs::path locked = dir / "locked.pdf";
    write(locked, locked_bytes);
    check(megapdf_open_file(utf8(locked).c_str(), nullptr) == nullptr && megapdf_last_error() == 4 /* FPDF_ERR_PASSWORD */,
          "open from file: encrypted.pdf asks to be unlocked");
    megapdf_document* e = megapdf_open_file(utf8(locked).c_str(), unlock);
    check(e != nullptr, "open from file: encrypted.pdf opens once unlocked");
    if (e) {
        std::vector<unsigned char> saved;
        check(megapdf_save(e, collect, &saved) == MEGAPDF_OK, "open from file: the unlocked document saves");
        const fs::path copy = dir / "locked-copy.pdf";
        write(copy, saved);
        check(megapdf_open_file(utf8(copy).c_str(), nullptr) == nullptr, "open from file: the saved copy is still protected");
        megapdf_document* again = megapdf_open_file_like(e, utf8(copy).c_str());
        check(again != nullptr && megapdf_page_count(again) == megapdf_page_count(e),
              "open from file: megapdf_open_file_like reads the saved copy back", std::to_string(megapdf_last_error()));
        megapdf_close(again);
        megapdf_close(e);
    }
    check(megapdf_open_file_like(nullptr, utf8(limited).c_str()) == nullptr, "open from file: no document to open like returns NULL");

#if defined(_WIN32)
    check(megapdf_open_fd(0, nullptr) == nullptr && megapdf_last_error() == 2, "open from fd: not supported on Windows");
#else
    int fd = ::open(utf8(limited).c_str(), O_RDONLY);
    megapdf_document* f = megapdf_open_fd(fd, nullptr);
    check(f != nullptr && megapdf_page_count(f) == 2, "open from fd: fixture.pdf opens from a descriptor", megapdf_last_error_message());
    if (f) {
        Page p(f, 0);
        check(p.page != nullptr && search(p.page, "fixture").size() == 1, "open from fd: page 1 loads and searches");
    }
    megapdf_close(f);
    check(::fcntl(fd, F_GETFD) == -1, "open from fd: closing the document closes the descriptor");

    fd = ::open(utf8(junk).c_str(), O_RDONLY);
    check(megapdf_open_fd(fd, nullptr) == nullptr && megapdf_last_error() == 3, "open from fd: junk reports FPDF_ERR_FORMAT");
    check(::fcntl(fd, F_GETFD) == -1, "open from fd: a failed open still closes the descriptor");

    fd = ::open(utf8(empty).c_str(), O_RDONLY);
    check(megapdf_open_fd(fd, nullptr) == nullptr && megapdf_last_error() == 2, "open from fd: an empty file reports FPDF_ERR_FILE");
    check(::fcntl(fd, F_GETFD) == -1, "open from fd: an empty file's descriptor is closed");

    fd = ::open(utf8(dir).c_str(), O_RDONLY);
    check(megapdf_open_fd(fd, nullptr) == nullptr && megapdf_last_error() == 2, "open from fd: a folder reports FPDF_ERR_FILE");
    check(::fcntl(fd, F_GETFD) == -1, "open from fd: a folder's descriptor is closed");

    check(megapdf_open_fd(-1, nullptr) == nullptr && megapdf_last_error() == 2, "open from fd: -1 reports FPDF_ERR_FILE");

    fd = ::open(utf8(limited).c_str(), O_RDONLY);
    check(megapdf_open_fd_like(nullptr, fd) == nullptr, "open from fd: no document to open like returns NULL");
    check(::fcntl(fd, F_GETFD) == -1, "open from fd: open_fd_like without a document still closes the descriptor");

    megapdf_document* e2 = megapdf_open_file(utf8(locked).c_str(), unlock);
    fd = ::open(utf8(locked).c_str(), O_RDONLY);
    megapdf_document* e3 = e2 ? megapdf_open_fd_like(e2, fd) : nullptr;
    check(e3 != nullptr, "open from fd: megapdf_open_fd_like unlocks with the document's credentials", std::to_string(megapdf_last_error()));
    if (e2 == nullptr) ::close(fd);
    megapdf_close(e3);
    megapdf_close(e2);
#endif

    fs::remove_all(dir, ec);
}

// #147: a platform that must write the document's own file in place (the macOS sandbox,
// Android's content URIs) first moves the document onto a private copy of it, and the
// document then keeps working however the original is written.
void test_read_from_copy(const std::string& fixtures) {
    namespace fs = std::filesystem;
    std::error_code ec;
#if defined(_WIN32)
    const long long pid = static_cast<long long>(_getpid());
#else
    const long long pid = static_cast<long long>(getpid());
#endif
    const fs::path dir = fs::temp_directory_path(ec) / ("megapdf-core-read-from-copy-" + std::to_string(pid));
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    auto write = [](const fs::path& path, const std::vector<unsigned char>& bytes) {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    };
    auto utf8 = [](const fs::path& path) { return path.u8string(); };
    // A copy's name cannot be opened once the move returns. On Windows it lingers, delete
    // pending, until the document closes, and asking whether it exists fails with access
    // denied: the overload that throws would abort the tests.
    auto name_unusable = [](const fs::path& path) {
        std::error_code e;
        return !fs::exists(path, e);
    };
    const auto plain = read_file(fixtures + "/fixture.pdf");
    const auto other = read_file(fixtures + "/cropped.pdf");
    const fs::path original = dir / "original.pdf";
    const fs::path link = dir / "link.pdf";
    const fs::path copy = dir / "copy.pdf";
    write(original, plain);

    megapdf_document* d = megapdf_open_file(utf8(original).c_str(), nullptr);
    check(d != nullptr, "read from copy: opens");
    if (!d) return;
    check(megapdf_reads_file(d, utf8(original).c_str()) == 1, "read from copy: the document reads its file");
    fs::create_hard_link(original, link, ec);
    if (!ec) check(megapdf_reads_file(d, utf8(link).c_str()) == 1, "read from copy: a second name for the file is the same file");
    check(megapdf_reads_file(d, utf8(dir / "missing.pdf").c_str()) == 0, "read from copy: a missing path is not the file");
    write(dir / "twin.pdf", plain);
    check(megapdf_reads_file(d, utf8(dir / "twin.pdf").c_str()) == 0, "read from copy: identical bytes elsewhere are not the file");
    check(megapdf_reads_file(nullptr, utf8(original).c_str()) == 0 && megapdf_reads_file(d, nullptr) == 0,
          "read from copy: NULLs are not the file");
#if !defined(_WIN32)
    int fd = ::open(utf8(original).c_str(), O_RDONLY);
    check(megapdf_reads_fd(d, fd) == 1, "read from copy: a descriptor on the file is the file");
    ::close(fd);
    fd = ::open(utf8(dir / "twin.pdf").c_str(), O_RDONLY);
    check(megapdf_reads_fd(d, fd) == 0, "read from copy: a descriptor on another file is not the file");
    ::close(fd);
#endif
    {
        Page p(d, 0);   // something parsed before the move, something (page 2) after
        check(p.page != nullptr, "read from copy: page 1 loads before the move");
    }

    // A copy that cannot be made leaves the document reading the original.
    write(copy, other);
    check(megapdf_read_from_copy(d, utf8(copy).c_str()) == MEGAPDF_ERR_FILE, "read from copy: an existing copy path is refused");
    check(megapdf_reads_file(d, utf8(original).c_str()) == 1, "read from copy: after a refusal the document still reads its file");
    fs::remove(copy, ec);
    check(megapdf_read_from_copy(d, nullptr) == MEGAPDF_ERR_ARGUMENT && megapdf_read_from_copy(nullptr, "x") == MEGAPDF_ERR_ARGUMENT,
          "read from copy: NULLs are refused");

    check(megapdf_read_from_copy(d, utf8(copy).c_str()) == MEGAPDF_OK, "read from copy: moves", megapdf_last_error_message());
    check(name_unusable(copy), "read from copy: the copy's name cannot be used once the move returns");
    check(megapdf_reads_file(d, utf8(original).c_str()) == 0, "read from copy: the document no longer reads its file");

    // Now the original is written over where it is, shorter, as a sandboxed save would.
    {
        std::fstream in_place(original, std::ios::binary | std::ios::in | std::ios::out);
        in_place.seekp(0);
        in_place.write(reinterpret_cast<const char*>(other.data()), static_cast<std::streamsize>(other.size()));
    }
    fs::resize_file(original, other.size(), ec);
    {
        Page p2(d, 1);
        check(p2.page != nullptr && !search(p2.page, "Page").empty(), "read from copy: page 2 still reads the original bytes");
    }
    std::vector<unsigned char> saved;
    check(megapdf_save(d, collect, &saved) == MEGAPDF_OK, "read from copy: saves after the original was written over");
    megapdf_document* back = megapdf_open(saved.data(), saved.size(), nullptr);
    check(back != nullptr && megapdf_page_count(back) == 2, "read from copy: the save is the document, not what was written");
    megapdf_close(back);
    const fs::path second = dir / "second-copy.pdf";
    check(megapdf_read_from_copy(d, utf8(second).c_str()) == MEGAPDF_OK && name_unusable(second), "read from copy: moving again works");
    megapdf_close(d);
    {
        std::error_code e1, e2;
        check(!fs::exists(copy, e1) && !e1 && !fs::exists(second, e2) && !e2, "read from copy: no copy is left once the document closes");
    }

    megapdf_document* m = megapdf_open(plain.data(), plain.size(), nullptr);
    check(m != nullptr && megapdf_reads_file(m, utf8(original).c_str()) == 0, "read from copy: a document from memory reads no file");
    check(megapdf_read_from_copy(m, utf8(copy).c_str()) == MEGAPDF_OK && name_unusable(copy),
          "read from copy: a document from memory has nothing to move");
    megapdf_close(m);

    fs::remove_all(dir, ec);
}

void test_protected_save(const std::string& fixtures) {
    const auto bytes = read_file(fixtures + "/encrypted.pdf");
    check(megapdf_open(bytes.data(), bytes.size(), nullptr) == nullptr, "encrypted.pdf does not open without unlocking");
    check(megapdf_last_error() == 4 /* FPDF_ERR_PASSWORD */, "encrypted.pdf reports FPDF_ERR_PASSWORD",
          std::to_string(megapdf_last_error()));
    const char* unlock = "u123";   // tools/gen_test_fixtures.py
    megapdf_document* d = megapdf_open(bytes.data(), bytes.size(), unlock);
    check(d != nullptr, "encrypted.pdf opens once unlocked");
    if (!d) return;

    std::vector<unsigned char> saved;
    check(megapdf_save(d, collect, &saved) == MEGAPDF_OK, "the unlocked document saves");
    keep_saved("protected-save", saved);
    check(megapdf_open(saved.data(), saved.size(), nullptr) == nullptr, "the saved copy is still protected");
    megapdf_document* again = megapdf_open_like(d, saved.data(), saved.size());
    check(again != nullptr, "megapdf_open_like reads the saved copy back", std::to_string(megapdf_last_error()));
    if (again) {
        check(megapdf_page_count(again) == megapdf_page_count(d), "the copy has the same pages");
        megapdf_close(again);
    }
    megapdf_close(d);

    const auto plain = read_file(fixtures + "/fixture.pdf");
    megapdf_document* p = megapdf_open(plain.data(), plain.size(), nullptr);
    megapdf_document* like_plain = p ? megapdf_open_like(p, plain.data(), plain.size()) : nullptr;
    check(like_plain != nullptr, "an unprotected document opens like itself");
    megapdf_close(like_plain);
    megapdf_close(p);
    check(megapdf_open_like(nullptr, plain.data(), plain.size()) == nullptr, "no document to open like returns NULL");
}

U16 font_of(const megapdf_page* page, int object_index) {
    megapdf_text* t = megapdf_text_load(page, MEGAPDF_TEXT_ALL);
    U16 font;
    for (size_t i = 0; i < megapdf_text_run_count(t); i++) {
        megapdf_text_run r{};
        megapdf_text_run_get(t, i, &r);
        if (r.object_index == object_index) font = run_string(t, i, MEGAPDF_TEXT_RUN_FONT);
    }
    megapdf_text_free(t);
    return font;
}

// #126: a heading in an embedded CID font: a Type0 font, Identity-H, over a CIDFontType2
// subset holding only the glyphs of "Hello World" (tools/gen_cid_font_fixture.py), the way
// Word, Chrome, LibreOffice and every CJK producer write text. PDFium can edit it in place:
// it finds a character's CID by reverse lookup in the ToUnicode map. A character the map
// does not name has no CID to find (Identity-H offers no other route from Unicode to a CID),
// so PDFium falls back to CID 0, .notdef, and the edit still "succeeds"; the read-back and
// glyph checks (#116, #130) refuse that, and the edit goes to the standard substitute.
void test_cid_font_glyphs() {
    const auto bytes = read_file(std::string(MEGAPDF_REPO_FIXTURES) + "/cid-font.pdf");
    struct Case { const char* text; int outcome; const char* why; };
    const Case cases[] = {
        {"Hello Word", MEGAPDF_EDIT_IN_PLACE, "letters the subset holds stay in the CID font"},
        {"World Hello", MEGAPDF_EDIT_IN_PLACE, "reordered letters the subset holds stay in the CID font"},
        {"Hex World", MEGAPDF_EDIT_SUBSTITUTED, "an x the subset lacks goes to the substitute"},
        {"Hello Old", MEGAPDF_EDIT_SUBSTITUTED, "a capital O the subset lacks goes to the substitute"},
    };
    const U16 body_text = without_nul(u16("Body line under it"));
    for (const Case& c : cases) {
        const std::string name = std::string("CID font, \"") + c.text + "\": ";
        OpenDoc d(bytes);
        check(d.doc != nullptr, "cid-font.pdf opens");
        if (!d.doc) return;
        std::vector<unsigned char> saved;
        megapdf_rect body_was{};
        {
            Page p(d.doc, 0);
            const int idx = first_line_object(p.page);
            for (const RunShot& r : run_shots(p.page)) if (r.text == body_text) body_was = r.bounds;
            check(idx >= 0 && text_of(p.page, idx) == without_nul(u16("Hello World")), "cid-font.pdf: the heading reads through its ToUnicode map",
                  show(text_of(p.page, idx)));
            const U16 cid_font = font_of(p.page, idx);
            const U16 want = u16(c.text);
            int outcome = -1;
            const int status = idx >= 0 ? megapdf_set_text(p.page, idx, want.data(), 0, &outcome, nullptr) : -99;
            check(status == MEGAPDF_OK && outcome == c.outcome, name + c.why, "status " + std::to_string(status) + ", outcome " + std::to_string(outcome));
            check(text_of(p.page, idx) == without_nul(want), name + "reads back exactly", show(text_of(p.page, idx)));
            const bool in_place = c.outcome == MEGAPDF_EDIT_IN_PLACE;
            check((font_of(p.page, idx) == cid_font) == in_place, name + (in_place ? "the run keeps the CID font" : "the run leaves the CID font"),
                  "'" + show(font_of(p.page, idx)) + "' vs '" + show(cid_font) + "'");
            check(megapdf_save(d.doc, collect, &saved) == MEGAPDF_OK, name + "saves");
            keep_saved("cid-font", saved);
        }
        OpenDoc again(saved);
        Page q(again.doc, 0);
        check(index_of_text(q.page, c.text) >= 0, name + "the edit reads back after reopening");
        bool body_kept = false;
        for (const RunShot& r : run_shots(q.page)) if (r.text == body_text) body_kept = rect_close(r.bounds, body_was, 0.5);
        check(body_kept, name + "the body line keeps its place");
    }
}

// #126: body text beside AcroForm fields and markup annotations: a filled text field and a
// checked checkbox with appearance streams, a square and a sticky note. The two markup
// annotations carry a MegaPDF_Id only so megapdf_stamps_load() reports their rects; to
// PDFium that is one more dictionary entry.
std::vector<unsigned char> fields_and_annotations_pdf() {
    std::string pdf = "%PDF-1.4\n";
    std::vector<size_t> offsets;
    auto add = [&](const std::string& body) { offsets.push_back(pdf.size()); pdf += std::to_string(offsets.size()) + " 0 obj\n" + body + "\nendobj\n"; };
    auto stream = [](const std::string& dict, const std::string& body) {
        return "<< " + dict + " /Length " + std::to_string(body.size()) + " >>\nstream\n" + body + "\nendstream";
    };
    add("<< /Type /Catalog /Pages 2 0 R /AcroForm << /Fields [6 0 R 7 0 R] /DA (/Helv 0 Tf 0 g) /DR << /Font << /Helv 4 0 R >> >> >> >>");
    add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Resources << /Font << /F1 4 0 R >> >> /Contents 5 0 R "
        "/Annots [6 0 R 7 0 R 10 0 R 11 0 R] >>");
    add("<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>");
    add(stream("", "BT /F1 18 Tf 72 700 Td (Plain heading) Tj ET BT /F1 12 Tf 72 660 Td (Body line under it) Tj ET"));
    add("<< /Type /Annot /Subtype /Widget /FT /Tx /T (fullname) /V (Ada Lovelace) /DA (/Helv 12 Tf 0 g) /Rect [300 655 500 675] /F 4 "
        "/P 3 0 R /AP << /N 8 0 R >> >>");
    add("<< /Type /Annot /Subtype /Widget /FT /Btn /T (agree) /V /Yes /AS /Yes /Rect [300 700 315 715] /F 4 /P 3 0 R "
        "/AP << /N << /Yes 9 0 R /Off 12 0 R >> >> >>");
    add(stream("/Type /XObject /Subtype /Form /BBox [0 0 200 20] /Resources << /Font << /Helv 4 0 R >> >>",
               "0.13 G 1 w 0.5 0.5 199 19 re S BT /Helv 12 Tf 0 g 2 5 Td (Ada Lovelace) Tj ET"));
    add(stream("/Type /XObject /Subtype /Form /BBox [0 0 15 15]", "0.13 G 1 w 0.5 0.5 14 14 re S 1.6 w 3 3 m 12 12 l S 3 12 m 12 3 l S"));
    add("<< /Type /Annot /Subtype /Square /Rect [72 580 172 630] /C [1 0 0] /BS << /W 3 >> /F 4 /P 3 0 R /MegaPDF_Id (note:square) >>");
    add("<< /Type /Annot /Subtype /Text /Rect [520 695 540 715] /Contents (A sticky note) /Name /Comment /F 4 /P 3 0 R /MegaPDF_Id (note:text) >>");
    add(stream("/Type /XObject /Subtype /Form /BBox [0 0 15 15]", "0.13 G 1 w 0.5 0.5 14 14 re S"));
    const size_t xref = pdf.size();
    pdf += "xref\n0 " + std::to_string(offsets.size() + 1) + "\n0000000000 65535 f \n";
    for (size_t off : offsets) { char line[32]; std::snprintf(line, sizeof line, "%010zu 00000 n \n", off); pdf += line; }
    pdf += "trailer\n<< /Size " + std::to_string(offsets.size() + 1) + " /Root 1 0 R >>\nstartxref\n" + std::to_string(xref) + "\n%%EOF\n";
    return std::vector<unsigned char>(pdf.begin(), pdf.end());
}

struct FieldShot { int kind; int checked; megapdf_rect bounds; U16 name, value; };

std::vector<FieldShot> field_shots(const megapdf_page* page) {
    std::vector<FieldShot> out;
    megapdf_form_fields* f = megapdf_form_fields_load(page);
    for (size_t i = 0; i < megapdf_form_field_count(f); i++) {
        megapdf_form_field field{};
        megapdf_form_field_get(f, i, &field);
        out.push_back(FieldShot{field.kind, field.is_checked, field.bounds, field_string(f, i, MEGAPDF_FIELD_NAME), field_string(f, i, MEGAPDF_FIELD_VALUE)});
    }
    megapdf_form_fields_free(f);
    return out;
}

bool same_fields(const std::vector<FieldShot>& a, const std::vector<FieldShot>& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); i++)
        if (a[i].kind != b[i].kind || a[i].checked != b[i].checked || a[i].name != b[i].name || a[i].value != b[i].value ||
            !rect_close(a[i].bounds, b[i].bounds, 0.01))
            return false;
    return true;
}

bool same_stamps(const StampList& a, const StampList& b) {
    if (a.ids != b.ids || a.stamps.size() != b.stamps.size()) return false;
    for (size_t i = 0; i < a.stamps.size(); i++)
        if (!rect_close(a.stamps[i].bounds, b.stamps[i].bounds, 0.01)) return false;
    return true;
}

// Strongly red pixels of a 612 x 792 BGRA render inside `r` (PDF points, bottom-left origin).
size_t red_pixels(const std::vector<unsigned char>& px, const megapdf_rect& r) {
    size_t n = 0;
    for (int y = static_cast<int>(792 - r.top); y < static_cast<int>(792 - r.bottom); y++)
        for (int x = static_cast<int>(r.left); x < static_cast<int>(r.right); x++) {
            const unsigned char* q = &px[(static_cast<size_t>(y) * 612 + x) * 4];
            if (q[2] > 180 && q[1] < 90 && q[0] < 90) n++;
        }
    return n;
}

void test_edit_beside_fields_and_annotations() {
    OpenDoc d(fields_and_annotations_pdf());
    check(d.doc != nullptr, "beside fields: the page opens");
    if (!d.doc) return;
    const megapdf_rect square{72, 580, 172, 630};
    const U16 heading = without_nul(u16("Plain heading"));
    const U16 want = u16("A retyped body line beside the fields");
    std::vector<FieldShot> fields_before;
    StampList notes_before;
    size_t red_before = 0;
    megapdf_rect heading_was{};
    std::vector<unsigned char> saved;
    {
        Page p(d.doc, 0);
        fields_before = field_shots(p.page);
        notes_before = stamps_of(p.page);
        check(fields_before.size() == 2 && fields_before[0].kind == MEGAPDF_FIELD_TEXT && show(fields_before[0].value) == "Ada Lovelace" &&
                  fields_before[1].kind == MEGAPDF_FIELD_CHECKBOX && fields_before[1].checked == 1,
              "beside fields: a filled text field and a checked checkbox", std::to_string(fields_before.size()) + " fields");
        check(notes_before.ids.size() == 2, "beside fields: the square and the sticky note are listed", std::to_string(notes_before.ids.size()));
        red_before = red_pixels(render_page(p.page), square);
        check(red_before > 0, "beside fields: the square annotation draws");
        for (const RunShot& r : run_shots(p.page)) if (r.text == heading) heading_was = r.bounds;

        const int body = index_of_text(p.page, "Body line under it");
        int outcome = -1;
        check(body >= 0 && megapdf_set_text(p.page, body, want.data(), 0, &outcome, nullptr) == MEGAPDF_OK && outcome == MEGAPDF_EDIT_IN_PLACE,
              "beside fields: the body line is retyped in place");
        check(same_fields(fields_before, field_shots(p.page)) && same_stamps(notes_before, stamps_of(p.page)),
              "beside fields: the edit leaves every field and annotation as it was");
        check(megapdf_save(d.doc, collect, &saved) == MEGAPDF_OK, "beside fields: saves");
        keep_saved("fields-and-annotations", saved);
    }
    OpenDoc again(saved);
    Page q(again.doc, 0);
    check(index_of_text(q.page, "A retyped body line beside the fields") >= 0, "beside fields: the edit reads back after reopening");
    bool heading_kept = false;
    for (const RunShot& r : run_shots(q.page)) if (r.text == heading) heading_kept = rect_close(r.bounds, heading_was, 0.5);
    check(heading_kept, "beside fields: the heading keeps its place");
    const auto fields_after = field_shots(q.page);
    check(same_fields(fields_before, fields_after), "beside fields: after reopening, every field keeps its name, value, state and rect",
          std::to_string(fields_after.size()) + " fields");
    const StampList notes_after = stamps_of(q.page);
    check(same_stamps(notes_before, notes_after), "beside fields: after reopening, every annotation keeps its rect",
          std::to_string(notes_after.ids.size()) + " annotations");
    const size_t red_after = red_pixels(render_page(q.page), square);
    check(red_after == red_before, "beside fields: the square still draws the same", std::to_string(red_before) + " -> " + std::to_string(red_after));
}

// #126: text drawn inside a form XObject. The core's runs are the page's own text objects,
// so text inside a form is not offered as a run, and megapdf_set_text() on the form object
// is an argument error rather than an edit of anything. Search still finds the text, because
// PDFium's text page reads into forms: the apps could tell a tap on it from a tap on nothing.
void test_form_xobject_text() {
    const std::string helvetica = "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>";
    const std::string form_body = "BT /F1 14 Tf 0 40 Td (Text inside a form) Tj ET";
    const std::string form = "<< /Type /XObject /Subtype /Form /BBox [0 0 300 100] /Resources << /Font << /F1 4 0 R >> >> /Length " +
                             std::to_string(form_body.size()) + " >>\nstream\n" + form_body + "\nendstream";
    OpenDoc d(one_page_pdf("BT /F1 18 Tf 72 700 Td (Plain heading) Tj ET q 1 0 0 1 72 560 cm /Fm1 Do Q BT /F1 12 Tf 72 520 Td (Body under a form) Tj ET",
                           helvetica, "/XObject << /Fm1 6 0 R >>", "", {form}));
    check(d.doc != nullptr, "form XObject: the page opens");
    if (!d.doc) return;
    Page p(d.doc, 0);
    const auto before = run_shots(p.page);
    const auto px_before = render_page(p.page);
    check(before.size() == 2 && index_of_text(p.page, "Text inside a form") < 0, "form XObject: its text is not offered as a run",
          std::to_string(before.size()) + " runs");
    check(search(p.page, "inside a form").size() == 1, "form XObject: search still finds its text");
    int form_index = -1;
    for (int i = 0; megapdf_object_type(p.page, i) >= 0; i++)
        if (megapdf_object_type(p.page, i) == 5 /* FPDF_PAGEOBJ_FORM */) form_index = i;
    check(form_index >= 0, "form XObject: the page lists the form object");
    if (form_index < 0) return;

    const U16 edit = u16("Edited form text");
    int outcome = -1;
    megapdf_detached* original = reinterpret_cast<megapdf_detached*>(1);
    check(megapdf_set_text(p.page, form_index, edit.data(), 0, &outcome, &original) == MEGAPDF_ERR_ARGUMENT && original == nullptr && outcome == -1,
          "form XObject: setting text on the form object is refused as an argument error");
    check(megapdf_text_editable(p.page, form_index) == MEGAPDF_ERR_ARGUMENT, "form XObject: it is not a text object to ask about either");
    check(same_runs(before, run_shots(p.page), 0.01) && render_page(p.page) == px_before, "form XObject: the refused page is untouched");

    // The heading beside the form still edits, and the form's text survives the rewrite.
    const U16 retyped = u16("A retyped heading above the form");
    const int head = index_of_text(p.page, "Plain heading");
    check(head >= 0 && megapdf_set_text(p.page, head, retyped.data(), 0, &outcome, nullptr) == MEGAPDF_OK,
          "form XObject: the heading beside it still edits");
    OpenDoc again(save_bytes(d.doc, "form-xobject"));
    Page q(again.doc, 0);
    check(search(q.page, "inside a form").size() == 1 && index_of_text(q.page, "Body under a form") >= 0 &&
              index_of_text(q.page, "A retyped heading above the form") >= 0,
          "form XObject: after reopening, the edit, the form's text and the body are all there");
    const auto px_after = render_page(q.page);
    size_t differing = 0;
    for (int y = 792 - 660; y < 792 - 540; y++)
        for (int x = 72; x < 372; x++) {
            const size_t i = (static_cast<size_t>(y) * 612 + x) * 4;
            if (std::abs(px_before[i] - px_after[i]) + std::abs(px_before[i + 1] - px_after[i + 1]) + std::abs(px_before[i + 2] - px_after[i + 2]) > 60)
                differing++;
        }
    check(differing == 0, "form XObject: the form and the body under it render as before", std::to_string(differing) + " pixels");
}

// --------------------------------------------------------------------------
// #136: a line drawn twice (fake bold, fill then stroke, a shadow). PDFium's text layer reads
// one copy; the other extracts as empty text, is never a run, and a delete or an edit that
// took only the runs left it drawn. doubled.pdf, in content order: 0 a plain line; 1 fake bold
// and 2 its copy; 3 filled and 4 its stroked copy; 5 a grey shadow and 6 the black text;
// 7 and 8 a two-run line with 9 and 10 their copies; 11 a closing line.

int objects_on(const megapdf_page* page) {
    int n = 0;
    while (megapdf_object_type(page, n) >= 0) n++;
    return n;
}

// Text objects overlapping `box`, runs or not: whatever is still drawn where a line was.
int text_objects_over(const megapdf_page* page, const megapdf_rect& box) {
    int n = 0;
    for (int i = 0; megapdf_object_type(page, i) >= 0; i++) {
        megapdf_rect r{};
        if (megapdf_object_type(page, i) != 1 || megapdf_object_bounds(page, i, &r) != MEGAPDF_OK) continue;
        if (r.left < box.right && r.right > box.left && r.bottom < box.top && r.top > box.bottom) n++;
    }
    return n;
}

std::string parts_of(const megapdf_detached* x) {
    std::string s;
    for (size_t i = 0; i < megapdf_detached_count(x); i++) {
        megapdf_detached_part part{};
        megapdf_detached_get(x, i, &part);
        s += "[" + std::to_string(part.object_index) + " of " + std::to_string(part.copy_of) + "]";
    }
    return s;
}

void test_hidden_copies(const std::string& fixtures) {
    const auto bytes = read_file(fixtures + "/doubled.pdf");
    struct Line {
        const char* name;
        std::vector<int> runs;   // as a caller passes them, in any order
        const char* taken;       // what the handle holds: [object index of the run it copies, or -1]
        megapdf_rect box;        // where the line is drawn
    };
    const std::vector<Line> lines = {
        {"fake bold", {1}, "[1 of -1][2 of 1]", {70, 674, 240, 694}},
        {"fill then stroke", {3}, "[3 of -1][4 of 3]", {70, 636, 240, 654}},
        {"shadow", {5}, "[5 of -1][6 of 5]", {70, 596, 240, 614}},
        {"two runs drawn twice", {8, 7}, "[7 of -1][8 of -1][9 of 7][10 of 8]", {70, 556, 240, 574}},
    };
    const megapdf_rect plain_box{70, 714, 240, 734}, closing_box{70, 512, 240, 534};
    const U16 retyped = u16("Retyped");
    {
        OpenDoc d(bytes);
        Page p(d.doc, 0);
        check(p.page != nullptr, "doubled.pdf: opens");
        if (p.page == nullptr) return;
        check(objects_on(p.page) == 12 && run_shots(p.page).size() == 7, "doubled.pdf: PDFium reads one copy of each doubled line",
              std::to_string(objects_on(p.page)) + " objects, " + std::to_string(run_shots(p.page).size()) + " runs");
        for (const Line& line : lines) check(megapdf_text_editable(p.page, line.runs[0]) == 1, std::string("doubled.pdf: editable: ") + line.name);
    }

    for (const Line& line : lines) {
        const std::string name = std::string("hidden copies: ") + line.name;
        const auto count = line.runs.size();
        const int taken = static_cast<int>(std::count(line.taken, line.taken + std::strlen(line.taken), '['));
        // Delete, then undo.
        {
            OpenDoc d(bytes);
            Page p(d.doc, 0);
            const auto px = render_page(p.page);
            const auto shots = run_shots(p.page);
            megapdf_detached* x = megapdf_detach_text_runs(p.page, line.runs.data(), count);
            check(x != nullptr && parts_of(x) == line.taken, name + ": the delete takes the runs and their hidden copies", parts_of(x));
            check(objects_on(p.page) == 12 - taken && text_objects_over(p.page, line.box) == 0,
                  name + ": nothing of the line is left drawn", std::to_string(text_objects_over(p.page, line.box)));
            check(text_objects_over(p.page, plain_box) == 1 && text_objects_over(p.page, closing_box) == 1, name + ": the other lines stay");
            check(megapdf_restore_object(p.page, x, line.runs[0]) == MEGAPDF_ERR_ARGUMENT && objects_on(p.page) == 12 - taken,
                  name + ": a handle of several objects does not go back as one");
            check(megapdf_restore_detached(p.page, x) == MEGAPDF_OK, name + ": the delete undoes");
            check(objects_on(p.page) == 12 && same_runs(shots, run_shots(p.page), 0.01) && render_page(p.page) == px,
                  name + ": undoing the delete puts both copies back where they were");
        }
        // Delete, save, reopen: the copy must not surface as the line.
        {
            OpenDoc d(bytes);
            {
                Page p(d.doc, 0);
                megapdf_discard_detached(megapdf_detach_text_runs(p.page, line.runs.data(), count));
            }
            OpenDoc again(save_bytes(d.doc, "hidden-copies"));
            Page q(again.doc, 0);
            check(q.page != nullptr && text_objects_over(q.page, line.box) == 0 && run_shots(q.page).size() == 7 - count &&
                      text_objects_over(q.page, plain_box) == 1 && text_objects_over(q.page, closing_box) == 1,
                  name + ": after saving and reopening, the line is gone and nothing surfaces in its place");
        }
        // Edit, undo, edit again, save, reopen.
        {
            OpenDoc d(bytes);
            {
                Page p(d.doc, 0);
                const auto px = render_page(p.page);
                const auto shots = run_shots(p.page);
                int outcome = -1;
                megapdf_detached* x = nullptr;
                check(megapdf_set_line_text(p.page, line.runs.data(), count, retyped.data(), 0, &outcome, &x) == MEGAPDF_OK &&
                          outcome == MEGAPDF_EDIT_IN_PLACE,
                      name + ": the edit lands in the run's own font");
                check(parts_of(x) == line.taken, name + ": the edit hands back the runs and their hidden copies", parts_of(x));
                check(text_objects_over(p.page, line.box) == 1 && objects_on(p.page) == 12 - taken + 1,
                      name + ": only the new text is drawn where the line was", std::to_string(text_objects_over(p.page, line.box)));
                check(megapdf_restore_detached(p.page, x) == MEGAPDF_OK && objects_on(p.page) == 12 &&
                          same_runs(shots, run_shots(p.page), 0.01) && render_page(p.page) == px,
                      name + ": undoing the edit puts both copies back where they were");
                x = nullptr;
                check(megapdf_set_line_text(p.page, line.runs.data(), count, retyped.data(), 0, &outcome, &x) == MEGAPDF_OK,
                      name + ": and it edits again");
                megapdf_discard_detached(x);
            }
            OpenDoc again(save_bytes(d.doc, "hidden-copies"));
            Page q(again.doc, 0);
            int over = 0;
            bool reads = false;
            for (const RunShot& r : run_shots(q.page)) {
                if (r.bounds.left < line.box.right && r.bounds.right > line.box.left && r.bounds.bottom < line.box.top && r.bounds.top > line.box.bottom) {
                    over++;
                    reads = r.text == without_nul(retyped);
                }
            }
            check(over == 1 && reads && text_objects_over(q.page, line.box) == 1,
                  name + ": after reopening, one run where the line was, reading as the edit, and nothing under it", std::to_string(over));
        }
    }

    // Several changes, undone last first: each handle's indices are the page's as it stood then.
    // Undone out of order, the page cannot be as that change left it, and nothing is touched.
    {
        OpenDoc d(bytes);
        Page p(d.doc, 0);
        const auto px = render_page(p.page);
        const int closing = 11, bold = 1, plain = 0;
        const int two[] = {7, 8};
        megapdf_detached* last_line = megapdf_detach_text_runs(p.page, &closing, 1);
        megapdf_detached* two_runs = megapdf_detach_text_runs(p.page, two, 2);
        int outcome = -1;
        megapdf_detached* edited = nullptr;
        check(last_line != nullptr && two_runs != nullptr &&
                  megapdf_set_line_text(p.page, &bold, 1, retyped.data(), 0, &outcome, &edited) == MEGAPDF_OK && edited != nullptr,
              "stacked: delete two lines, then edit a doubled one");
        check(objects_on(p.page) == 6, "stacked: six objects are left", std::to_string(objects_on(p.page)));
        megapdf_detached* first_line = megapdf_detach_text_runs(p.page, &plain, 1);
        check(megapdf_restore_detached(p.page, last_line) == MEGAPDF_ERR_ARGUMENT, "stacked: a delete undone before the later changes is refused");
        check(megapdf_restore_detached(p.page, edited) == MEGAPDF_ERR_ARGUMENT, "stacked: an edit undone before a later delete is refused");
        check(objects_on(p.page) == 5, "stacked: and the refusals changed nothing");
        check(megapdf_restore_detached(p.page, first_line) == MEGAPDF_OK && megapdf_restore_detached(p.page, edited) == MEGAPDF_OK &&
                  megapdf_restore_detached(p.page, two_runs) == MEGAPDF_OK && megapdf_restore_detached(p.page, last_line) == MEGAPDF_OK,
              "stacked: undone last first, every undo lands");
        check(objects_on(p.page) == 12 && render_page(p.page) == px, "stacked: the page is as it was");
    }

    // A line drawn once takes only itself, and undoing its edit the pre-#136 way still works.
    // megapdf_set_text on a doubled run takes the copy too.
    {
        OpenDoc d(bytes);
        Page p(d.doc, 0);
        const auto px = render_page(p.page);
        const int plain = 0, bold = 1;
        megapdf_detached* x = megapdf_detach_text_runs(p.page, &plain, 1);
        check(parts_of(x) == "[0 of -1]", "plain line: only its run is taken", parts_of(x));
        check(megapdf_restore_object(p.page, x, 0) == MEGAPDF_OK && render_page(p.page) == px, "plain line: a one-object handle goes back with megapdf_restore_object");
        const U16 plain_text = u16("Retyped plain line");
        int outcome = -1;
        megapdf_detached* original = nullptr;
        check(megapdf_set_text(p.page, plain, plain_text.data(), 0, &outcome, &original) == MEGAPDF_OK && parts_of(original) == "[0 of -1]",
              "plain line: its edit hands back only the original", parts_of(original));
        megapdf_discard_detached(megapdf_detach_object(p.page, plain));
        check(megapdf_restore_object(p.page, original, plain) == MEGAPDF_OK && render_page(p.page) == px,
              "plain line: detaching the edit and restoring the original undoes it, as before");
        original = nullptr;
        check(megapdf_set_text(p.page, bold, retyped.data(), 0, &outcome, &original) == MEGAPDF_OK && parts_of(original) == "[1 of -1][2 of 1]",
              "megapdf_set_text takes a doubled run's hidden copy", parts_of(original));
        check(megapdf_restore_detached(p.page, original) == MEGAPDF_OK && render_page(p.page) == px, "megapdf_restore_detached undoes it");
    }

    // The same text on another line is a run of its own, never a copy.
    {
        OpenDoc d(one_page_pdf("BT /F1 14 Tf 72 700 Td (Repeated line) Tj ET BT /F1 14 Tf 72 680 Td (Repeated line) Tj ET",
                               "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>"));
        Page p(d.doc, 0);
        const int first = 0;
        megapdf_detached* x = megapdf_detach_text_runs(p.page, &first, 1);
        check(parts_of(x) == "[0 of -1]" && run_shots(p.page).size() == 1, "a repeated line elsewhere is not taken as a copy", parts_of(x));
        megapdf_discard_detached(x);
    }

    // Refusals leave the page alone.
    {
        OpenDoc d(bytes);
        Page p(d.doc, 0);
        const int repeated[] = {1, 1};
        const int missing[] = {1, 99};
        check(megapdf_detach_text_runs(p.page, repeated, 2) == nullptr && megapdf_detach_text_runs(p.page, missing, 2) == nullptr &&
                  megapdf_detach_text_runs(p.page, repeated, 0) == nullptr && megapdf_detach_text_runs(nullptr, repeated, 1) == nullptr &&
                  objects_on(p.page) == 12,
              "hidden copies: a repeated or missing index, no runs or no page is refused, and nothing is taken");
        int outcome = -1;
        megapdf_detached* x = reinterpret_cast<megapdf_detached*>(1);
        check(megapdf_set_line_text(p.page, missing, 2, retyped.data(), 0, &outcome, &x) == MEGAPDF_ERR_ARGUMENT && x == nullptr &&
                  objects_on(p.page) == 12 && render_page(p.page) == [&] { OpenDoc fresh(bytes); Page f(fresh.doc, 0); return render_page(f.page); }(),
              "hidden copies: a line edit naming a missing object is refused before anything changes");
        check(megapdf_restore_detached(p.page, nullptr) == MEGAPDF_ERR_ARGUMENT && megapdf_restore_detached(nullptr, nullptr) == MEGAPDF_ERR_ARGUMENT &&
                  megapdf_detached_count(nullptr) == 0,
              "hidden copies: null handles are refused");
    }
}

// #136 reopened: copies PDFium hides character by character, out of reach of its five-object
// check. doubled-far.pdf, in content order: 0-6 a copy of each word of a seven-word line drawn
// before it (0.7 pt right and up); 7-13 the line's runs; 14-20 and 21-27 copies drawn 7 and 14
// objects after their runs (0.7 pt right; 0.7 pt up); 28 a closing line.
void test_far_hidden_copies(const std::string& fixtures) {
    const auto bytes = read_file(fixtures + "/doubled-far.pdf");
    const std::vector<int> runs = {13, 7, 10, 8, 9, 12, 11};   // as a caller passes them, in any order
    std::string taken;
    for (int i = 0; i < 28; i++) {
        const int copy_of = i < 7 ? i + 7 : i < 14 ? -1 : 7 + (i - 14) % 7;
        taken += "[" + std::to_string(i) + " of " + std::to_string(copy_of) + "]";
    }
    const megapdf_rect line_box{60, 690, 340, 720}, closing_box{60, 650, 240, 675};
    const U16 retyped = u16("Retyped");
    {
        OpenDoc d(bytes);
        Page p(d.doc, 0);
        check(p.page != nullptr && objects_on(p.page) == 29 && run_shots(p.page).size() == 8,
              "doubled-far.pdf: PDFium reads one copy of the line", p.page ? std::to_string(run_shots(p.page).size()) + " runs" : "no page");
        if (p.page == nullptr) return;
    }
    // Delete, then undo.
    {
        OpenDoc d(bytes);
        Page p(d.doc, 0);
        const auto px = render_page(p.page);
        const auto shots = run_shots(p.page);
        megapdf_detached* x = megapdf_detach_text_runs(p.page, runs.data(), runs.size());
        check(x != nullptr && parts_of(x) == taken, "far copies: the delete takes the runs and the copies drawn before and far after them", parts_of(x));
        check(objects_on(p.page) == 1 && text_objects_over(p.page, line_box) == 0 && text_objects_over(p.page, closing_box) == 1,
              "far copies: nothing of the line is left drawn, and the closing line stays", std::to_string(text_objects_over(p.page, line_box)));
        check(megapdf_restore_detached(p.page, x) == MEGAPDF_OK && objects_on(p.page) == 29 && same_runs(shots, run_shots(p.page), 0.01) &&
                  render_page(p.page) == px,
              "far copies: undoing the delete puts every copy back where it was");
    }
    // Delete, save, reopen.
    {
        OpenDoc d(bytes);
        {
            Page p(d.doc, 0);
            megapdf_discard_detached(megapdf_detach_text_runs(p.page, runs.data(), runs.size()));
        }
        OpenDoc again(save_bytes(d.doc, "far-copies"));
        Page q(again.doc, 0);
        check(q.page != nullptr && text_objects_over(q.page, line_box) == 0 && run_shots(q.page).size() == 1 &&
                  text_objects_over(q.page, closing_box) == 1,
              "far copies: after saving and reopening, the line is gone and nothing surfaces in its place");
    }
    // Edit, undo, edit again, save, reopen.
    {
        OpenDoc d(bytes);
        {
            Page p(d.doc, 0);
            const auto px = render_page(p.page);
            const auto shots = run_shots(p.page);
            int outcome = -1;
            megapdf_detached* x = nullptr;
            check(megapdf_set_line_text(p.page, runs.data(), runs.size(), retyped.data(), 0, &outcome, &x) == MEGAPDF_OK &&
                      outcome == MEGAPDF_EDIT_IN_PLACE,
                  "far copies: the edit lands in the run's own font");
            check(parts_of(x) == taken, "far copies: the edit hands back the runs and every copy", parts_of(x));
            check(text_objects_over(p.page, line_box) == 1 && objects_on(p.page) == 2,
                  "far copies: only the new text is drawn where the line was", std::to_string(text_objects_over(p.page, line_box)));
            check(megapdf_restore_detached(p.page, x) == MEGAPDF_OK && objects_on(p.page) == 29 && same_runs(shots, run_shots(p.page), 0.01) &&
                      render_page(p.page) == px,
                  "far copies: undoing the edit puts every copy back where it was");
            x = nullptr;
            check(megapdf_set_line_text(p.page, runs.data(), runs.size(), retyped.data(), 0, &outcome, &x) == MEGAPDF_OK,
                  "far copies: and it edits again");
            megapdf_discard_detached(x);
        }
        OpenDoc again(save_bytes(d.doc, "far-copies"));
        Page q(again.doc, 0);
        int over = 0;
        bool reads = false;
        for (const RunShot& r : run_shots(q.page)) {
            if (r.bounds.left < line_box.right && r.bounds.right > line_box.left && r.bounds.bottom < line_box.top && r.bounds.top > line_box.bottom) {
                over++;
                reads = r.text == without_nul(retyped);
            }
        }
        check(over == 1 && reads && text_objects_over(q.page, line_box) == 1,
              "far copies: after reopening, one run where the line was, reading as the edit, and nothing under it", std::to_string(over));
    }
    // One word retyped: megapdf_set_text takes its three copies, and undo puts them back.
    {
        OpenDoc d(bytes);
        Page p(d.doc, 0);
        const auto px = render_page(p.page);
        int outcome = -1;
        megapdf_detached* x = nullptr;
        check(megapdf_set_text(p.page, 10, retyped.data(), 0, &outcome, &x) == MEGAPDF_OK &&
                  parts_of(x) == "[3 of 10][10 of -1][17 of 10][24 of 10]" && objects_on(p.page) == 26,
              "far copies: megapdf_set_text on one word takes its copies before and after it", parts_of(x));
        check(megapdf_restore_detached(p.page, x) == MEGAPDF_OK && objects_on(p.page) == 29 && render_page(p.page) == px,
              "far copies: undoing the one-word edit restores the page");
    }
}

// #152: a render much smaller than a JPEG decodes it at a reduced size (PDFium patch 0021; PDFium
// sizes the decode against the whole render). A JPEG libjpeg will not scale (a lossless one) must still
// draw, at full size (0022): at patch 21 it failed to load and its page stayed blank. Each page is
// filled by one 661 x 855 image of mid gray with a dark bar, rendered at 80 x 103 px (a 1/4 decode).
void test_scaled_jpeg_render() {
    const auto bytes = read_file(std::string(MEGAPDF_REPO_FIXTURES) + "/scaled-jpeg.pdf");
    megapdf_document* d = megapdf_open(bytes.data(), bytes.size(), nullptr);
    check(d != nullptr, "scaled-jpeg.pdf opens");
    if (!d) return;
    const int patches = MEGAPDF_PDFIUM_PATCHES;
    const char* const names[3] = {"the progressive CMYK JPEG of odd size", "the baseline RGB JPEG of odd size", "the lossless JPEG"};
    for (int page_index = 0; page_index < 3; page_index++) {
        Page p(d, page_index);
        const int w = 80, h = 103;
        std::vector<unsigned char> px(static_cast<size_t>(w) * h * 4, 0);
        check(megapdf_render(p.page, px.data(), w, h, w * 4, MEGAPDF_RENDER_BGRA) == MEGAPDF_OK,
              std::string("scaled-jpeg: page ") + std::to_string(page_index + 1) + " renders small");
        int drawn = 0;
        for (size_t i = 0; i < px.size(); i += 4) {
            const int sum = px[i] + px[i + 1] + px[i + 2];
            if (sum < 700 && sum > 30) drawn++;
        }
        const double share = static_cast<double>(drawn) / (w * h);
        if (page_index == 2 && patches == 21) {
            check(share < 0.05, "scaled-jpeg: at patch 21 the lossless JPEG fails to load (fixed by 0022)", std::to_string(share));
        } else {
            check(share > 0.5, std::string("scaled-jpeg: ") + names[page_index] + " draws at a reduced size", std::to_string(share));
        }
    }
    megapdf_close(d);
}

// #149: the core reads every text object's text in one pass over the page's characters instead
// of calling FPDFTextObj_GetText per object, which walks the whole page each time. PDFium's own
// call, on a second copy of the same document, is the oracle: every run's text must be exactly
// what it returns, and every object left out must extract as nothing or whitespace.
bool is_white_space(unsigned short c) {
    return (c >= 0x09 && c <= 0x0D) || c == 0x20 || c == 0x85 || c == 0xA0 || c == 0x1680 ||
           (c >= 0x2000 && c <= 0x200A) || c == 0x2028 || c == 0x2029 || c == 0x202F || c == 0x205F || c == 0x3000;
}

void check_texts_match_pdfium(const std::vector<unsigned char>& bytes, const std::string& tag, int max_pages = 8) {
    megapdf_document* d = megapdf_open(bytes.data(), bytes.size(), nullptr);
    FPDF_DOCUMENT raw = FPDF_LoadMemDocument(bytes.data(), static_cast<int>(bytes.size()), nullptr);
    check(d != nullptr && raw != nullptr, "text oracle: " + tag + " opens twice");
    if (d == nullptr || raw == nullptr) {
        megapdf_close(d);
        if (raw != nullptr) FPDF_CloseDocument(raw);
        return;
    }
    const int pages = std::min(megapdf_page_count(d), max_pages);
    for (int pi = 0; pi < pages; pi++) {
        const std::string where = tag + " page " + std::to_string(pi + 1);
        std::map<int, U16> oracle;
        FPDF_PAGE page = FPDF_LoadPage(raw, pi);
        FPDF_TEXTPAGE text_page = page != nullptr ? FPDFText_LoadPage(page) : nullptr;
        const int objects = page != nullptr ? FPDFPage_CountObjects(page) : 0;
        for (int j = 0; j < objects && text_page != nullptr; j++) {
            FPDF_PAGEOBJECT obj = FPDFPage_GetObject(page, j);
            if (FPDFPageObj_GetType(obj) != FPDF_PAGEOBJ_TEXT) continue;
            const unsigned long n = FPDFTextObj_GetText(obj, text_page, nullptr, 0);   // bytes, with the terminator
            U16 text(n / 2);
            if (n > 2) FPDFTextObj_GetText(obj, text_page, text.data(), n);
            if (!text.empty()) text.pop_back();
            oracle[j] = text;
        }
        if (text_page != nullptr) FPDFText_ClosePage(text_page);
        if (page != nullptr) FPDF_ClosePage(page);

        Page p(d, pi);
        megapdf_text* t = megapdf_text_load(p.page, MEGAPDF_TEXT_ALL);
        std::map<int, U16> runs;
        for (size_t i = 0; i < megapdf_text_run_count(t); i++) {
            megapdf_text_run r{};
            megapdf_text_run_get(t, i, &r);
            runs[r.object_index] = run_string(t, i, MEGAPDF_TEXT_RUN_TEXT);
        }
        megapdf_text_free(t);
        int wrong = 0;
        std::string first;
        for (const auto& [index, text] : oracle) {
            const auto it = runs.find(index);
            const bool blank = std::all_of(text.begin(), text.end(), is_white_space);
            const bool ok = it == runs.end() ? blank : !blank && it->second == text;
            if (!ok && wrong++ == 0) first = "object " + std::to_string(index);
        }
        for (const auto& run : runs)
            if (oracle.find(run.first) == oracle.end() && wrong++ == 0) first = "run " + std::to_string(run.first) + " is no text object";
        check(wrong == 0, "text oracle: every run reads as FPDFTextObj_GetText does", where + ": " + std::to_string(wrong) + " wrong, first " + first);
    }
    megapdf_close(d);
    FPDF_CloseDocument(raw);
}

void test_text_in_one_pass(const std::string& fixtures, const std::string& schematic) {
    const std::string helvetica = "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>";
    // What decides the text PDFium gives one object: separator spaces it generates between
    // objects on a line, spaces it generates inside a wide TJ, line breaks when an object's
    // characters resume on another line, duplicates it drops, and text drawn in another order.
    const std::string tricky =
        "BT /F1 12 Tf 72 700 Td (Hello) Tj ET BT /F1 12 Tf 110 700 Td (world) Tj ET "
        "BT /F1 12 Tf 72 680 Td [(Wide) -3000 (gap) -200 (kern) 400 (tight)] TJ ET "
        "BT /F1 12 Tf 72 660 Td ( leading and  double  spaces ) Tj ET "
        "BT /F1 12 Tf 300 640 Td (right first) Tj ET BT /F1 12 Tf 72 640 Td (then left) Tj ET "
        "BT /F1 12 Tf 72 620 Td (Twice) Tj ET BT /F1 12 Tf 72 620 Td (Twice) Tj ET "
        "BT /F1 12 Tf 72 600 Td (d\351j\340 vu) Tj 0 -14 Td (next line, same object) Tj ET "
        "BT /F1 12 Tf 0 1 -1 0 500 300 Tm (Rotated text) Tj ET "
        "BT /F1 12 Tf 72 560 Td (   ) Tj ET "
        "BT /F1 12 Tf 72 540 Td (up) Tj 0 40 Td (and back) Tj ET "
        "BT /F1 12 Tf 3 Tr 72 520 Td (invisible) Tj ET "
        "BT /F1 6 Tf 72 500 Td (small) Tj /F1 30 Tf 30 0 Td (LARGE) Tj ET";
    check_texts_match_pdfium(one_page_pdf(tricky, helvetica), "tricky page");
    for (const char* name : {"fixture.pdf", "forms.pdf", "formtext.pdf", "textbox.pdf", "doubled.pdf", "doubled-far.pdf",
                             "demo.pdf", "demo-fr.pdf", "demo-fr-FR.pdf", "cropped.pdf", "stamped.pdf", "softmask.pdf"})
        check_texts_match_pdfium(read_file(fixtures + "/" + name), name);
    check_texts_match_pdfium(read_file(schematic), "microbit-v2-schematic.pdf");
    for (const char* name : {"cid-font.pdf", "subset-font.pdf"})
        check_texts_match_pdfium(read_file(std::string(MEGAPDF_REPO_FIXTURES) + "/" + name), name);

    // And the time it takes grows with the page, not with its square. 30,000 one-word objects
    // took about 25 s to list read one by one (11 s at 20,000); read in one pass, well under 0.1 s
    // in a Release build. The budget sits far from both, so neither a slow runner nor a sanitizer
    // makes it flaky, and the old way cannot pass it.
    std::string many;
    for (int i = 0; i < 30000; i++) {
        char obj[96];
        std::snprintf(obj, sizeof obj, "BT /F1 1 Tf %d %d Td (w%d) Tj ET\n", 20 + (i % 60) * 9, 770 - (i / 60) * 3 / 2, i);
        many += obj;
    }
    OpenDoc d(one_page_pdf(many, helvetica));
    Page p(d.doc, 0);
    const auto started = std::chrono::steady_clock::now();
    megapdf_text* t = megapdf_text_load(p.page, MEGAPDF_TEXT_ALL);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    const size_t runs = megapdf_text_run_count(t);
    U16 last = runs > 0 ? run_string(t, runs - 1, MEGAPDF_TEXT_RUN_TEXT) : U16{};
    last.push_back(0);   // u16() ends with a terminator
    megapdf_text_free(t);
    check(runs == 30000 && last == u16("w29999"), "text in one pass: 30,000 text objects are 30,000 runs", std::to_string(runs) + " runs");
    check(ms < 5000, "text in one pass: 30,000 text objects list in under 5 s", std::to_string(static_cast<int>(ms)) + " ms");
}

// #151: the guard draws images of 16 megapixels or more as stand-ins in its compare renders, so
// a huge scan is not decoded twice per edit. What a rewrite can get wrong about an image must
// still show: where it lands, which way up, its clip, and which image it is; and a stencil
// mask, whose colour is the content stream's, keeps its own pixels. Each case compares a page
// with a copy that differs in one way, as the guard compares a page before and after a rewrite.
std::vector<unsigned char> big_image_pdf(const std::string& content, unsigned char shade, bool stencil, int side = 4000) {
    const int w = side, h = side;   // 4,000: 16 megapixels, the stand-in threshold
    // RunLengthDecode keeps the fixture small without zlib: grey bands, in runs of up to 128 bytes.
    std::string data;
    auto run = [&](unsigned char value, int count) {
        for (; count > 0; count -= 128) {
            const int n = count > 128 ? 128 : count;
            data += static_cast<char>(n == 1 ? 0 : 257 - n);
            data += static_cast<char>(value);
        }
    };
    const int row_bytes = stencil ? (w + 7) / 8 : w * 3;
    for (int y = 0; y < h; y++) {
        for (int band = 0; band < 8; band++) {
            const unsigned char v = stencil ? ((band + y / 500) % 2 ? 0xFF : 0x00)
                                            : static_cast<unsigned char>((band * 30 + y / 16 + shade) & 0xFF);
            run(v, band < 7 ? row_bytes / 8 : row_bytes - 7 * (row_bytes / 8));
        }
    }
    data += static_cast<char>(128);   // EOD
    const std::string dict = "<< /Type /XObject /Subtype /Image /Width " + std::to_string(w) + " /Height " + std::to_string(h) + " " +
                             (stencil ? "/ImageMask true /BitsPerComponent 1" : "/ColorSpace /DeviceRGB /BitsPerComponent 8") +
                             " /Filter /RunLengthDecode /Length " + std::to_string(data.size()) + " >>";
    return one_page_pdf(content, "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>",
                        "/XObject << /Im1 6 0 R >>", "", {dict + "\nstream\n" + data + "\nendstream"});
}

void test_large_image_stand_ins() {
    struct Case {
        const char* what;
        std::string was, now;
        unsigned char shade_now;
        bool stencil, same;
    };
    const std::string text = "BT /F1 12 Tf 72 740 Td (Caption above the image) Tj ET ";
    const std::string placed = text + "q 400 0 0 300 100 300 cm /Im1 Do Q";
    const std::vector<Case> cases = {
        {"the same page", placed, placed, 0, false, true},
        {"the image moved by 12 pt", placed, text + "q 400 0 0 300 112 300 cm /Im1 Do Q", 0, false, false},
        {"the image flipped", placed, text + "q 400 0 0 -300 100 600 cm /Im1 Do Q", 0, false, false},
        {"the image clipped", placed, text + "q 100 300 200 150 re W n 400 0 0 300 100 300 cm /Im1 Do Q", 0, false, false},
        {"another image of the same size", placed, placed, 90, false, false},
        {"a path under the image changed", "0 0 1 rg 150 350 60 60 re f " + placed, "1 0 0 rg 150 350 60 60 re f " + placed, 0, false, false},
        {"the same stencil mask", text + "q 0 0 1 rg 400 0 0 300 100 300 cm /Im1 Do Q", text + "q 0 0 1 rg 400 0 0 300 100 300 cm /Im1 Do Q", 0, true, true},
        {"a stencil mask in another colour", text + "q 0 0 1 rg 400 0 0 300 100 300 cm /Im1 Do Q", text + "q 1 0 0 rg 400 0 0 300 100 300 cm /Im1 Do Q", 0, true, false},
    };
    for (const Case& c : cases) {
        OpenDoc a(big_image_pdf(c.was, 0, c.stencil));
        OpenDoc b(big_image_pdf(c.now, c.shade_now, c.stencil));
        const std::string what = std::string("stand-ins: ") + c.what;
        check(a.doc != nullptr && b.doc != nullptr, what + ": both pages open");
        if (a.doc == nullptr || b.doc == nullptr) continue;
        Page pa(a.doc, 0), pb(b.doc, 0);
        megapdf_layout_verdict v{};
        const int editable = megapdf_testing_compare_pages(pa.page, pb.page, &v);
        check(editable == (c.same ? 1 : 0), what + (c.same ? " compares as unchanged" : " is seen"),
              "cause " + std::to_string(v.cause) + ", " + std::to_string(v.changed_pixels) + " of " + std::to_string(v.total_pixels) + " px");
    }
}

// #151, PDFium patch 0025: an image of 60 MB or more decoded was never kept by PDFium's page
// image cache in a usable form, so every render of its page inflated the whole stream again,
// however small the render. The patch keeps a copy reduced towards the render size for the
// page's life. Renders through the page handle must come out the same each time, show the
// image's content, and after the first be drawn from the page's image cache, which the test
// sees as the image's stream not being read from the file again (#698). Counted, never timed:
// a ratio of two wall-clock times on a shared runner measures the runner as much as the cache.
void test_huge_image_render_cache() {
    namespace fs = std::filesystem;
    std::error_code ec;
#if defined(_WIN32)
    const long long pid = static_cast<long long>(_getpid());
#else
    const long long pid = static_cast<long long>(getpid());
#endif
    const fs::path dir = fs::temp_directory_path(ec) / ("megapdf-core-huge-image-" + std::to_string(pid));
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    check(!ec, "huge image cache: a scratch folder", ec.message());

    const int side = 5000;   // 75 MB of RGB decoded, over PDFium's 60 MB "huge image" line
    const auto fixture = big_image_pdf("q 612 0 0 792 0 0 cm /Im1 Do Q", 0, false, side);
    const fs::path file = dir / "huge-image.pdf";
    {
        std::ofstream out(file, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(fixture.data()), static_cast<std::streamsize>(fixture.size()));
    }
    {
        // Opened from the file, not from memory: patch 0024 keeps the image's stream in the
        // file, and only a document read through the core's own callback has its reads counted.
        struct FileDoc {
            megapdf_document* doc = nullptr;
            explicit FileDoc(const std::string& path) : doc(megapdf_open_file(path.c_str(), nullptr)) {}
            ~FileDoc() { megapdf_close(doc); }
        };
        FileDoc d(file.u8string());
        OpenDoc fresh(fixture);   // only the pixel reference for large_fresh
        check(d.doc != nullptr && fresh.doc != nullptr, "huge image cache: the page opens", megapdf_last_error_message());
        if (d.doc != nullptr && fresh.doc != nullptr) {
            Page p(d.doc, 0), q(fresh.doc, 0);
            auto render = [](megapdf_document* doc, const megapdf_page* page, int w, int h, double* ms, unsigned long long* read) {
                std::vector<unsigned char> px(static_cast<size_t>(w) * h * 4);
                const unsigned long long before = megapdf_testing_bytes_read(doc);
                const auto started = std::chrono::steady_clock::now();
                const int rc = megapdf_render(page, px.data(), w, h, w * 4, MEGAPDF_RENDER_BGRA);
                if (ms != nullptr) *ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
                if (read != nullptr) *read = megapdf_testing_bytes_read(doc) - before;
                if (rc != MEGAPDF_OK) px.clear();
                return px;
            };
            const int w = 306, h = 396;
            double first_ms = 0, second_ms = 0, third_ms = 0;
            unsigned long long first_read = 0, second_read = 0, third_read = 0;
            const auto first = render(d.doc, p.page, w, h, &first_ms, &first_read);
            const auto second = render(d.doc, p.page, w, h, &second_ms, &second_read);
            const auto third = render(d.doc, p.page, w, h, &third_ms, &third_read);
            check(!first.empty() && first == second && second == third, "huge image cache: repeated renders of the page are identical");

            // What the image holds: eight vertical grey bands, each 30 levels apart, darkening
            // downwards by one level per 16 image rows (modulo 256).
            int wrong = 0, sampled = 0;
            for (int band = 0; band < 8 && !first.empty(); band++) {
                for (int k = 1; k <= 5; k++) {
                    const int x = static_cast<int>((band + 0.5) * w / 8), y = k * h / 6;
                    const int row = static_cast<int>((y + 0.5) * side / h);
                    const int expected = (band * 30 + row / 16) % 256;
                    if (expected < 12 || expected > 243) continue;   // next to a wrap, where averaging mixes both sides
                    const unsigned char* px = &first[(static_cast<size_t>(y) * w + x) * 4];
                    sampled++;
                    if (std::abs(px[0] - expected) > 10 || std::abs(px[1] - expected) > 10 || std::abs(px[2] - expected) > 10) wrong++;
                }
            }
            check(sampled > 20 && wrong == 0, "huge image cache: the render shows the image's bands",
                  std::to_string(wrong) + " of " + std::to_string(sampled) + " samples off");

            // A larger render afterwards is not drawn from the smaller copy: the same as on a page
            // that never rendered small.
            double large_ms = 0;
            unsigned long long large_read = 0;
            const auto large = render(d.doc, p.page, 1224, 1584, &large_ms, &large_read);
            const auto large_fresh = render(fresh.doc, q.page, 1224, 1584, nullptr, nullptr);
            check(!large.empty() && large == large_fresh, "huge image cache: a larger render matches a page that never rendered small");

            // Zooming out and back in again: the smaller render draws from the larger copy, and
            // keeps it, so the larger render after it does not decode the image again.
            double small_again_ms = 0, large_again_ms = 0;
            unsigned long long small_again_read = 0, large_again_read = 0;
            const auto small_again = render(d.doc, p.page, w, h, &small_again_ms, &small_again_read);
            const auto large_again = render(d.doc, p.page, 1224, 1584, &large_again_ms, &large_again_read);
            check(!small_again.empty() && !large_again.empty() && large_again == large,
                  "huge image cache: zooming out and in again renders the same");

            // PDFium patch 0024 keeps every stream of 64 KiB or more in the file, and this image's
            // stream is about 1.2 MB: a render that decodes the image reads it all again, and one
            // drawn from the page's image cache reads none of it. Counted, never timed (#698): a
            // ratio of two wall-clock times on a shared runner failed on two runners at once. The
            // timings below are for the log only; do not assert on them.
            constexpr unsigned long long kDecodeReads = 64 * 1024;
            std::printf("huge image cache: bytes read first %llu, again %llu/%llu, larger %llu, out %llu, in again %llu; "
                        "ms %.0f, %.0f/%.0f, %.0f, %.0f, %.0f (PDFium patches %d)\n",
                        first_read, second_read, third_read, large_read, small_again_read, large_again_read,
                        first_ms, second_ms, third_ms, large_ms, small_again_ms, large_again_ms, MEGAPDF_PDFIUM_PATCHES);
            if (MEGAPDF_PDFIUM_PATCHES >= 25) {
                const auto read_list = [](std::initializer_list<unsigned long long> reads) {
                    std::string out;
                    for (const unsigned long long r : reads) out += (out.empty() ? "" : ", ") + std::to_string(r);
                    return out + " bytes read";
                };
                check(first_read >= kDecodeReads, "huge image cache: the first render decodes the image from the file",
                      read_list({first_read}));
                check(second_read < kDecodeReads && third_read < kDecodeReads,
                      "huge image cache: rendering the page again does not decode the image again (patch 0025)",
                      read_list({second_read, third_read}));
                check(large_read >= kDecodeReads,
                      "huge image cache: a render larger than the kept copy decodes the image again (patch 0025)",
                      read_list({large_read}));
                check(small_again_read < kDecodeReads && large_again_read < kDecodeReads,
                      "huge image cache: zooming out and in again does not decode the image again (patch 0025)",
                      read_list({small_again_read, large_again_read}));
            }
        }
    }
    fs::remove_all(dir, ec);   // after the documents close, so the file is never deleted while open
}

// #137: megapdf_text_editable() caches its verdict per object, and a change to the page moves
// object indices and rewrites the page's streams. After a change every answer must be what a
// fresh open of the saved page gives. PDFium regenerates every stream of a page (patch 5), so one
// page's verdicts agree with each other and the stale answer shows when a change alters whether
// the page can be rewritten at all: here, a form whose text inherits its font, which the writer
// cannot keep. Removing the path before it, which the guard does not judge, moves both texts down.
void test_verdicts_follow_changes() {
    const std::string content = "0 0 1 rg 72 500 50 50 re f BT /F1 18 Tf 72 700 Td (Plain heading) Tj ET "
                                "BT /F1 12 Tf 72 660 Td (Body line) Tj ET q /F1 30 Tf 1 0 0 rg /Fm1 Do Q";
    OpenDoc d(one_page_pdf(content, "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>",
                           kFormInheritingTextResources, "", {form_inheriting_text_object()}));
    std::vector<int> after;
    {
        Page p(d.doc, 0);
        check(megapdf_text_editable(p.page, 1) >= 0 && megapdf_text_editable(p.page, 2) >= 0, "verdicts: both texts are judged before the change");
        megapdf_discard_detached(megapdf_detach_object(p.page, 0));
        check(megapdf_object_type(p.page, 0) == 1 && megapdf_object_type(p.page, 1) == 1, "verdicts: the change moved both texts down one");
        after = {megapdf_text_editable(p.page, 0), megapdf_text_editable(p.page, 1)};
    }
    OpenDoc fresh(save_bytes(d.doc, "verdicts"));
    Page q(fresh.doc, 0);
    const std::vector<int> expected = {megapdf_text_editable(q.page, 0), megapdf_text_editable(q.page, 1)};
    check(after == expected, "verdicts: after a change they are what a fresh open of the saved page says",
          std::to_string(after[0]) + std::to_string(after[1]) + " vs " + std::to_string(expected[0]) + std::to_string(expected[1]));
}

// #128: megapdf_text_editable_reason() names the check that refused, with the numbers the dry run
// saw, and megapdf_last_layout_verdict() hands the same verdict back after a refused edit.
void test_layout_verdicts() {
    const std::string helvetica = "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>";
    auto same = [](const megapdf_layout_verdict& a, const megapdf_layout_verdict& b) {
        return a.editable == b.editable && a.cause == b.cause && a.where == b.where && a.changed_pixels == b.changed_pixels &&
               a.total_pixels == b.total_pixels && a.max_shift_pt == b.max_shift_pt;
    };
    auto describe = [](const megapdf_layout_verdict& v) {
        return "editable " + std::to_string(v.editable) + ", cause " + std::to_string(v.cause) + ", where " + std::to_string(v.where) + ", " +
               std::to_string(v.changed_pixels) + "/" + std::to_string(v.total_pixels) + " px, shift " + std::to_string(v.max_shift_pt) + " pt";
    };
    const auto retyped = utf16("Annual report");

    // An editable line: nothing changed at all.
    {
        OpenDoc d(one_page_pdf("BT /F1 18 Tf 72 700 Td (Plain heading) Tj ET BT /F1 12 Tf 72 660 Td (Body line under it) Tj ET", helvetica));
        Page p(d.doc, 0);
        megapdf_layout_verdict v{};
        const int r = megapdf_text_editable_reason(p.page, 0, &v);
        check(r == 1 && v.editable == 1 && v.cause == MEGAPDF_LAYOUT_OK && v.changed_pixels == 0 && v.total_pixels == 612 * 792 &&
                  v.where == 0 && v.max_shift_pt <= 0.01,
              "layout verdict: an editable line is OK, with nothing changed", describe(v));
        check(megapdf_text_editable(p.page, 0) == 1, "layout verdict: megapdf_text_editable gives the same answer");
        megapdf_layout_verdict unused{};
        check(megapdf_text_editable_reason(nullptr, 0, &unused) == MEGAPDF_ERR_ARGUMENT &&
                  megapdf_text_editable_reason(p.page, 0, nullptr) == MEGAPDF_ERR_ARGUMENT &&
                  megapdf_text_editable_reason(p.page, 9999, &unused) == MEGAPDF_ERR_ARGUMENT && megapdf_last_layout_verdict(nullptr) == MEGAPDF_ERR_ARGUMENT,
              "layout verdict: a bad page, index or out pointer is an argument error");
        megapdf_detached* original = nullptr;
        int outcome = -1;
        megapdf_layout_verdict last{};
        check(megapdf_set_text(p.page, 0, retyped.data(), 0, &outcome, &original) == MEGAPDF_OK && megapdf_last_layout_verdict(&last) == MEGAPDF_OK &&
                  last.editable == 1 && last.cause == MEGAPDF_LAYOUT_OK,
              "layout verdict: an edit that goes through leaves no refusal behind", describe(last));
        megapdf_discard_detached(original);
    }

    // Refused for the render: a form whose text inherits the font set before it, which the writer
    // cannot keep, the page every platform's layout-guard test uses. The heading itself is
    // untouched; the form's text is what changes.
    {
        OpenDoc d(one_page_pdf(kFormInheritingTextPage, helvetica, kFormInheritingTextResources, "", {form_inheriting_text_object()}));
        Page p(d.doc, 0);
        megapdf_layout_verdict v{};
        check(megapdf_text_editable_reason(p.page, 0, &v) == 0 && v.editable == 0 && v.cause == MEGAPDF_LAYOUT_RENDER,
              "layout verdict: a form's inherited text is refused for the render", describe(v));
        check(v.total_pixels == 612 * 792 && v.changed_pixels * 2000 > v.total_pixels && v.changed_pixels <= 400 * 100 && v.max_shift_pt <= 0.5,
              "layout verdict: the render numbers are the form text's: over the budget, within a 400 x 100 box, no text moved", describe(v));
        check((v.where & MEGAPDF_LAYOUT_WHERE_OTHER) != 0 && (v.where & MEGAPDF_LAYOUT_WHERE_OBJECT) == 0,
              "layout verdict: the change is off text and away from the heading", describe(v));
        megapdf_layout_verdict form{};
        check(megapdf_text_editable_reason(p.page, 1, &form) == MEGAPDF_ERR_ARGUMENT,
              "layout verdict: the form itself is no text run, so it is not judged as one");

        megapdf_layout_verdict again{};
        check(megapdf_text_editable_reason(p.page, 0, &again) == 0 && same(again, v), "layout verdict: asked again, the cached verdict is the same", describe(again));

        megapdf_layout_verdict last{};
        int outcome = -1;
        megapdf_detached* original = nullptr;
        check(megapdf_set_text(p.page, 0, retyped.data(), 0, &outcome, &original) == MEGAPDF_ERR_LAYOUT && megapdf_last_layout_verdict(&last) == MEGAPDF_OK &&
                  same(last, v),
              "layout verdict: megapdf_set_text's refusal hands back the verdict", describe(last));
        const int line[1] = {0};
        check(megapdf_set_line_text(p.page, line, 1, retyped.data(), 0, &outcome, &original) == MEGAPDF_ERR_LAYOUT &&
                  megapdf_last_layout_verdict(&last) == MEGAPDF_OK && same(last, v),
              "layout verdict: megapdf_set_line_text's refusal hands back the first refused run's verdict", describe(last));
        const int bad[1] = {9999};
        check(megapdf_detach_text_runs(p.page, bad, 1) == nullptr && megapdf_last_layout_verdict(&last) == MEGAPDF_OK && last.editable == 1 &&
                  last.cause == MEGAPDF_LAYOUT_OK,
              "layout verdict: a detach that fails for another reason resets it to editable", describe(last));
        const int heading[1] = {0};
        check(megapdf_detach_text_runs(p.page, heading, 1) == nullptr && megapdf_last_layout_verdict(&last) == MEGAPDF_OK && same(last, v),
              "layout verdict: megapdf_detach_text_runs's refusal hands back the verdict", describe(last));
        check(megapdf_detach_object(p.page, 0) == nullptr && megapdf_last_layout_verdict(&last) == MEGAPDF_OK && same(last, v),
              "layout verdict: megapdf_detach_object's refusal hands back the verdict", describe(last));
    }

    // Refused because text would move: a font written straight into the page's resources with its
    // own /Widths. Below patch 14 the writer re-creates a direct font dictionary from its base font,
    // without the widths, so every run in it comes back at Helvetica's own advance (#141). No other
    // way of moving text on a rewrite is known (the corpus battery has never refused an edit as
    // TEXT_MOVED), so from patch 14 this page pins the fix instead: the same verdict is editable.
    if (MEGAPDF_PDFIUM_PATCHES >= 14) {
        std::string widths;
        for (int i = 32; i <= 126; i++) widths += " 1000";
        const std::string direct_font =
            "/F2 << /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding /FirstChar 32 /LastChar 126 /Widths [" + widths + " ] >>";
        OpenDoc d(one_page_pdf("BT /F2 18 Tf 72 700 Td (Heading) Tj ET BT /F2 12 Tf 72 660 Td (Body line here) Tj ET", helvetica, "", direct_font));
        Page p(d.doc, 0);
        megapdf_layout_verdict v{};
        check(megapdf_text_editable_reason(p.page, 0, &v) == 1 && v.editable == 1 && v.cause == MEGAPDF_LAYOUT_OK,
              "layout verdict: a direct font keeps its widths from patch 14, so its page is editable (#141)", describe(v));
    } else {
        std::string widths;
        for (int i = 32; i <= 126; i++) widths += " 1000";
        const std::string direct_font =
            "/F2 << /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding /FirstChar 32 /LastChar 126 /Widths [" + widths + " ] >>";
        OpenDoc d(one_page_pdf("BT /F2 18 Tf 72 700 Td (Heading) Tj ET BT /F2 12 Tf 72 660 Td (Body line here) Tj ET", helvetica, "", direct_font));
        Page p(d.doc, 0);
        megapdf_layout_verdict v{};
        check(megapdf_text_editable_reason(p.page, 0, &v) == 0 && v.editable == 0 && v.cause == MEGAPDF_LAYOUT_TEXT_MOVED,
              "layout verdict: a direct font's lost widths are refused because text moves", describe(v));
        check(v.max_shift_pt > 0.5 && v.changed_pixels > 0 && (v.where & (MEGAPDF_LAYOUT_WHERE_OBJECT | MEGAPDF_LAYOUT_WHERE_TEXT)) != 0,
              "layout verdict: the moved runs' numbers: a shift past 0.5 pt, pixels on the text", describe(v));
        megapdf_layout_verdict last{};
        int outcome = -1;
        check(megapdf_set_text(p.page, 1, retyped.data(), 0, &outcome, nullptr) == MEGAPDF_ERR_LAYOUT && megapdf_last_layout_verdict(&last) == MEGAPDF_OK &&
                  last.cause == MEGAPDF_LAYOUT_TEXT_MOVED,
              "layout verdict: the edit's refusal names the text move", describe(last));
    }

    // The cache follows changes (#137): removing the path before the texts moves both down one,
    // and each index must then give what a fresh open of the saved page gives, in full.
    {
        OpenDoc d(one_page_pdf("0 0 1 rg 72 300 50 50 re f BT /F1 24 Tf 72 700 Td (Spaced report) Tj ET "
                               "BT /F1 12 Tf 72 660 Td (Body line) Tj ET q /F1 72 Tf 0 0 1 rg /Fm1 Do Q",
                               helvetica, kFormInheritingTextResources, "", {form_inheriting_text_object()}));
        std::vector<megapdf_layout_verdict> after(2);
        {
            Page p(d.doc, 0);
            megapdf_layout_verdict before{};
            check(megapdf_text_editable_reason(p.page, 1, &before) >= 0 && megapdf_text_editable_reason(p.page, 2, &before) >= 0,
                  "layout verdict: both texts are judged before the change");
            megapdf_discard_detached(megapdf_detach_object(p.page, 0));
            check(megapdf_object_type(p.page, 0) == 1 && megapdf_object_type(p.page, 1) == 1, "layout verdict: the change moved both texts down one");
            megapdf_text_editable_reason(p.page, 0, &after[0]);
            megapdf_text_editable_reason(p.page, 1, &after[1]);
        }
        OpenDoc fresh(save_bytes(d.doc, "layout-verdicts"));
        Page q(fresh.doc, 0);
        for (int i = 0; i < 2; i++) {
            megapdf_layout_verdict expected{};
            megapdf_text_editable_reason(q.page, i, &expected);
            check(same(after[static_cast<size_t>(i)], expected), "layout verdict: after a change, object " + std::to_string(i) + " is judged afresh",
                  describe(after[static_cast<size_t>(i)]) + " vs " + describe(expected));
        }
    }
}

// #139: changes the text guard never judges (whiteouts, text boxes, removing a path) regenerate
// the page as well. megapdf_page_regeneration_verdict() says whether that alone changes the page,
// so the apps can warn; the change itself is never refused.
void test_page_regeneration_verdict() {
    const std::string helvetica = "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>";
    auto describe = [](const megapdf_layout_verdict& v) {
        return "editable " + std::to_string(v.editable) + ", cause " + std::to_string(v.cause) + ", where " + std::to_string(v.where) + ", " +
               std::to_string(v.changed_pixels) + "/" + std::to_string(v.total_pixels) + " px, shift " + std::to_string(v.max_shift_pt) + " pt";
    };
    // Pixels that differ past the guard's threshold, outside a box in page space (612 x 792 at 1 px per pt).
    auto changed_outside = [](const std::vector<unsigned char>& a, const std::vector<unsigned char>& b, const std::vector<megapdf_rect>& boxes) {
        int changed = 0;
        for (int y = 0; y < 792; y++) {
            for (int x = 0; x < 612; x++) {
                const double px = x + 0.5, py = 792 - (y + 0.5);
                bool inside = false;
                for (const megapdf_rect& box : boxes) {
                    if (px >= box.left - 2 && px <= box.right + 2 && py >= box.bottom - 2 && py <= box.top + 2) inside = true;
                }
                if (inside) continue;
                const size_t i = (static_cast<size_t>(y) * 612 + static_cast<size_t>(x)) * 4;
                if (std::abs(a[i] - b[i]) + std::abs(a[i + 1] - b[i + 1]) + std::abs(a[i + 2] - b[i + 2]) > 60) changed++;
            }
        }
        return changed;
    };
    const megapdf_rect corner{500, 20, 560, 60};

    // A plain page keeps its look: no warning, and a whiteout changes nothing but its own box.
    {
        const auto bytes = one_page_pdf("BT /F1 18 Tf 72 700 Td (Plain heading) Tj ET 0 0 1 rg 72 500 200 40 re f", helvetica);
        OpenDoc d(bytes);
        {
            Page p(d.doc, 0);
            megapdf_layout_verdict v{};
            check(megapdf_page_regeneration_verdict(p.page, &v) == 1 && v.editable == 1 && v.cause == MEGAPDF_LAYOUT_OK && v.changed_pixels == 0 &&
                      v.where == 0 && v.total_pixels == 612 * 792,
                  "page verdict: a plain page keeps its look", describe(v));
            megapdf_layout_verdict unused{};
            check(megapdf_page_regeneration_verdict(nullptr, &unused) == MEGAPDF_ERR_ARGUMENT &&
                      megapdf_page_regeneration_verdict(p.page, nullptr) == MEGAPDF_ERR_ARGUMENT,
                  "page verdict: a NULL page or out pointer is an argument error");
            int index = -1;
            check(megapdf_add_whiteout(p.page, &corner, &index) == MEGAPDF_OK, "page verdict: a whiteout on a plain page applies");
        }
        OpenDoc was(bytes);
        OpenDoc saved(save_bytes(d.doc, "page-verdict"));
        Page a(was.doc, 0), b(saved.doc, 0);
        const int changed = changed_outside(render_page(a.page), render_page(b.page), {corner});
        check(changed == 0, "page verdict: on a plain page the whiteout changes nothing outside itself", std::to_string(changed) + " px");
    }

    // A page with no objects has nothing to rewrite.
    {
        OpenDoc d(one_page_pdf("", helvetica));
        Page p(d.doc, 0);
        megapdf_layout_verdict v{};
        check(megapdf_page_regeneration_verdict(p.page, &v) == 1 && v.cause == MEGAPDF_LAYOUT_OK, "page verdict: an empty page keeps its look", describe(v));
    }

    // The inherited-text form page every platform's layout-guard test uses: the text guard refuses
    // it, the page verdict says a regeneration changes it, and a whiteout and a text box still apply.
    {
        const auto bytes = one_page_pdf(kFormInheritingTextPage, helvetica, kFormInheritingTextResources, "", {form_inheriting_text_object()});
        OpenDoc d(bytes);
        megapdf_rect box_bounds{};
        {
            Page p(d.doc, 0);
            megapdf_layout_verdict v{};
            check(megapdf_page_regeneration_verdict(p.page, &v) == 0 && v.editable == 0 && v.cause == MEGAPDF_LAYOUT_RENDER,
                  "page verdict: the inherited-text page changes when regenerated", describe(v));
            check(v.changed_pixels * 2000 > v.total_pixels && (v.where & MEGAPDF_LAYOUT_WHERE_OTHER) != 0 && (v.where & MEGAPDF_LAYOUT_WHERE_OBJECT) == 0,
                  "page verdict: over the budget, off text, and never on a judged object", describe(v));
            megapdf_layout_verdict again{};
            check(megapdf_page_regeneration_verdict(p.page, &again) == 0 && again.changed_pixels == v.changed_pixels && again.where == v.where,
                  "page verdict: asked again, the cached verdict is the same", describe(again));
            check(megapdf_text_editable(p.page, 0) == 0, "page verdict: the text guard refuses the same page");

            int index = -1;
            check(megapdf_add_whiteout(p.page, &corner, &index) == MEGAPDF_OK && whiteouts_of(p.page).size() == 1,
                  "page verdict: a whiteout still applies on a page that changes");
            // Judged afresh, not from the cache: the whiteout already had PDFium write the page, so its
            // streams are PDFium's own now and writing them again changes nothing. The first change
            // is the one that alters the page, which is why the apps ask before it.
            megapdf_layout_verdict after{};
            const int after_result = megapdf_page_regeneration_verdict(p.page, &after);
            check(after_result == 1 && after.cause == MEGAPDF_LAYOUT_OK,
                  "page verdict: judged afresh after the whiteout, the rewritten page keeps its new look", std::to_string(after_result) + ": " + describe(after));
            const auto text = utf16("Note");
            const auto id = utf16("text:139");
            check(megapdf_add_text_box(p.page, -1, text.data(), "Helvetica", 12, 300, 300, id.data(), &index) == MEGAPDF_OK &&
                      megapdf_find_text_box(p.page, id.data()) == index,
                  "page verdict: a text box still applies on a page that changes");
            megapdf_object_bounds(p.page, index, &box_bounds);
        }
        // Why the apps warn: the regeneration the whiteout forced changed the page outside it.
        OpenDoc was(bytes);
        OpenDoc saved(save_bytes(d.doc, "page-verdict"));
        Page a(was.doc, 0), b(saved.doc, 0);
        const int changed = changed_outside(render_page(a.page), render_page(b.page), {corner, box_bounds});
        check(box_bounds.right > box_bounds.left && changed > 0,
              "page verdict: on the inherited-text page the change reaches outside the whiteout and the text box", std::to_string(changed) + " px");
    }
}

// #145: the page check started early, in the background. It can be cancelled, lets other calls
// run between its stages, survives its document being closed, and does not cache an answer for
// a page that changed while it ran.
void test_page_check_cancel_and_concurrency() {
    const std::string helvetica = "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>";
    // Heavy enough that each stage of the dry run takes a while: thousands of small filled squares.
    std::string heavy = "BT /F1 18 Tf 72 740 Td (Heavy page) Tj ET 0 0 1 rg ";
    for (int i = 0; i < 20000; i++) {
        heavy += std::to_string(20 + (i % 560)) + " " + std::to_string(20 + (i / 560) % 700) + " 0.8 0.8 re f ";
    }
    const auto bytes = one_page_pdf(heavy, helvetica);
    using clock = std::chrono::steady_clock;
    auto ms_since = [](clock::time_point t) {
        return std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - t).count()) + " ms";
    };

    // Raised before it starts: stops at once, leaves `out` alone, and caches nothing.
    {
        OpenDoc d(bytes);
        Page p(d.doc, 0);
        megapdf_cancel* cancel = megapdf_cancel_new();
        check(cancel != nullptr, "page check: a cancel flag is created");
        megapdf_cancel_raise(cancel);
        megapdf_layout_verdict v{};
        v.cause = 12345;
        check(megapdf_page_regeneration_verdict_cancellable(p.page, cancel, &v) == MEGAPDF_ERR_CANCELLED && v.cause == 12345,
              "page check: a flag raised before the check stops it, out untouched");
        megapdf_layout_verdict cached{};
        check(megapdf_page_regeneration_verdict_cached(p.page, &cached) == MEGAPDF_ERR_NOT_JUDGED, "page check: a cancelled check caches nothing");
        megapdf_cancel_free(cancel);

        check(megapdf_page_regeneration_verdict_cached(nullptr, &cached) == MEGAPDF_ERR_ARGUMENT &&
                  megapdf_page_regeneration_verdict_cached(p.page, nullptr) == MEGAPDF_ERR_ARGUMENT &&
                  megapdf_page_regeneration_verdict_cancellable(nullptr, nullptr, &cached) == MEGAPDF_ERR_ARGUMENT &&
                  megapdf_page_regeneration_verdict_cancellable(p.page, nullptr, nullptr) == MEGAPDF_ERR_ARGUMENT,
              "page check: NULL arguments are argument errors");
        megapdf_cancel_raise(nullptr);
        megapdf_cancel_free(nullptr);

        const auto started = clock::now();
        megapdf_layout_verdict answer{};
        const int result = megapdf_page_regeneration_verdict_cancellable(p.page, nullptr, &answer);
        const std::string took = ms_since(started);
        std::printf("page check: the heavy page is judged in %s\n", took.c_str());
        megapdf_layout_verdict kept{};
        check((result == 1 || result == 0) && megapdf_page_regeneration_verdict_cached(p.page, &kept) == result &&
                  kept.changed_pixels == answer.changed_pixels && kept.cause == answer.cause,
              "page check: without a flag it answers, and the cached answer is the same", took);
        megapdf_cancel* late = megapdf_cancel_new();
        megapdf_cancel_raise(late);
        check(megapdf_page_regeneration_verdict_cancellable(p.page, late, &kept) == result,
              "page check: a page already judged answers from the cache, whatever the flag");
        megapdf_cancel_free(late);
    }

    // From here the check is parked at a stage by megapdf_testing_set_page_check_hook(), so what
    // happens "while it runs" is decided by the test, not raced against the machine (#145). A
    // fast macOS runner judged the heavy page in stages under the 20 ms hand-over threshold, and
    // the timing version of these checks failed there.
    struct Park {
        std::mutex m;
        std::condition_variable cv;
        int calls = 0;
        bool parked = false;
        bool go = false;
        std::function<void()> on_first;   // runs on the check's thread, lock let go, before parking
        bool park = true;
    };
    auto hook = [](void* context) {
        auto* park = static_cast<Park*>(context);
        std::unique_lock<std::mutex> lock(park->m);
        if (park->calls++ > 0) return;
        if (park->on_first) {
            lock.unlock();
            park->on_first();
            lock.lock();
        }
        if (!park->park) return;
        park->parked = true;
        park->cv.notify_all();
        park->cv.wait(lock, [park] { return park->go; });
    };
    auto wait_parked = [](Park& park) {
        std::unique_lock<std::mutex> lock(park.m);
        return park.cv.wait_for(lock, std::chrono::seconds(120), [&park] { return park.parked; });
    };
    auto release = [](Park& park) {
        std::lock_guard<std::mutex> lock(park.m);
        park.go = true;
        park.cv.notify_all();
    };
    const auto light = one_page_pdf("BT /F1 18 Tf 72 700 Td (Parked page) Tj ET 0 0 1 rg 72 500 200 40 re f", helvetica);

    // Raised while it runs: it stops at the stage and caches nothing.
    {
        OpenDoc d(light);
        Page p(d.doc, 0);
        megapdf_cancel* cancel = megapdf_cancel_new();
        Park park;
        park.park = false;
        park.on_first = [cancel] { megapdf_cancel_raise(cancel); };
        megapdf_testing_set_page_check_hook(hook, &park);
        megapdf_layout_verdict v{};
        const int result = megapdf_page_regeneration_verdict_cancellable(p.page, cancel, &v);
        megapdf_testing_set_page_check_hook(nullptr, nullptr);
        megapdf_layout_verdict cached{};
        check(park.calls > 0 && result == MEGAPDF_ERR_CANCELLED &&
                  megapdf_page_regeneration_verdict_cached(p.page, &cached) == MEGAPDF_ERR_NOT_JUDGED,
              "page check: a flag raised mid-run stops it and caches nothing", std::to_string(result));
        megapdf_cancel_free(cancel);
    }

    // Other calls run between its stages: parked with the lock let go, a call on another document
    // completes. With the lock held for the whole run it could not return until the check did.
    {
        OpenDoc d(light);
        OpenDoc other(one_page_pdf("BT /F1 12 Tf 72 700 Td (Other) Tj ET", helvetica));
        Page p(d.doc, 0);
        Page q(other.doc, 0);
        Park park;
        megapdf_testing_set_page_check_hook(hook, &park);
        std::atomic<int> result{999};
        std::thread check_thread([&] {
            megapdf_layout_verdict v{};
            result = megapdf_page_regeneration_verdict_cancellable(p.page, nullptr, &v);
        });
        const bool parked = wait_parked(park);
        std::atomic<bool> call_done{false};
        std::thread call_thread([&] {
            megapdf_page_width(q.page);
            call_done = true;
        });
        bool completed = false;
        for (int i = 0; i < 1200 && parked && !(completed = call_done.load()); i++) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        {
            std::lock_guard<std::mutex> lock(park.m);
            check(!park.go, "page check: it stays parked until released");
        }
        release(park);
        call_thread.join();
        check_thread.join();
        megapdf_testing_set_page_check_hook(nullptr, nullptr);
        check(parked && completed, "page check: another call completes while it is parked between stages");
        check(result == 1, "page check: released, it finishes with its answer", std::to_string(result.load()));
    }

    // Its document closed while it runs: close waits for the parked check, which then stops,
    // and nothing is used after it is freed (ASan on Linux).
    {
        std::vector<unsigned char> copy = light;
        megapdf_document* doc = megapdf_open(copy.data(), copy.size(), nullptr);
        megapdf_page* page = megapdf_load_page(doc, 0);
        Park park;
        megapdf_testing_set_page_check_hook(hook, &park);
        std::atomic<int> result{999};
        std::thread check_thread([&] {
            megapdf_layout_verdict v{};
            result = megapdf_page_regeneration_verdict_cancellable(page, nullptr, &v);
        });
        const bool parked = wait_parked(park);
        std::atomic<bool> closed{false};
        std::thread close_thread([&] {
            megapdf_close(doc);   // releases the page handle too, leaving it valid to close (#551)
            closed = true;
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        check(parked && !closed, "page check: closing its document waits while the check is parked");
        release(park);
        close_thread.join();
        check_thread.join();
        megapdf_testing_set_page_check_hook(nullptr, nullptr);
        check(closed && (result == MEGAPDF_ERR_CANCELLED || result == 1), "page check: closing its document mid-run stops it cleanly",
              std::to_string(result.load()));
        megapdf_close_page(page);   // still owed, and harmless after the close (#551)
    }

    // The page changes while it runs: the answer describes the page as it was and is not kept.
    {
        OpenDoc d(light);
        Page p(d.doc, 0);
        Page same(d.doc, 0);
        Park park;
        park.park = false;
        int edit = MEGAPDF_ERR_ARGUMENT;
        park.on_first = [&] {
            const megapdf_rect box{500, 20, 560, 60};
            int index = -1;
            edit = megapdf_add_whiteout(same.page, &box, &index);
        };
        megapdf_testing_set_page_check_hook(hook, &park);
        megapdf_layout_verdict v{};
        const int result = megapdf_page_regeneration_verdict_cancellable(p.page, nullptr, &v);
        megapdf_testing_set_page_check_hook(nullptr, nullptr);
        megapdf_layout_verdict cached{};
        check(edit == MEGAPDF_OK && (result == 1 || result == 0), "page check: an edit applies while the check runs, and the check still answers");
        check(megapdf_page_regeneration_verdict_cached(p.page, &cached) == MEGAPDF_ERR_NOT_JUDGED,
              "page check: a page edited while it was judged keeps no answer");
    }
}

// #150: /UserUnit. userunit.pdf is cropped.pdf drawn in 2-point units (MediaBox [0 0 306 396],
// CropBox [0 50 306 350], /UserUnit 2), so every coordinate and size crossing the ABI is in
// points: (user - crop origin) x 2 out, the inverse in. Needs PDFium patch 0023.
void test_user_unit(const std::string& fixtures) {
    check(megapdf_page_user_unit(nullptr) == 1.0, "a null page has a user unit of 1");
    {
        Doc c(fixtures + "/cropped.pdf");
        Page cp(c.doc, 0);
        check(cp.page != nullptr && megapdf_page_user_unit(cp.page) == 1.0, "a page without /UserUnit has 1");
    }
    Doc d(fixtures + "/userunit.pdf");
    if (!d.doc) { check(false, "userunit.pdf opens"); return; }
    Page p(d.doc, 0);
    if (!p.page) { check(false, "userunit.pdf page loads"); return; }
    check(close_to(megapdf_page_user_unit(p.page), 2.0, 1e-9), "userunit.pdf has /UserUnit 2",
          std::to_string(megapdf_page_user_unit(p.page)));
    check(close_to(megapdf_page_width(p.page), 612) && close_to(megapdf_page_height(p.page), 600),
          "userunit.pdf measures 612 x 600 pt, not its 306 x 300 units",
          std::to_string(megapdf_page_width(p.page)) + "x" + std::to_string(megapdf_page_height(p.page)));
    double ox = -1, oy = -1;
    megapdf_page_crop_origin(p.page, &ox, &oy);
    check(close_to(ox, 0) && close_to(oy, 50), "the crop origin stays in user space (0,50)",
          std::to_string(ox) + "," + std::to_string(oy));

    // Drawn squares: 5.5 units with the stroke is 11 pt, a checkbox only in points.
    auto sq = squares(p.page);
    check(sq.size() == 1 && rect_close(sq[0], megapdf_rect{100, 400, 110, 410}, 1.0),
          "the 10 pt square is found at (100,400)-(110,410)", sq.empty() ? "none" : rect_str(sq[0]));

    // Search and text runs.
    auto hits = search(p.page, "megapdf");
    check(hits.size() == 1 && !hits[0].rects.empty() && hits[0].rects[0].bottom > 530 && hits[0].rects[0].bottom < 560 &&
              hits[0].rects[0].left > 150 && hits[0].rects[0].right < 340,
          "a search hit is in points (bottom near the 550 pt baseline)",
          hits.empty() || hits[0].rects.empty() ? "none" : rect_str(hits[0].rects[0]));
    megapdf_text* t = megapdf_text_load(p.page, MEGAPDF_TEXT_ALL);
    megapdf_text_run run{};
    check(megapdf_text_run_count(t) == 1 && megapdf_text_run_get(t, 0, &run) == MEGAPDF_OK && close_to(run.font_size, 36, 0.01) &&
              run.bounds.bottom < 550 && run.bounds.top > 570 && close_to(run.bounds.left, 72, 4.0),
          "the text run is 36 pt at x = 72 pt", std::to_string(run.font_size) + " " + rect_str(run.bounds));
    megapdf_text_free(t);

    // Form fields: bounds out, a tap in.
    megapdf_form_fields* f = megapdf_form_fields_load(p.page);
    megapdf_form_field field{};
    check(megapdf_form_field_count(f) == 2 && megapdf_form_field_get(f, 0, &field) == MEGAPDF_OK &&
              rect_close(field.bounds, megapdf_rect{100, 300, 300, 320}, 0.01),
          "the text field is at (100,300)-(300,320) pt", rect_str(field.bounds));
    megapdf_form_field box{};
    check(megapdf_form_field_get(f, 1, &box) == MEGAPDF_OK && box.kind == MEGAPDF_FIELD_CHECKBOX && !box.is_checked &&
              rect_close(box.bounds, megapdf_rect{100, 260, 115, 275}, 0.01),
          "the checkbox is at (100,260)-(115,275) pt", rect_str(box.bounds));
    megapdf_form_fields_free(f);
    megapdf_form_click(p.page, 107.5, 267.5);
    f = megapdf_form_fields_load(p.page);
    check(megapdf_form_field_get(f, 1, &box) == MEGAPDF_OK && box.is_checked, "a tap at the checkbox's centre in points ticks it");
    megapdf_form_fields_free(f);
    auto value = utf16("Ada Lovelace");
    megapdf_form_set_text(p.page, 200, 310, value.data());
    f = megapdf_form_fields_load(p.page);
    check(show(field_string(f, 0, MEGAPDF_FIELD_VALUE)) == "Ada Lovelace", "a tap at the field's centre in points fills it",
          show(field_string(f, 0, MEGAPDF_FIELD_VALUE)));
    megapdf_form_fields_free(f);

    // Stamps land where the UI asked, with the mark's stroke in points.
    const megapdf_rect square{200, 200, 220, 220};
    auto mark_id = utf16("mark:uu");
    check(megapdf_add_check_mark(p.page, &square, MEGAPDF_MARK_CROSS, mark_id.data()) == MEGAPDF_OK, "a mark goes on");
    const megapdf_rect sig{300, 100, 400, 150};
    std::vector<unsigned char> bgra(4 * 4 * 4, 0x80);
    auto sig_id = utf16("sig:uu");
    check(megapdf_add_image_stamp(p.page, bgra.data(), 4, 4, &sig, sig_id.data()) == MEGAPDF_OK, "a signature goes on");
    auto list = stamps_of(p.page);
    check(list.ids.size() == 2 && rect_close(list.stamps[0].bounds, megapdf_rect{202, 202, 218, 218}, 0.05) &&
              rect_close(list.stamps[1].bounds, sig, 0.05),
          "the mark and the signature read back where they were placed, in points",
          list.ids.size() == 2 ? rect_str(list.stamps[0].bounds) + " / " + rect_str(list.stamps[1].bounds) : "count");
    const megapdf_rect moved{350, 200, 450, 250};
    check(megapdf_move_image_stamp(p.page, sig_id.data(), &moved) == MEGAPDF_OK, "the signature moves");
    list = stamps_of(p.page);
    check(list.ids.size() == 2 && rect_close(list.stamps[1].bounds, moved, 0.05), "the moved signature is where it was dropped",
          list.ids.size() == 2 ? rect_str(list.stamps[1].bounds) : "count");

    // Whiteouts, text boxes and a recreated run: positions and font sizes in points.
    const megapdf_rect cover{10, 10, 50, 30};
    int wo = -1;
    check(megapdf_add_whiteout(p.page, &cover, &wo) == MEGAPDF_OK, "a whiteout goes on");
    auto covers = whiteouts_of(p.page);
    check(covers.size() == 1 && rect_close(covers[0].bounds, cover, 0.05), "the whiteout reads back in points",
          covers.empty() ? "none" : rect_str(covers[0].bounds));
    megapdf_rect wb{};
    check(megapdf_object_bounds(p.page, wo, &wb) == MEGAPDF_OK && rect_close(wb, cover, 0.05), "object bounds are in points", rect_str(wb));

    auto text = utf16("Unit"), box_id = utf16("text:uu");
    int index = -1;
    check(megapdf_add_text_box(p.page, -1, text.data(), "Courier", 10, 40, 60, box_id.data(), &index) == MEGAPDF_OK, "a text box goes on");
    auto boxes = boxes_of(p.page);
    check(boxes.size() == 1 && close_to(boxes[0].size, 10, 0.01) && close_to(boxes[0].bounds.left, 40, 1.0) &&
              boxes[0].bounds.bottom < 60 && boxes[0].bounds.top > 60 && boxes[0].bounds.top - boxes[0].bounds.bottom < 14,
          "a 10 pt text box reads back 10 pt tall at its baseline", boxes.empty() ? "none" : std::to_string(boxes[0].size) + " " + rect_str(boxes[0].bounds));
    check(megapdf_move_text_box(p.page, index, 80, 90) == MEGAPDF_OK, "the text box moves");
    boxes = boxes_of(p.page);
    check(boxes.size() == 1 && close_to(boxes[0].bounds.left, 80, 0.05) && close_to(boxes[0].bounds.bottom, 90, 0.05),
          "the moved text box's corner is where it was dropped", boxes.empty() ? "none" : rect_str(boxes[0].bounds));
    auto run_text = utf16("Recreated");
    const int objects = FPDFPage_CountObjects_via_bounds_probe(p.page);
    check(megapdf_insert_text_run(p.page, objects, run_text.data(), "Helvetica", 12, 40, 500) == MEGAPDF_OK, "a run is recreated");
    megapdf_rect rb{};
    megapdf_object_bounds(p.page, objects, &rb);
    check(close_to(rb.left, 40, 2.0) && rb.bottom < 500 && rb.top > 505 && rb.top - rb.bottom < 16,
          "the recreated 12 pt run stands at its baseline in points", rect_str(rb));

    // Images: shrink sizes its target from the placed size in points.
    megapdf_images* images = megapdf_images_load(d.doc);
    megapdf_image_info info{};
    check(megapdf_image_count(images) == 1 && megapdf_image_get(images, 0, &info) == MEGAPDF_OK &&
              close_to(info.display_width, 100, 0.01) && close_to(info.display_height, 50, 0.01),
          "the image is placed 100 x 50 pt", std::to_string(info.display_width) + "x" + std::to_string(info.display_height));
    megapdf_images_free(images);

    // The layout guard's budgets are points: an untouched rewrite keeps the page.
    megapdf_layout_verdict page_verdict{};
    check(megapdf_page_regeneration_verdict(p.page, &page_verdict) == 1, "the page keeps its look when regenerated",
          std::to_string(page_verdict.cause));

    // A save keeps the unit, and everything stays where it was put.
    std::vector<unsigned char> out;
    check(megapdf_save(d.doc, collect, &out) == MEGAPDF_OK, "userunit.pdf saves");
    keep_saved("userunit", out);
    megapdf_document* again = megapdf_open(out.data(), out.size(), nullptr);
    megapdf_page* ap = again ? megapdf_load_page(again, 0) : nullptr;
    check(ap != nullptr && close_to(megapdf_page_user_unit(ap), 2.0, 1e-9) && close_to(megapdf_page_width(ap), 612),
          "the saved copy keeps /UserUnit 2");
    if (ap != nullptr) {
        auto reboxes = boxes_of(ap);
        check(reboxes.size() == 1 && close_to(reboxes[0].bounds.left, 80, 0.05) && close_to(reboxes[0].bounds.bottom, 90, 0.05),
              "the text box is where it was left after a reopen", reboxes.empty() ? "none" : rect_str(reboxes[0].bounds));
        megapdf_close_page(ap);
    }
    megapdf_close(again);
}

// #241: "Remove protection" must write a plain file. No /Encrypt, nothing of the
// security handler left anywhere in it, strings and streams in the clear -- and nothing
// a reader can see changed by the removal. The fixtures are eight handlers over
// secure-source.pdf (tools/gen_security_fixtures.sh), a document with two pages of text,
// a filled text field, a checked checkbox, a red square and a sticky note.
//
// Until PDFium patch 0029 the trailer was clean and the bytes were in the clear, but the
// encryption dictionary itself survived in the body as an orphan object, carrying /O,
// /U, /OE, /UE, /Perms and the old /P -- and, for a document whose cross-reference is a
// stream, so did that stream, still naming it. CI runs qpdf --check, --show-encryption
// and pdftotext over everything keep_saved() writes; these asserts are the part that
// needs no other reader.

// A page as a reader sees it: its text, its fields, its annotations and its pixels.
struct PageShot {
    std::vector<RunShot> runs;
    std::vector<FieldShot> fields;
    StampList stamps;
    std::vector<unsigned char> px;
};

std::vector<PageShot> page_shots(megapdf_document* doc) {
    std::vector<PageShot> out;
    for (int i = 0; i < megapdf_page_count(doc); i++) {
        Page p(doc, i);
        if (p.page == nullptr) break;
        out.push_back(PageShot{run_shots(p.page), field_shots(p.page), stamps_of(p.page), render_page(p.page)});
    }
    return out;
}

// The bytes with every space and line break dropped, so a dictionary PDFium wrote over
// several lines is still found by a plain substring search.
std::string squeezed(const std::vector<unsigned char>& bytes) {
    std::string out;
    out.reserve(bytes.size());
    for (unsigned char c : bytes)
        if (c != ' ' && c != '\r' && c != '\n' && c != '\t') out.push_back(static_cast<char>(c));
    return out;
}

void test_remove_protection() {
    const std::string dir = MEGAPDF_SECURITY_FIXTURES;
    struct Protected {
        const char* file;
        int revision;
        const char* user;   // null when the document has no user credential
        const char* owner;
        bool restricts;     // an open that is not the owner's may not remove the security
    };
    // tools/gen_security_fixtures.sh. Every credential here is test data.
    const Protected matrix[] = {
        {"remove-rc4-40.pdf", 2, "u-remove-40", "o-remove-40", false},
        {"remove-rc4-128.pdf", 3, "u-remove-128", "o-remove-128", false},
        {"remove-aes-128.pdf", 4, "u-remove-a128", "o-remove-a128", false},
        {"remove-aes-256.pdf", 6, "u-remove-a256", "o-remove-a256", false},
        {"remove-owner-only.pdf", 6, nullptr, "o-remove-owner", true},
        {"remove-user-owner.pdf", 6, "u-remove-both", "o-remove-both", true},
        // The same handlers with object streams and a cross-reference stream. That
        // stream is itself the trailer, so it has an object number of its own, and a
        // removal that leaves it behind leaves an /Encrypt reference in the file.
        {"remove-objstm-aes256.pdf", 6, "u-remove-x256", "o-remove-x256", false},
        {"remove-objstm-rc4-128.pdf", 3, "u-remove-x128", "o-remove-x128", false},
    };

    for (const Protected& f : matrix) {
        const std::string name = f.file;
        const auto bytes = read_file(dir + "/" + f.file);

        // An open that is not the owner's sees the restrictions and may not remove them.
        if (f.restricts) {
            megapdf_document* limited = megapdf_open(bytes.data(), bytes.size(), f.user);
            check(limited != nullptr, name + ": it opens without the owner credential",
                  megapdf_last_error_message());
            if (limited != nullptr) {
                megapdf_security s{};
                check(megapdf_security_info(limited, &s) == MEGAPDF_OK && s.encrypted == 1 && s.full_access == 0,
                      name + ": that open is restricted", std::to_string(s.permissions));
                std::vector<unsigned char> refused;
                check(megapdf_save_without_security(limited, collect, &refused) == MEGAPDF_ERR_RESTRICTED,
                      name + ": it will not remove the protection without the owner credential");
                megapdf_close(limited);
            }
        }

        megapdf_document* owner = megapdf_open(bytes.data(), bytes.size(), f.owner);
        check(owner != nullptr, name + ": the owner credential opens it", megapdf_last_error_message());
        if (owner == nullptr) continue;
        megapdf_security before{};
        check(megapdf_security_info(owner, &before) == MEGAPDF_OK && before.encrypted == 1 &&
                  before.revision == f.revision && before.full_access == 1,
              name + ": protected at the revision it was written with, opened with full access",
              std::to_string(before.revision));

        const std::vector<PageShot> was = page_shots(owner);
        check(was.size() == 2, name + ": two pages before", std::to_string(was.size()));

        std::vector<unsigned char> plain;
        check(megapdf_save_without_security(owner, collect, &plain) == MEGAPDF_OK,
              name + ": the owner removes the protection", megapdf_last_error_message());
        keep_saved("remove-protection", plain);
        megapdf_close(owner);
        if (plain.empty()) continue;

        // The file itself: no /Encrypt anywhere, and no security handler dictionary left
        // in the body either -- the orphan #241 was about.
        const std::string flat = squeezed(plain);
        check(flat.find("/Encrypt") == std::string::npos, name + ": the plain copy has no /Encrypt");
        check(flat.find("/Filter/Standard") == std::string::npos,
              name + ": the plain copy has no security handler dictionary");
        check(flat.find("/Perms") == std::string::npos && flat.find("/StdCF") == std::string::npos,
              name + ": and none of its entries");

        // It opens with no credential at all, and may do everything.
        megapdf_document* after = megapdf_open(plain.data(), plain.size(), nullptr);
        check(after != nullptr, name + ": the plain copy opens with no credential",
              std::to_string(megapdf_last_error()));
        if (after == nullptr) continue;
        megapdf_security now{};
        check(megapdf_security_info(after, &now) == MEGAPDF_OK && now.encrypted == 0 && now.revision == -1 &&
                  now.full_access == 1 && now.permissions == MEGAPDF_PERMIT_ALL,
              name + ": it reports no security and full access", std::to_string(now.permissions));

        // And nothing a reader can see has moved.
        const std::vector<PageShot> is = page_shots(after);
        check(is.size() == was.size(), name + ": the page count is unchanged",
              std::to_string(was.size()) + " -> " + std::to_string(is.size()));
        for (size_t i = 0; i < is.size() && i < was.size(); i++) {
            const std::string where = name + ", page " + std::to_string(i + 1);
            check(same_runs(was[i].runs, is[i].runs, 0.01), where + ": the page content is unchanged",
                  std::to_string(was[i].runs.size()) + " -> " + std::to_string(is[i].runs.size()) + " runs");
            check(same_fields(was[i].fields, is[i].fields), where + ": the form fields are unchanged",
                  std::to_string(was[i].fields.size()) + " -> " + std::to_string(is[i].fields.size()) + " fields");
            check(same_stamps(was[i].stamps, is[i].stamps), where + ": the annotations are unchanged",
                  std::to_string(was[i].stamps.ids.size()) + " -> " + std::to_string(is[i].stamps.ids.size()));
            check(was[i].px == is[i].px, where + ": it renders the same");
        }
        // The fixture really does carry all three, or the comparisons above prove nothing.
        if (!is.empty())
            check(is[0].fields.size() == 2 && is[0].stamps.ids.size() == 2 && !is[0].runs.empty(),
                  name + ": page 1 has its text, both fields and both annotations",
                  std::to_string(is[0].fields.size()) + " fields, " + std::to_string(is[0].stamps.ids.size()) +
                      " annotations, " + std::to_string(is[0].runs.size()) + " runs");
        megapdf_close(after);
    }
}

// #246: a copy written with new security must name an encryption dictionary that is
// actually in the file. PDFium numbered it in two places that could disagree -- the body
// wrote it at `last_obj_num_ + 1`, which WriteOldObjs() may have lowered to the last
// object it could reach, while the trailer named `document_->GetLastObjNum() + 1`. On a
// document whose highest object number is one nothing refers to, the trailer then pointed
// at an object that was never written: every reader concluded the file was not encrypted,
// and read its enciphered streams as if they were plain. MegaPDF was the one reader that
// did not notice, because PDFium opens an unencrypted document whatever it is given and
// rebuilds a cross-reference table that does not add up.
//
// unused-tail.pdf is that shape in five objects. 30% of the 4,337-document corpus had it.

// The object number the last /Encrypt reference in `bytes` names, or 0 for none.
unsigned long encrypt_reference(const std::vector<unsigned char>& bytes) {
    const std::string text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    unsigned long found = 0;
    for (size_t at = text.find("/Encrypt"); at != std::string::npos; at = text.find("/Encrypt", at + 1)) {
        size_t i = at + 8;
        while (i < text.size() && std::isspace(static_cast<unsigned char>(text[i]))) i++;
        size_t start = i;
        while (i < text.size() && std::isdigit(static_cast<unsigned char>(text[i]))) i++;
        if (i > start) found = std::stoul(text.substr(start, i - start));
    }
    return found;
}

bool writes_object(const std::vector<unsigned char>& bytes, unsigned long objnum) {
    const std::string text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    return text.find("\n" + std::to_string(objnum) + " 0 obj") != std::string::npos ||
           text.find("\r" + std::to_string(objnum) + " 0 obj") != std::string::npos;
}

void test_protect_names_the_dictionary_it_wrote(const std::string& fixtures) {
    struct Case { const char* file; const char* why; };
    const Case cases[] = {
        {"unused-tail.pdf", "its highest object number is one nothing refers to (#246)"},
        {"fixture.pdf", "every object is reachable"},
        {"forms.pdf", "it has a form field"},
        {"secure-source.pdf", "it has fields and annotations"},
    };
    for (const Case& c : cases) {
        const std::string name = c.file;
        const auto bytes = read_file(fixtures + "/" + c.file);
        megapdf_document* d = megapdf_open(bytes.data(), bytes.size(), nullptr);
        check(d != nullptr, name + ": opens");
        if (d == nullptr) continue;
        const std::string before = first_run_text(d);

        std::vector<unsigned char> locked;
        // Test data, in this file only.
        const char* user = "tail-user";
        const char* owner = "tail-owner";
        check(megapdf_save_with_security(d, user, owner, MEGAPDF_PERMIT_PRINT, collect, &locked) == MEGAPDF_OK,
              name + ": a copy saves with new security", megapdf_last_error_message());
        megapdf_close(d);
        if (locked.empty()) continue;
        keep_saved("protect-numbering", locked);

        const unsigned long named = encrypt_reference(locked);
        check(named != 0, name + ": the copy's trailer names an /Encrypt object");
        check(named != 0 && writes_object(locked, named),
              name + ": and that object is in the file -- " + std::string(c.why),
              "/Encrypt " + std::to_string(named) + " 0 R");

        // What every other reader concludes: it needs a credential, and it is the one
        // we set.
        megapdf_document* bare = megapdf_open(locked.data(), locked.size(), nullptr);
        check(bare == nullptr && megapdf_last_error() == 4 /* FPDF_ERR_PASSWORD */,
              name + ": the protected copy does not open without a credential");
        megapdf_close(bare);

        megapdf_document* open = megapdf_open(locked.data(), locked.size(), owner);
        megapdf_security s{};
        check(open != nullptr && megapdf_security_info(open, &s) == MEGAPDF_OK && s.encrypted == 1 &&
                  s.revision == 6 && s.full_access == 1,
              name + ": the owner credential opens it, protected at revision 6",
              std::to_string(s.revision));
        if (open != nullptr) {
            check(first_run_text(open) == before, name + ": and it reads what it read before",
                  first_run_text(open));
            megapdf_close(open);
        }
    }
}

// --------------------------------------------------------------------------
// #267: what a saved file's cross-reference table says about where its objects are.
//
// Every reader but MegaPDF trusts that table. PDFium's own parser does not -- it
// rebuilds one that does not add up -- which is why a 2.68 GB file saved through the
// core reopened happily here and told poppler to reconstruct, on a document big enough
// that reconstruction had not finished after twenty minutes. Two writers were wrong:
// the classic table formatted an FX_FILESIZE through "%d", so every offset past 2 GiB
// came out negative, and the cross-reference stream wrote a four-byte offset field, so
// every offset past 4 GiB wrapped. PDFium patch 0031 fixes both.
//
// The walk below is the stranger's walk: startxref, the section it names, the sections
// its /Prev chains to, and for every in-use entry, "is this offset a number a reader can
// use, and does it land on the object it names?".

// A saved file read at 64-bit offsets, without holding it in memory: these files are
// bigger than any buffer the suite is willing to allocate.
class SavedFile {
  public:
    explicit SavedFile(const std::string& path) : in_(path, std::ios::binary) {
        if (in_) {
            in_.seekg(0, std::ios::end);
            size_ = static_cast<long long>(in_.tellg());
        }
    }
    long long size() const { return size_; }
    std::string at(long long offset, size_t len) {
        if (offset < 0 || offset >= size_ || len == 0) return std::string();
        in_.clear();
        in_.seekg(static_cast<std::streamoff>(offset));
        std::string buf(len, '\0');
        in_.read(&buf[0], static_cast<std::streamsize>(len));
        buf.resize(static_cast<size_t>(in_.gcount()));
        return buf;
    }

  private:
    std::ifstream in_;
    long long size_ = 0;
};

struct XRefRead {
    bool parsed = false;
    std::string form;                 // "table", "stream", or both down the /Prev chain
    long long entries = 0;            // in-use entries read
    long long negative = 0;           // offsets written as a negative number
    long long misplaced = 0;          // offsets that do not land on "<num> 0 obj"
    long long max_offset = 0;
    int newest_offset_field = 0;      // /W's offset width in the newest stream section
    long long declared_length = -1;   // that section's /Length ...
    long long actual_length = -1;     // ... and the bytes actually between stream/endstream
    bool typed_xref = false;          // it says /Type /XRef, as table 17 requires
    bool ends_the_object = false;     // "endstream" is followed by "endobj"
    bool indexes_itself = false;      // it carries an entry for its own object number
    int sections = 0;
    int undecodable = 0;              // sections behind a filter this walk will not decode
    std::string trouble;
};

long long dict_int(const std::string& dict, const char* key) {
    const size_t at = dict.find(key);
    if (at == std::string::npos) return -1;
    return std::strtoll(dict.c_str() + at + std::strlen(key), nullptr, 10);
}

// The object an offset claims to be at is at it: "<num> 0 obj", and nothing before it.
bool lands_on_object(SavedFile& f, long long offset, unsigned long long objnum) {
    const std::string want = std::to_string(objnum) + " 0 obj";
    const std::string there = f.at(offset, want.size());
    return there == want;
}

void read_classic_section(SavedFile& f, const std::string& sect, XRefRead& r, long long* prev) {
    if (r.form.find("table") == std::string::npos) r.form += (r.form.empty() ? "" : "+") + std::string("table");
    std::istringstream in(sect);
    std::string word;
    in >> word;   // "xref"
    while (in >> word) {
        if (word == "trailer") break;
        const long long start = std::strtoll(word.c_str(), nullptr, 10);
        long long count = 0;
        if (!(in >> count)) { r.trouble = "a subsection header with no count"; return; }
        for (long long k = 0; k < count; k++) {
            std::string off, gen, kind;
            if (!(in >> off >> gen >> kind)) { r.trouble = "the table ends inside a subsection"; return; }
            if (kind != "n") continue;
            r.entries++;
            // The bug's own signature: a ten-digit field that reads "-1610552185".
            if (off.find('-') != std::string::npos) { r.negative++; continue; }
            const long long offset = std::strtoll(off.c_str(), nullptr, 10);
            r.max_offset = std::max(r.max_offset, offset);
            if (!lands_on_object(f, offset, static_cast<unsigned long long>(start + k))) r.misplaced++;
        }
    }
    const size_t t = sect.find("trailer");
    *prev = (t == std::string::npos) ? -1 : dict_int(sect.substr(t), "/Prev");
}

void read_stream_section(SavedFile& f, const std::string& sect, XRefRead& r, long long* prev) {
    const size_t ds = sect.find("<<");
    const size_t st = sect.find("stream", ds == std::string::npos ? 0 : ds);
    if (ds == std::string::npos || st == std::string::npos) {
        r.trouble = "startxref names neither a table nor a cross-reference stream";
        return;
    }
    if (r.form.find("stream") == std::string::npos) r.form += (r.form.empty() ? "" : "+") + std::string("stream");
    const std::string dict = sect.substr(ds, st - ds);
    // The stream's own object number, off the "N 0 obj" the startxref pointed at.
    const long long self = std::strtoll(sect.c_str(), nullptr, 10);
    const bool newest = r.declared_length < 0;
    if (newest) {
        r.typed_xref = dict.find("/XRef") != std::string::npos;
        const size_t es = sect.find("endstream", st + 6);
        if (es != std::string::npos) {
            size_t after = es + 9;
            while (after < sect.size() && (sect[after] == '\r' || sect[after] == '\n')) after++;
            r.ends_the_object = sect.compare(after, 6, "endobj") == 0;
        }
    }
    *prev = dict_int(dict, "/Prev");
    // Another writer's compressed cross-reference stream (qpdf's, say). Not this writer's
    // output, and decoding it is not what this test is for: counted, and the chain stops.
    if (dict.find("/Filter") != std::string::npos) { r.undecodable++; *prev = -1; return; }

    int w[3] = {0, 0, 0};
    const size_t wat = dict.find("/W");
    if (wat == std::string::npos) { r.trouble = "a cross-reference stream with no /W"; return; }
    {
        std::istringstream win(dict.substr(dict.find('[', wat) + 1));
        win >> w[0] >> w[1] >> w[2];
    }
    if (w[1] <= 0 || w[1] > 8 || w[0] < 0 || w[0] > 4 || w[2] < 0 || w[2] > 4) {
        r.trouble = "a cross-reference stream with an unusable /W";
        return;
    }
    if (r.newest_offset_field == 0) r.newest_offset_field = w[1];

    const long long length = dict_int(dict, "/Length");
    size_t p = st + 6;
    if (p < sect.size() && sect[p] == '\r') p++;
    if (p < sect.size() && sect[p] == '\n') p++;
    const size_t end = sect.find("endstream", p);
    if (r.declared_length < 0) {
        r.declared_length = length;
        // The gap between "stream" and "endstream", less the end-of-line the writer puts
        // between them. Every entry this writer emits ends on its zero generation byte, so
        // a trailing 0x0a or 0x0d in the gap is that separator and not data.
        long long gap = end == std::string::npos ? -1 : static_cast<long long>(end - p);
        while (gap > 0 && (sect[p + static_cast<size_t>(gap) - 1] == '\n' || sect[p + static_cast<size_t>(gap) - 1] == '\r')) gap--;
        r.actual_length = gap;
    }
    if (length < 0 || static_cast<size_t>(length) > sect.size() - p) {
        r.trouble = "a cross-reference stream whose /Length is not in the file";
        return;
    }
    const std::string data = sect.substr(p, static_cast<size_t>(length));

    // /Index [start count start count ...]; absent means one run of /Size from 0.
    std::vector<std::pair<long long, long long>> runs;
    const size_t iat = dict.find("/Index");
    const size_t iopen = iat == std::string::npos ? std::string::npos : dict.find('[', iat);
    const size_t iclose = iopen == std::string::npos ? std::string::npos : dict.find(']', iopen);
    if (iclose != std::string::npos) {
        std::istringstream iin(dict.substr(iopen + 1, iclose - iopen - 1));
        long long s = 0, c = 0;
        while (iin >> s >> c) runs.emplace_back(s, c);
    } else {
        runs.emplace_back(0, dict_int(dict, "/Size"));
    }

    const size_t stride = static_cast<size_t>(w[0] + w[1] + w[2]);
    size_t at = 0;
    auto field = [&](size_t from, int width) {
        unsigned long long v = 0;
        for (int b = 0; b < width; b++) v = (v << 8) | static_cast<unsigned char>(data[from + b]);
        return v;
    };
    for (const auto& run : runs) {
        for (long long k = 0; k < run.second; k++, at += stride) {
            if (at + stride > data.size()) { r.trouble = "the cross-reference stream is shorter than its /Index"; return; }
            const unsigned long long type = w[0] == 0 ? 1 : field(at, w[0]);
            if (type != 1) continue;   // free, or living in an object stream
            r.entries++;
            const long long objnum = run.first + k;
            const unsigned long long offset = field(at + w[0], w[1]);
            r.max_offset = std::max<long long>(r.max_offset, static_cast<long long>(offset));
            if (newest && objnum == self) r.indexes_itself = true;
            if (!lands_on_object(f, static_cast<long long>(offset), static_cast<unsigned long long>(objnum))) r.misplaced++;
        }
    }
}

XRefRead read_xref(const std::string& path) {
    XRefRead r;
    SavedFile f(path);
    if (f.size() <= 0) { r.trouble = "the file is empty or will not open"; return r; }

    const long long look = std::min<long long>(f.size(), 2048);
    const std::string tail = f.at(f.size() - look, static_cast<size_t>(look));
    const size_t sx = tail.rfind("startxref");
    if (sx == std::string::npos) { r.trouble = "no startxref in the last 2 KB"; return r; }
    long long next = std::strtoll(tail.c_str() + sx + 9, nullptr, 10);

    std::set<long long> seen;
    while (next >= 0 && next < f.size() && seen.insert(next).second && seen.size() < 64) {
        // A section and its trailer sit at the end of the revision that wrote them, so
        // this is kilobytes even in a 5 GB file; the cap is there for a malformed one.
        const long long room = std::min<long long>(f.size() - next, 64LL << 20);
        const std::string sect = f.at(next, static_cast<size_t>(room));
        r.sections++;
        long long prev = -1;
        if (sect.compare(0, 4, "xref") == 0) {
            read_classic_section(f, sect, r, &prev);
        } else {
            read_stream_section(f, sect, r, &prev);
        }
        if (!r.trouble.empty()) return r;
        next = prev;
    }
    r.parsed = true;
    return r;
}

// Every in-use entry, in one line of assertions, named for the file it came from.
void check_xref(const std::string& what, const XRefRead& x, long long past = 0) {
    check(x.parsed, what + ": its cross-reference reads end to end", x.trouble);
    check(x.entries > 0, what + ": it has in-use entries", std::to_string(x.entries));
    check(x.negative == 0, what + ": no entry is a negative offset (#267)",
          std::to_string(x.negative) + " of " + std::to_string(x.entries) + " negative");
    check(x.misplaced == 0, what + ": every entry lands on the \"N 0 obj\" it names (#267)",
          std::to_string(x.misplaced) + " of " + std::to_string(x.entries) + " misplaced");
    if (past > 0) {
        check(x.max_offset >= past, what + ": and its entries really do reach past the line being tested",
              "highest offset " + std::to_string(x.max_offset));
    }
}

// A saved file written straight to disk: these are gigabytes, so nothing here collects
// them in a vector the way collect() does.
struct FileSink {
    FILE* fp = nullptr;
    long long written = 0;
    explicit FileSink(const std::string& path) : fp(std::fopen(path.c_str(), "wb")) {}
    ~FileSink() { if (fp != nullptr) std::fclose(fp); }
    void close() { if (fp != nullptr) { std::fclose(fp); fp = nullptr; } }
};

int to_file(void* ctx, const void* data, size_t size) {
    auto* sink = static_cast<FileSink*>(ctx);
    if (sink->fp == nullptr) return 0;
    if (std::fwrite(data, 1, size, sink->fp) != size) return 0;
    sink->written += static_cast<long long>(size);
    return 1;
}

// PDFium's own FPDF_FILEWRITE, for the one save shape the core does not expose: an
// incremental one, which is the only way this writer ever reaches its cross-reference
// *stream* branch (`is_incremental_ && parser_->IsXRefStream()`).
struct IncrementalWriter {
    FPDF_FILEWRITE fw{};
    FileSink sink;
    explicit IncrementalWriter(const std::string& path) : sink(path) {
        fw.version = 1;
        fw.WriteBlock = [](FPDF_FILEWRITE* self, const void* data, unsigned long size) -> int {
            return to_file(&reinterpret_cast<IncrementalWriter*>(self)->sink, data, size);
        };
    }
};

// A five-object document whose cross-reference is a *stream*, not a table -- the shape
// PDFium only writes back when it saves incrementally. Uncompressed, /W [1 4 2], so the
// bytes are readable in a hex dump when this test fails.
std::vector<unsigned char> xref_stream_pdf() {
    std::string pdf = "%PDF-1.5\n";
    std::vector<size_t> offsets;
    auto add = [&](const std::string& body) {
        offsets.push_back(pdf.size());
        pdf += std::to_string(offsets.size()) + " 0 obj\n" + body + "\nendobj\n";
    };
    add("<< /Type /Catalog /Pages 2 0 R >>");
    add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Resources << /Font << /F1 5 0 R >> >> /Contents 4 0 R >>");
    const std::string content = "BT /F1 24 Tf 72 700 Td (Cross-reference stream) Tj ET";
    add("<< /Length " + std::to_string(content.size()) + " >>\nstream\n" + content + "\nendstream");
    add("<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>");

    const size_t xref = pdf.size();
    const size_t self = offsets.size() + 1;            // the stream indexes itself
    std::string data;
    auto entry = [&](unsigned char type, unsigned long long off, unsigned gen) {
        data.push_back(static_cast<char>(type));
        for (int b = 3; b >= 0; b--) data.push_back(static_cast<char>((off >> (8 * b)) & 0xff));
        data.push_back(static_cast<char>((gen >> 8) & 0xff));
        data.push_back(static_cast<char>(gen & 0xff));
    };
    entry(0, 0, 65535);
    for (size_t off : offsets) entry(1, off, 0);
    entry(1, xref, 0);
    pdf += std::to_string(self) + " 0 obj\n<< /Type /XRef /Size " + std::to_string(self + 1) +
           " /W [1 4 2] /Root 1 0 R /Length " + std::to_string(data.size()) + " >>\nstream\n" + data +
           "\nendstream\nendobj\nstartxref\n" + std::to_string(xref) + "\n%%EOF\n";
    return std::vector<unsigned char>(pdf.begin(), pdf.end());
}

// The always-on half of #267: the writer's two cross-reference forms, on documents small
// enough for every CI runner. It proves the shapes -- entries that parse, that are
// non-negative, that land on their object, and a stream whose /Length is the length of
// the stream -- on every push. The offsets here are small; the half that needs real
// offsets past 2 and 4 GiB is test_large_file_xref(), below.
void test_xref_entries_are_findable(const std::string& fixtures) {
    std::filesystem::path tmp = std::filesystem::temp_directory_path() / "megapdf-267-xref";
    std::error_code ec;
    std::filesystem::create_directories(tmp, ec);

    // The classic table, through the core's own save, over the fixtures CI already has.
    for (const char* name : {"fixture.pdf", "forms.pdf", "textbox.pdf", "unused-tail.pdf"}) {
        const auto bytes = read_file(fixtures + "/" + name);
        if (bytes.empty()) continue;
        megapdf_document* d = megapdf_open(bytes.data(), bytes.size(), nullptr);
        check(d != nullptr, std::string("xref shapes: ") + name + " opens");
        if (d == nullptr) continue;
        const std::string out = (tmp / (std::string("classic-") + name)).string();
        FileSink sink(out);
        const int rc = megapdf_save(d, to_file, &sink);
        sink.close();
        megapdf_close(d);
        check(rc == MEGAPDF_OK, std::string("xref shapes: ") + name + " saves", megapdf_last_error_message());
        if (rc != MEGAPDF_OK) continue;
        const XRefRead x = read_xref(out);
        check(x.form == "table", std::string("xref shapes: ") + name + " saves a classic table", x.form);
        check_xref(std::string("xref shapes: ") + name, x);
        std::filesystem::remove(out, ec);
    }

    // The cross-reference stream. Only an incremental save reaches it, and nothing in the
    // core's API asks for one, so this goes through PDFium directly.
    const auto source = xref_stream_pdf();
    {
        // It really is a stream, before anything is saved: otherwise this would quietly
        // test the classic branch twice.
        const std::string in = (tmp / "xref-stream-source.pdf").string();
        std::ofstream(in, std::ios::binary).write(reinterpret_cast<const char*>(source.data()),
                                                  static_cast<std::streamsize>(source.size()));
        const XRefRead x0 = read_xref(in);
        check(x0.form == "stream", "xref shapes: the incremental source has a cross-reference stream", x0.form);
        check_xref("xref shapes: the incremental source", x0);
        std::filesystem::remove(in, ec);
    }
    FPDF_DOCUMENT doc = FPDF_LoadMemDocument(source.data(), static_cast<int>(source.size()), nullptr);
    check(doc != nullptr, "xref shapes: PDFium opens the cross-reference-stream document");
    if (doc != nullptr) {
        // Something for the incremental revision to carry.
        FPDF_PAGE page = FPDF_LoadPage(doc, 0);
        if (page != nullptr) {
            FPDF_PAGEOBJECT box = FPDFPageObj_CreateNewRect(72, 100, 200, 60);
            FPDFPageObj_SetFillColor(box, 20, 90, 180, 255);
            FPDFPage_InsertObject(page, box);
            FPDFPage_GenerateContent(page);
            FPDF_ClosePage(page);
        }
        const std::string out = (tmp / "incremental-xref-stream.pdf").string();
        IncrementalWriter w(out);
        const bool saved = FPDF_SaveAsCopy(doc, &w.fw, FPDF_INCREMENTAL) == 1;
        w.sink.close();
        FPDF_CloseDocument(doc);
        check(saved, "xref shapes: it saves incrementally");
        if (saved) {
            const XRefRead x = read_xref(out);
            check(x.form.find("stream") != std::string::npos,
                  "xref shapes: the incremental revision is a cross-reference stream too", x.form);
            check_xref("xref shapes: the incremental revision", x);
            // The /Length fix that rode along with the widening: upstream declared
            // `last_obj_num_ * 5` on one branch, counting numbers rather than entries.
            check(x.declared_length >= 0 && x.declared_length == x.actual_length,
                  "xref shapes: the stream's /Length is the length of the stream (#267)",
                  std::to_string(x.declared_length) + " declared, " + std::to_string(x.actual_length) + " written");
            check(x.newest_offset_field == 4,
                  "xref shapes: a small file still uses a four-byte offset field, as it always did",
                  "/W offset width " + std::to_string(x.newest_offset_field));
            // Three things upstream never wrote, each of which on its own made every
            // incremental save of a cross-reference-stream document a file qpdf calls
            // damaged and rebuilds the table of. Found while making the stream form work
            // past 4 GiB, fixed in the same patch, and unlike the offsets themselves each
            // shows on a five-object document (#267).
            check(x.typed_xref, "xref shapes: the cross-reference stream says /Type /XRef (#267)");
            check(x.ends_the_object, "xref shapes: and is closed with endobj (#267)");
            check(x.indexes_itself,
                  "xref shapes: and carries an entry for itself, so /Size names an object a reader can see (#267)");
            std::filesystem::remove(out, ec);
        }
    }
    std::filesystem::remove_all(tmp, ec);
}

// The half that needs a file bigger than 4 GiB. Those are generated, not committed
// (tools/gen_large_fixtures.py, and tools/make_xref_stream.py for the second shape), so
// this runs where they exist and says loudly where they do not.
//
//   MEGAPDF_LARGE_FIXTURES=<dir>  holding huge-4_5gb.pdf, and optionally
//                                 huge-4_5gb-xrefstream.pdf
//   MEGAPDF_LARGE_SCRATCH=<dir>   where the multi-GB copies go; the fixtures dir by default
void test_large_file_xref() {
    const char* dir = std::getenv("MEGAPDF_LARGE_FIXTURES");
    if (dir == nullptr || *dir == 0) {
        std::printf("large-file xref: skipped -- set MEGAPDF_LARGE_FIXTURES to a directory holding "
                    "huge-4_5gb.pdf (tools/gen_large_fixtures.py) to run it (#267)\n");
        return;
    }
    const char* scratch_env = std::getenv("MEGAPDF_LARGE_SCRATCH");
    const std::filesystem::path scratch = (scratch_env != nullptr && *scratch_env != 0) ? scratch_env : dir;
    std::error_code ec;

    struct Case {
        const char* file;
        const char* form;      // the cross-reference form the save is expected to write
        bool incremental;
        long long past;        // the offset line this case is here to cross
    };
    const Case cases[] = {
        // The file #267 was found on: 2.68 GB, 1,000 pages, a classic table, every offset
        // in its second half past the signed 32-bit line.
        {"huge-2_5gb.pdf", "table", false, 2LL << 30},
        {"huge-4_5gb.pdf", "table", false, 4LL << 30},
        {"huge-4_5gb-xrefstream.pdf", "stream", true, 4LL << 30},
    };

    for (const Case& c : cases) {
        const std::string in = std::string(dir) + "/" + c.file;
        if (!std::filesystem::exists(in, ec)) {
            std::printf("large-file xref: skipped %s -- not in %s\n", c.file, dir);
            continue;
        }
        const long long in_size = static_cast<long long>(std::filesystem::file_size(in, ec));
        // A full save is the size of its source. An incremental one is that again on top:
        // upstream's InitNewObjNumOffsets() treats every object the document has parsed as
        // new, so the revision it appends repeats the body. Refusing beats filling a shared
        // disk -- this is gigabytes either way.
        const auto space = std::filesystem::space(scratch, ec);
        const long long need = (c.incremental ? 2 * in_size : in_size) + (1LL << 30);
        if (ec || static_cast<long long>(space.available) < need) {
            std::printf("large-file xref: skipped %s -- %lld GiB free under %s, %lld GiB needed\n",
                        c.file, static_cast<long long>(space.available) >> 30,
                        scratch.string().c_str(), need >> 30);
            continue;
        }

        const std::string out = (scratch / (std::string("saved-") + c.file)).string();
        const auto started = std::chrono::steady_clock::now();
        bool saved = false;
        long long written = 0;

        if (!c.incremental) {
            // The core's own route, and the one the 2.68 GB file in #267 took: open the
            // file (never a 5 GB byte array -- #148), edit a heading, save.
            megapdf_document* d = megapdf_open_file(in.c_str(), nullptr);
            check(d != nullptr, std::string("large-file xref: ") + c.file + " opens from the file",
                  megapdf_last_error_message());
            if (d == nullptr) continue;
            check(megapdf_page_count(d) > 100, std::string("large-file xref: ") + c.file + " has its pages",
                  std::to_string(megapdf_page_count(d)));
            FileSink sink(out);
            saved = megapdf_save(d, to_file, &sink) == MEGAPDF_OK;
            written = sink.written;
            sink.close();
            megapdf_close(d);
            check(saved, std::string("large-file xref: ") + c.file + " saves", megapdf_last_error_message());
        } else {
            FPDF_DOCUMENT doc = FPDF_LoadDocument(in.c_str(), nullptr);
            check(doc != nullptr, std::string("large-file xref: ") + c.file + " opens in PDFium");
            if (doc == nullptr) continue;
            FPDF_PAGE page = FPDF_LoadPage(doc, 0);
            if (page != nullptr) {
                FPDF_PAGEOBJECT box = FPDFPageObj_CreateNewRect(72, 100, 200, 60);
                FPDFPageObj_SetFillColor(box, 20, 90, 180, 255);
                FPDFPage_InsertObject(page, box);
                FPDFPage_GenerateContent(page);
                FPDF_ClosePage(page);
            }
            IncrementalWriter w(out);
            saved = FPDF_SaveAsCopy(doc, &w.fw, FPDF_INCREMENTAL) == 1;
            written = w.sink.written;
            w.sink.close();
            FPDF_CloseDocument(doc);
            check(saved, std::string("large-file xref: ") + c.file + " saves incrementally");
        }
        const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();

        if (saved) {
            check(written > c.past, std::string("large-file xref: ") + c.file + " wrote a file past " +
                      std::to_string(c.past >> 30) + " GiB",
                  std::to_string(written >> 20) + " MB");
            const XRefRead x = read_xref(out);
            check(x.form.find(c.form) != std::string::npos,
                  std::string("large-file xref: ") + c.file + " saves a cross-reference " + c.form, x.form);
            check_xref(std::string("large-file xref: ") + c.file, x, c.past);
            const std::string width = x.newest_offset_field == 0
                                          ? std::string()
                                          : ", /W offset width " + std::to_string(x.newest_offset_field);
            std::printf("large-file xref: %s -> %lld MB in %.0f s, %s, %lld entries, highest offset %lld%s\n",
                        c.file, written >> 20, secs, x.form.c_str(), x.entries, x.max_offset, width.c_str());
            if (x.newest_offset_field != 0) {
                check(x.newest_offset_field >= 5,
                      std::string("large-file xref: ") + c.file +
                          ": the stream's offset field widened past four bytes (#267)",
                      "/W offset width " + std::to_string(x.newest_offset_field));
            }
        }
        // The disk is shared. Nothing this size outlives the case that wrote it, unless
        // the run asked for it back.
        if (std::getenv("MEGAPDF_LARGE_KEEP") == nullptr) std::filesystem::remove(out, ec);
    }
}


// #270, found while testing the stream half of #267: a document over 4 GiB whose
// cross-reference is a *stream* did not open from that stream. PDFium read every offset
// in it as a 32-bit value -- `GetVarInt`'s accumulator, whatever /W said -- so the table
// it built pointed at nothing and the parser rebuilt it by scanning the whole file.
//
// There is no small reproduction: the truncation only shows for a value past 4 GiB, which
// for an offset means a file past 4 GiB. So this lives in the gated tier with #267's
// large-file test, and the signal is the clock. The two answers are not close: on the
// shipped 30-patch build the same 4.50 GiB document took 19,177 ms to open as a stream and
// 0.9 ms as a classic table. A second is a threshold nothing can reach by being slow.
void test_large_xref_stream_opens_from_its_table() {
    const char* dir = std::getenv("MEGAPDF_LARGE_FIXTURES");
    if (dir == nullptr || *dir == 0) {
        std::printf("large xref stream: skipped -- set MEGAPDF_LARGE_FIXTURES to run it (#270)\n");
        return;
    }
    std::error_code ec;
    double table_ms = 0, stream_ms = 0;
    int table_pages = 0, stream_pages = 0;
    struct Shape { const char* file; double* ms; int* pages; };
    const Shape shapes[] = {
        {"huge-4_5gb.pdf", &table_ms, &table_pages},
        {"huge-4_5gb-xrefstream.pdf", &stream_ms, &stream_pages},
    };
    for (const Shape& s : shapes) {
        const std::string path = std::string(dir) + "/" + s.file;
        if (!std::filesystem::exists(path, ec)) {
            std::printf("large xref stream: skipped %s -- not in %s\n", s.file, dir);
            return;
        }
        const auto started = std::chrono::steady_clock::now();
        FPDF_DOCUMENT doc = FPDF_LoadDocument(path.c_str(), nullptr);
        *s.pages = doc == nullptr ? 0 : FPDF_GetPageCount(doc);
        *s.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
        check(doc != nullptr, std::string("large xref stream: ") + s.file + " opens");
        if (doc != nullptr) FPDF_CloseDocument(doc);
    }
    std::printf("large xref stream: classic table %.1f ms, cross-reference stream %.1f ms (PDFium patches %d)\n",
                table_ms, stream_ms, MEGAPDF_PDFIUM_PATCHES);
    check(table_pages > 100 && stream_pages == table_pages,
          "large xref stream: both shapes of the document have the same pages",
          std::to_string(table_pages) + " and " + std::to_string(stream_pages));
    check(stream_ms < 1000.0,
          "large xref stream: a document past 4 GiB opens from its cross-reference stream, "
          "not by rebuilding one (#270)",
          std::to_string(static_cast<int>(stream_ms)) + " ms against " +
              std::to_string(static_cast<int>(table_ms)) + " ms for the same document with a table");
}

// --------------------------------------------------------------------------
// Contract 9 (#142, #353): document structure. Golden block dumps follow text_runs.txt's
// discipline (regenerate only when the contract is meant to change): set
// MEGAPDF_WRITE_STRUCTURE_GOLDENS=1 to (re)write core/tests/expected/structure/*.blocks
// instead of comparing against them.
// --------------------------------------------------------------------------

namespace {

std::string hex_utf16_s(const unsigned short* s, size_t n) {
    if (n == 0) return "-";
    static const char kDigits[] = "0123456789abcdef";
    std::string out;
    out.reserve(n * 4);
    for (size_t i = 0; i < n; i++) {
        const unsigned short c = s[i];
        out += kDigits[(c >> 12) & 0xF];
        out += kDigits[(c >> 8) & 0xF];
        out += kDigits[(c >> 4) & 0xF];
        out += kDigits[c & 0xF];
    }
    return out;
}

std::string block_string_hex(const megapdf_structure* s, size_t i, megapdf_block_field which) {
    const size_t n = megapdf_block_string(s, i, which, nullptr, 0);
    std::vector<unsigned short> buf(n);
    if (n > 0) megapdf_block_string(s, i, which, buf.data(), n);
    return hex_utf16_s(buf.data(), n);
}

std::string span_string_hex(const megapdf_structure* s, size_t bi, size_t si) {
    const size_t n = megapdf_block_span_string(s, bi, si, nullptr, 0);
    std::vector<unsigned short> buf(n);
    if (n > 0) megapdf_block_span_string(s, bi, si, buf.data(), n);
    return hex_utf16_s(buf.data(), n);
}

std::string fmt_rect_2(const megapdf_rect& r) {
    char buf[128];
    std::snprintf(buf, sizeof buf, "%.2f %.2f %.2f %.2f", r.left, r.bottom, r.right, r.top);
    return buf;
}

// Every block (and its spans) of `s` in a stable text format, plus the two per-page facts
// (confidence, source) that are not otherwise pinned by any one block. Coordinates round to
// 0.01 pt for float formatting. Embedded fonts (tools/gen_structure_fixtures.py) do NOT make
// them bit-exact across OSes, despite the original design assumption here (#359 CI evidence:
// deltas up to 0.72 pt between Linux/Windows/macOS builds of the same PDFium patch series, on
// fixtures whose every font is embedded) — PDFium's measured glyph/character bounding boxes
// carry real, small, platform-dependent rasterizer noise. structure_dump_matches() below is
// where that gets a tolerance; everything else in this dump (block/span counts, kind, level,
// font_size, size_ratio, text, flags, confidence, source, object_index) still must match
// exactly, since a difference there is a real behavioral divergence, not sub-pixel noise.
std::string dump_structure(const megapdf_structure* s, int first_page, int page_count) {
    std::ostringstream out;
    out << "body_size " << megapdf_structure_body_size(s) << "\n";
    for (int p = first_page; p < first_page + page_count; p++) {
        out << "page " << p << " confidence " << megapdf_structure_page_confidence(s, p) << " source "
            << megapdf_structure_page_source(s, p) << "\n";
    }
    const size_t n = megapdf_block_count(s);
    out << "blocks " << n << "\n";
    for (size_t i = 0; i < n; i++) {
        megapdf_block b{};
        megapdf_block_get(s, i, &b);
        out << "block " << i << " kind=" << b.kind << " level=" << b.level << " page=" << b.page << " bounds="
            << fmt_rect_2(b.bounds) << " object_index=" << b.object_index << " continues=" << b.continues
            << " source=" << b.source << " confidence=" << b.confidence
            << " marker=" << block_string_hex(s, i, MEGAPDF_BLOCK_MARKER)
            << " alt=" << block_string_hex(s, i, MEGAPDF_BLOCK_ALT)
            << " text=" << block_string_hex(s, i, MEGAPDF_BLOCK_TEXT) << "\n";
        const size_t sn = megapdf_block_span_count(s, i);
        for (size_t si = 0; si < sn; si++) {
            megapdf_span sp{};
            megapdf_block_span_get(s, i, si, &sp);
            out << "  span " << si << " flags=" << sp.flags << " font_size=" << sp.font_size << " size_ratio="
                << sp.size_ratio << " bounds=" << fmt_rect_2(sp.bounds) << " object_index=" << sp.object_index
                << " text=" << span_string_hex(s, i, si) << "\n";
        }
    }
    return out.str();
}

// See dump_structure()'s comment: the only field that has shown real cross-platform drift
// (#359 CI evidence, up to 0.72 pt on fixtures with every font embedded) is a block's or
// span's `bounds=`. Comfortably above that observed maximum, with headroom for a different
// fixture or a different pair of platforms to drift a little further without this needing to
// be re-tuned; still tight enough to catch a genuinely different block boundary (those move
// by whole line/column widths, not fractions of a point).
constexpr double kStructureBoundsTolerancePt = 1.0;

// True when `a` and `b` are the same dump line, or differ only in the four numbers right
// after "bounds=" by no more than kStructureBoundsTolerancePt each — everything before
// "bounds=" (block/span index, kind, level, page, flags, font_size, size_ratio) and
// everything after the four numbers (object_index, continues, source, confidence, marker,
// alt, text) must still match exactly.
bool structure_line_matches(const std::string& a, const std::string& b) {
    if (a == b) return true;
    const size_t apos = a.find("bounds=");
    const size_t bpos = b.find("bounds=");
    if (apos == std::string::npos || bpos == std::string::npos) return false;
    if (a.compare(0, apos + 7, b, 0, bpos + 7) != 0) return false;
    std::istringstream as(a.substr(apos + 7)), bs(b.substr(bpos + 7));
    for (int i = 0; i < 4; i++) {
        double av = 0, bv = 0;
        if (!(as >> av) || !(bs >> bv)) return false;
        if (std::fabs(av - bv) > kStructureBoundsTolerancePt) return false;
    }
    std::string arest, brest;
    std::getline(as, arest);
    std::getline(bs, brest);
    return arest == brest;
}

// Line-by-line version of structure_line_matches(), used in place of plain string equality
// for the golden block dump (see its comment).
bool structure_dump_matches(const std::string& expected, const std::string& dump) {
    if (expected == dump) return true;
    std::vector<std::string> exp_lines, got_lines;
    { std::istringstream es(expected); for (std::string l; std::getline(es, l);) exp_lines.push_back(l); }
    { std::istringstream gs(dump); for (std::string l; std::getline(gs, l);) got_lines.push_back(l); }
    if (exp_lines.size() != got_lines.size()) return false;
    for (size_t i = 0; i < exp_lines.size(); i++) {
        if (!structure_line_matches(exp_lines[i], got_lines[i])) return false;
    }
    return true;
}

bool write_structure_goldens() {
    const char* v = std::getenv("MEGAPDF_WRITE_STRUCTURE_GOLDENS");
    return v != nullptr && *v != '\0' && std::string(v) != "0";
}

// Loads `path`, infers structure over [first_page, first_page + page_count) (page_count <= 0
// means the whole document) and either compares the dump against
// `expected_dir`/`name`.blocks or (MEGAPDF_WRITE_STRUCTURE_GOLDENS=1) writes it — unless
// `check_golden` is false, in which case the structure is still built (so a real-world
// fixture that cannot have a portable golden still gets exercised) but nothing is compared or
// written. Returns the structure's block count so callers that also want content assertions
// are not left re-doing the load; NULL through `out_doc`/`out_structure` on any failure
// (already checked here).
size_t test_structure_golden(const std::string& name, const std::string& path, int first_page, int page_count,
                             unsigned int flags, const std::string& expected_dir, bool check_golden = true) {
    auto bytes = read_file(path);
    megapdf_document* d = megapdf_open(bytes.data(), bytes.size(), nullptr);
    check(d != nullptr, "structure " + name + ": document opens", path);
    if (d == nullptr) return 0;
    const int total = megapdf_page_count(d);
    const int count = page_count > 0 ? page_count : total;
    megapdf_structure* s = megapdf_structure_load(d, first_page, count, flags, nullptr);
    check(s != nullptr, "structure " + name + ": loads");
    size_t blocks = 0;
    if (s != nullptr) {
        blocks = megapdf_block_count(s);
    }
    if (s != nullptr && check_golden) {
        const std::string dump = dump_structure(s, first_page, count);
        const std::string expected_path = expected_dir + "/" + name + ".blocks";
        if (write_structure_goldens()) {
            std::ofstream out(expected_path, std::ios::binary);
            out << dump;
            std::printf("wrote %s (%zu bytes, %zu blocks)\n", expected_path.c_str(), dump.size(), blocks);
        } else {
            std::ifstream in(expected_path, std::ios::binary);
            check(in.good(), "structure " + name + ": golden file exists", expected_path);
            if (in.good()) {
                const std::string expected((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                const bool matches = structure_dump_matches(expected, dump);
                check(matches,
                      "structure " + name + ": matches its golden block dump (bounds within " +
                          std::to_string(kStructureBoundsTolerancePt) + " pt)",
                      expected_path);
                // #353/#359: on a mismatch, show what actually differs — the pass/fail line alone
                // does not say whether this is a real structural difference or a formatting/precision
                // one, and that distinction is the whole point of the check.
                if (!matches) {
                    std::vector<std::string> exp_lines, got_lines;
                    std::istringstream es(expected), gs(dump);
                    for (std::string l; std::getline(es, l);) exp_lines.push_back(l);
                    for (std::string l; std::getline(gs, l);) got_lines.push_back(l);
                    const size_t total = std::max(exp_lines.size(), got_lines.size());
                    size_t shown = 0;
                    for (size_t li = 0; li < total && shown < 8; li++) {
                        const std::string e = li < exp_lines.size() ? exp_lines[li] : "<no such line>";
                        const std::string g = li < got_lines.size() ? got_lines[li] : "<no such line>";
                        if (structure_line_matches(e, g)) continue;
                        std::fprintf(stderr, "  structure %s line %zu:\n    golden: %s\n    actual: %s\n",
                                     name.c_str(), li, e.c_str(), g.c_str());
                        shown++;
                    }
                    std::fprintf(stderr, "  structure %s: %zu golden lines, %zu actual lines (%zu differing line(s) shown)\n",
                                 name.c_str(), exp_lines.size(), got_lines.size(), shown);
                }
            }
        }
    }
    if (s != nullptr) megapdf_structure_free(s);
    megapdf_close(d);
    return blocks;
}

}  // namespace

void test_structure_goldens(const std::string& fixtures, const std::string& schematic, const std::string& repo,
                            const std::string& expected_dir) {
    struct Case {
        const char* name; std::string path; int first_page, page_count; unsigned int flags;
        bool check_golden = true;
    };
    const Case cases[] = {
        // Existing shared fixtures the issue names (#353): a real prose page, the #136
        // hidden-copy fixtures, forms with and without a text field, /UserUnit, and the #98
        // schematic. ALL_FIELDS keeps forms.pdf/formtext.pdf's goldens independent of the
        // default omission rule for empty/unchecked fields, so that rule gets its own,
        // separate assertion in test_structure_fields() instead.
        {"demo", fixtures + "/demo.pdf", 0, 0, MEGAPDF_STRUCTURE_ALL_FIELDS},
        {"doubled", fixtures + "/doubled.pdf", 0, 0, 0},
        {"doubled-far", fixtures + "/doubled-far.pdf", 0, 0, 0},
        {"forms", fixtures + "/forms.pdf", 0, 0, MEGAPDF_STRUCTURE_ALL_FIELDS},
        {"formtext", fixtures + "/formtext.pdf", 0, 0, MEGAPDF_STRUCTURE_ALL_FIELDS},
        {"userunit", fixtures + "/userunit.pdf", 0, 0, MEGAPDF_STRUCTURE_ALL_FIELDS},
        // No golden here (#359): unlike every other fixture in this list, the #98 schematic is
        // a real-world PDF, not one of tools/gen_test_fixtures.py's/gen_structure_fixtures.py's
        // DejaVu-embedded ones, and most of its fonts are NOT embedded (`pdffonts` on it shows
        // Courier, Times New Roman, Segoe UI and Microsoft Sans Serif all `emb=no`). PDFium
        // substitutes a real (platform-installed) font for those, which genuinely differs by
        // OS — CI evidence: macOS produced a different block count (1720 vs Linux's golden
        // 1721) and different span text/ordering for it, not just shifted bounds. That is a
        // real, expected difference for this one fixture, not something a tolerance should
        // paper over; test_structure_findability() and test_text_in_one_pass() below already
        // exercise it in ways that tolerate font substitution (hit counts, PDFium-parity text).
        {"microbit-v2-schematic", schematic, 0, 0, 0, false},
        // New fixtures (design §7, tools/gen_structure_fixtures.py). furniture.pdf's golden
        // keeps the furniture blocks (KEEP_FURNITURE) so the dump documents what the default
        // drops; test_structure_furniture() below asserts the drop itself, separately.
        {"columns", repo + "/structure/columns.pdf", 0, 0, 0},
        {"furniture", repo + "/structure/furniture.pdf", 0, 0, MEGAPDF_STRUCTURE_KEEP_FURNITURE},
        {"lists", repo + "/structure/lists.pdf", 0, 0, 0},
        {"hanging-markers", repo + "/structure/hanging-markers.pdf", 0, 0, 0},   // #836
        // #837: test_structure_page_numbers() asserts what these are for.
        {"page-number-in-body", repo + "/structure/page-number-in-body.pdf", 0, 0, MEGAPDF_STRUCTURE_KEEP_FURNITURE},
        {"page-number-tagged", repo + "/structure/page-number-tagged.pdf", 0, 0, MEGAPDF_STRUCTURE_KEEP_FURNITURE},
        {"page-totals", repo + "/structure/page-totals.pdf", 0, 0, MEGAPDF_STRUCTURE_KEEP_FURNITURE},
        {"hyphen-accented", repo + "/structure/hyphen-accented.pdf", 0, 0, 0},   // #756
        // #843: with the border of ")" kept; the .txt and .md goldens are without it.
        {"jurat", repo + "/structure/jurat.pdf", 0, 0, MEGAPDF_STRUCTURE_KEEP_FURNITURE},
        {"heavy-weight-names", repo + "/structure/heavy-weight-names.pdf", 0, 0, 0},   // #878
        // #664: a bullet glyph that reads back as a letter, and the negative page that stops
        // the repetition rule becoming "the first word of any line is a bullet". See
        // gen_symbol_bullets()'s comment for the shape; test_structure_symbol_bullets()
        // below asserts the classification itself rather than leaving it to a golden diff.
        {"symbol-bullets", repo + "/structure/symbol-bullets.pdf", 0, 0, 0},
        // #669: the document-confirmed signature; test_structure_symbol_bullets_document() asserts it.
        {"symbol-bullets-document", repo + "/structure/symbol-bullets-document.pdf", 0, 0, 0},
        {"headings", repo + "/structure/headings.pdf", 0, 0, 0},
        // #375: two genuine bold-at-body headings bracketing a run of two false-positive
        // "form label" lines and one isolated numeric-like false positive -- see
        // gen_tabular_headings()'s own comment for the shape.
        {"tabular-headings", repo + "/structure/tabular-headings.pdf", 0, 0, 0},
        // #384: the confidence-penalty mitigation's own regression case -- see
        // gen_reading_order_jump()'s own comment for the shape (a bottom-of-page paragraph
        // followed, in reading order, by a rotated top-of-page snippet: a large same-column
        // backward jump with every other confidence deduction deliberately kept from firing).
        // test_structure_reading_order_jump() below asserts the confidence value itself, not
        // just the golden dump, so a regression here fails loudly rather than only on a golden
        // diff nobody reads closely.
        {"reading-order-jump", repo + "/structure/reading-order-jump.pdf", 0, 0, 0},
        {"xobject-text", repo + "/structure/xobject-text.pdf", 0, 0, 0},
        {"scan", repo + "/structure/scan.pdf", 0, 0, 0},
        // #671: a page with nothing on it at all, next to scan.pdf's all-image page.
        {"empty-page", repo + "/structure/empty-page.pdf", 0, 0, 0},
        {"mixed", repo + "/structure/mixed.pdf", 0, 0, 0},
        // #358: the tagged path's two fixtures (gen_tagged()/gen_tagged_wrong()'s comments have
        // the shapes), each dumped both ways -- the default load (tree trusted on tagged.pdf,
        // rejected on tagged-wrong.pdf) and HEURISTIC_ONLY (what --heuristic gives) -- so the
        // golden documents both the tree's answer and exactly what the flag changes; and #382's
        // tiny-font-size.pdf (gen_tiny_font_size()'s comment), whose golden pins body_size at
        // the caption's 12 pt rather than 0. KEEP_FURNITURE on the tagged ones so the /Artifact
        // running header shows up in the dump as FURNITURE, the tagged path's furniture.
        {"tagged", repo + "/structure/tagged.pdf", 0, 0, MEGAPDF_STRUCTURE_KEEP_FURNITURE},
        {"tagged-heuristic", repo + "/structure/tagged.pdf", 0, 0,
         MEGAPDF_STRUCTURE_KEEP_FURNITURE | MEGAPDF_STRUCTURE_HEURISTIC_ONLY},
        {"tagged-wrong", repo + "/structure/tagged-wrong.pdf", 0, 0, MEGAPDF_STRUCTURE_KEEP_FURNITURE},
        {"tiny-font-size", repo + "/structure/tiny-font-size.pdf", 0, 0, 0},
        {"styled-run-edges", repo + "/structure/styled-run-edges.pdf", 0, 0, 0},   // #842
        // #496/#524: the same ink three ways -- the size in Tf, the size in Tm (10x
        // understated), the size in Tm the other way (10x overstated). The golden pins all
        // three pages to the same structure; test_structure_tm_scaled_size() below asserts
        // they are equal to each other, which is the property rather than the numbers.
        {"tm-scaled-size", repo + "/structure/tm-scaled-size.pdf", 0, 0, 0},
        // #444: two vertical-writing-mode (Identity-V) composite-font words, "Hello" and
        // "World" (tools/gen_vertical_cid_fixture.py's own comment has the full diagnosis).
        // Before the #444 fix, BuildWords always treated a character's LOCAL +x as its advance
        // axis; a WMode-1 composite font's upright-but-vertically-advancing glyphs failed that
        // axis's baseline test on every consecutive pair, so this fixture's golden would show
        // ten one-glyph words/paragraphs instead of the two five-letter ones below.
        {"vertical-cid", repo + "/structure/vertical-cid.pdf", 0, 0, 0},
        // #873: the same page at 1 Tf in a 24x text matrix instead of 24 Tf, the other way
        // producers write it (tools/gen_vertical_cid_scaled_fixture.py derives it from
        // vertical-cid.pdf, so only the content stream differs). The first version of PDFium
        // patch 0034 built a vertical character's advance box from the Tf size alone, so here
        // every box was 1 unit square and "Hello" came apart into five one-letter words. Its
        // golden must say exactly what vertical-cid's does; the loop below checks that too.
        {"vertical-cid-scaled", repo + "/structure/vertical-cid-scaled.pdf", 0, 0, 0},
        // #482: the same writing direction at the level ABOVE words -- seven columns of an
        // ordinary simple font, read right to left (tools/gen_vertical_tbrl_fixture.py's own
        // comment has the shape and why it is not vertical-cid.pdf again). #451 made BuildWords
        // keep such a column whole; BuildLines and the XY-cut above it still sorted the columns
        // by LEFT EDGE, so the page read left to right and this fixture's sentence came out
        // backwards -- `TOPDOWN TOLEFT RIGHT READ ARE COLUMNS VERTICAL`. The golden below is the
        // fix: the same words, in the order the page is actually read in. Not one character was
        // ever lost, which is exactly why the corpus TOKEN-fidelity measure could not see this
        // and #482 was filed against a number that turned out to be measuring something else.
        {"vertical-tbrl", repo + "/structure/vertical-tbrl.pdf", 0, 0, 0},
        // #453/#444: the same BuildWords defect at its COMMON trigger -- an ordinary Type1
        // font on a rotated page, not a WMode-1 composite font. #363's matrix inversion leaves a
        // rotated page's characters advancing along their local +y, the very condition the #444
        // fix taught BuildWords to recognise, so "vertical-cid" above and this share a code path
        // while only this one resembles a document anybody actually has. Before that fix the
        // 90-degree page here reads `A lp h a B ra v o C h a rlieD e lta` and measure 1 comes out
        // 44 tokens against PDFium's 16 (F1 0.267); after it, 16/16 exactly. #453 -- two qpdf
        // page-rotation fixtures over-counting 1.9-2.7x -- was this, reported from a build made
        // before the fix landed.
        //
        // The golden also PINS TWO KNOWN-WRONG BEHAVIOURS, both older than the #444 fix and both
        // filed as #472: /Rotate 180 and 270 emit the page's words in reverse order, and
        // /Rotate 90 and 270 lose the inter-word gaps. poppler reads all four pages correctly.
        // Do not "correct" the golden by hand -- when the engine is fixed this golden SHOULD
        // change, and that diff is the proof it worked.
        {"rotated-pages", repo + "/structure/rotated-pages.pdf", 0, 0, 0},
    };
    for (const Case& c : cases) {
        test_structure_golden(c.name, c.path, c.first_page, c.page_count, c.flags, expected_dir, c.check_golden);
    }
    // #873: a size set by the text matrix lays out exactly as the same size set by Tf.
    const auto plain = read_file(expected_dir + "/vertical-cid.blocks");
    const auto scaled = read_file(expected_dir + "/vertical-cid-scaled.blocks");
    check(!plain.empty() && plain == scaled,
          "structure vertical-cid-scaled: the golden is byte-for-byte vertical-cid's (1 Tf in a 24x matrix = 24 Tf)");
}

// --------------------------------------------------------------------------
// #358: the tagged path, asserted directly (not only through the golden dumps, whose diffs
// nobody reads closely): which page took which source, the trust rule's verdict on the
// deliberately wrong tree, and each block kind the tree supplies.
// --------------------------------------------------------------------------

namespace {

std::string block_text_ascii(const megapdf_structure* s, size_t i, megapdf_block_field which) {
    const size_t n = megapdf_block_string(s, i, which, nullptr, 0);
    std::vector<unsigned short> buf(n);
    if (n > 0) megapdf_block_string(s, i, which, buf.data(), n);
    std::string out;
    for (unsigned short u : buf) out.push_back(u < 0x80 ? static_cast<char>(u) : '?');
    return out;
}

std::string span_text_ascii(const megapdf_structure* s, size_t bi, size_t si) {
    const size_t n = megapdf_block_span_string(s, bi, si, nullptr, 0);
    std::vector<unsigned short> buf(n);
    if (n > 0) megapdf_block_span_string(s, bi, si, buf.data(), n);
    std::string out;
    for (unsigned short u : buf) out.push_back(u < 0x80 ? static_cast<char>(u) : '?');
    return out;
}

// The first block on `page` of `kind` whose text starts with `prefix`, or -1.
long find_block(const megapdf_structure* s, int page, int kind, const std::string& prefix) {
    const size_t n = megapdf_block_count(s);
    for (size_t i = 0; i < n; i++) {
        megapdf_block b{};
        if (megapdf_block_get(s, i, &b) != MEGAPDF_OK || b.page != page || b.kind != kind) continue;
        if (block_text_ascii(s, i, MEGAPDF_BLOCK_TEXT).compare(0, prefix.size(), prefix) == 0) return static_cast<long>(i);
    }
    return -1;
}

}  // namespace

// #496/#524: what a page extracts must not depend on how its producer split the glyph size
// between the `Tf` operand and the text matrix. tm-scaled-size.pdf draws the same three
// lines and the same two-column pair on three pages at scales 1, 10 and 0.1 (see
// gen_tm_scaled_size()'s comment) -- identical advances, identical boxes, identical
// characters -- so anything that differs between the pages is the size bookkeeping and
// nothing else.
//
// Before the fix, FPDFText_GetFontSize's raw operand was taken as the drawn size, and the
// three pages came out as 7, 43 and 5 blocks: the understated page had BuildLines' threshold
// 10x too small and split every word into its own block, and the overstated page had it 10x
// too large and merged the two columns into one line. After it, all three are 3 blocks.
//
// The middle page is what #496's 190-page UN document does on every one of its 400,000+
// characters. Note that page 0's own matrix is the identity and it STILL moved: body_size is
// computed once over the whole load (ComputeBodySize takes every page), so one mis-sized page
// perturbs the block structure of every other page in the same document.
// Contract 9 (#514, docs/reading-mode-plan.md section 3 item 3): megapdf_block_span_font gives a
// span's family name as the document writes it.
//
// headings.pdf, because it draws both of the structure fixtures' embedded faces --
// MegaPDFStructureFixture-Regular and MegaPDFStructureFixture-Bold (tools/gen_structure_fixtures
// .py embeds DejaVu Sans under those /BaseFont names) -- so the test can prove the name is the
// span's OWN font and not one constant handed to everybody. A single-font fixture could not tell
// those two apart, and that is the failure mode worth catching: a plumbing bug that reads the
// first font on the page, or the last, looks perfect until two fonts are present.
void test_structure_span_font(const std::string& repo) {
    Doc d(repo + "/structure/headings.pdf");
    if (!d.doc) { check(false, "structure span font: headings.pdf opens"); return; }
    megapdf_structure* s = megapdf_structure_load(d.doc, 0, megapdf_page_count(d.doc), 0, nullptr);
    check(s != nullptr, "structure span font: loads");
    if (s == nullptr) return;

    auto font_of = [&](size_t bi, size_t si) {
        const size_t n = megapdf_block_span_font(s, bi, si, nullptr, 0);
        std::vector<unsigned short> buf(n);
        if (n > 0) megapdf_block_span_font(s, bi, si, buf.data(), n);
        std::string out;
        for (unsigned short u : buf) out.push_back(u < 0x80 ? static_cast<char>(u) : '?');
        return out;
    };

    // Every span of every text block, with the weight flag it carries.
    std::vector<std::string> bold_names, plain_names;
    size_t named = 0, spans_seen = 0;
    for (size_t i = 0; i < megapdf_block_count(s); i++) {
        megapdf_block b{};
        if (megapdf_block_get(s, i, &b) != MEGAPDF_OK) continue;
        if (b.kind != MEGAPDF_BLOCK_HEADING && b.kind != MEGAPDF_BLOCK_PARAGRAPH &&
            b.kind != MEGAPDF_BLOCK_LIST_ITEM) {
            continue;
        }
        for (size_t si = 0; si < megapdf_block_span_count(s, i); si++) {
            megapdf_span sp{};
            if (megapdf_block_span_get(s, i, si, &sp) != MEGAPDF_OK) continue;
            spans_seen++;
            const std::string name = font_of(i, si);
            if (!name.empty()) named++;
            ((sp.flags & MEGAPDF_SPAN_BOLD) ? bold_names : plain_names).push_back(name);
        }
    }
    check(spans_seen > 0, "structure span font: the fixture has spans to ask about",
          std::to_string(spans_seen));
    check(named == spans_seen,
          "structure span font: every span of a text block names a font (an embedded /BaseFont is "
          "always nameable, so a blank here is plumbing, not the document)",
          std::to_string(named) + " of " + std::to_string(spans_seen));
    check(!plain_names.empty() && plain_names[0] == "MegaPDFStructureFixture-Regular",
          "structure span font: a regular span is the document's own /BaseFont name, subset tag and "
          "all",
          plain_names.empty() ? "(no regular spans)" : plain_names[0]);
    check(!bold_names.empty() && bold_names[0] == "MegaPDFStructureFixture-Bold",
          "structure span font: a bold span names the BOLD face, so the answer follows the span and "
          "is not one page-wide constant",
          bold_names.empty() ? "(no bold spans)" : bold_names[0]);

    // Count-then-fill, the convention every string accessor in this header follows.
    size_t block_with_span = 0;
    bool found = false;
    for (size_t i = 0; i < megapdf_block_count(s) && !found; i++) {
        if (megapdf_block_span_count(s, i) > 0 && !font_of(i, 0).empty()) { block_with_span = i; found = true; }
    }
    check(found, "structure span font: a block with a named span was found to test the convention on");
    if (found) {
        const size_t n = megapdf_block_span_font(s, block_with_span, 0, nullptr, 0);
        check(n > 0, "structure span font: a null buffer counts rather than fills", std::to_string(n));
        std::vector<unsigned short> part(n, 0xFFFF);
        const size_t again = megapdf_block_span_font(s, block_with_span, 0, part.data(), 3);
        check(again == n, "structure span font: a short buffer still returns the full length",
              std::to_string(again) + " vs " + std::to_string(n));
        check(part[3] == 0xFFFF, "structure span font: a short buffer is not written past its capacity");
    }

    // Bad handles and indices answer 0, like every other accessor here.
    check(megapdf_block_span_font(nullptr, 0, 0, nullptr, 0) == 0, "structure span font: a null handle is 0");
    check(megapdf_block_span_font(s, megapdf_block_count(s), 0, nullptr, 0) == 0,
          "structure span font: a block index past the end is 0");
    check(megapdf_block_span_font(s, block_with_span, 1u << 20, nullptr, 0) == 0,
          "structure span font: a span index past the end is 0");

    // The #514 span-split refinement: the family is part of "same style", so the spans of a block
    // still concatenate to exactly its text (SDD §6.2 contract 6). Splitting more finely must not
    // drop or duplicate a character.
    for (size_t i = 0; i < megapdf_block_count(s); i++) {
        megapdf_block b{};
        if (megapdf_block_get(s, i, &b) != MEGAPDF_OK) continue;
        if (megapdf_block_span_count(s, i) == 0) continue;
        std::string joined;
        for (size_t si = 0; si < megapdf_block_span_count(s, i); si++) joined += span_text_ascii(s, i, si);
        check(joined == block_text_ascii(s, i, MEGAPDF_BLOCK_TEXT),
              "structure span font: block " + std::to_string(i) +
                  "'s spans still concatenate to its text after the family split");
    }
    megapdf_structure_free(s);
}

void test_structure_tm_scaled_size(const std::string& repo) {
    Doc d(repo + "/structure/tm-scaled-size.pdf");
    if (!d.doc) { check(false, "structure tm-scaled-size: opens"); return; }
    megapdf_structure* s = megapdf_structure_load(d.doc, 0, 3, 0, nullptr);
    check(s != nullptr, "structure tm-scaled-size: loads");
    if (s == nullptr) return;

    // Every page's blocks, in order, as "kind|text" -- the whole structure of the page
    // reduced to something comparable between pages.
    std::vector<std::vector<std::string>> per_page(3);
    for (size_t i = 0; i < megapdf_block_count(s); i++) {
        megapdf_block b{};
        if (megapdf_block_get(s, i, &b) != MEGAPDF_OK) continue;
        if (b.page < 0 || b.page > 2) continue;
        per_page[static_cast<size_t>(b.page)].push_back(
            std::to_string(static_cast<int>(b.kind)) + "|" + block_text_ascii(s, i, MEGAPDF_BLOCK_TEXT));
    }

    const char* kNames[3] = {"size in Tf (scale 1)", "size in Tm (scale 10)", "size in Tm (scale 0.1)"};
    for (int p = 1; p < 3; p++) {
        const bool same = per_page[static_cast<size_t>(p)] == per_page[0];
        check(same, std::string("structure tm-scaled-size: ") + kNames[p] + " reads the same as " +
                        kNames[0] + " (" + std::to_string(per_page[static_cast<size_t>(p)].size()) +
                        " blocks vs " + std::to_string(per_page[0].size()) + ")");
    }
    // The shape itself, so a change that made all three pages equally wrong would still fail:
    // three lines of prose as one paragraph, plus the two columns either side of the gutter.
    check(per_page[0].size() == 3,
          "structure tm-scaled-size: the size-in-Tf page is 3 blocks (got " +
              std::to_string(per_page[0].size()) + ")");
    megapdf_structure_free(s);
}

// #472: a page's text reads the same whatever its /Rotate. rotated-pages.pdf draws the same
// four words on four pages that differ only in /Rotate, so anything that moves between them is
// the rotation handling and nothing else. Before the fix, 180 and 270 came out in reverse word
// order ("Delta Charlie Bravo Alpha") and 90 and 270 lost the gaps ("AlphaBravoCharlieDelta").
void test_structure_rotated_pages(const std::string& repo) {
    const std::string kExpected = "Alpha Bravo Charlie Delta";
    const int kRotations[4] = {0, 90, 180, 270};

    {
        Doc d(repo + "/structure/rotated-pages.pdf");
        if (!d.doc) { check(false, "structure rotated-pages: opens"); return; }
        megapdf_structure* s = megapdf_structure_load(d.doc, 0, 4, 0, nullptr);
        check(s != nullptr, "structure rotated-pages: loads");
        if (s == nullptr) return;
        for (int page = 0; page < 4; page++) {
            const long bi = find_block(s, page, MEGAPDF_BLOCK_PARAGRAPH, "");
            if (bi < 0) {
                check(false, "structure rotated-pages: /Rotate " + std::to_string(kRotations[page]) +
                                 " has one paragraph");
                continue;
            }
            const std::string got = block_text_ascii(s, static_cast<size_t>(bi), MEGAPDF_BLOCK_TEXT);
            check(got == kExpected,
                  "structure rotated-pages: /Rotate " + std::to_string(kRotations[page]) +
                      " reads \"" + kExpected + "\" (got \"" + got + "\")");
        }
        // One paragraph per page and no more: a lost word gap used to show up here as four.
        check(megapdf_block_count(s) == 4,
              "structure rotated-pages: four pages, one paragraph each (got " +
                  std::to_string(megapdf_block_count(s)) + ")");
        megapdf_structure_free(s);
    }

    // A quarter turn four times is the identity: the text must read the same at every step, and
    // the page must come back to the bounds it started with rather than drifting a turn at a
    // time. Driven through the shipped rotate contract (#174), on page 0 so it starts at
    // /Rotate 0 and visits all four.
    {
        Doc d(repo + "/structure/rotated-pages.pdf");
        if (!d.doc) { check(false, "structure rotated-pages round trip: opens"); return; }
        megapdf_rect first{};
        bool have_first = false;
        for (int turn = 0; turn <= 4; turn++) {
            if (turn > 0) {
                check(megapdf_page_rotate(d.doc, 0, 1) == MEGAPDF_OK,
                      "structure rotated-pages round trip: turn " + std::to_string(turn) + " rotates");
            }
            megapdf_structure* s = megapdf_structure_load(d.doc, 0, 1, 0, nullptr);
            check(s != nullptr, "structure rotated-pages round trip: loads after turn " + std::to_string(turn));
            if (s == nullptr) return;
            const long bi = find_block(s, 0, MEGAPDF_BLOCK_PARAGRAPH, "");
            const std::string got = bi < 0 ? std::string("<no paragraph>")
                                           : block_text_ascii(s, static_cast<size_t>(bi), MEGAPDF_BLOCK_TEXT);
            check(got == kExpected,
                  "structure rotated-pages round trip: after " + std::to_string(turn) +
                      " quarter turn(s) the text still reads \"" + kExpected + "\" (got \"" + got + "\")");
            if (bi >= 0) {
                megapdf_block b{};
                if (megapdf_block_get(s, static_cast<size_t>(bi), &b) == MEGAPDF_OK) {
                    if (!have_first) { first = b.bounds; have_first = true; }
                    else if (turn == 4) {
                        check(rect_close(first, b.bounds, 0.01),
                              "structure rotated-pages round trip: four turns come back to the "
                              "bounds it started with");
                    }
                }
            }
            megapdf_structure_free(s);
        }
    }
}

// --------------------------------------------------------------------------
// #584: PDFium masks a line-end hyphen's own FPDFText_GetUnicode to 2 (Char::is_hyphen's
// comment, megapdf_structure.cpp). BuildPieces used to rewrite that masked value to a real
// U+002D in exactly one place -- its join branch's "kept" case -- so a flagged hyphen whose
// line is the LAST line of its own block (the join branch is only ever entered for a line
// that has a NEXT line in the same block) went into MEGAPDF_BLOCK_TEXT as a literal U+0002
// control character instead. ReadChars now normalises the code point once, at the source,
// for every is_hyphen character, so there is no remaining path that can miss it.
// --------------------------------------------------------------------------

namespace {

// A hyphenated line immediately followed by a differently-styled (bold, larger) heading
// line. FPDFText_IsHyphen's own judgement is purely geometric -- confirmed with a standalone
// probe against this exact shape while diagnosing #584 -- so it still flags the trailing
// "-", but the style change starts a new block here, same as headings.pdf's body/heading
// pairs do. That makes the hyphenated line the last line of ITS block, so BuildPieces'
// `li + 1 < line_indices.size()` guard is false for it and the join branch -- the one place
// the original fix lived -- never runs. Three lines/blocks (paragraph, heading, a second
// paragraph) rather than two, so the fixture does not depend on end-of-page being special.
std::vector<unsigned char> hyphen_block_boundary_pdf() {
    std::string pdf = "%PDF-1.4\n";
    std::vector<size_t> offsets;
    auto add = [&](const std::string& body) {
        offsets.push_back(pdf.size());
        pdf += std::to_string(offsets.size()) + " 0 obj\n" + body + "\nendobj\n";
    };
    add("<< /Type /Catalog /Pages 2 0 R >>");
    add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] "
        "/Resources << /Font << /F1 4 0 R /F2 5 0 R >> >> /Contents 6 0 R >>");
    add("<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>");
    add("<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica-Bold /Encoding /WinAnsiEncoding >>");
    const std::string content =
        "BT /F1 12 Tf 72 700 Td (This line ends with a trailing hy-) Tj ET "
        "BT /F2 20 Tf 72 680 Td (Unrelated Heading) Tj ET "
        "BT /F1 12 Tf 72 650 Td (Body text under the new heading.) Tj ET";
    add("<< /Length " + std::to_string(content.size()) + " >>\nstream\n" + content + "\nendstream");
    const size_t xref = pdf.size();
    pdf += "xref\n0 " + std::to_string(offsets.size() + 1) + "\n0000000000 65535 f \n";
    for (size_t off : offsets) {
        char line[32];
        std::snprintf(line, sizeof line, "%010zu 00000 n \n", off);
        pdf += line;
    }
    pdf += "trailer\n<< /Size " + std::to_string(offsets.size() + 1) + " /Root 1 0 R >>\nstartxref\n" +
           std::to_string(xref) + "\n%%EOF\n";
    return std::vector<unsigned char>(pdf.begin(), pdf.end());
}

// True for a control character design never puts in block text on purpose. AppendSeparator
// only ever emits ' ' (0x20); \n, \t, \r and \f can still arrive as a document's own (mis)coded
// text (tools/structure-check/structure_check.cpp's own comment on a real U+000C from a bad
// ToUnicode map), so they are not failures here -- this is the same "control characters other
// than \n \t \r \f" contract #584's own corpus measurement used.
bool is_disallowed_control(unsigned short u) {
    return u < 0x20 && u != '\n' && u != '\t' && u != '\r' && u != '\f';
}

// Every block's MEGAPDF_BLOCK_TEXT/ALT/MARKER and every span's text in `s`, scanned for a
// stray control character; prints where when it finds one (the pass/fail line alone does not
// say which block). Returns the count.
size_t count_stray_controls(const megapdf_structure* s, const std::string& label) {
    size_t total = 0;
    const size_t n = megapdf_block_count(s);
    const megapdf_block_field fields[] = {MEGAPDF_BLOCK_TEXT, MEGAPDF_BLOCK_ALT, MEGAPDF_BLOCK_MARKER};
    for (size_t i = 0; i < n; i++) {
        for (megapdf_block_field f : fields) {
            const size_t len = megapdf_block_string(s, i, f, nullptr, 0);
            std::vector<unsigned short> buf(len);
            if (len > 0) megapdf_block_string(s, i, f, buf.data(), len);
            for (unsigned short u : buf) {
                if (!is_disallowed_control(u)) continue;
                total++;
                std::fprintf(stderr, "  structure %s: block %zu field %d carries U+%04X\n", label.c_str(), i,
                             static_cast<int>(f), u);
            }
        }
        const size_t sn = megapdf_block_span_count(s, i);
        for (size_t si = 0; si < sn; si++) {
            const size_t len = megapdf_block_span_string(s, i, si, nullptr, 0);
            std::vector<unsigned short> buf(len);
            if (len > 0) megapdf_block_span_string(s, i, si, buf.data(), len);
            for (unsigned short u : buf) {
                if (!is_disallowed_control(u)) continue;
                total++;
                std::fprintf(stderr, "  structure %s: block %zu span %zu carries U+%04X\n", label.c_str(), i, si, u);
            }
        }
    }
    return total;
}

}  // namespace

void test_structure_no_stray_control_characters(const std::string& fixtures, const std::string& schematic,
                                                const std::string& repo) {
    // #584's own regression case (see hyphen_block_boundary_pdf()'s comment): a hyphen PDFium
    // flags whose join branch is never reached because its line is the last one in its block.
    {
        auto bytes = hyphen_block_boundary_pdf();
        megapdf_document* d = megapdf_open(bytes.data(), bytes.size(), nullptr);
        check(d != nullptr, "structure hyphen-block-boundary: opens");
        if (d != nullptr) {
            megapdf_structure* s = megapdf_structure_load(d, 0, 1, MEGAPDF_STRUCTURE_DEFAULT, nullptr);
            check(s != nullptr, "structure hyphen-block-boundary: loads");
            if (s != nullptr) {
                check(megapdf_block_count(s) == 3,
                      "structure hyphen-block-boundary: three blocks (hyphenated paragraph, heading, body)",
                      std::to_string(megapdf_block_count(s)));
                const std::string first = block_text_ascii(s, 0, MEGAPDF_BLOCK_TEXT);
                check(first == "This line ends with a trailing hy-",
                      "structure hyphen-block-boundary: a block-final flagged hyphen reads as a real "
                      "U+002D, not a literal control character (#584)",
                      first);
                check(count_stray_controls(s, "hyphen-block-boundary") == 0,
                      "structure hyphen-block-boundary: no stray control characters");
                megapdf_structure_free(s);
            }
            megapdf_close(d);
        }
    }

    // The broader sweep (#584): every committed structure fixture, scanned the same way, so a
    // masked-character path on a different shape regresses here instead of only in real
    // extracted text. None of these happened to hit the bug (the gap needed a block boundary
    // right after a flagged hyphen, which nothing here has), but this is the net that would
    // have caught it, and catches whatever comes next.
    struct Case {
        const char* name;
        std::string path;
        unsigned int flags;
    };
    const Case cases[] = {
        {"demo", fixtures + "/demo.pdf", MEGAPDF_STRUCTURE_ALL_FIELDS},
        {"doubled", fixtures + "/doubled.pdf", 0},
        {"doubled-far", fixtures + "/doubled-far.pdf", 0},
        {"forms", fixtures + "/forms.pdf", MEGAPDF_STRUCTURE_ALL_FIELDS},
        {"formtext", fixtures + "/formtext.pdf", MEGAPDF_STRUCTURE_ALL_FIELDS},
        {"userunit", fixtures + "/userunit.pdf", MEGAPDF_STRUCTURE_ALL_FIELDS},
        {"microbit-v2-schematic", schematic, 0},
        {"columns", repo + "/structure/columns.pdf", 0},
        {"furniture", repo + "/structure/furniture.pdf", MEGAPDF_STRUCTURE_KEEP_FURNITURE},
        {"lists", repo + "/structure/lists.pdf", 0},
        {"hanging-markers", repo + "/structure/hanging-markers.pdf", 0},
        {"page-number-in-body", repo + "/structure/page-number-in-body.pdf", 0},
        {"page-number-tagged", repo + "/structure/page-number-tagged.pdf", 0},
        {"page-totals", repo + "/structure/page-totals.pdf", 0},
        {"hyphen-accented", repo + "/structure/hyphen-accented.pdf", 0},
        {"jurat", repo + "/structure/jurat.pdf", 0},
        {"heavy-weight-names", repo + "/structure/heavy-weight-names.pdf", 0},
        {"symbol-bullets", repo + "/structure/symbol-bullets.pdf", 0},
        {"symbol-bullets-document", repo + "/structure/symbol-bullets-document.pdf", 0},
        {"headings", repo + "/structure/headings.pdf", 0},
        {"tabular-headings", repo + "/structure/tabular-headings.pdf", 0},
        {"reading-order-jump", repo + "/structure/reading-order-jump.pdf", 0},
        {"xobject-text", repo + "/structure/xobject-text.pdf", 0},
        {"scan", repo + "/structure/scan.pdf", 0},
        {"empty-page", repo + "/structure/empty-page.pdf", 0},   // #671
        {"mixed", repo + "/structure/mixed.pdf", 0},
        {"tagged", repo + "/structure/tagged.pdf", MEGAPDF_STRUCTURE_KEEP_FURNITURE},
        {"tagged-wrong", repo + "/structure/tagged-wrong.pdf", MEGAPDF_STRUCTURE_KEEP_FURNITURE},
        {"tiny-font-size", repo + "/structure/tiny-font-size.pdf", 0},
        {"tm-scaled-size", repo + "/structure/tm-scaled-size.pdf", 0},
        {"vertical-cid", repo + "/structure/vertical-cid.pdf", 0},
        {"vertical-cid-scaled", repo + "/structure/vertical-cid-scaled.pdf", 0},
        {"vertical-tbrl", repo + "/structure/vertical-tbrl.pdf", 0},
        {"rotated-pages", repo + "/structure/rotated-pages.pdf", 0},
    };
    size_t total = 0;
    for (const Case& c : cases) {
        auto bytes = read_file(c.path);
        megapdf_document* d = megapdf_open(bytes.data(), bytes.size(), nullptr);
        if (d == nullptr) continue;
        const int count = megapdf_page_count(d);
        megapdf_structure* s = megapdf_structure_load(d, 0, count, c.flags, nullptr);
        if (s != nullptr) {
            total += count_stray_controls(s, c.name);
            megapdf_structure_free(s);
        }
        megapdf_close(d);
    }
    check(total == 0,
          "structure: no committed fixture's block/span text carries a stray control character (#584)",
          std::to_string(total));
}

// --------------------------------------------------------------------------
// #496: a wrap hyphen at the end of a block's FIRST line is never joined, because BuildPieces
// joins a line only to the next line of the SAME block, and the reference side of measure 1
// (structure_check's JoinLineWrapHyphens) joins across blocks. On one UN document the Spanish
// edition wraps with hyphens 367 times and every one of them sat on exactly that boundary: a
// numbered paragraph whose continuation lines return to the left margin, so GatherOneBlock cut
// the item after its first line. Three layouts, each with the number or the first line drawn
// to the right of where the continuation starts.
// --------------------------------------------------------------------------

namespace {

// A one-page, US Letter, Helvetica document whose page content is `content`.
std::vector<unsigned char> plain_text_pdf(const std::string& content) {
    std::string pdf = "%PDF-1.4\n";
    std::vector<size_t> offsets;
    auto add = [&](const std::string& body) {
        offsets.push_back(pdf.size());
        pdf += std::to_string(offsets.size()) + " 0 obj\n" + body + "\nendobj\n";
    };
    add("<< /Type /Catalog /Pages 2 0 R >>");
    add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] "
        "/Resources << /Font << /F1 4 0 R >> >> /Contents 5 0 R >>");
    add("<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>");
    add("<< /Length " + std::to_string(content.size()) + " >>\nstream\n" + content + "\nendstream");
    const size_t xref = pdf.size();
    pdf += "xref\n0 " + std::to_string(offsets.size() + 1) + "\n0000000000 65535 f \n";
    for (size_t off : offsets) {
        char line[32];
        std::snprintf(line, sizeof line, "%010zu 00000 n \n", off);
        pdf += line;
    }
    pdf += "trailer\n<< /Size " + std::to_string(offsets.size() + 1) + " /Root 1 0 R >>\nstartxref\n" +
           std::to_string(xref) + "\n%%EOF\n";
    return std::vector<unsigned char>(pdf.begin(), pdf.end());
}

// A text-showing operator at (x, y), 10 pt Helvetica.
std::string text_at(int x, int y, const char* text) {
    return "BT /F1 10 Tf " + std::to_string(x) + " " + std::to_string(y) + " Td (" + text + ") Tj ET ";
}

// "12." at the margin, its text 28 pt in, the wrapped word's second half back at the margin, and
// a second numbered item below. The continuation sits under the NUMBER, not under the text.
std::vector<unsigned char> numbered_paragraph_hyphen_pdf() {
    return plain_text_pdf(text_at(72, 700, "12.") + text_at(100, 700, "La Cumbre reconoce la importan-") +
                          text_at(72, 688, "cia de los compromisos asumidos en materia de desarrollo.") +
                          text_at(72, 664, "13.") + text_at(100, 664, "El siguiente punto trata de otro asunto."));
}

// The first line indented 36 pt, the rest at the margin: one paragraph, as a typeset page reads.
std::vector<unsigned char> indented_paragraph_hyphen_pdf() {
    return plain_text_pdf(text_at(108, 700, "Los Estados deben adoptar medidas urgen-") +
                          text_at(72, 688, "tes para aplicar el plan.") +
                          text_at(72, 676, "Segunda frase del mismo parrafo."));
}

// A numbered paragraph whose number is itself indented (the "a)", "b)" sub-items of a resolution)
// with the continuation back at the margin, 24 pt to the LEFT of the number.
std::vector<unsigned char> indented_numbered_hyphen_pdf() {
    return plain_text_pdf(text_at(96, 700, "12.") + text_at(124, 700, "La Cumbre reconoce la importan-") +
                          text_at(72, 688, "cia de los compromisos asumidos en materia de desarrollo.") +
                          text_at(96, 664, "13.") + text_at(124, 664, "El siguiente punto trata de otro asunto."));
}

bool block_text_has(const megapdf_structure* s, size_t i, const std::string& needle) {
    return block_text_ascii(s, i, MEGAPDF_BLOCK_TEXT).find(needle) != std::string::npos;
}

}  // namespace

// #756: IsLowerLetter against Unicode's own table: every lower-case letter (Ll) up to U+017F except
// the micro sign, U+00B5, which is a unit and never starts the rest of a word.
void test_lower_letters() {
    const unsigned int ranges[][2] = {
        {0x61,0x7A}, {0xDF,0xF6}, {0xF8,0xFF}, {0x101,0x101}, {0x103,0x103}, {0x105,0x105}, {0x107,0x107},
        {0x109,0x109}, {0x10B,0x10B}, {0x10D,0x10D}, {0x10F,0x10F}, {0x111,0x111}, {0x113,0x113},
        {0x115,0x115}, {0x117,0x117}, {0x119,0x119}, {0x11B,0x11B}, {0x11D,0x11D}, {0x11F,0x11F},
        {0x121,0x121}, {0x123,0x123}, {0x125,0x125}, {0x127,0x127}, {0x129,0x129}, {0x12B,0x12B},
        {0x12D,0x12D}, {0x12F,0x12F}, {0x131,0x131}, {0x133,0x133}, {0x135,0x135}, {0x137,0x138},
        {0x13A,0x13A}, {0x13C,0x13C}, {0x13E,0x13E}, {0x140,0x140}, {0x142,0x142}, {0x144,0x144},
        {0x146,0x146}, {0x148,0x149}, {0x14B,0x14B}, {0x14D,0x14D}, {0x14F,0x14F}, {0x151,0x151},
        {0x153,0x153}, {0x155,0x155}, {0x157,0x157}, {0x159,0x159}, {0x15B,0x15B}, {0x15D,0x15D},
        {0x15F,0x15F}, {0x161,0x161}, {0x163,0x163}, {0x165,0x165}, {0x167,0x167}, {0x169,0x169},
        {0x16B,0x16B}, {0x16D,0x16D}, {0x16F,0x16F}, {0x171,0x171}, {0x173,0x173}, {0x175,0x175},
        {0x177,0x177}, {0x17A,0x17A}, {0x17C,0x17C}, {0x17E,0x17F},
    };
    std::string wrong;
    for (unsigned int cp = 0; cp <= 0x180; cp++) {
        bool expected = false;
        for (const auto& r : ranges) expected = expected || (cp >= r[0] && cp <= r[1]);
        if (IsLowerLetter(cp) != expected) wrong += " " + std::to_string(cp);
    }
    check(wrong.empty(), "lower letters: the same as Unicode's table up to U+0180", wrong);
}

// #878: Black and Heavy as weights in a font's name, and not as the start of another word.
void test_heavy_weight_names(const std::string& repo) {
    for (const char* name : {"Arial-Black", "ABCDEF+Arial-Black", "ArialBlack", "Arial,Black", "FranklinGothic-Heavy",
                             "Frutiger-ExtraBlack", "Frutiger-extrablack", "Avenir-BlackOblique"}) {
        check(NameHasHeavyWeightWord(name), std::string("heavy names: a weight in ") + name);
    }
    for (const char* name : {"Blackadder", "BlackadderITC-Regular", "ABCDEF+Blackadder", "Heavyweight-Regular",
                             "Fixture-Blackletter", "FuturaHvBT", "Dax-Medium", "HelveticaNeue-UltraLight", "Black", ""}) {
        check(!NameHasHeavyWeightWord(name), std::string("heavy names: no weight in ") + name);
    }
    Doc d(repo + "/structure/heavy-weight-names.pdf");
    megapdf_structure* s = d.doc ? megapdf_structure_load(d.doc, 0, 3, MEGAPDF_STRUCTURE_DEFAULT, nullptr) : nullptr;
    check(s != nullptr, "heavy names: the fixture loads");
    if (s == nullptr) return;
    std::string bold;
    for (size_t b = 0; b < megapdf_block_count(s); b++) {
        for (size_t i = 0; i < megapdf_block_span_count(s, b); i++) {
            megapdf_span span{};
            if (megapdf_block_span_get(s, b, i, &span) == MEGAPDF_OK) bold += (span.flags & MEGAPDF_SPAN_BOLD) != 0 ? 'B' : '-';
        }
    }
    megapdf_structure_free(s);
    check(bold == "B-B--", "heavy names: bold by name, not bold, bold by declared weight, and two nobody can see", bold);
}

void test_structure_wrap_hyphen_across_indent() {
    {
        auto bytes = numbered_paragraph_hyphen_pdf();
        megapdf_document* d = megapdf_open(bytes.data(), bytes.size(), nullptr);
        check(d != nullptr, "structure wrap-hyphen numbered: opens");
        if (d != nullptr) {
            megapdf_structure* s = megapdf_structure_load(d, 0, 1, MEGAPDF_STRUCTURE_DEFAULT, nullptr);
            check(s != nullptr, "structure wrap-hyphen numbered: loads");
            if (s != nullptr) {
                megapdf_block b0{};
                const bool got0 = megapdf_block_count(s) > 0 && megapdf_block_get(s, 0, &b0) == MEGAPDF_OK;
                check(megapdf_block_count(s) == 2 && got0 && b0.kind == MEGAPDF_BLOCK_LIST_ITEM,
                      "structure wrap-hyphen numbered: one item holds both lines (#496)",
                      std::to_string(megapdf_block_count(s)) + " blocks");
                check(megapdf_block_count(s) > 0 && block_text_has(s, 0, "importancia") &&
                          !block_text_has(s, 0, "importan-"),
                      "structure wrap-hyphen numbered: the wrap hyphen is joined (#496)",
                      megapdf_block_count(s) > 0 ? block_text_ascii(s, 0, MEGAPDF_BLOCK_TEXT) : "");
                megapdf_structure_free(s);
            }
            megapdf_close(d);
        }
    }
    {
        auto bytes = indented_paragraph_hyphen_pdf();
        megapdf_document* d = megapdf_open(bytes.data(), bytes.size(), nullptr);
        check(d != nullptr, "structure wrap-hyphen indented: opens");
        if (d != nullptr) {
            megapdf_structure* s = megapdf_structure_load(d, 0, 1, MEGAPDF_STRUCTURE_DEFAULT, nullptr);
            check(s != nullptr, "structure wrap-hyphen indented: loads");
            if (s != nullptr) {
                check(megapdf_block_count(s) == 1, "structure wrap-hyphen indented: one paragraph (#496)",
                      std::to_string(megapdf_block_count(s)) + " blocks");
                check(megapdf_block_count(s) > 0 && block_text_has(s, 0, "urgentes") &&
                          !block_text_has(s, 0, "urgen-"),
                      "structure wrap-hyphen indented: the wrap hyphen is joined (#496)",
                      megapdf_block_count(s) > 0 ? block_text_ascii(s, 0, MEGAPDF_BLOCK_TEXT) : "");
                megapdf_structure_free(s);
            }
            megapdf_close(d);
        }
    }
    {
        auto bytes = indented_numbered_hyphen_pdf();
        megapdf_document* d = megapdf_open(bytes.data(), bytes.size(), nullptr);
        check(d != nullptr, "structure wrap-hyphen indented number: opens");
        if (d != nullptr) {
            megapdf_structure* s = megapdf_structure_load(d, 0, 1, MEGAPDF_STRUCTURE_DEFAULT, nullptr);
            check(s != nullptr, "structure wrap-hyphen indented number: loads");
            if (s != nullptr) {
                megapdf_block b0{};
                const bool got0 = megapdf_block_count(s) > 0 && megapdf_block_get(s, 0, &b0) == MEGAPDF_OK;
                check(megapdf_block_count(s) == 2 && got0 && b0.kind == MEGAPDF_BLOCK_LIST_ITEM,
                      "structure wrap-hyphen indented number: one item holds both lines (#496)",
                      std::to_string(megapdf_block_count(s)) + " blocks");
                check(megapdf_block_count(s) > 0 && block_text_has(s, 0, "importancia") &&
                          !block_text_has(s, 0, "importan-"),
                      "structure wrap-hyphen indented number: the wrap hyphen is joined (#496)",
                      megapdf_block_count(s) > 0 ? block_text_ascii(s, 0, MEGAPDF_BLOCK_TEXT) : "");
                megapdf_structure_free(s);
            }
            megapdf_close(d);
        }
    }
}

// --------------------------------------------------------------------------
// #781: a wrap hyphen at the END of a block whose continuation starts the NEXT block. The
// paragraph builder cut the block at that line (here by a wide vertical gap, in the corpus by
// the pitch rule), so BuildPieces never saw the two halves together. The fidelity reference
// joins them; the engine now moves the continuation word to the prefix's block. The negative
// cases pin what must NOT join: an uppercase continuation, and a compound hyphen that is not at
// a block end.
// --------------------------------------------------------------------------

namespace {

struct CrossBlockResult {
    bool ok = false;
    std::vector<std::string> blocks;
};

CrossBlockResult load_block_texts(const std::vector<unsigned char>& bytes, const char* label) {
    CrossBlockResult r;
    megapdf_document* d = megapdf_open(bytes.data(), bytes.size(), nullptr);
    check(d != nullptr, std::string("structure cross-block hyphen ") + label + ": opens");
    if (d == nullptr) return r;
    megapdf_structure* s = megapdf_structure_load(d, 0, 1, MEGAPDF_STRUCTURE_DEFAULT, nullptr);
    check(s != nullptr, std::string("structure cross-block hyphen ") + label + ": loads");
    if (s != nullptr) {
        r.ok = true;
        for (size_t i = 0; i < megapdf_block_count(s); i++) r.blocks.push_back(block_text_ascii(s, i, MEGAPDF_BLOCK_TEXT));
        megapdf_structure_free(s);
    }
    megapdf_close(d);
    return r;
}

std::string join_blocks(const std::vector<std::string>& b) {
    std::string out;
    for (const auto& t : b) out += "[" + t + "]";
    return out;
}

}  // namespace

void test_structure_cross_block_hyphen() {
    {
        // The continuation is a lowercase word at the start of the next block: it moves up.
        auto r = load_block_texts(plain_text_pdf(text_at(72, 700, "The grid supplies alimen-") +
                                                 text_at(72, 640, "tation to the whole plant today.") +
                                                 text_at(72, 628, "Another sentence follows here.")),
                                  "lowercase");
        check(r.ok && r.blocks.size() == 2 && r.blocks[0] == "The grid supplies alimentation" &&
                  r.blocks[1] == "to the whole plant today. Another sentence follows here.",
              "structure cross-block hyphen: a block-final wrap hyphen takes the next block's first word (#781)",
              join_blocks(r.blocks));
    }
    {
        // The next block was only that word: the block goes, the paragraph after it stays.
        auto r = load_block_texts(plain_text_pdf(text_at(72, 700, "The grid supplies alimen-") +
                                                 text_at(72, 640, "tation") +
                                                 text_at(72, 580, "Another paragraph starts here.")),
                                  "one-word block");
        check(r.ok && r.blocks.size() == 2 && r.blocks[0] == "The grid supplies alimentation" &&
                  r.blocks[1] == "Another paragraph starts here.",
              "structure cross-block hyphen: a next block that was only the continuation is absorbed (#781)",
              join_blocks(r.blocks));
    }
    {
        // Uppercase after the hyphen: BuildPieces' own strip test says no, so nothing moves.
        auto r = load_block_texts(plain_text_pdf(text_at(72, 700, "The grid supplies alimen-") +
                                                 text_at(72, 640, "Tation is a proper name here.")),
                                  "uppercase");
        check(r.ok && r.blocks.size() == 2 && r.blocks[0] == "The grid supplies alimen-" &&
                  r.blocks[1] == "Tation is a proper name here.",
              "structure cross-block hyphen: an uppercase continuation is not joined (#781)",
              join_blocks(r.blocks));
    }
    {
        // The next block in reading order starts with a lowercase word, but the producer drew the
        // hyphen's real continuation right after it, lower on the page: the unrelated word that
        // reading order happens to put next must not be glued on.
        auto r = load_block_texts(plain_text_pdf(text_at(72, 700, "The grid supplies alimen-") +
                                                 text_at(72, 580, "tation was drawn second.") +
                                                 text_at(72, 640, "unrelated words sit here today.")),
                                  "not drawn next");
        check(r.ok && !r.blocks.empty() && r.blocks[0] == "The grid supplies alimen-",
              "structure cross-block hyphen: a lowercase block that is not the next thing drawn is not joined (#781)",
              join_blocks(r.blocks));
    }
    {
        // A compound hyphen in the middle of a line, and a block that does not end in one: untouched.
        auto r = load_block_texts(plain_text_pdf(text_at(72, 700, "The well-known grid supplies power") +
                                                 text_at(72, 640, "tation is lowercase but nothing wraps.")),
                                  "compound");
        check(r.ok && r.blocks.size() == 2 && r.blocks[0] == "The well-known grid supplies power" &&
                  r.blocks[1] == "tation is lowercase but nothing wraps.",
              "structure cross-block hyphen: a mid-line compound hyphen is left alone (#781)",
              join_blocks(r.blocks));
    }
}

void test_structure_tagged(const std::string& repo) {
    Doc d(repo + "/structure/tagged.pdf");
    if (!d.doc) { check(false, "structure tagged: opens"); return; }
    megapdf_structure* s = megapdf_structure_load(d.doc, 0, 2, 0, nullptr);
    check(s != nullptr, "structure tagged: loads");
    if (s == nullptr) return;
    check(megapdf_structure_page_source(s, 0) == MEGAPDF_STRUCTURE_SOURCE_TAGGED &&
              megapdf_structure_page_source(s, 1) == MEGAPDF_STRUCTURE_SOURCE_TAGGED,
          "structure tagged: both pages come from the tree (source TAGGED)");
    check(megapdf_structure_page_confidence(s, 0) == 100 && megapdf_structure_page_confidence(s, 1) == 100,
          "structure tagged: a fully covered tree reads back as confidence 100",
          std::to_string(megapdf_structure_page_confidence(s, 0)) + "/" + std::to_string(megapdf_structure_page_confidence(s, 1)));

    // Headings at the tree's levels, including the /RoleMap-mapped /MyHeading -> /H2.
    const long h1 = find_block(s, 0, MEGAPDF_BLOCK_HEADING, "Tagged Document Title");
    const long h2 = find_block(s, 0, MEGAPDF_BLOCK_HEADING, "Items");
    const long h2_mapped = find_block(s, 1, MEGAPDF_BLOCK_HEADING, "Table of Values");
    check(h1 >= 0 && h2 >= 0 && h2_mapped >= 0, "structure tagged: the three tagged headings are HEADING blocks");
    if (h1 >= 0 && h2 >= 0 && h2_mapped >= 0) {
        megapdf_block b1{}, b2{}, b3{};
        megapdf_block_get(s, static_cast<size_t>(h1), &b1);
        megapdf_block_get(s, static_cast<size_t>(h2), &b2);
        megapdf_block_get(s, static_cast<size_t>(h2_mapped), &b3);
        check(b1.level == 1 && b2.level == 2, "structure tagged: /H1 and /H2 keep their tagged levels",
              std::to_string(b1.level) + "/" + std::to_string(b2.level));
        check(b3.level == 2, "structure tagged: a /RoleMap-mapped custom type (/MyHeading -> /H2) is an H2",
              std::to_string(b3.level));
    }

    // The two-MCID paragraph is one block; the list is five items at two depths with the
    // /Lbl as the marker.
    const long para = find_block(s, 0, MEGAPDF_BLOCK_PARAGRAPH, "First paragraph");
    check(para >= 0 && block_text_ascii(s, static_cast<size_t>(para), MEGAPDF_BLOCK_TEXT) ==
                           "First paragraph of tagged text with a second line inside the same paragraph.",
          "structure tagged: a /P with two marked-content IDs is one paragraph, lines joined by a space");
    int items = 0;
    const size_t n = megapdf_block_count(s);
    for (size_t i = 0; i < n; i++) {
        megapdf_block b{};
        megapdf_block_get(s, i, &b);
        if (b.kind == MEGAPDF_BLOCK_LIST_ITEM) items++;
    }
    check(items == 5, "structure tagged: five /LI blocks", std::to_string(items));
    const long milk = find_block(s, 0, MEGAPDF_BLOCK_LIST_ITEM, "Milk");
    const long wheat = find_block(s, 0, MEGAPDF_BLOCK_LIST_ITEM, "Whole wheat");
    if (milk >= 0 && wheat >= 0) {
        megapdf_block bm{}, bw{};
        megapdf_block_get(s, static_cast<size_t>(milk), &bm);
        megapdf_block_get(s, static_cast<size_t>(wheat), &bw);
        check(bm.level == 1 && bw.level == 2, "structure tagged: list depth follows /L nesting",
              std::to_string(bm.level) + "/" + std::to_string(bw.level));
        check(block_text_ascii(s, static_cast<size_t>(milk), MEGAPDF_BLOCK_MARKER) == "?" /* U+2022 */ &&
                  block_text_ascii(s, static_cast<size_t>(wheat), MEGAPDF_BLOCK_MARKER) == "-",
              "structure tagged: the /Lbl is the marker, the /LBody the text");
    } else {
        check(false, "structure tagged: the Milk and Whole wheat items are LIST_ITEM blocks");
    }

    // The table: three rows, cells flagged, the /THead row's cells flagged as headers.
    int rows = 0;
    for (size_t i = 0; i < n; i++) {
        megapdf_block b{};
        megapdf_block_get(s, i, &b);
        if (b.kind != MEGAPDF_BLOCK_TABLE_ROW) continue;
        rows++;
        int starts = 0, headers = 0;
        const size_t sn = megapdf_block_span_count(s, i);
        for (size_t si = 0; si < sn; si++) {
            megapdf_span sp{};
            megapdf_block_span_get(s, i, si, &sp);
            if (sp.flags & MEGAPDF_SPAN_CELL_START) starts++;
            if (sp.flags & MEGAPDF_SPAN_CELL_HEADER) headers++;
        }
        check(starts == 3, "structure tagged: every row has three CELL_START spans", std::to_string(starts));
        check(b.level == rows, "structure tagged: level is the 1-based row number", std::to_string(b.level));
        check((b.continues != 0) == (rows > 1), "structure tagged: rows after the first continue the table");
        if (rows == 1) {
            check(headers == 3, "structure tagged: the /THead row's cells carry CELL_HEADER", std::to_string(headers));
            check(block_text_ascii(s, i, MEGAPDF_BLOCK_TEXT) == "Name Count Price",
                  "structure tagged: a row's canonical text is its cells joined by single spaces",
                  block_text_ascii(s, i, MEGAPDF_BLOCK_TEXT));
        } else {
            check(headers == 0, "structure tagged: a /TBody row has no CELL_HEADER", std::to_string(headers));
        }
    }
    check(rows == 3, "structure tagged: three TABLE_ROW blocks", std::to_string(rows));

    // The figure: alt text from the tree, the image object found through its marked-content ID.
    bool figure_ok = false;
    bool figure_image_ok = false;
    for (size_t i = 0; i < n; i++) {
        megapdf_block b{};
        megapdf_block_get(s, i, &b);
        if (b.kind != MEGAPDF_BLOCK_FIGURE) continue;
        figure_ok = b.page == 1 && b.object_index >= 0 &&
                    block_text_ascii(s, i, MEGAPDF_BLOCK_ALT) == "A grey square standing in for a chart";
        // #671: a tagged /Figure that resolved to a real image object can describe it, even
        // though this one has /Alt and so will be rendered from that instead.
        megapdf_block_image_info image{};
        figure_image_ok = megapdf_block_image(s, i, &image) == MEGAPDF_OK && image.count == 1 &&
                          image.pixel_width > 0 && image.pixel_height > 0;
    }
    check(figure_ok, "structure tagged: the /Figure is a FIGURE block with its /Alt text and its image object");
    check(figure_image_ok, "structure tagged: #671 the /Figure's image reports count 1 and a pixel size");

    // The link: a span under /Link carries SPAN_LINK, and the paragraph around it is whole.
    const long link_para = find_block(s, 1, MEGAPDF_BLOCK_PARAGRAPH, "See the");
    check(link_para >= 0 && block_text_ascii(s, static_cast<size_t>(link_para), MEGAPDF_BLOCK_TEXT) ==
                                "See the project site for details.",
          "structure tagged: inline /Link content stays inside its paragraph");
    if (link_para >= 0) {
        bool link_span = false;
        const size_t sn = megapdf_block_span_count(s, static_cast<size_t>(link_para));
        for (size_t si = 0; si < sn; si++) {
            megapdf_span sp{};
            megapdf_block_span_get(s, static_cast<size_t>(link_para), si, &sp);
            // The span carries the word separator that follows it (as a bold span would), so
            // the comparison is on the trimmed text.
            std::string text = span_text_ascii(s, static_cast<size_t>(link_para), si);
            while (!text.empty() && text.back() == ' ') text.pop_back();
            if ((sp.flags & MEGAPDF_SPAN_LINK) && text == "project site") link_span = true;
        }
        check(link_span, "structure tagged: the /Link's characters are one SPAN_LINK span");
    }

    // Order comes from the tree: the link paragraph is drawn above the heading on page two
    // but tagged last, and that is where it reads.
    if (link_para >= 0 && h2_mapped >= 0) {
        check(link_para > h2_mapped, "structure tagged: reading order is the tree's, not the page geometry's");
    }
    megapdf_structure_free(s);

    // --heuristic: the same document without its tree.
    megapdf_structure* h = megapdf_structure_load(d.doc, 0, 2, MEGAPDF_STRUCTURE_HEURISTIC_ONLY, nullptr);
    check(h != nullptr, "structure tagged: HEURISTIC_ONLY loads");
    if (h != nullptr) {
        check(megapdf_structure_page_source(h, 0) == MEGAPDF_STRUCTURE_SOURCE_HEURISTIC &&
                  megapdf_structure_page_source(h, 1) == MEGAPDF_STRUCTURE_SOURCE_HEURISTIC,
              "structure tagged: HEURISTIC_ONLY forces the heuristic path on a tagged document");
        bool any_row = false;
        const size_t hn = megapdf_block_count(h);
        for (size_t i = 0; i < hn; i++) {
            megapdf_block b{};
            megapdf_block_get(h, i, &b);
            if (b.kind == MEGAPDF_BLOCK_TABLE_ROW) any_row = true;
        }
        check(!any_row, "structure tagged: the heuristic path never produces TABLE_ROW blocks");
        const long link_h = find_block(h, 1, MEGAPDF_BLOCK_PARAGRAPH, "See the");
        const long head_h = find_block(h, 1, MEGAPDF_BLOCK_HEADING, "Table of Values");
        check(link_h >= 0 && head_h >= 0 && link_h < head_h,
              "structure tagged: the heuristic path reads page two top-down (the link paragraph first)");
        megapdf_structure_free(h);
    }

    // The trust rule: tagged-wrong.pdf's tree covers 58% of the page in a scrambled order.
    Doc w(repo + "/structure/tagged-wrong.pdf");
    if (!w.doc) { check(false, "structure tagged-wrong: opens"); return; }
    megapdf_structure* ws = megapdf_structure_load(w.doc, 0, 1, 0, nullptr);
    check(ws != nullptr, "structure tagged-wrong: loads");
    if (ws != nullptr) {
        check(megapdf_structure_page_source(ws, 0) == MEGAPDF_STRUCTURE_SOURCE_HEURISTIC,
              "structure tagged-wrong: a tree covering 58% of the text is not trusted (source HEURISTIC)");
        check(megapdf_structure_page_confidence(ws, 0) <= 80,
              "structure tagged-wrong: the fallback page's confidence is capped at 80",
              std::to_string(megapdf_structure_page_confidence(ws, 0)));
        check(find_block(ws, 0, MEGAPDF_BLOCK_PARAGRAPH, "First paragraph") >= 0 ||
                  find_block(ws, 0, MEGAPDF_BLOCK_PARAGRAPH, "First") >= 0,
              "structure tagged-wrong: the text the tree left out is still extracted");
        megapdf_structure_free(ws);
    }
}

// #382: tiny-font-size.pdf (gen_tiny_font_size()'s comment) -- the body size must come from
// the visible 12 pt caption, not round to 0 from the invisible 0.01 Tf layer, and only the
// 20 pt heading is a HEADING.
void test_structure_tiny_font_size(const std::string& repo) {
    Doc d(repo + "/structure/tiny-font-size.pdf");
    if (!d.doc) { check(false, "structure tiny-font-size: opens"); return; }
    megapdf_structure* s = megapdf_structure_load(d.doc, 0, 1, 0, nullptr);
    check(s != nullptr, "structure tiny-font-size: loads");
    if (s == nullptr) return;
    check(std::fabs(megapdf_structure_body_size(s) - 12.0) < 0.01,
          "structure tiny-font-size: body size is the caption's 12 pt, not 0 (#382)",
          std::to_string(megapdf_structure_body_size(s)));
    int headings = 0, paragraphs = 0;
    const size_t n = megapdf_block_count(s);
    for (size_t i = 0; i < n; i++) {
        megapdf_block b{};
        megapdf_block_get(s, i, &b);
        if (b.kind == MEGAPDF_BLOCK_HEADING) headings++;
        if (b.kind == MEGAPDF_BLOCK_PARAGRAPH) paragraphs++;
    }
    check(headings == 1, "structure tiny-font-size: exactly one HEADING (the 20 pt one), the invisible layer is not headings",
          std::to_string(headings));
    check(paragraphs >= 1, "structure tiny-font-size: the invisible layer's text is still extracted as paragraphs",
          std::to_string(paragraphs));
    megapdf_structure_free(s);
}

// #358's robustness bar: "0 crashes on malformed trees (a core test mutates the fixture's
// tree a few hundred ways, ASan on)". Same-length byte substitutions (so the xref stays
// valid and the document still opens) aimed at the structure tree's own syntax -- /K arrays,
// /MCID values, /S types, /Pg and /P references, the /ParentTree's /Nums -- plus a few
// anywhere in the file, 300 mutants, each loaded through the default path (tree first) and
// written as Markdown. There is nothing to assert about the output; the assertion is that
// this function returns, and under core-tests.yml's Linux leg, that ASan stays quiet.
void test_structure_tagged_mutations(const std::string& repo) {
    const std::vector<unsigned char> original = read_file(repo + "/structure/tagged.pdf");
    if (original.empty()) { check(false, "structure tagged mutations: fixture read"); return; }
    const std::string text(original.begin(), original.end());
    std::vector<size_t> hot;
    for (const char* needle : {"/K [", "/MCID ", "/S /", "/Pg ", "/P ", "/Nums [", "/StructParents ", "/RoleMap"}) {
        const std::string pat(needle);
        for (size_t at = text.find(pat); at != std::string::npos; at = text.find(pat, at + 1)) {
            for (size_t k = 0; k < pat.size() + 14 && at + k < text.size(); k++) hot.push_back(at + k);
        }
    }
    check(hot.size() > 200, "structure tagged mutations: the fixture has a tree to mutate", std::to_string(hot.size()));
    static const char kReplacements[] = "0123456789 []/Rnul-<>";
    uint32_t rng = 0x00358358u;
    auto next = [&rng]() { rng = rng * 1664525u + 1013904223u; return rng >> 8; };
    int opened = 0, structured = 0;
    std::string sink;
    auto sink_fn = [](void* ctx, const void* data, size_t size) -> int {
        static_cast<std::string*>(ctx)->append(static_cast<const char*>(data), size);
        return 1;
    };
    for (int iter = 0; iter < 300; iter++) {
        std::vector<unsigned char> m = original;
        const int edits = 1 + static_cast<int>(next() % 5);
        for (int e = 0; e < edits; e++) {
            const size_t at = (next() % 7 == 0) ? next() % m.size() : hot[next() % hot.size()];
            m[at] = static_cast<unsigned char>(kReplacements[next() % (sizeof(kReplacements) - 1)]);
        }
        megapdf_document* d = megapdf_open(m.data(), m.size(), nullptr);
        if (d == nullptr) continue;
        opened++;
        const int pages = megapdf_page_count(d);
        if (pages > 0) {
            megapdf_structure* s = megapdf_structure_load(d, 0, pages, MEGAPDF_STRUCTURE_KEEP_FURNITURE, nullptr);
            if (s != nullptr) {
                structured++;
                const size_t n = megapdf_block_count(s);
                for (size_t i = 0; i < n; i++) {
                    (void)block_text_ascii(s, i, MEGAPDF_BLOCK_TEXT);
                    (void)block_text_ascii(s, i, MEGAPDF_BLOCK_MARKER);
                    (void)block_text_ascii(s, i, MEGAPDF_BLOCK_ALT);
                    const size_t sn = megapdf_block_span_count(s, i);
                    for (size_t si = 0; si < sn; si++) (void)span_text_ascii(s, i, si);
                }
                megapdf_structure_free(s);
            }
            sink.clear();
            (void)megapdf_write_text(d, 0, pages, MEGAPDF_WRITE_MARKDOWN, nullptr, sink_fn, &sink, nullptr);
        }
        megapdf_close(d);
    }
    check(opened > 150, "structure tagged mutations: most mutants still open (the mutations hit the tree, not the xref)",
          std::to_string(opened));
    check(structured > 100, "structure tagged mutations: most mutants still produce a structure",
          std::to_string(structured));
    check(true, "structure tagged mutations: 300 malformed trees, no crash");
}

// design §2 bar 2 / this issue's own acceptance criterion: every term SearchParityTests
// asserts on the #98 schematic (4/6/2 hits for "the", page by page) is found the same number
// of times, as a whitespace-normalised substring, in that page's extracted block text.
void test_structure_findability(const std::string& schematic) {
    Doc d(schematic);
    if (!d.doc) { check(false, "structure findability: schematic opens"); return; }
    const int pages = megapdf_page_count(d.doc);
    megapdf_structure* s = megapdf_structure_load(d.doc, 0, pages, 0, nullptr);
    check(s != nullptr, "structure findability: schematic loads");
    if (s == nullptr) return;
    const size_t n = megapdf_block_count(s);
    const int expected[3] = {4, 6, 2};
    for (int p = 0; p < pages && p < 3; p++) {
        std::string joined;
        for (size_t i = 0; i < n; i++) {
            megapdf_block b{};
            megapdf_block_get(s, i, &b);
            if (b.page != p) continue;
            const size_t tn = megapdf_block_string(s, i, MEGAPDF_BLOCK_TEXT, nullptr, 0);
            std::vector<unsigned short> buf(tn);
            if (tn > 0) megapdf_block_string(s, i, MEGAPDF_BLOCK_TEXT, buf.data(), tn);
            for (unsigned short c : buf) joined += (c < 128) ? static_cast<char>(std::tolower(c)) : '?';
            joined += ' ';
        }
        int count = 0;
        for (size_t at = joined.find("the"); at != std::string::npos; at = joined.find("the", at + 1)) count++;
        check(count == expected[p], "structure findability: schematic 'the' count matches SearchParityTests",
              "page " + std::to_string(p + 1) + ": " + std::to_string(count) + " vs " + std::to_string(expected[p]));
    }
    megapdf_structure_free(s);
}

// #136, restated for contract 9: the hidden second copies doubled.pdf and doubled-far.pdf
// draw must not appear in any block's text, because FPDF_TEXTPAGE already hides them (design
// §1.2 "Duplicates") and nothing here re-adds them.
void test_structure_no_doubled_copies(const std::string& fixtures) {
    struct Case { const char* file; std::vector<const char*> needles; };
    const Case cases[] = {
        // gen_doubled(): a fake-bold heading, a filled-then-stroked line and a two-run line
        // each drawn twice (megapdf_core.h's TextRun docs and the fixture's own comment).
        {"doubled.pdf", {"Fake bold heading", "Filled then stroked", "Two runs", "drawn twice"}},
        // gen_doubled_far(): the same seven words drawn four times each (before, at, and two
        // "far" offsets after their real run) — PDFium hides the copies character by
        // character here, not object by object, which is the harder case (#136).
        {"doubled-far.pdf", {"One", "two", "red", "fox", "ran", "far", "off"}},
    };
    for (const Case& c : cases) {
        Doc d(fixtures + "/" + c.file);
        if (!d.doc) { check(false, std::string("structure doubled: ") + c.file + " opens"); continue; }
        megapdf_structure* s = megapdf_structure_load(d.doc, 0, megapdf_page_count(d.doc), 0, nullptr);
        check(s != nullptr, std::string("structure doubled: ") + c.file + " loads");
        if (s == nullptr) continue;
        std::string all;
        const size_t n = megapdf_block_count(s);
        for (size_t i = 0; i < n; i++) {
            const size_t tn = megapdf_block_string(s, i, MEGAPDF_BLOCK_TEXT, nullptr, 0);
            std::vector<unsigned short> buf(tn);
            if (tn > 0) megapdf_block_string(s, i, MEGAPDF_BLOCK_TEXT, buf.data(), tn);
            for (unsigned short ch : buf) all += (ch < 128) ? static_cast<char>(ch) : '?';
            all += '\n';
        }
        for (const char* needle : c.needles) {
            int count = 0;
            for (size_t at = all.find(needle); at != std::string::npos; at = all.find(needle, at + 1)) count++;
            check(count == 1, std::string("structure doubled: ") + c.file + " '" + needle + "' appears once, not " +
                  std::to_string(count) + " times", all);
        }
        megapdf_structure_free(s);
    }
}

// design §1 item 2: xobject-text.pdf's form-XObject text must be present (megapdf_text_load
// would miss it — the reason contract 9 reads FPDF_TEXTPAGE instead) with object_index -1 on
// its span (a form-XObject run has no page-level text object of its own).
void test_structure_xobject_text(const std::string& repo) {
    Doc d(repo + "/structure/xobject-text.pdf");
    if (!d.doc) { check(false, "structure xobject-text: opens"); return; }
    megapdf_structure* s = megapdf_structure_load(d.doc, 0, 1, 0, nullptr);
    check(s != nullptr, "structure xobject-text: loads");
    if (s == nullptr) return;
    const size_t n = megapdf_block_count(s);
    bool found = false;
    bool has_negative_object_index = false;
    for (size_t i = 0; i < n && !found; i++) {
        const size_t tn = megapdf_block_string(s, i, MEGAPDF_BLOCK_TEXT, nullptr, 0);
        std::vector<unsigned short> buf(tn);
        if (tn > 0) megapdf_block_string(s, i, MEGAPDF_BLOCK_TEXT, buf.data(), tn);
        std::string text;
        for (unsigned short c : buf) text += (c < 128) ? static_cast<char>(c) : '?';
        if (text.find("form XObject") == std::string::npos) continue;
        found = true;
        const size_t sn = megapdf_block_span_count(s, i);
        for (size_t si = 0; si < sn; si++) {
            megapdf_span sp{};
            megapdf_block_span_get(s, i, si, &sp);
            if (sp.object_index < 0) has_negative_object_index = true;
        }
    }
    check(found, "structure xobject-text: the form XObject's text is in some block's text");
    check(has_negative_object_index,
          "structure xobject-text: a span drawn by the XObject has object_index -1 (no page-level object)");
    megapdf_structure_free(s);
}

// design §1 item 7: FIELD blocks come from megapdf_form_fields_load; an empty text field and
// an unchecked box are omitted by default and present with MEGAPDF_STRUCTURE_ALL_FIELDS.
void test_structure_fields(const std::string& fixtures) {
    Doc d(fixtures + "/forms.pdf");   // one checkbox, unchecked (/AS /Off)
    if (!d.doc) { check(false, "structure fields: forms.pdf opens"); return; }
    megapdf_structure* default_s = megapdf_structure_load(d.doc, 0, 1, 0, nullptr);
    megapdf_structure* all_s = megapdf_structure_load(d.doc, 0, 1, MEGAPDF_STRUCTURE_ALL_FIELDS, nullptr);
    check(default_s != nullptr && all_s != nullptr, "structure fields: forms.pdf loads both ways");
    if (default_s == nullptr || all_s == nullptr) { megapdf_structure_free(default_s); megapdf_structure_free(all_s); return; }
    auto count_fields = [&](const megapdf_structure* s) {
        size_t n = megapdf_block_count(s), fields = 0;
        for (size_t i = 0; i < n; i++) {
            megapdf_block b{};
            megapdf_block_get(s, i, &b);
            if (b.kind == MEGAPDF_BLOCK_FIELD) fields++;
        }
        return fields;
    };
    check(count_fields(default_s) == 0, "structure fields: an unchecked box is omitted by default",
          std::to_string(count_fields(default_s)));
    check(count_fields(all_s) == 1, "structure fields: MEGAPDF_STRUCTURE_ALL_FIELDS includes it",
          std::to_string(count_fields(all_s)));
    megapdf_structure_free(default_s);
    megapdf_structure_free(all_s);
}

// design §1.2 "Furniture": the running header and "Page N of 3" footer are dropped by
// default and kept with MEGAPDF_STRUCTURE_KEEP_FURNITURE — furniture.pdf's own three pages.
void test_structure_furniture(const std::string& repo) {
    Doc d(repo + "/structure/furniture.pdf");
    if (!d.doc) { check(false, "structure furniture: opens"); return; }
    const int pages = megapdf_page_count(d.doc);
    megapdf_structure* dropped = megapdf_structure_load(d.doc, 0, pages, 0, nullptr);
    megapdf_structure* kept = megapdf_structure_load(d.doc, 0, pages, MEGAPDF_STRUCTURE_KEEP_FURNITURE, nullptr);
    check(dropped != nullptr && kept != nullptr, "structure furniture: loads both ways");
    if (dropped == nullptr || kept == nullptr) { megapdf_structure_free(dropped); megapdf_structure_free(kept); return; }
    auto count_furniture = [&](const megapdf_structure* s) {
        size_t n = megapdf_block_count(s), f = 0;
        for (size_t i = 0; i < n; i++) {
            megapdf_block b{};
            megapdf_block_get(s, i, &b);
            if (b.kind == MEGAPDF_BLOCK_FURNITURE) f++;
        }
        return f;
    };
    check(count_furniture(dropped) == 0, "structure furniture: dropped by default");
    check(count_furniture(kept) == 2 * static_cast<size_t>(pages),
          "structure furniture: header and footer kept on every page with MEGAPDF_STRUCTURE_KEEP_FURNITURE",
          std::to_string(count_furniture(kept)));
    check(megapdf_structure_body_size(dropped) > 10.5,
          "structure furniture: body size reflects the body text, not the smaller furniture text",
          std::to_string(megapdf_structure_body_size(dropped)));
    megapdf_structure_free(dropped);
    megapdf_structure_free(kept);
}

// #384: HasImplausibleReadingOrderJump()'s regression case, asserted directly (not just
// through the golden dump) so a regression here is unmistakable -- reading-order-jump.pdf
// (gen_reading_order_jump()'s own comment has the shape) is built so exactly ONE of design §1
// item 6's deductions fires: the bottom-of-page paragraph and the rotated top-of-page trailing
// paragraph are far apart with no real 2D overlap (the pre-existing overlap penalty does not
// fire) and the rotated snippet is far under kConfidenceRotatedTextShare of the page's
// characters (the rotated-text penalty does not fire either) -- so a confidence anywhere other
// than exactly 100 - kConfidenceOverlapPenalty (the same point value the #384 mitigation
// reuses) means either the new penalty did not fire, or something else on this fixture did.
void test_structure_reading_order_jump(const std::string& repo) {
    Doc d(repo + "/structure/reading-order-jump.pdf");
    if (!d.doc) { check(false, "structure reading-order-jump: opens"); return; }
    megapdf_structure* s = megapdf_structure_load(d.doc, 0, 1, 0, nullptr);
    check(s != nullptr, "structure reading-order-jump: loads");
    if (s == nullptr) return;
    const int confidence = megapdf_structure_page_confidence(s, 0);
    check(confidence == 80,
          "structure reading-order-jump: confidence takes exactly the #384 jump deduction "
          "(100 - 20), no other design §1 item 6 penalty firing alongside it",
          std::to_string(confidence));
    const size_t n = megapdf_block_count(s);
    for (size_t i = 0; i < n; i++) {
        megapdf_block b{};
        megapdf_block_get(s, i, &b);
        check(b.confidence == confidence, "structure reading-order-jump: every block carries the page confidence");
    }
    megapdf_structure_free(s);
}

// #664: a bullet drawn with a symbol face whose glyph maps to an ordinary letter. Both halves
// of the rule are asserted here, because only one of them is a feature: page 1 proves the
// items are found, and page 2 proves the rule that finds them has not become "the first word
// of any line is a bullet". gen_symbol_bullets()'s comment has the shape and why no code point
// or font rule can take this case.
void test_structure_symbol_bullets(const std::string& repo) {
    Doc d(repo + "/structure/symbol-bullets.pdf");
    if (!d.doc) { check(false, "structure symbol-bullets: opens"); return; }
    megapdf_structure* s = megapdf_structure_load(d.doc, 0, 2, 0, nullptr);
    check(s != nullptr, "structure symbol-bullets: loads");
    if (s == nullptr) return;

    // Page 1: five items, each a LIST_ITEM whose marker is the letter the glyph maps to.
    int items = 0, lone = 0, word_marked = 0;
    const size_t n = megapdf_block_count(s);
    for (size_t i = 0; i < n; i++) {
        megapdf_block b{};
        megapdf_block_get(s, i, &b);
        if (b.kind != MEGAPDF_BLOCK_LIST_ITEM) continue;
        if (b.page == 0) items++;
        if (b.page == 1) lone++;
    }
    check(items == 5,
          "structure symbol-bullets: all five repeated 'l' markers are LIST_ITEM blocks (#664)",
          std::to_string(items));
    // Page 2 is the regression half: one unrepeated 'l' and three 'A' lines, none a marker.
    check(lone == 0,
          "structure symbol-bullets: page 2 has no list items -- an unrepeated letter is prose, "
          "and 'A' is a word however often it repeats (#664)",
          std::to_string(lone));

    const long first = find_block(s, 0, MEGAPDF_BLOCK_LIST_ITEM, "Your phone number");
    check(first >= 0, "structure symbol-bullets: the first item's text excludes the marker");
    if (first >= 0) {
        // The marker is reported separately, as the tagged path reports a /Lbl.
        const int len = megapdf_block_string(s, static_cast<size_t>(first), MEGAPDF_BLOCK_MARKER, nullptr, 0);
        std::vector<unsigned short> buf(static_cast<size_t>(len > 0 ? len : 1), 0);
        megapdf_block_string(s, static_cast<size_t>(first), MEGAPDF_BLOCK_MARKER, buf.data(), len);
        check(len == 1 && buf[0] == 'l',
              "structure symbol-bullets: the marker is carried as the document wrote it, not normalised",
              std::to_string(len) + " u+" + std::to_string(buf.empty() ? 0 : buf[0]));
    }
    (void)word_marked;
    megapdf_structure_free(s);
}

// #669: a bullet signature the document has confirmed lends its evidence to pages too short
// to confirm their own. Pages 1-2 of symbol-bullets-document.pdf carry three markers each (the
// per-page rule, unchanged); pages 3 and 4 carry two and one in the same face at the same
// indent and must be LIST_ITEMs; page 5 is a lone "l" in an ordinary
// face (prose), and page 6 one in the marker face at an indent no other page uses (a list item: a
// nested list on a page of its own, as in the reporter's manual). The existing
// symbol-bullets.pdf, whose page 2 has a lone "l" in the SAME face as page 1's bullets but only
// ONE confirming page, is asserted by test_structure_symbol_bullets and must not move.
void test_structure_symbol_bullets_document(const std::string& repo) {
    Doc d(repo + "/structure/symbol-bullets-document.pdf");
    if (!d.doc) { check(false, "structure symbol-bullets-document: opens"); return; }
    megapdf_structure* s = megapdf_structure_load(d.doc, 0, 6, 0, nullptr);
    check(s != nullptr, "structure symbol-bullets-document: loads");
    if (s == nullptr) return;
    int items[6] = {0, 0, 0, 0, 0, 0};
    const size_t n = megapdf_block_count(s);
    for (size_t i = 0; i < n; i++) {
        megapdf_block b{};
        megapdf_block_get(s, i, &b);
        if (b.kind == MEGAPDF_BLOCK_LIST_ITEM && b.page >= 0 && b.page < 6) items[b.page]++;
    }
    check(items[0] == 3 && items[1] == 3,
          "structure symbol-bullets-document: the pages that confirm the signature keep their three items (#664 rule unchanged)",
          std::to_string(items[0]) + "," + std::to_string(items[1]));
    check(items[2] == 2, "structure symbol-bullets-document: a page of two borrows the document's evidence (#669)",
          std::to_string(items[2]));
    check(items[3] == 1, "structure symbol-bullets-document: a page of one borrows the document's evidence (#669)",
          std::to_string(items[3]));
    check(items[4] == 0,
          "structure symbol-bullets-document: a lone 'l' in an ordinary face stays prose however the document bullets (#669)",
          std::to_string(items[4]));
    check(items[5] == 1,
          "structure symbol-bullets-document: the marker face at an indent no other page uses is still a list item (#669: the indent is not part of the signature)",
          std::to_string(items[5]));
    check(find_block(s, 3, MEGAPDF_BLOCK_LIST_ITEM, "Check the spindle belt") >= 0,
          "structure symbol-bullets-document: the borrowed item's text excludes the marker");
    megapdf_structure_free(s);
}

// #145's cancellation pattern: a cancel raised before the call returns NULL, with
// megapdf_last_error() reading back MEGAPDF_ERR_CANCELLED (cast to unsigned — the same
// extension of that field MEGAPDF_OPEN_ERR_TOO_LARGE already makes for megapdf_open_file()).
// Run under ASan (core-tests.yml's Linux leg) this also proves the partially-built structure
// leaks nothing.
void test_structure_cancel(const std::string& schematic) {
    Doc d(schematic);
    if (!d.doc) { check(false, "structure cancel: schematic opens"); return; }
    megapdf_cancel* c = megapdf_cancel_new();
    check(c != nullptr, "structure cancel: megapdf_cancel_new succeeds");
    if (c == nullptr) return;
    megapdf_cancel_raise(c);
    megapdf_structure* s = megapdf_structure_load(d.doc, 0, megapdf_page_count(d.doc), 0, c);
    check(s == nullptr, "structure cancel: a load cancelled before it starts returns NULL");
    check(megapdf_last_error() == static_cast<unsigned int>(MEGAPDF_ERR_CANCELLED),
          "structure cancel: megapdf_last_error() reads back MEGAPDF_ERR_CANCELLED",
          std::to_string(megapdf_last_error()));
    megapdf_structure_free(s);   // NULL is fine; exercises the free-of-NULL path under ASan too
    megapdf_cancel_free(c);
}

// --------------------------------------------------------------------------
// The plain-text writer (#142, #355): megapdf_write_text(), over the same fixtures #353's
// block goldens use. Golden .txt files follow text_runs.txt's/the .blocks goldens' own
// discipline (regenerate only when the contract is meant to change): set
// MEGAPDF_WRITE_TEXT_GOLDENS=1 to (re)write core/tests/expected/structure/*.txt instead of
// comparing against them. Every golden here uses plain default options (no keep_furniture, no
// keep_lines) deliberately: keep_lines' line-break decisions read span bounds, and the .blocks
// goldens' own comment already documents real cross-platform bounds drift (up to 0.72 pt) that
// could flip a decision right at that threshold. Plain text content and block classification
// are exactly what the .blocks goldens already assert must match byte-for-byte (only their
// bounds get a tolerance), so this stays exact-match without needing one of its own.
// --------------------------------------------------------------------------

namespace {

struct TextSink {
    std::string text;
};

int write_to_text_sink(void* context, const void* data, size_t size) {
    auto* sink = static_cast<TextSink*>(context);
    sink->text.append(static_cast<const char*>(data), size);
    return 1;
}

bool write_text_goldens() {
    const char* v = std::getenv("MEGAPDF_WRITE_TEXT_GOLDENS");
    return v != nullptr && *v != '\0' && std::string(v) != "0";
}

}  // namespace

void test_write_text_golden(const std::string& name, const std::string& path, const std::string& expected_dir) {
    Doc d(path);
    check(d.doc != nullptr, "write_text " + name + ": document opens", path);
    if (d.doc == nullptr) return;
    const int pages = megapdf_page_count(d.doc);
    megapdf_write_options opt{};
    TextSink sink;
    const int rc = megapdf_write_text(d.doc, 0, pages, MEGAPDF_WRITE_TEXT, &opt, write_to_text_sink, &sink, nullptr);
    check(rc >= 0, "write_text " + name + ": succeeds", std::to_string(rc));
    if (rc < 0) return;
    const std::string expected_path = expected_dir + "/" + name + ".txt";
    if (write_text_goldens()) {
        std::ofstream out(expected_path, std::ios::binary);
        out << sink.text;
        std::printf("wrote %s (%zu bytes)\n", expected_path.c_str(), sink.text.size());
        return;
    }
    std::ifstream in(expected_path, std::ios::binary);
    check(in.good(), "write_text " + name + ": golden file exists", expected_path);
    if (!in.good()) return;
    const std::string expected((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    check(expected == sink.text, "write_text " + name + ": matches its golden text (exact)", expected_path);
}

void test_write_text_goldens(const std::string& repo, const std::string& expected_dir) {
    struct Case {
        const char* name;
        std::string path;
    };
    const Case cases[] = {
        {"columns", repo + "/structure/columns.pdf"},     {"furniture", repo + "/structure/furniture.pdf"},
        {"lists", repo + "/structure/lists.pdf"},          {"headings", repo + "/structure/headings.pdf"},
        {"symbol-bullets", repo + "/structure/symbol-bullets.pdf"},
        {"symbol-bullets-document", repo + "/structure/symbol-bullets-document.pdf"},
        {"tabular-headings", repo + "/structure/tabular-headings.pdf"},
        {"xobject-text", repo + "/structure/xobject-text.pdf"}, {"scan", repo + "/structure/scan.pdf"},
        {"empty-page", repo + "/structure/empty-page.pdf"},   // #671, next to scan.pdf
        {"mixed", repo + "/structure/mixed.pdf"},
        // #358 / #382 (test_structure_goldens' comment on these three).
        {"tagged", repo + "/structure/tagged.pdf"},        {"tagged-wrong", repo + "/structure/tagged-wrong.pdf"},
        {"tiny-font-size", repo + "/structure/tiny-font-size.pdf"},
        {"styled-run-edges", repo + "/structure/styled-run-edges.pdf"},   // #842
        {"hanging-markers", repo + "/structure/hanging-markers.pdf"},     // #836
        {"page-number-in-body", repo + "/structure/page-number-in-body.pdf"},
        {"page-number-tagged", repo + "/structure/page-number-tagged.pdf"},
        {"page-totals", repo + "/structure/page-totals.pdf"},
        {"hyphen-accented", repo + "/structure/hyphen-accented.pdf"},     // #756
        {"jurat", repo + "/structure/jurat.pdf"},                         // #843
        {"heavy-weight-names", repo + "/structure/heavy-weight-names.pdf"},   // #878
    };
    for (const Case& c : cases) test_write_text_golden(c.name, c.path, expected_dir);
}

// #882: MEGAPDF_WRITE_LAYOUT. Columns are rounded from positions, so what is asserted beside the
// golden is the promise itself: a row's date, description and amount are on one line.
void test_write_layout(const std::string& repo, const std::string& fixtures, const std::string& expected_dir) {
    auto layout = [](const std::string& path, megapdf_write_options opt, int* rc) {
        Doc d(path);
        TextSink sink;
        *rc = d.doc == nullptr ? -99 : megapdf_write_text(d.doc, 0, megapdf_page_count(d.doc), MEGAPDF_WRITE_LAYOUT, &opt,
                                                          write_to_text_sink, &sink, nullptr);
        return sink.text;
    };
    int rc = 0;
    for (const char* name : {"statement", "columns", "furniture", "mixed", "scan"}) {
        const std::string text = layout(repo + "/structure/" + name + ".pdf", megapdf_write_options{}, &rc);
        check(rc >= 0, std::string("write_layout ") + name + ": succeeds", std::to_string(rc));
        const std::string path = expected_dir + "/" + name + ".layout.txt";
        if (write_text_goldens()) { std::ofstream(path, std::ios::binary) << text; continue; }
        std::ifstream in(path, std::ios::binary);
        const std::string expected((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        check(in.good() && expected == text, std::string("write_layout ") + name + ": matches its golden", path);
        bool trailing = false;
        for (size_t i = 1; i < text.size(); i++) trailing = trailing || (text[i] == '\n' && text[i - 1] == ' ');
        check(!trailing, std::string("write_layout ") + name + ": no line ends in a space");
    }

    const std::string text = layout(repo + "/structure/statement.pdf", megapdf_write_options{}, &rc);
    auto line_with = [&](const std::string& what) {
        const size_t at = text.find(what);
        if (at == std::string::npos) return std::string();
        const size_t from = text.rfind('\n', at);
        const size_t start = from == std::string::npos ? 0 : from + 1;
        return text.substr(start, text.find('\n', at) - start);
    };
    const char* rows[][3] = {{"Date", "Description", "Amount"}, {"01 May", "Opening balance", "1,204.50"},
        {"02 May", "Card payment, corner shop", "12.99"}, {"03 May", "Rent", "950.00"},
        {"04 May", "Transfer to savings", "200.00"}, {"06 May", "Salary", "2,310.75"},
        {"07 May", "Electricity and water for the", "148.20"}, {"08 May", "Library fine", "0.75"},
        {"09 May", "Train ticket", "36.40"}, {"10 May", "Refund, train ticket", "36.40"},
        {"11 May", "Card payment, bakery", "8.15"}, {"12 May", "Closing balance", "2,195.16"}};
    for (const auto& row : rows) {
        const std::string line = line_with(row[0]);
        const size_t what = line.find(row[1]), amount = line.rfind(row[2]);
        check(line.rfind(row[0], 0) == 0 && what != std::string::npos && amount != std::string::npos && amount > what,
              std::string("write_layout statement: one line for ") + row[0], line);
    }
    check(line_with("05 May").find("address changed") != std::string::npos, "write_layout statement: a row without an amount");
    check(text.find("\nKeep this page for your records\n") != std::string::npos, "write_layout statement: the vertical note is one line");

    check(line_with("Account type").find(" \xF0\x9D\x90\x80") != std::string::npos,
          "write_layout statement: a character outside the basic plane is one character", line_with("Account type"));

    megapdf_write_options opt{};
    opt.fields = MEGAPDF_WRITE_FIELDS_NONE;
    const std::string form = fixtures + "/forms.pdf";
    const std::string without = layout(form, opt, &rc);
    opt.fields = MEGAPDF_WRITE_FIELDS_ALL;
    const std::string with = layout(form, opt, &rc);
    check(rc >= 0 && with.size() > without.size() && with.find("[ ] ") != std::string::npos &&
              without.find("[ ] ") == std::string::npos,
          "write_layout form: fields follow the option", with);

    megapdf_cancel* stop = megapdf_cancel_new();
    megapdf_cancel_raise(stop);
    Doc d(form);
    TextSink sink;
    check(megapdf_write_text(d.doc, 0, 1, MEGAPDF_WRITE_LAYOUT, nullptr, write_to_text_sink, &sink, stop) ==
              MEGAPDF_ERR_CANCELLED && sink.text.empty(), "write_layout: a stop writes nothing");
    megapdf_cancel_free(stop);
    check(megapdf_write_text(d.doc, 5000, 1, MEGAPDF_WRITE_LAYOUT, nullptr, write_to_text_sink, &sink, nullptr) ==
              MEGAPDF_ERR_ARGUMENT, "write_layout: a page that is not there is refused");
}

// #837: a page number that only its counting gives away is furniture, tagged or not, and a sentence
// that runs over the page end is one paragraph unless something is printed between the pages.
void test_page_numbers_and_page_ends(const std::string& repo) {
    auto write = [](const std::string& path, int format, int page_break) {
        Doc d(path);
        TextSink sink;
        megapdf_write_options opt{};
        opt.page_break = page_break;
        if (d.doc != nullptr) {
            megapdf_write_text(d.doc, 0, megapdf_page_count(d.doc), format, &opt, write_to_text_sink, &sink, nullptr);
        }
        return sink.text;
    };
    const std::string joined = "practises in the field of alternative dispute resolution";
    for (const char* name : {"page-number-in-body", "page-number-tagged"}) {
        const std::string path = repo + "/structure/" + name + ".pdf";
        const std::string label = std::string("page numbers ") + name;
        const std::string md = write(path, MEGAPDF_WRITE_MARKDOWN, MEGAPDF_PAGE_BREAK_FORM_FEED);
        check(md.find_first_of("5678") == std::string::npos, label + ": no page number is left", md);
        check(md.find(joined) != std::string::npos, label + ": the sentence is one paragraph", md);
        check(md.find("and they \xC3\xA9galement") != std::string::npos, label + ": and so is one before an accented letter", md);
        check(md.find("kept with the\n\nThis page opens") != std::string::npos,
              label + ": a page that opens a new sentence is not joined", md);
        check(md == write(path, MEGAPDF_WRITE_MARKDOWN, MEGAPDF_PAGE_BREAK_NONE),
              label + ": Markdown is the same with no page breaks asked for");
        const std::string marked = write(path, MEGAPDF_WRITE_MARKDOWN, MEGAPDF_PAGE_BREAK_MARKER);
        check(marked.find("in the field of\n\n<!-- page 2 -->\n\nalternative") != std::string::npos,
              label + ": a page marker keeps the pages apart", marked);
        const std::string text = write(path, MEGAPDF_WRITE_TEXT, MEGAPDF_PAGE_BREAK_NONE);
        check(text.find(joined) != std::string::npos, label + ": text with no page breaks joins too", text);
        const std::string fed = write(path, MEGAPDF_WRITE_TEXT, MEGAPDF_PAGE_BREAK_FORM_FEED);
        check(fed.find("in the field of\n\f\nalternative") != std::string::npos,
              label + ": a form feed keeps the pages apart", fed);
    }
    const std::string totals = write(repo + "/structure/page-totals.pdf", MEGAPDF_WRITE_MARKDOWN, MEGAPDF_PAGE_BREAK_NONE);
    for (const char* total : {"112", "113", "87", "88"}) {
        check(totals.find(total) != std::string::npos, std::string("page numbers: the total ") + total + " is kept", totals);
    }
}

// #873: the same text on every machine for a document whose font is not embedded.
// tools/gen_test_fixtures.py's nonembedded-fonts.pdf is set in Times New Roman, named and
// measured but not embedded, with a footer whose two halves sit across the line-split
// threshold in 0.1 pt steps. The font PDFium stands in for it differs by platform (Windows
// and macOS have Times New Roman, Linux falls back to PDFium's built-in serif), and before
// #873 the layout was built from glyph boxes that include its outlines. Measured with the
// 2.5.0 CLI: Linux x64 kept all 61 footers on one line each, Windows x64 and macOS arm64 kept
// 25 and split the other 36 (Windows and macOS agreeing with each other). There is one golden and
// no tolerance, so every platform's CI leg (Linux x64 and arm64, Windows, macOS) has to
// produce the same bytes, and a layout decision that depends on the substituted font fails here.
void test_write_text_nonembedded_fonts(const std::string& fixtures, const std::string& expected_dir) {
    check(MEGAPDF_PDFIUM_PATCHES >= 34,
          "write_text nonembedded-fonts: built against PDFium with FPDFText_GetCharAdvanceBox (patch 0034)",
          std::to_string(MEGAPDF_PDFIUM_PATCHES));
    test_write_text_golden("nonembedded-fonts", fixtures + "/nonembedded-fonts.pdf", expected_dir);
}

// --------------------------------------------------------------------------
// The Markdown writer (#142, #357): megapdf_write_text() with MEGAPDF_WRITE_MARKDOWN, over the
// same fixtures the .blocks/.txt goldens use, same discipline: set
// MEGAPDF_WRITE_MARKDOWN_GOLDENS=1 to (re)write core/tests/expected/structure/*.md instead of
// comparing against them. Plain default options, for the same reason test_write_text_goldens
// uses them (keep_lines' line-break decisions read span bounds close to the cross-platform
// tolerance the .blocks goldens already document).
// --------------------------------------------------------------------------

bool write_markdown_goldens() {
    const char* v = std::getenv("MEGAPDF_WRITE_MARKDOWN_GOLDENS");
    return v != nullptr && *v != '\0' && std::string(v) != "0";
}

void test_write_markdown_golden(const std::string& name, const std::string& path, const std::string& expected_dir) {
    Doc d(path);
    check(d.doc != nullptr, "write_markdown " + name + ": document opens", path);
    if (d.doc == nullptr) return;
    const int pages = megapdf_page_count(d.doc);
    megapdf_write_options opt{};
    TextSink sink;
    const int rc =
        megapdf_write_text(d.doc, 0, pages, MEGAPDF_WRITE_MARKDOWN, &opt, write_to_text_sink, &sink, nullptr);
    check(rc >= 0, "write_markdown " + name + ": succeeds", std::to_string(rc));
    if (rc < 0) return;
    const std::string expected_path = expected_dir + "/" + name + ".md";
    if (write_markdown_goldens()) {
        std::ofstream out(expected_path, std::ios::binary);
        out << sink.text;
        std::printf("wrote %s (%zu bytes)\n", expected_path.c_str(), sink.text.size());
        return;
    }
    std::ifstream in(expected_path, std::ios::binary);
    check(in.good(), "write_markdown " + name + ": golden file exists", expected_path);
    if (!in.good()) return;
    const std::string expected((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    check(expected == sink.text, "write_markdown " + name + ": matches its golden text (exact)", expected_path);
}

void test_write_markdown_goldens(const std::string& repo, const std::string& expected_dir) {
    struct Case {
        const char* name;
        std::string path;
    };
    const Case cases[] = {
        {"columns", repo + "/structure/columns.pdf"},     {"furniture", repo + "/structure/furniture.pdf"},
        {"lists", repo + "/structure/lists.pdf"},          {"headings", repo + "/structure/headings.pdf"},
        {"symbol-bullets", repo + "/structure/symbol-bullets.pdf"},
        {"symbol-bullets-document", repo + "/structure/symbol-bullets-document.pdf"},
        {"tabular-headings", repo + "/structure/tabular-headings.pdf"},
        {"xobject-text", repo + "/structure/xobject-text.pdf"}, {"scan", repo + "/structure/scan.pdf"},
        {"empty-page", repo + "/structure/empty-page.pdf"},   // #671, next to scan.pdf
        {"mixed", repo + "/structure/mixed.pdf"},
        // #358 / #382 (test_structure_goldens' comment on these three).
        {"tagged", repo + "/structure/tagged.pdf"},        {"tagged-wrong", repo + "/structure/tagged-wrong.pdf"},
        {"tiny-font-size", repo + "/structure/tiny-font-size.pdf"},
        {"styled-run-edges", repo + "/structure/styled-run-edges.pdf"},   // #842
        {"hanging-markers", repo + "/structure/hanging-markers.pdf"},     // #836
        {"page-number-in-body", repo + "/structure/page-number-in-body.pdf"},
        {"page-number-tagged", repo + "/structure/page-number-tagged.pdf"},
        {"page-totals", repo + "/structure/page-totals.pdf"},
        {"hyphen-accented", repo + "/structure/hyphen-accented.pdf"},     // #756
        {"jurat", repo + "/structure/jurat.pdf"},                         // #843
        {"heavy-weight-names", repo + "/structure/heavy-weight-names.pdf"},   // #878
    };
    for (const Case& c : cases) test_write_markdown_golden(c.name, c.path, expected_dir);
}

// --------------------------------------------------------------------------
// #683: megapdf_write_text_recognised(). Scanned pages the caller has read are written as a
// recognition note and a block quote (Markdown) or the plain paragraphs (text); everything else
// is byte-for-byte what megapdf_write_text() writes. The goldens scan-recognised.md/.txt are
// written by hand from the design, not generated from the writer.
// --------------------------------------------------------------------------

std::string read_text_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

void add_recognised(megapdf_recognised* r, int page, const std::u16string& text, double bottom, double top) {
    const int rc = megapdf_recognised_add_line(r, page, reinterpret_cast<const unsigned short*>(text.data()),
                                               text.size(), 72, bottom, 540, top);
    check(rc == MEGAPDF_OK, "recognised: add_line succeeds", std::to_string(rc));
}

struct RecognisedWrite {
    int rc = 0;
    std::string text;
    std::vector<int> unread;
    size_t unread_count = 0;
    int callbacks = 0;
};

int count_text_sink(void* context, const void* data, size_t size) {
    auto* r = static_cast<std::pair<TextSink*, int*>*>(context);
    (*r->second)++;
    return write_to_text_sink(r->first, data, size);
}

RecognisedWrite write_recognised(const std::string& path, int format, const megapdf_recognised* rec,
                                 const megapdf_write_options* opt = nullptr, const megapdf_cancel* cancel = nullptr) {
    RecognisedWrite w;
    Doc d(path);
    if (d.doc == nullptr) { w.rc = MEGAPDF_ERR_ARGUMENT; return w; }
    TextSink sink;
    int callbacks = 0;
    std::pair<TextSink*, int*> ctx(&sink, &callbacks);
    int pages[64] = {};
    w.rc = megapdf_write_text_recognised(d.doc, 0, megapdf_page_count(d.doc), format, opt, rec, pages, 64,
                                         &w.unread_count, count_text_sink, &ctx, cancel);
    w.text = sink.text;
    w.callbacks = callbacks;
    for (size_t i = 0; i < w.unread_count && i < 64; i++) w.unread.push_back(pages[i]);
    return w;
}

void test_write_text_recognised(const std::string& repo, const std::string& expected_dir) {
    const std::string scan = repo + "/structure/scan.pdf";
    const char* const same_as_plain[] = {"columns", "furniture", "lists",  "headings",        "symbol-bullets",
                                         "symbol-bullets-document", "tabular-headings", "xobject-text", "scan",
                                         "empty-page", "mixed",     "tagged", "tagged-wrong", "tiny-font-size"};
    // (a) With nothing recognised, every case is megapdf_write_text()'s output byte for byte, in both
    // formats, with and without keep_lines.
    for (const char* name : same_as_plain) {
        const std::string path = repo + "/structure/" + name + ".pdf";
        for (int format : {MEGAPDF_WRITE_TEXT, MEGAPDF_WRITE_MARKDOWN}) {
            for (int keep : {0, 1}) {
                Doc d(path);
                if (d.doc == nullptr) { check(false, std::string("recognised ") + name + ": opens", path); continue; }
                megapdf_write_options opt{};
                opt.keep_lines = keep;
                TextSink plain;
                const int prc = megapdf_write_text(d.doc, 0, megapdf_page_count(d.doc), format, &opt,
                                                   write_to_text_sink, &plain, nullptr);
                megapdf_recognised* empty = megapdf_recognised_new();
                for (const megapdf_recognised* rec : {static_cast<const megapdf_recognised*>(nullptr),
                                                      static_cast<const megapdf_recognised*>(empty)}) {
                    const RecognisedWrite w = write_recognised(path, format, rec, &opt);
                    check(w.rc == prc && w.text == plain.text,
                          std::string("recognised ") + name + ": nothing recognised is megapdf_write_text() byte for byte",
                          w.text);
                }
                megapdf_recognised_free(empty);
            }
        }
    }

    // (b) Which pages are still scanned pages.
    {
        const RecognisedWrite w = write_recognised(scan, MEGAPDF_WRITE_MARKDOWN, nullptr);
        check(w.unread_count == 1 && w.unread == std::vector<int>{0}, "recognised scan.pdf: reports page 0 to read",
              std::to_string(w.unread_count));
        const RecognisedWrite mixed = write_recognised(repo + "/structure/mixed.pdf", MEGAPDF_WRITE_TEXT, nullptr);
        check(mixed.unread == std::vector<int>{1}, "recognised mixed.pdf: reports only the scanned middle page");
        for (const char* name : {"empty-page", "headings"}) {
            const RecognisedWrite e = write_recognised(repo + "/structure/" + name + ".pdf", MEGAPDF_WRITE_MARKDOWN,
                                                       nullptr);
            check(e.unread_count == 0 && e.unread.empty(), std::string("recognised ") + name + ".pdf: nothing to read");
        }
        // A capacity of 0 still reports the count, and nothing is written past the array.
        Doc d(scan);
        TextSink sink;
        size_t n = 99;
        const int rc = megapdf_write_text_recognised(d.doc, 0, 1, MEGAPDF_WRITE_MARKDOWN, nullptr, nullptr, nullptr, 0,
                                                     &n, write_to_text_sink, &sink, nullptr);
        check(rc == 0 && n == 1, "recognised scan.pdf: capacity 0 still counts", std::to_string(n));
    }

    // (c) Three lines: two adjacent, then one after a gap, make two paragraphs.
    megapdf_recognised* rec = megapdf_recognised_new();
    check(rec != nullptr, "recognised: handle allocates");
    add_recognised(rec, 0, u"First line", 700, 712);
    add_recognised(rec, 0, u"second line", 686, 698);
    add_recognised(rec, 0, u"Third line", 600, 612);
    {
        const RecognisedWrite md = write_recognised(scan, MEGAPDF_WRITE_MARKDOWN, rec);
        check(md.rc == 0, "recognised scan.pdf md: a recognised page is not a text layer", std::to_string(md.rc));
        check(md.unread_count == 0, "recognised scan.pdf md: nothing left to read");
        const std::string golden = read_text_file(expected_dir + "/scan-recognised.md");
        check(!golden.empty() && md.text == golden, "recognised scan.pdf md: matches scan-recognised.md", md.text);
        const RecognisedWrite tx = write_recognised(scan, MEGAPDF_WRITE_TEXT, rec);
        const std::string tgolden = read_text_file(expected_dir + "/scan-recognised.txt");
        check(!tgolden.empty() && tx.text == tgolden, "recognised scan.pdf txt: matches scan-recognised.txt", tx.text);
        megapdf_write_options keep{};
        keep.keep_lines = 1;
        const RecognisedWrite kl = write_recognised(scan, MEGAPDF_WRITE_MARKDOWN, rec, &keep);
        check(kl.text.find("> First line\n> second line\n>\n> Third line\n") != std::string::npos,
              "recognised scan.pdf md: keep_lines keeps the recogniser's lines", kl.text);
        // The scanned page sits between two text pages and leaves them alone.
        megapdf_recognised* mid = megapdf_recognised_new();
        add_recognised(mid, 1, u"Read me", 700, 712);
        const RecognisedWrite m = write_recognised(repo + "/structure/mixed.pdf", MEGAPDF_WRITE_MARKDOWN, mid);
        check(m.text == "First page has text.\n\n*[Page 2 is a scanned image, read by text recognition: the text may "
                        "contain mistakes]*\n\n> Read me\n\nThird page has text too.\n",
              "recognised mixed.pdf md: only the scanned page changes", m.text);
        // Lines for a page that has its own text, or no image, are ignored.
        megapdf_recognised* wrong = megapdf_recognised_new();
        add_recognised(wrong, 0, u"ignored", 700, 712);
        const RecognisedWrite ignored = write_recognised(repo + "/structure/mixed.pdf", MEGAPDF_WRITE_MARKDOWN, wrong);
        const RecognisedWrite plain_mixed = write_recognised(repo + "/structure/mixed.pdf", MEGAPDF_WRITE_MARKDOWN, nullptr);
        check(ignored.text == plain_mixed.text, "recognised mixed.pdf: lines for a page with text are ignored");
        const RecognisedWrite blank = write_recognised(repo + "/structure/empty-page.pdf", MEGAPDF_WRITE_MARKDOWN, wrong);
        check(blank.text == "*[Page 1 has no text layer]*\n", "recognised empty-page.pdf: a blank page is never read",
              blank.text);
        megapdf_recognised_free(wrong);
        megapdf_recognised_free(mid);
    }
    megapdf_recognised_free(rec);

    // (d) Recognised text is escaped as the start of a line inside the quote.
    {
        megapdf_recognised* esc = megapdf_recognised_new();
        add_recognised(esc, 0, u"# 5 apples", 700, 712);
        add_recognised(esc, 0, u"1. x", 686, 698);
        add_recognised(esc, 0, u"a*b_c", 672, 684);
        const RecognisedWrite md = write_recognised(scan, MEGAPDF_WRITE_MARKDOWN, esc);
        check(md.text.find("> \\# 5 apples 1. x a\\*b\\_c\n") != std::string::npos,
              "recognised md: only the start of the joined paragraph is a line start", md.text);
        megapdf_write_options keep{};
        keep.keep_lines = 1;
        const RecognisedWrite kl = write_recognised(scan, MEGAPDF_WRITE_MARKDOWN, esc, &keep);
        check(kl.text.find("> \\# 5 apples\n> 1\\. x\n> a\\*b\\_c\n") != std::string::npos,
              "recognised md: # and 1. are escaped at each line start inside the quote", kl.text);
        megapdf_recognised_free(esc);
    }

    // (e) Whitespace-only lines are ignored: the page keeps today's note and is still reported.
    {
        megapdf_recognised* blank = megapdf_recognised_new();
        add_recognised(blank, 0, u"", 700, 712);
        add_recognised(blank, 0, u"  \u00A0\u3000 ", 686, 698);
        const RecognisedWrite w = write_recognised(scan, MEGAPDF_WRITE_MARKDOWN, blank);
        const RecognisedWrite plain = write_recognised(scan, MEGAPDF_WRITE_MARKDOWN, nullptr);
        check(w.text == plain.text && w.unread == std::vector<int>{0},
              "recognised scan.pdf: whitespace lines leave today's note and the page still to read", w.text);
        megapdf_recognised_free(blank);
    }

    // Handle argument checks.
    {
        const unsigned short x = 'x';
        megapdf_recognised* h = megapdf_recognised_new();
        check(megapdf_recognised_add_line(nullptr, 0, &x, 1, 0, 0, 1, 1) == MEGAPDF_ERR_ARGUMENT,
              "recognised: a NULL handle is refused");
        check(megapdf_recognised_add_line(h, -1, &x, 1, 0, 0, 1, 1) == MEGAPDF_ERR_ARGUMENT,
              "recognised: a negative page is refused");
        check(megapdf_recognised_add_line(h, 0, nullptr, 1, 0, 0, 1, 1) == MEGAPDF_ERR_ARGUMENT,
              "recognised: NULL text with a length is refused");
        check(megapdf_recognised_add_line(h, 0, nullptr, 0, 0, 0, 1, 1) == MEGAPDF_OK,
              "recognised: NULL text with length 0 is accepted and ignored");
        megapdf_recognised_free(h);
        megapdf_recognised_free(nullptr);
    }

    // (f) A raised cancel writes nothing.
    {
        megapdf_recognised* one = megapdf_recognised_new();
        add_recognised(one, 0, u"text", 700, 712);
        megapdf_cancel* cancel = megapdf_cancel_new();
        megapdf_cancel_raise(cancel);
        const RecognisedWrite w = write_recognised(scan, MEGAPDF_WRITE_MARKDOWN, one, nullptr, cancel);
        check(w.rc == MEGAPDF_ERR_CANCELLED && w.callbacks == 0 && w.text.empty(),
              "recognised: a raised cancel returns CANCELLED and never calls write", std::to_string(w.rc));
        megapdf_cancel_free(cancel);
        megapdf_recognised_free(one);
    }
}

// --------------------------------------------------------------------------
// #671: an export must say that a picture was there. Before this, an alt-less figure was
// dropped from both writers entirely -- a page reading "as the chart below shows" exported with
// no chart and no mention of one -- and a scanned page's note was byte-identical to a blank
// page's, so a caller could not tell "you may want to OCR this" from "there is nothing here".
// The goldens above pin the exact bytes; this pins the properties, so a future rewording still
// has to keep saying the things a caller acts on.
// --------------------------------------------------------------------------

std::string write_one(const std::string& path, int format) {
    Doc d(path);
    if (d.doc == nullptr) return std::string();
    megapdf_write_options opt{};
    opt.page_break = MEGAPDF_PAGE_BREAK_NONE;
    TextSink sink;
    const int rc = megapdf_write_text(d.doc, 0, megapdf_page_count(d.doc), format, &opt, write_to_text_sink, &sink,
                                      nullptr);
    return rc < 0 ? std::string() : sink.text;
}

// #696: a JPEG 2000 picture is described without being decoded. PDFium answers
// FPDFImageObj_GetImageMetadata's depth and colour space for JPEG 2000 by decoding the whole image,
// and asking for every page's scan made a 1,710-page JPEG 2000 document export 27x slower (14 s
// before #677, 382 s after). The structure pass now reads the pixel size and computes the DPI
// itself, and leaves the depth and colour space unknown for this codec.
void test_image_jpx_not_decoded(const std::string& repo) {
    const std::string path = repo + "/structure/scan-jpx.pdf";
    Doc d(path);
    check(d.doc != nullptr, "#696 JPEG 2000 scan: document opens", path);
    if (d.doc == nullptr) return;
    megapdf_structure* s = megapdf_structure_load(d.doc, 0, megapdf_page_count(d.doc), 0, nullptr);
    check(s != nullptr, "#696 JPEG 2000 scan: structure loads");
    if (s == nullptr) return;
    bool found = false;
    for (size_t i = 0; i < megapdf_block_count(s) && !found; i++) {
        megapdf_block b{};
        if (megapdf_block_get(s, i, &b) != MEGAPDF_OK || b.kind != MEGAPDF_BLOCK_PAGE_IMAGE) continue;
        found = true;
        megapdf_block_image_info image{};
        megapdf_block_image(s, i, &image);
        const std::string detail = std::to_string(image.pixel_width) + "x" + std::to_string(image.pixel_height) +
                                   " px, dpi " + std::to_string(image.dpi_horizontal) + "x" +
                                   std::to_string(image.dpi_vertical) + ", " + std::to_string(image.bits_per_pixel) +
                                   " bpp, colorspace " + std::to_string(image.colorspace);
        check(image.count == 1 && image.pixel_width == 16 && image.pixel_height == 16,
              "#696 JPEG 2000 scan: one image, its stored size read from the dictionary", detail);
        // 16 px over 468 pt is 2.46 DPI, over 648 pt 1.78: both round to 2, PDFium's own formula.
        check(image.dpi_horizontal == 2 && image.dpi_vertical == 2,
              "#696 JPEG 2000 scan: the effective DPI is computed, not decoded for", detail);
        check(image.bits_per_pixel == 0 && image.colorspace == 0,
              "#696 JPEG 2000 scan: depth and colour space stay unknown rather than decode the image", detail);
    }
    check(found, "#696 JPEG 2000 scan: the page is a PAGE_IMAGE block");
    const std::string txt = write_one(path, MEGAPDF_WRITE_TEXT);
    check(txt.find("[Page 1 has no text layer: 1 image, 16 \xC3\x97 16 px, 21.6 \xC3\x97 27.9 cm]") != std::string::npos,
          "#696 JPEG 2000 scan: the page note is the same shape as for any other scan", txt);
    megapdf_structure_free(s);
}

void test_image_notes(const std::string& repo, const std::string& generated) {
    // A figure on a page that also has text: named, with both the stored resolution and the
    // size it occupies, in both formats. tiny-font-size.pdf is an all-page image under an
    // invisible OCR text layer, so the page has text AND a figure -- exactly the shape that
    // used to lose the picture.
    const std::string md = write_one(repo + "/structure/tiny-font-size.pdf", MEGAPDF_WRITE_MARKDOWN);
    const std::string txt = write_one(repo + "/structure/tiny-font-size.pdf", MEGAPDF_WRITE_TEXT);
    check(md.find("*[Image: 2 \xC3\x97 2 px, 16.5 \xC3\x97 10.6 cm]*") != std::string::npos,
          "#671 figure note: Markdown names the picture, its pixels and its placed size", md);
    check(txt.find("[Image: 2 \xC3\x97 2 px, 16.5 \xC3\x97 10.6 cm]") != std::string::npos &&
              txt.find("*[Image") == std::string::npos,
          "#671 figure note: the text format writes the same note without the emphasis", txt);

    // A textless page says whether it was scanned or simply empty. These two notes differing is
    // the whole point: they were the same bytes before.
    const std::string scan = write_one(repo + "/structure/scan.pdf", MEGAPDF_WRITE_TEXT);
    const std::string empty = write_one(repo + "/structure/empty-page.pdf", MEGAPDF_WRITE_TEXT);
    check(scan.find("[Page 1 has no text layer: 1 image, 2 \xC3\x97 2 px, 21.6 \xC3\x97 27.9 cm]") != std::string::npos,
          "#671/#677 page-image note: an all-image page names the image it has and the page it fills", scan);
    check(empty.find("[Page 1 has no text layer]") != std::string::npos,
          "#671 page-image note: a page with nothing on it claims no image", empty);
    check(scan != empty, "#671 page-image note: a scanned page and a blank page no longer export alike");

    // megapdf_block_image() itself, which is where a platform consumer would read this rather
    // than by parsing the writer's prose.
    struct Case {
        const char* name;
        std::string path;
        int kind;
        int count;
        bool want_pixels;
    };
    const Case cases[] = {
        {"scan", repo + "/structure/scan.pdf", MEGAPDF_BLOCK_PAGE_IMAGE, 1, true},
        {"empty-page", repo + "/structure/empty-page.pdf", MEGAPDF_BLOCK_PAGE_IMAGE, 0, false},
        {"tiny-font-size", repo + "/structure/tiny-font-size.pdf", MEGAPDF_BLOCK_FIGURE, 1, true},
    };
    for (const Case& c : cases) {
        Doc d(c.path);
        check(d.doc != nullptr, std::string("#671 block_image ") + c.name + ": document opens", c.path);
        if (d.doc == nullptr) continue;
        megapdf_structure* s = megapdf_structure_load(d.doc, 0, megapdf_page_count(d.doc), 0, nullptr);
        check(s != nullptr, std::string("#671 block_image ") + c.name + ": structure loads");
        if (s == nullptr) continue;
        bool found = false;
        const size_t n = megapdf_block_count(s);
        for (size_t i = 0; i < n && !found; i++) {
            megapdf_block b{};
            if (megapdf_block_get(s, i, &b) != MEGAPDF_OK || b.kind != c.kind) continue;
            found = true;
            megapdf_block_image_info image{};
            check(megapdf_block_image(s, i, &image) == MEGAPDF_OK,
                  std::string("#671 block_image ") + c.name + ": the accessor answers");
            check(image.count == c.count, std::string("#671 block_image ") + c.name + ": image count",
                  std::to_string(image.count));
            check((image.pixel_width > 0 && image.pixel_height > 0) == c.want_pixels,
                  std::string("#671 block_image ") + c.name + ": a stored resolution exactly when there is one image",
                  std::to_string(image.pixel_width) + "x" + std::to_string(image.pixel_height));
            // #677: PDFium's own resolution and depth ride along with the pixel size, and are
            // unknown (0) exactly when there is no single image to describe.
            const std::string detail = "dpi " + std::to_string(image.dpi_horizontal) + "x" +
                                       std::to_string(image.dpi_vertical) + ", " +
                                       std::to_string(image.bits_per_pixel) + " bpp, colorspace " +
                                       std::to_string(image.colorspace);
            check((image.dpi_horizontal > 0 && image.dpi_vertical > 0) == c.want_pixels,
                  std::string("#677 block_image ") + c.name + ": an effective DPI exactly when there is one image",
                  detail);
            check((image.bits_per_pixel > 0) == c.want_pixels,
                  std::string("#677 block_image ") + c.name + ": a bit depth exactly when there is one image", detail);
            check(c.want_pixels || (image.colorspace == 0 && image.dpi_horizontal == 0),
                  std::string("#677 block_image ") + c.name + ": no image, no colour space or DPI", detail);
        }
        check(found, std::string("#671 block_image ") + c.name + ": the expected block kind is present");
        // A kind with no picture in it must answer zeroes rather than leak another block's.
        for (size_t i = 0; i < n; i++) {
            megapdf_block b{};
            if (megapdf_block_get(s, i, &b) != MEGAPDF_OK) continue;
            if (b.kind == MEGAPDF_BLOCK_FIGURE || b.kind == MEGAPDF_BLOCK_PAGE_IMAGE) continue;
            megapdf_block_image_info image{};
            megapdf_block_image(s, i, &image);
            if (image.count != 0 || image.pixel_width != 0 || image.pixel_height != 0 || image.dpi_horizontal != 0 ||
                image.dpi_vertical != 0 || image.bits_per_pixel != 0 || image.colorspace != 0) {
                check(false, std::string("#671 block_image ") + c.name + ": a non-picture block answers zeroes",
                      std::to_string(b.kind));
                break;
            }
        }
        megapdf_structure_free(s);
    }

    // #680: a bilevel scan reports 1 bit per pixel -- the strongest "OCR will work here" signal the
    // field exists to carry, and the one value the 8- and 24-bit fixtures above cannot exercise.
    // Both are generated fixtures (tools/gen_test_fixtures.py), a CCITT Group 4 page and a JBIG2
    // generic region, each a page that is one image and nothing else.
    for (const char* name : {"image-ccitt", "image-jbig2"}) {
        Doc d(generated + "/" + name + ".pdf");
        check(d.doc != nullptr, std::string("#680 bilevel ") + name + ": document opens");
        if (d.doc == nullptr) continue;
        megapdf_structure* s = megapdf_structure_load(d.doc, 0, 1, 0, nullptr);
        check(s != nullptr, std::string("#680 bilevel ") + name + ": structure loads");
        if (s == nullptr) continue;
        bool found = false;
        for (size_t i = 0, n = megapdf_block_count(s); i < n && !found; i++) {
            megapdf_block b{};
            if (megapdf_block_get(s, i, &b) != MEGAPDF_OK ||
                (b.kind != MEGAPDF_BLOCK_PAGE_IMAGE && b.kind != MEGAPDF_BLOCK_FIGURE))
                continue;
            megapdf_block_image_info bilevel{};
            check(megapdf_block_image(s, i, &bilevel) == MEGAPDF_OK && bilevel.count == 1,
                  std::string("#680 bilevel ") + name + ": one image", std::to_string(bilevel.count));
            check(bilevel.bits_per_pixel == 1, std::string("#680 bilevel ") + name + ": stored at 1 bit per pixel",
                  std::to_string(bilevel.bits_per_pixel));
            found = true;
        }
        check(found, std::string("#680 bilevel ") + name + ": a picture block is present");
        megapdf_structure_free(s);
    }

    megapdf_block_image_info image{};
    check(megapdf_block_image(nullptr, 0, &image) == MEGAPDF_ERR_ARGUMENT,
          "#671 block_image: a NULL handle is MEGAPDF_ERR_ARGUMENT");
}

// design §2 bar 2 / the issue's own acceptance criterion, restated for the writer's actual
// output rather than the raw block text test_structure_findability() already checks: every
// term SearchParityTests asserts on the #98 schematic (4/6/2 hits for "the") is found the same
// number of times, as a whitespace-normalised substring, in the corresponding page's extracted
// TEXT (split on the default form-feed page separator).
void test_write_text_findability(const std::string& schematic) {
    Doc d(schematic);
    if (!d.doc) { check(false, "write_text findability: schematic opens"); return; }
    const int pages = megapdf_page_count(d.doc);
    megapdf_write_options opt{};
    TextSink sink;
    const int rc = megapdf_write_text(d.doc, 0, pages, MEGAPDF_WRITE_TEXT, &opt, write_to_text_sink, &sink, nullptr);
    check(rc >= 0, "write_text findability: succeeds", std::to_string(rc));
    if (rc < 0) return;

    std::vector<std::string> pages_text;
    {
        std::string cur;
        for (char c : sink.text) {
            if (c == '\f') { pages_text.push_back(cur); cur.clear(); }
            else cur += c;
        }
        pages_text.push_back(cur);
    }
    const int expected[3] = {4, 6, 2};
    for (int p = 0; p < pages && p < 3 && static_cast<size_t>(p) < pages_text.size(); p++) {
        std::string lowered;
        for (unsigned char c : pages_text[static_cast<size_t>(p)]) lowered += static_cast<char>(std::tolower(c));
        std::string norm;
        bool last_space = true;
        for (char c : lowered) {
            const bool is_space = std::isspace(static_cast<unsigned char>(c)) != 0;
            if (is_space) {
                if (!last_space) norm += ' ';
                last_space = true;
            } else {
                norm += c;
                last_space = false;
            }
        }
        int count = 0;
        for (size_t at = norm.find("the"); at != std::string::npos; at = norm.find("the", at + 1)) count++;
        check(count == expected[p], "write_text findability: schematic 'the' count matches SearchParityTests",
              "page " + std::to_string(p + 1) + ": " + std::to_string(count) + " vs " + std::to_string(expected[p]));
    }
}

// --------------------------------------------------------------------------
// megapdf-cli (#355) subprocess tests: exit codes and stderr are the shell's, not the
// writer's, so these run the built binary rather than call megapdf_write_text() directly.
// --------------------------------------------------------------------------

namespace {

struct CliResult {
    int exit_code = -1;
    std::string out;
    std::string err;
};

#if defined(_WIN32)
std::string quote_arg(const std::string& s) {
    std::string out = "\"";
    for (char c : s) {
        if (c == '"') out += '\\';
        out += c;
    }
    out += "\"";
    return out;
}
#else
std::string quote_arg(const std::string& s) {
    std::string out = "'";
    for (char c : s) {
        if (c == '\'') out += "'\\''";
        else out += c;
    }
    out += "'";
    return out;
}
#endif

std::string read_text_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// Runs `cli_path` with `args` (each individually quoted for the platform's shell — none of the
// fixture paths or flags used below need it, but a Windows or corpus path with a space does),
// redirecting stdout/stderr to scratch files in the test binary's own working directory. No
// password is ever an argument here: a caller that needs one writes it to its own temp file
// first and passes --password-file <path>, exactly as a real user would.
CliResult run_cli(const std::string& cli_path, const std::vector<std::string>& args) {
    static int call_count = 0;
    const std::string out_path = "cli_test_stdout_" + std::to_string(call_count) + ".tmp";
    const std::string err_path = "cli_test_stderr_" + std::to_string(call_count) + ".tmp";
    call_count++;

    std::string cmd = quote_arg(cli_path);
    for (const std::string& a : args) cmd += " " + quote_arg(a);
    cmd += " >" + quote_arg(out_path) + " 2>" + quote_arg(err_path);

#if defined(_WIN32)
    // std::system() runs `cmd.exe /c <string>` on Windows, and cmd.exe has a well-known
    // quirk: when a command line STARTS with a quote, it strips only the very first and very
    // last quote character in the whole line before doing anything else, not the pair around
    // the executable's own path -- so "a.exe" "arg" >"out" ends up as one mangled "command
    // name" spanning everything between those two, and cmd.exe reports it as unrecognized
    // (caught by the first real Windows CI run of PR #367). The fix is the same one
    // CreateProcess's own documentation gives for this case: wrap the ENTIRE command line in
    // one more pair of quotes, which cmd.exe then strips as the outermost layer and parses
    // the rest normally.
    cmd = "\"" + cmd + "\"";
#endif
    const int raw = std::system(cmd.c_str());
    CliResult result;
#if defined(_WIN32)
    result.exit_code = raw;
#else
    result.exit_code = (raw != -1 && WIFEXITED(raw)) ? WEXITSTATUS(raw) : -1;
#endif
    result.out = read_text_file(out_path);
    result.err = read_text_file(err_path);
    std::remove(out_path.c_str());
    std::remove(err_path.c_str());
    return result;
}

}  // namespace

// design §3's own bar, restated as an automatic check (#357's issue text, "Tests"): rendering a
// golden through an independent CommonMark implementation (`cmark`) and counting <heading>/
// <item> tags in its XML output proves the writer's escaping never accidentally breaks a real
// block out of its own markup (a stray unescaped '#' or '-' turning a paragraph into a heading
// or list item) or hides a real one (a stray backslash swallowing a marker). `cmark` is a
// tooling dependency (design §3's own named oracle, installed on the Linux leg of
// core-tests.yml), not a core assertion, so a PATH without it skips rather than fails.
namespace {

bool cmark_available() { return run_cli("cmark", {"--version"}).exit_code == 0; }

// Counts opening tags named `tag` in cmark's --to xml output, guarding against a longer tag
// name that merely starts with the same letters (e.g. "heading" inside a hypothetical
// "heading_level" attribute-less tag never occurs in cmark's schema, but this stays exact all
// the same by requiring the character after the name to end the tag or start its attributes).
int count_xml_tag(const std::string& xml, const std::string& tag) {
    int n = 0;
    const std::string needle = "<" + tag;
    for (size_t at = xml.find(needle); at != std::string::npos; at = xml.find(needle, at + needle.size())) {
        const size_t after = at + needle.size();
        if (after < xml.size() && (xml[after] == ' ' || xml[after] == '>' || xml[after] == '\n')) n++;
    }
    return n;
}

}  // namespace

void test_markdown_round_trip(const std::string& name, const std::string& pdf_path, const std::string& expected_dir) {
    if (!cmark_available()) {
        std::printf("markdown round trip: skipped (%s -- cmark not found on PATH)\n", name.c_str());
        return;
    }
    Doc d(pdf_path);
    check(d.doc != nullptr, "markdown round trip " + name + ": document opens", pdf_path);
    if (d.doc == nullptr) return;
    const int pages = megapdf_page_count(d.doc);
    megapdf_structure* s = megapdf_structure_load(d.doc, 0, pages, MEGAPDF_STRUCTURE_DEFAULT, nullptr);
    check(s != nullptr, "markdown round trip " + name + ": structure loads");
    if (s == nullptr) return;
    int expected_headings = 0, expected_items = 0;
    const size_t n = megapdf_block_count(s);
    for (size_t i = 0; i < n; i++) {
        megapdf_block b{};
        if (megapdf_block_get(s, i, &b) != MEGAPDF_OK) continue;
        if (b.kind == MEGAPDF_BLOCK_HEADING) expected_headings++;
        if (b.kind != MEGAPDF_BLOCK_LIST_ITEM) continue;
        // #841: a lettered or roman item ("a)", "iv.") is a paragraph in Markdown. A letter with
        // nothing after it is a symbol font's bullet (#664), which is a list item.
        const std::string marker = block_text_ascii(s, i, MEGAPDF_BLOCK_MARKER);
        const bool lettered = marker.size() > 1 && std::any_of(marker.begin(), marker.end(), [](char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        });
        if (!lettered) expected_items++;
    }
    megapdf_structure_free(s);

    const std::string golden_path = expected_dir + "/" + name + ".md";
    CliResult r = run_cli("cmark", {golden_path, "--to", "xml"});
    check(r.exit_code == 0, "markdown round trip " + name + ": cmark parses the golden", golden_path);
    if (r.exit_code != 0) return;
    const int got_headings = count_xml_tag(r.out, "heading");
    const int got_items = count_xml_tag(r.out, "item");
    check(got_headings == expected_headings,
          "markdown round trip " + name + ": cmark heading count matches the block count",
          std::to_string(got_headings) + " vs " + std::to_string(expected_headings));
    check(got_items == expected_items,
          "markdown round trip " + name + ": cmark list-item count matches the block count",
          std::to_string(got_items) + " vs " + std::to_string(expected_items));
    // #904: an item indented further than its place in the list is a code block.
    check(count_xml_tag(r.out, "code_block") == 0, "markdown round trip " + name + ": nothing reads as code", r.out);
    // #842: a marker the reader does not take for one is shown as asterisks. None of these
    // documents has an asterisk of its own.
    check(r.out.find('*') == std::string::npos, "markdown round trip " + name + ": no asterisk is left as text", r.out);
}

void test_markdown_round_trips(const std::string& repo, const std::string& expected_dir) {
    struct Case {
        const char* name;
        std::string path;
    };
    const Case cases[] = {
        {"columns", repo + "/structure/columns.pdf"},     {"furniture", repo + "/structure/furniture.pdf"},
        {"lists", repo + "/structure/lists.pdf"},          {"headings", repo + "/structure/headings.pdf"},
        {"symbol-bullets", repo + "/structure/symbol-bullets.pdf"},
        {"symbol-bullets-document", repo + "/structure/symbol-bullets-document.pdf"},
        {"tabular-headings", repo + "/structure/tabular-headings.pdf"},
        {"xobject-text", repo + "/structure/xobject-text.pdf"}, {"scan", repo + "/structure/scan.pdf"},
        {"empty-page", repo + "/structure/empty-page.pdf"},   // #671, next to scan.pdf
        {"mixed", repo + "/structure/mixed.pdf"},
        // #358 / #382 (test_structure_goldens' comment on these three).
        {"tagged", repo + "/structure/tagged.pdf"},        {"tagged-wrong", repo + "/structure/tagged-wrong.pdf"},
        {"tiny-font-size", repo + "/structure/tiny-font-size.pdf"},
        {"styled-run-edges", repo + "/structure/styled-run-edges.pdf"},   // #842
        {"hanging-markers", repo + "/structure/hanging-markers.pdf"},     // #836
        {"page-number-in-body", repo + "/structure/page-number-in-body.pdf"},
        {"page-number-tagged", repo + "/structure/page-number-tagged.pdf"},
        {"page-totals", repo + "/structure/page-totals.pdf"},
        {"hyphen-accented", repo + "/structure/hyphen-accented.pdf"},     // #756
        {"jurat", repo + "/structure/jurat.pdf"},                         // #843
        {"heavy-weight-names", repo + "/structure/heavy-weight-names.pdf"},   // #878
    };
    for (const Case& c : cases) test_markdown_round_trip(c.name, c.path, expected_dir);
}

// A basic end-to-end sanity check: `megapdf-cli extract fixture.pdf` from a plain shell works
// and its stdout is exactly what megapdf_write_text() itself returns for the same document —
// i.e. the CLI is a thin, faithful shell over the writer, as designed.
void test_cli_smoke(const std::string& fixtures, const std::string& cli_path) {
    const std::string pdf = fixtures + "/fixture.pdf";
    Doc d(pdf);
    check(d.doc != nullptr, "cli smoke: fixture.pdf opens directly (sanity)", pdf);
    megapdf_write_options opt{};
    TextSink sink;
    if (d.doc != nullptr) {
        megapdf_write_text(d.doc, 0, megapdf_page_count(d.doc), MEGAPDF_WRITE_TEXT, &opt, write_to_text_sink, &sink,
                           nullptr);
    }
    CliResult r = run_cli(cli_path, {"extract", pdf, "--quiet"});
    check(r.exit_code == 0, "cli smoke: extract exits 0 on a plain fixture", std::to_string(r.exit_code));
    check(r.out == sink.text, "cli smoke: stdout matches megapdf_write_text()'s own output exactly");

    CliResult ver = run_cli(cli_path, {"--version"});
    check(ver.exit_code == 0, "cli smoke: --version exits 0", std::to_string(ver.exit_code));
    check(!ver.out.empty(), "cli smoke: --version prints something");

    CliResult help = run_cli(cli_path, {"--help"});
    check(help.exit_code == 0, "cli smoke: --help exits 0", std::to_string(help.exit_code));

    CliResult missing = run_cli(cli_path, {"extract", fixtures + "/does-not-exist.pdf"});
    check(missing.exit_code == 2, "cli smoke: a missing file exits 2", std::to_string(missing.exit_code));

    CliResult usage = run_cli(cli_path, {"extract"});
    check(usage.exit_code == 1, "cli smoke: extract with no path is a usage error (exit 1)",
          std::to_string(usage.exit_code));
}

// megapdf-cli pages (#174): the shipped binary over contract 10 — a rotate, a delete and a
// move saved through its write-whole, read-back, rename path, and an extract written by the
// core; each output opened again and read back.
void test_cli_pages(const std::string& fixtures, const std::string& cli_path) {
    const std::string pdf = fixtures + "/fixture.pdf";
    const std::string out = "cli_pages_out.pdf";
    std::remove(out.c_str());

    CliResult r = run_cli(cli_path, {"pages", pdf, "--out", out, "--rotate", "1:1", "--quiet"});
    check(r.exit_code == 0, "cli pages: rotate exits 0", std::to_string(r.exit_code) + " " + r.err);
    {
        Doc d(out);
        check(d.doc != nullptr && megapdf_page_count(d.doc) == 2 && megapdf_page_rotation(d.doc, 0) == 1 && megapdf_page_rotation(d.doc, 1) == 0,
              "cli pages: the rotated document reads back with page 1 turned");
    }
    r = run_cli(cli_path, {"pages", pdf, "--out", out, "--delete", "1", "--quiet"});
    check(r.exit_code == 0, "cli pages: delete exits 0", std::to_string(r.exit_code) + " " + r.err);
    {
        Doc d(out);
        check(d.doc != nullptr && megapdf_page_count(d.doc) == 1, "cli pages: one page after the delete");
    }
    r = run_cli(cli_path, {"pages", pdf, "--out", out, "--move", "2:1", "--blank", "3:200x300", "--quiet"});
    check(r.exit_code == 0, "cli pages: move and blank exit 0", std::to_string(r.exit_code) + " " + r.err);
    {
        Doc d(out);
        Page moved(d.doc, 0);
        Page blank(d.doc, 2);
        check(d.doc != nullptr && megapdf_page_count(d.doc) == 3 && index_of_text(moved.page, "Page 2") >= 0,
              "cli pages: the second page is first after the move");
        check(close_to(megapdf_page_width(blank.page), 200) && close_to(megapdf_page_height(blank.page), 300), "cli pages: the blank page is 200 x 300");
    }
    r = run_cli(cli_path, {"pages", pdf, "--out", out, "--import", fixtures + "/forms.pdf@1", "--extract", "1,3", "--quiet"});
    check(r.exit_code == 0, "cli pages: import then extract exits 0", std::to_string(r.exit_code) + " " + r.err);
    {
        Doc d(out);
        Page first(d.doc, 0);
        check(d.doc != nullptr && megapdf_page_count(d.doc) == 2 && field_shots(first.page).size() == 1,
              "cli pages: the extract's first page is the imported form page");
    }
    r = run_cli(cli_path, {"pages", pdf, "--out", out, "--delete", "1-2", "--quiet"});
    check(r.exit_code == 9, "cli pages: deleting every page is refused by the engine (exit 9)", std::to_string(r.exit_code));
    r = run_cli(cli_path, {"pages", pdf, "--out", out, "--move", "5:1", "--quiet"});
    check(r.exit_code == 1, "cli pages: a page past the end is a usage error", std::to_string(r.exit_code));
    r = run_cli(cli_path, {"pages", pdf, "--rotate", "1:1"});
    check(r.exit_code == 1, "cli pages: no --out is a usage error", std::to_string(r.exit_code));
    r = run_cli(cli_path, {"pages", fixtures + "/does-not-exist.pdf", "--out", out, "--rotate", "1:1"});
    check(r.exit_code == 2, "cli pages: a missing file exits 2", std::to_string(r.exit_code));
    std::remove(out.c_str());
}

// #443: a document whose page tree opens and whose page count PDFium never validates against
// Kids actually resolving (megapdf_page_count() just reads /Count) can still fail to load one
// of its pages -- exactly what tools/structure-check calls "result=format" for a document that
// opened fine. fixture.pdf's own Kids array ("/Kids [<page1> 0 R <page2> 0 R]",
// tools/gen_test_fixtures.py) is mutated with a same-length substitution -- test_structure_
// tagged_mutations' own technique, so every other byte, and so the whole xref table, stays
// exactly where it was: the second Kid is repointed at an object number nothing in the file
// defines. megapdf_open_file() still succeeds and megapdf_page_count() still says 2 (both read
// straight off bytes this edit never touches), but there is nothing for megapdf_load_page(1)
// to load. Before #443, megapdf-cli extract mapped that into exit 7 ("--out could not be
// written") and printed "internal error extracting <path>" even though no --out was ever named
// on the command line -- a code that invocation cannot have produced, and the exact gate
// failure #443 fixes (structure-battery.sh --cli's "cli bad exit codes" measure).
void test_cli_unreadable_document(const std::string& fixtures, const std::string& cli_path) {
    std::vector<unsigned char> pdf = read_file(fixtures + "/fixture.pdf");
    check(!pdf.empty(), "cli unreadable document: fixture.pdf reads");
    if (pdf.empty()) return;
    std::string text(pdf.begin(), pdf.end());

    const std::string needle = "/Kids [";
    const size_t kids_at = text.find(needle);
    check(kids_at != std::string::npos, "cli unreadable document: fixture.pdf has a /Kids array");
    if (kids_at == std::string::npos) return;
    size_t at = kids_at + needle.size();
    while (at < text.size() && text[at] != ' ') at++;   // past the first Kid's digits (left alone)
    at++;                                                // the space before its "0 R"
    check(text.compare(at, 3, "0 R") == 0, "cli unreadable document: fixture.pdf's Kids shape is as expected",
          text.substr(kids_at, 40));
    if (text.compare(at, 3, "0 R") != 0) return;
    at += 4;   // "0 R "; `at` now sits on the second Kid's first digit
    const size_t second_start = at;
    size_t second_end = second_start;
    while (second_end < text.size() && text[second_end] >= '0' && text[second_end] <= '9') second_end++;
    const size_t digits = second_end - second_start;
    check(digits > 0, "cli unreadable document: fixture.pdf's second Kid is a number");
    if (digits == 0) return;
    // Same digit width, so the file's length -- and every byte after this point, including the
    // whole xref table -- is unchanged; a run of '9's is past any object number this tiny a
    // fixture ever reaches, so it can only be a dangling reference.
    text.replace(second_start, digits, std::string(digits, '9'));

    const std::string broken_path = "cli_test_unreadable.tmp.pdf";
    {
        std::ofstream out(broken_path, std::ios::binary);
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
    }

    // Confirm the corruption is what this test thinks it is, through the API directly, before
    // trusting the CLI subprocess's exit code to it.
    {
        Doc d(broken_path);
        check(d.doc != nullptr, "cli unreadable document: the mutated file still opens");
        check(d.doc != nullptr && megapdf_page_count(d.doc) == 2, "cli unreadable document: it still reports 2 pages",
              d.doc != nullptr ? std::to_string(megapdf_page_count(d.doc)) : "");
        if (d.doc != nullptr) {
            megapdf_page* p0 = megapdf_load_page(d.doc, 0);
            check(p0 != nullptr, "cli unreadable document: page 1 (untouched) still loads");
            megapdf_close_page(p0);
            megapdf_page* p1 = megapdf_load_page(d.doc, 1);
            check(p1 == nullptr, "cli unreadable document: page 2 (the mutated Kid) does not load");
            megapdf_close_page(p1);
        }
    }

    CliResult r = run_cli(cli_path, {"extract", broken_path, "--quiet"});
    std::remove(broken_path.c_str());
    check(r.exit_code == 2, "cli unreadable document: extract exits 2, not 7 (#443)",
          "exit " + std::to_string(r.exit_code) + ", stderr: " + r.err);
    check(r.err.find("--out") == std::string::npos,
          "cli unreadable document: stderr never blames --out, which was never given", r.err);
    check(r.err.find("internal error") == std::string::npos,
          "cli unreadable document: stderr says what really happened, not \"internal error\"", r.err);
    check(r.out.empty(), "cli unreadable document: nothing is written to stdout on this failure", r.out);
}

// Password handling (#355, design §6): the encrypted fixture opens with --password-file and
// fails with exit 3 without one; the password never appears on argv (run_cli's own comment).
// remove-aes-256.pdf is secure-source.pdf (#241's richer fixture — two pages, a filled text
// field, a checked checkbox, two annotations) encrypted by tools/gen_security_fixtures.sh,
// whose own committed table names this exact password as test data, same as
// core_tests.cpp's other security tests (test_protected_save()) already hardcode it.
void test_cli_password(const std::string& security_dir, const std::string& cli_path) {
    const std::string pdf = security_dir + "/remove-aes-256.pdf";

    CliResult without = run_cli(cli_path, {"extract", pdf, "--quiet"});
    check(without.exit_code == 3, "cli password: encrypted fixture without a password exits 3",
          std::to_string(without.exit_code));

    const std::string pw_path = "cli_test_password.tmp";
    {
        std::ofstream pw(pw_path, std::ios::binary);
        pw << "u-remove-a256\n";
    }
    CliResult with = run_cli(cli_path, {"extract", pdf, "--password-file", pw_path, "--all-fields", "--quiet"});
    std::remove(pw_path.c_str());
    check(with.exit_code == 0, "cli password: encrypted fixture opens with --password-file",
          std::to_string(with.exit_code));
    check(with.out.find("fullname: Ada Lovelace") != std::string::npos,
          "cli password: secure-source's filled text field prints \"name: value\"", with.out);
    check(with.out.find("[x] agree") != std::string::npos,
          "cli password: secure-source's checked box prints \"[x] name\"", with.out);
}

// scan.pdf and mixed.pdf (design §5/§6): a page with no text layer never silences the run —
// it gets a stderr note and a placeholder line — and --strict is the only thing that turns a
// textless page into a failing exit code.
void test_cli_scan_mixed(const std::string& repo, const std::string& cli_path) {
    CliResult scan = run_cli(cli_path, {"extract", repo + "/structure/scan.pdf"});
    check(scan.exit_code == 5, "cli scan/mixed: scan.pdf exits 5 (no text on any requested page)",
          std::to_string(scan.exit_code));
    check(scan.err.find("no text layer on 1 of 1 pages; MegaPDF does not do OCR") != std::string::npos,
          "cli scan/mixed: scan.pdf prints the no-OCR stderr note", scan.err);

    CliResult mixed = run_cli(cli_path, {"extract", repo + "/structure/mixed.pdf"});
    check(mixed.exit_code == 0, "cli scan/mixed: mixed.pdf exits 0 without --strict",
          std::to_string(mixed.exit_code));

    CliResult mixed_strict = run_cli(cli_path, {"extract", repo + "/structure/mixed.pdf", "--strict"});
    check(mixed_strict.exit_code == 6, "cli scan/mixed: mixed.pdf exits 6 with --strict",
          std::to_string(mixed_strict.exit_code));

    // #671: this file's exit code and its per-page notes are read back out of the text the
    // writer produced (see megapdf_cli.cpp's header comment on why), so a change to the wording
    // of the PAGE_IMAGE placeholder silently turns exit 5 into exit 0 and drops every stderr
    // note. That is exactly what #671's first cut did, and nothing failed until the binary was
    // run. The checks above pass for scan.pdf's note; these pin the two tails it can now carry.
    CliResult empty_page = run_cli(cli_path, {"extract", repo + "/structure/empty-page.pdf"});
    check(empty_page.exit_code == 5, "cli scan/mixed: #671 a blank page still exits 5",
          std::to_string(empty_page.exit_code));
    check(empty_page.err.find("no text layer on 1 of 1 pages") != std::string::npos,
          "cli scan/mixed: #671 a blank page still prints the per-run stderr note", empty_page.err);
    check(scan.err.find("page 1: no text layer") != std::string::npos,
          "cli scan/mixed: #671 an image-naming note still produces the per-page note", scan.err);
    // mixed.pdf's page 2 is the image-naming form, and it is page 2 of 3: the note has to be
    // located, and its page number read out of it, for either of these to be right. (scan.pdf
    // cannot test --strict: every page of it is textless, so exit 5 outranks --strict's 6.)
    check(mixed.err.find("page 2: no text layer") != std::string::npos,
          "cli scan/mixed: #671 the page number is still read out of an image-naming note", mixed.err);
}

// #357: `--format md` is the same thin shell over megapdf_write_text() the txt path already is
// (test_cli_smoke's own check, restated for MEGAPDF_WRITE_MARKDOWN).
void test_cli_markdown_smoke(const std::string& fixtures, const std::string& cli_path) {
    const std::string pdf = fixtures + "/structure/headings.pdf";
    Doc d(pdf);
    check(d.doc != nullptr, "cli markdown smoke: headings.pdf opens directly (sanity)", pdf);
    megapdf_write_options opt{};
    TextSink sink;
    if (d.doc != nullptr) {
        megapdf_write_text(d.doc, 0, megapdf_page_count(d.doc), MEGAPDF_WRITE_MARKDOWN, &opt, write_to_text_sink,
                           &sink, nullptr);
    }
    CliResult r = run_cli(cli_path, {"extract", pdf, "--format", "md", "--quiet"});
    check(r.exit_code == 0, "cli markdown smoke: extract --format md exits 0", std::to_string(r.exit_code));
    check(r.out == sink.text, "cli markdown smoke: stdout matches megapdf_write_text()'s own Markdown exactly");

    CliResult bad = run_cli(cli_path, {"extract", pdf, "--format", "rtf"});
    check(bad.exit_code == 1, "cli markdown smoke: an unknown --format is a usage error (exit 1)",
          std::to_string(bad.exit_code));
}

// --------------------------------------------------------------------------
// Contract 10 (#174): page tools. Each operation on the generated fixtures, then a save,
// a reopen and a read-back; a rotated page renders rotated; a moved page keeps its fields;
// an import keeps the other file's fonts and renames a clashing field; an extract reads
// back through the file open and is kept for CI's qpdf --check.

namespace pages {

std::vector<unsigned char> render_at(const megapdf_page* page, int w, int h) {
    std::vector<unsigned char> px(static_cast<size_t>(w) * h * 4, 0);
    check(megapdf_render(page, px.data(), w, h, w * 4, MEGAPDF_RENDER_BGRA) == MEGAPDF_OK, "pages: a render returns OK");
    return px;
}

// The bounding box of every non-white pixel: left, top, right, bottom in pixels, or all -1.
struct InkBox { int l = -1, t = -1, r = -1, b = -1; };

InkBox ink_box(const std::vector<unsigned char>& px, int w, int h) {
    InkBox box;
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            const unsigned char* q = &px[(static_cast<size_t>(y) * w + x) * 4];
            if (q[0] > 240 && q[1] > 240 && q[2] > 240) continue;
            if (box.l < 0 || x < box.l) box.l = x;
            if (box.r < 0 || x > box.r) box.r = x;
            if (box.t < 0 || y < box.t) box.t = y;
            if (box.b < 0 || y > box.b) box.b = y;
        }
    }
    return box;
}

std::string box_str(const InkBox& b) {
    return "(" + std::to_string(b.l) + "," + std::to_string(b.t) + ")-(" + std::to_string(b.r) + "," + std::to_string(b.b) + ")";
}

// Pixels of two same-sized renders that differ by more than 60 across the channels.
size_t differing(const std::vector<unsigned char>& a, const std::vector<unsigned char>& b) {
    size_t n = 0;
    for (size_t i = 0; i + 3 < a.size() && i + 3 < b.size(); i += 4) {
        const int d = std::abs(a[i] - b[i]) + std::abs(a[i + 1] - b[i + 1]) + std::abs(a[i + 2] - b[i + 2]);
        if (d > 60) n++;
    }
    return n;
}

// Every run's text on the page, in object order — the page's identity for these tests.
std::vector<U16> texts_of(const megapdf_page* page) {
    std::vector<U16> out;
    for (const RunShot& r : run_shots(page)) out.push_back(r.text);
    return out;
}

std::vector<U16> fonts_of(const megapdf_page* page) {
    std::vector<U16> out;
    megapdf_text* t = megapdf_text_load(page, MEGAPDF_TEXT_ALL);
    for (size_t i = 0; i < megapdf_text_run_count(t); i++) out.push_back(run_string(t, i, MEGAPDF_TEXT_RUN_FONT));
    megapdf_text_free(t);
    return out;
}

std::vector<U16> field_names(const megapdf_page* page) {
    std::vector<U16> out;
    for (const FieldShot& f : field_shots(page)) out.push_back(f.name);
    return out;
}

std::string names_str(const std::vector<U16>& names) {
    std::string s;
    for (const U16& n : names) s += (s.empty() ? "" : ", ") + show(n);
    return s.empty() ? "(none)" : s;
}

std::string shots_str(const std::vector<FieldShot>& shots) {
    std::string s;
    for (const FieldShot& f : shots)
        s += (s.empty() ? "" : "; ") + show(f.name) + "=" + show(f.value) + " kind " + std::to_string(f.kind) + (f.checked ? " checked" : "");
    return s.empty() ? "(none)" : s;
}

// A one-page form whose two text widgets are kids of a parent field "person": the
// top-level name lives on the parent dictionary, not on the widgets, which is the
// shape megapdf_pages_import's clash rename has to walk up to.
std::vector<unsigned char> parent_fields_pdf() {
    std::string pdf = "%PDF-1.4\n";
    std::vector<size_t> offsets;
    auto add = [&](const std::string& body) { offsets.push_back(pdf.size()); pdf += std::to_string(offsets.size()) + " 0 obj\n" + body + "\nendobj\n"; };
    auto stream = [](const std::string& dict, const std::string& body) {
        return "<< " + dict + " /Length " + std::to_string(body.size()) + " >>\nstream\n" + body + "\nendstream";
    };
    add("<< /Type /Catalog /Pages 2 0 R /AcroForm << /Fields [6 0 R] /DA (/Helv 0 Tf 0 g) /DR << /Font << /Helv 4 0 R >> >> >> >>");
    add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Resources << /Font << /F1 4 0 R >> >> /Contents 5 0 R "
        "/Annots [7 0 R 8 0 R] >>");
    add("<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>");
    add(stream("", "BT /F1 14 Tf 72 720 Td (Two fields under one parent) Tj ET"));
    add("<< /FT /Tx /T (person) /Kids [7 0 R 8 0 R] >>");
    add("<< /Type /Annot /Subtype /Widget /Parent 6 0 R /T (first) /V (Ada) /DA (/Helv 12 Tf 0 g) /Rect [100 600 300 620] /F 4 /P 3 0 R "
        "/AP << /N 9 0 R >> >>");
    add("<< /Type /Annot /Subtype /Widget /Parent 6 0 R /T (last) /V (Lovelace) /DA (/Helv 12 Tf 0 g) /Rect [100 560 300 580] /F 4 /P 3 0 R "
        "/AP << /N 10 0 R >> >>");
    add(stream("/Type /XObject /Subtype /Form /BBox [0 0 200 20] /Resources << /Font << /Helv 4 0 R >> >>",
               "0.13 G 1 w 0.5 0.5 199 19 re S BT /Helv 12 Tf 0 g 2 5 Td (Ada) Tj ET"));
    add(stream("/Type /XObject /Subtype /Form /BBox [0 0 200 20] /Resources << /Font << /Helv 4 0 R >> >>",
               "0.13 G 1 w 0.5 0.5 199 19 re S BT /Helv 12 Tf 0 g 2 5 Td (Lovelace) Tj ET"));
    const size_t xref = pdf.size();
    pdf += "xref\n0 " + std::to_string(offsets.size() + 1) + "\n0000000000 65535 f \n";
    for (size_t off : offsets) { char line[32]; std::snprintf(line, sizeof line, "%010zu 00000 n \n", off); pdf += line; }
    pdf += "trailer\n<< /Size " + std::to_string(offsets.size() + 1) + " /Root 1 0 R >>\nstartxref\n" + std::to_string(xref) + "\n%%EOF\n";
    return std::vector<unsigned char>(pdf.begin(), pdf.end());
}

bool contains(const std::vector<unsigned char>& bytes, const char* needle) {
    return std::search(bytes.begin(), bytes.end(), needle, needle + std::strlen(needle)) != bytes.end();
}

}  // namespace pages

void test_page_tools(const std::string& fixtures, const std::string& repo_fixtures, const std::string& security_fixtures) {
    using namespace pages;
    namespace fs = std::filesystem;
    std::error_code ec;
#if defined(_WIN32)
    const long long pid = static_cast<long long>(_getpid());
#else
    const long long pid = static_cast<long long>(getpid());
#endif
    const fs::path dir = fs::temp_directory_path(ec) / ("megapdf-core-pages-" + std::to_string(pid));
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    check(!ec, "pages: a scratch folder", ec.message());
    auto utf8 = [](const fs::path& path) { return path.u8string(); };
    auto write = [](const fs::path& path, const std::vector<unsigned char>& bytes) {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    };
    const std::string fixture_path = fixtures + "/fixture.pdf";
    const std::string forms_path = fixtures + "/forms.pdf";
    const std::string formtext_path = fixtures + "/formtext.pdf";
    const std::string subset_path = repo_fixtures + "/subset-font.pdf";

    // Bad handles and indices: a status, never a crash.
    {
        check(megapdf_page_index(nullptr) == -1, "pages: the index of a NULL page is -1");
        check(megapdf_page_rotation(nullptr, 0) == MEGAPDF_ERR_ARGUMENT, "pages: rotation of a NULL document");
        check(megapdf_page_rotate(nullptr, 0, 1) == MEGAPDF_ERR_ARGUMENT, "pages: rotate on a NULL document");
        check(megapdf_page_delete(nullptr, 0, nullptr) == MEGAPDF_ERR_ARGUMENT, "pages: delete on a NULL document");
        check(megapdf_page_restore(nullptr, nullptr, 0) == MEGAPDF_ERR_ARGUMENT, "pages: restore of nothing");
        check(megapdf_page_move(nullptr, 0, 1) == MEGAPDF_ERR_ARGUMENT, "pages: move on a NULL document");
        check(megapdf_page_insert_blank(nullptr, 0, 100, 100) == MEGAPDF_ERR_ARGUMENT, "pages: blank on a NULL document");
        check(megapdf_pages_import(nullptr, "x.pdf", nullptr, nullptr, 0, 0, nullptr) == MEGAPDF_ERR_ARGUMENT, "pages: import into a NULL document");
        check(megapdf_pages_extract(nullptr, nullptr, 0, "x.pdf", nullptr) == MEGAPDF_ERR_ARGUMENT, "pages: extract from a NULL document");
        megapdf_discard_removed_page(nullptr);
        Doc d(fixture_path);
        if (!d.doc) { check(false, "pages: fixture.pdf opens"); return; }
        check(megapdf_page_rotation(d.doc, 2) == MEGAPDF_ERR_ARGUMENT && megapdf_page_rotation(d.doc, -1) == MEGAPDF_ERR_ARGUMENT,
              "pages: rotation of a page that is not there");
        check(megapdf_page_rotate(d.doc, 2, 1) == MEGAPDF_ERR_ARGUMENT, "pages: rotating a page that is not there");
        check(megapdf_page_delete(d.doc, 2, nullptr) == MEGAPDF_ERR_ARGUMENT, "pages: deleting a page that is not there");
        check(megapdf_page_move(d.doc, 0, 2) == MEGAPDF_ERR_ARGUMENT && megapdf_page_move(d.doc, 2, 0) == MEGAPDF_ERR_ARGUMENT,
              "pages: moving to or from a page that is not there");
        check(megapdf_page_insert_blank(d.doc, 3, 100, 100) == MEGAPDF_ERR_ARGUMENT, "pages: a blank page past the end");
        check(megapdf_page_insert_blank(d.doc, 0, 0, 100) == MEGAPDF_ERR_ARGUMENT, "pages: a blank page with no width");
        const int bad = 5;
        check(megapdf_pages_extract(d.doc, &bad, 1, utf8(dir / "bad.pdf").c_str(), nullptr) == MEGAPDF_ERR_ARGUMENT,
              "pages: extracting a page that is not there");
        check(megapdf_pages_extract(d.doc, nullptr, 0, "", nullptr) == MEGAPDF_ERR_ARGUMENT, "pages: extracting to no path");
        check(megapdf_pages_import(d.doc, utf8(dir / "missing.pdf").c_str(), nullptr, nullptr, 0, 0, nullptr) == MEGAPDF_ERR_FILE,
              "pages: importing from a file that is not there", megapdf_last_error_message());
        check(megapdf_pages_import(d.doc, forms_path.c_str(), nullptr, &bad, 1, 0, nullptr) == MEGAPDF_ERR_ARGUMENT,
              "pages: importing a page the other file does not have");
        check(megapdf_pages_import(d.doc, forms_path.c_str(), nullptr, nullptr, 0, 3, nullptr) == MEGAPDF_ERR_ARGUMENT,
              "pages: importing past the end");
        check(megapdf_page_count(d.doc) == 2, "pages: the refusals changed nothing");
    }

    // Rotate: /Rotate changes, the size and the render follow, the content does not move.
    {
        Doc d(fixture_path);
        Page p0(d.doc, 0);
        if (!p0.page) { check(false, "pages: fixture.pdf page 0 loads"); return; }
        check(megapdf_page_rotation(d.doc, 0) == 0 && megapdf_page_rotation(d.doc, 1) == 0, "pages: fixture.pdf pages start unrotated");
        const auto upright = render_at(p0.page, 612, 792);
        const InkBox was = ink_box(upright, 612, 792);
        const auto texts_before = texts_of(p0.page);
        check(megapdf_page_rotate(d.doc, 0, 1) == MEGAPDF_OK, "pages: a quarter turn clockwise", megapdf_last_error_message());
        check(megapdf_page_rotation(d.doc, 0) == 1, "pages: the rotation reads back as 1", std::to_string(megapdf_page_rotation(d.doc, 0)));
        check(close_to(megapdf_page_width(p0.page), 792) && close_to(megapdf_page_height(p0.page), 612),
              "pages: the open handle answers the rotated size",
              std::to_string(megapdf_page_width(p0.page)) + "x" + std::to_string(megapdf_page_height(p0.page)));
        // A 90° clockwise turn takes a pixel at (x, y) of the 612 × 792 render to (791 - y, x) of the
        // 792 × 612 one; the ink's bounding box must land where that says, within a pixel or two.
        const auto turned = render_at(p0.page, 792, 612);
        const InkBox now = ink_box(turned, 792, 612);
        const InkBox want{791 - was.b, was.l, 791 - was.t, was.r};
        check(std::abs(now.l - want.l) <= 2 && std::abs(now.t - want.t) <= 2 && std::abs(now.r - want.r) <= 2 && std::abs(now.b - want.b) <= 2,
              "pages: the rotated page renders rotated", "ink " + box_str(now) + " wanted " + box_str(want));
        check(texts_of(p0.page) == texts_before, "pages: rotating rewrites no content");
        check(megapdf_page_rotate(d.doc, 0, -1) == MEGAPDF_OK && megapdf_page_rotation(d.doc, 0) == 0, "pages: a turn back");
        check(megapdf_page_rotate(d.doc, 0, 5) == MEGAPDF_OK && megapdf_page_rotation(d.doc, 0) == 1, "pages: five quarter turns is one");
        check(megapdf_page_rotate(d.doc, 0, 0) == MEGAPDF_OK && megapdf_page_rotation(d.doc, 0) == 1, "pages: no turns is fine");
        check(megapdf_page_rotate(d.doc, 1, 2) == MEGAPDF_OK && megapdf_page_rotation(d.doc, 1) == 2,
              "pages: a page with no open handle rotates too");
        {
            Page p1(d.doc, 1);
            check(close_to(megapdf_page_width(p1.page), 612) && close_to(megapdf_page_height(p1.page), 792),
                  "pages: a half turn keeps the page's size");
        }
        const auto saved = save_bytes(d.doc, "pages-rotate");
        OpenDoc again(saved);
        check(again.doc != nullptr && megapdf_page_rotation(again.doc, 0) == 1 && megapdf_page_rotation(again.doc, 1) == 2,
              "pages: rotations survive a save and reopen");
        Page q0(again.doc, 0);
        check(close_to(megapdf_page_width(q0.page), 792) && close_to(megapdf_page_height(q0.page), 612),
              "pages: the reopened page is rotated");
        check(texts_of(q0.page) == texts_before, "pages: the reopened page has its text");
    }

    // Delete and restore: the page comes back as it was, the handles follow their pages,
    // and a page deleted for good is not in the saved file.
    {
        Doc d(fixture_path);
        Page p0(d.doc, 0);
        Page p1(d.doc, 1);
        if (!p0.page || !p1.page) { check(false, "pages: fixture.pdf pages load"); return; }
        const auto r0 = render_at(p0.page, 612, 792);
        const auto t0 = texts_of(p0.page);
        const auto t1 = texts_of(p1.page);
        check(!t0.empty() && !t1.empty() && t0 != t1, "pages: fixture.pdf's two pages read differently");
        const auto full = save_bytes(d.doc, "pages-delete");
        megapdf_removed_page* removed = nullptr;
        check(megapdf_page_delete(d.doc, 0, &removed) == MEGAPDF_OK && removed != nullptr, "pages: page 0 is deleted, kept for an undo",
              megapdf_last_error_message());
        check(megapdf_page_count(d.doc) == 1, "pages: one page left", std::to_string(megapdf_page_count(d.doc)));
        check(megapdf_page_index(p1.page) == 0, "pages: the handle on page 1 now says 0", std::to_string(megapdf_page_index(p1.page)));
        check(megapdf_page_index(p0.page) == -1, "pages: the handle on the deleted page says -1", std::to_string(megapdf_page_index(p0.page)));
        check(texts_of(p1.page) == t1, "pages: the remaining page reads as page 1 did");
        std::vector<unsigned char> px(612 * 792 * 4, 0);
        check(megapdf_render(p0.page, px.data(), 612, 792, 612 * 4, MEGAPDF_RENDER_BGRA) == MEGAPDF_OK,
              "pages: a handle on a deleted page still renders");
        {
            Page now0(d.doc, 0);
            check(texts_of(now0.page) == t1, "pages: loading page 0 now gives what was page 1");
        }
        check(megapdf_page_restore(d.doc, removed, 2) == MEGAPDF_ERR_ARGUMENT, "pages: restoring past the end is refused");
        check(megapdf_page_restore(d.doc, removed, 0) == MEGAPDF_OK, "pages: the page is put back at 0", megapdf_last_error_message());
        check(megapdf_page_count(d.doc) == 2, "pages: two pages again");
        check(megapdf_page_index(p1.page) == 1, "pages: the handle on page 1 says 1 again");
        {
            Page back(d.doc, 0);
            check(texts_of(back.page) == t0, "pages: the restored page has its text");
            const auto r = render_at(back.page, 612, 792);
            const size_t diff = differing(r, r0);
            check(diff == 0, "pages: the restored page renders as it did", std::to_string(diff) + " pixels differ");
        }
        const auto saved = save_bytes(d.doc, "pages-delete");
        {
            OpenDoc again(saved);
            check(again.doc != nullptr && megapdf_page_count(again.doc) == 2, "pages: delete and undo, saved and reopened: two pages");
            Page q0(again.doc, 0);
            Page q1(again.doc, 1);
            check(texts_of(q0.page) == t0 && texts_of(q1.page) == t1, "pages: delete and undo, saved and reopened: the pages read as before");
        }
        // Gone for good: the saved file is smaller, since the page's objects are not reached.
        check(megapdf_page_delete(d.doc, 1, nullptr) == MEGAPDF_OK && megapdf_page_count(d.doc) == 1, "pages: page 1 is deleted for good");
        const auto shorter = save_bytes(d.doc, "pages-delete");
        check(shorter.size() < full.size(), "pages: the file shrinks when a page goes",
              std::to_string(shorter.size()) + " vs " + std::to_string(full.size()) + " bytes");
        {
            OpenDoc again(shorter);
            check(again.doc != nullptr && megapdf_page_count(again.doc) == 1, "pages: reopened with one page");
            Page q0(again.doc, 0);
            check(texts_of(q0.page) == t0, "pages: the page kept is page 0");
        }
        check(megapdf_page_delete(d.doc, 0, nullptr) == MEGAPDF_ERR_ARGUMENT, "pages: the last page cannot be deleted");
        // A removed page still held at close: the document frees the page copy and leaves the
        // handle valid, so the discard below is still owed (#551; it used to free the handle
        // here, which made a late discard a use-after-free — see test_dead_handles).
        Doc leak(fixture_path);
        megapdf_removed_page* held = nullptr;
        check(megapdf_page_delete(leak.doc, 1, &held) == MEGAPDF_OK && held != nullptr, "pages: a page deleted and never restored");
        Doc other(fixture_path);
        check(megapdf_page_restore(other.doc, held, 0) == MEGAPDF_ERR_ARGUMENT, "pages: a removed page restores only into its own document");
        megapdf_discard_removed_page(held);
        megapdf_removed_page* discarded = nullptr;
        check(megapdf_page_delete(other.doc, 0, &discarded) == MEGAPDF_OK, "pages: another delete");
        megapdf_discard_removed_page(discarded);
        check(megapdf_page_count(other.doc) == 1, "pages: discarding the removed page leaves the document as it was");
    }

    // Move: the page dictionary goes as it is, so its fields go with it. forms.pdf (a
    // checkbox) plus formtext.pdf (a text field) imported after it, values set, then swapped.
    {
        Doc d(forms_path);
        if (!d.doc) { check(false, "pages: forms.pdf opens"); return; }
        int imported = -1;
        check(megapdf_pages_import(d.doc, formtext_path.c_str(), nullptr, nullptr, 0, 1, &imported) == MEGAPDF_OK && imported == 1,
              "pages: formtext.pdf's page is imported after the checkbox page", megapdf_last_error_message());
        check(megapdf_page_count(d.doc) == 2, "pages: two pages after the import");
        Page p0(d.doc, 0);
        Page p1(d.doc, 1);
        auto fields0 = field_shots(p0.page);
        auto fields1 = field_shots(p1.page);
        check(fields0.size() == 1 && show(fields0[0].name) == "agree", "pages: the checkbox page lists its field", names_str(field_names(p0.page)));
        check(fields1.size() == 1 && show(fields1[0].name) == "fullname" && fields1[0].kind == MEGAPDF_FIELD_TEXT,
              "pages: the imported page lists its text field", names_str(field_names(p1.page)));
        if (fields0.size() == 1 && fields1.size() == 1) {
            const auto centre = [](const megapdf_rect& r) { return std::make_pair((r.left + r.right) / 2, (r.bottom + r.top) / 2); };
            const auto c0 = centre(fields0[0].bounds);
            const auto c1 = centre(fields1[0].bounds);
            check(megapdf_form_click(p0.page, c0.first, c0.second) == MEGAPDF_OK, "pages: the checkbox is clicked");
            const U16 value = u16("Ada Lovelace");
            check(megapdf_form_set_text(p1.page, c1.first, c1.second, value.data()) == MEGAPDF_OK, "pages: the imported text field takes a value");
            megapdf_form_commit(d.doc);
            fields0 = field_shots(p0.page);
            fields1 = field_shots(p1.page);
            check(fields0.size() == 1 && fields0[0].checked == 1, "pages: the checkbox is checked");
            check(fields1.size() == 1 && show(fields1[0].value) == "Ada Lovelace", "pages: the imported field holds its value",
                  fields1.empty() ? "no field" : show(fields1[0].value));
        }
        check(megapdf_page_move(d.doc, 1, 0) == MEGAPDF_OK, "pages: the text-field page moves to the front", megapdf_last_error_message());
        check(megapdf_page_index(p1.page) == 0 && megapdf_page_index(p0.page) == 1, "pages: the handles follow the move",
              std::to_string(megapdf_page_index(p1.page)) + "/" + std::to_string(megapdf_page_index(p0.page)));
        {
            Page now0(d.doc, 0);
            Page now1(d.doc, 1);
            check(same_fields(field_shots(now0.page), fields1), "pages: the moved page keeps its field, value and rect", names_str(field_names(now0.page)));
            check(same_fields(field_shots(now1.page), fields0), "pages: the page it passed keeps its field too", names_str(field_names(now1.page)));
        }
        check(megapdf_page_move(d.doc, 0, 0) == MEGAPDF_OK, "pages: moving a page onto itself is fine");
        const auto saved = save_bytes(d.doc, "pages-move");
        OpenDoc again(saved);
        check(again.doc != nullptr && megapdf_page_count(again.doc) == 2, "pages: the moved document reopens with two pages");
        Page q0(again.doc, 0);
        Page q1(again.doc, 1);
        check(same_fields(field_shots(q0.page), fields1), "pages: after reopening, the moved page keeps its field", names_str(field_names(q0.page)));
        check(same_fields(field_shots(q1.page), fields0), "pages: after reopening, the other page keeps its field", names_str(field_names(q1.page)));
        // Delete the page whose field was imported: the field leaves the AcroForm with it.
        check(megapdf_page_delete(again.doc, 0, nullptr) == MEGAPDF_OK, "pages: the text-field page is deleted");
        const auto without = save_bytes(again.doc, "pages-delete-field");
        check(!contains(without, "fullname"), "pages: the deleted page's field is not in the saved file");
        check(contains(without, "agree"), "pages: the other field still is");
        OpenDoc third(without);
        Page r0(third.doc, 0);
        check(megapdf_page_count(third.doc) == 1 && same_fields(field_shots(r0.page), fields0), "pages: the page kept has its field",
              names_str(field_names(r0.page)));
    }

    // A clashing field name on import is renamed before the copy: a widget carrying its own
    // name, and a widget whose name is its parent's.
    {
        Doc d(forms_path);
        int imported = 0;
        check(megapdf_pages_import(d.doc, forms_path.c_str(), nullptr, nullptr, 0, 1, &imported) == MEGAPDF_OK && imported == 1,
              "pages: forms.pdf imported into itself", megapdf_last_error_message());
        Page p0(d.doc, 0);
        Page p1(d.doc, 1);
        check(names_str(field_names(p0.page)) == "agree", "pages: the existing field keeps its name", names_str(field_names(p0.page)));
        check(names_str(field_names(p1.page)) == "agree_2", "pages: the imported clash is renamed", names_str(field_names(p1.page)));
        const auto saved = save_bytes(d.doc, "pages-import-clash");
        OpenDoc again(saved);
        Page q1(again.doc, 1);
        check(names_str(field_names(q1.page)) == "agree_2", "pages: the renamed field reads back after a reopen", names_str(field_names(q1.page)));

        // A second import of the same file: the next free suffix, and the first rename holds.
        check(megapdf_pages_import(d.doc, forms_path.c_str(), nullptr, nullptr, 0, 2, &imported) == MEGAPDF_OK, "pages: a third copy of forms.pdf");
        Page p2(d.doc, 2);
        check(names_str(field_names(p2.page)) == "agree_3", "pages: the next free suffix", names_str(field_names(p2.page)));
        check(names_str(field_names(p1.page)) == "agree_2", "pages: the earlier rename holds", names_str(field_names(p1.page)));

        // Fields in a hierarchy (a /Parent field dictionary): PDFium's page copy carries the
        // chain across documents once the linked PDFium has the patch that fixes it (#452,
        // tools/pdfium/patches/0033) -- megapdf_pages_import and megapdf_pages_extract are
        // compiled with MEGAPDF_PDFIUM_PATCHES set to the count from that same PDFium's own
        // VERSION file (core/CMakeLists.txt, android/engine/src/main/cpp/CMakeLists.txt), and
        // gate their relaxed behaviour on it (>= 33) rather than trust it unconditionally: a
        // save-and-reopen runtime probe was tried and rejected instead (PDFium's own
        // orphan-widget recovery, CPDFSDK_PageView::FixPageFields, papers over the very bug
        // such a probe looks for, on some real documents but not others -- see the commit
        // that added and then removed it, kept out of this file). Below patch 33 both calls
        // refuse a hierarchy exactly as every patch level always has (#174); this suite is
        // built against one PDFium the way the app will be, so it asserts whichever of the
        // two this build's own MEGAPDF_PDFIUM_PATCHES selects, precisely, in both branches. A
        // delete and its undo — a copy within the same document — always kept the hierarchy
        // either way, and still does below.
        const fs::path parents = dir / "parents.pdf";
        write(parents, parent_fields_pdf());
        Doc h(utf8(parents));
        check(h.doc != nullptr, "pages: the parent-field fixture opens");
        if (h.doc) {
            Page h0(h.doc, 0);
            const auto hierarchy = field_shots(h0.page);
            check(names_str(field_names(h0.page)) == "person.first, person.last", "pages: the parent fixture's names",
                  names_str(field_names(h0.page)));

            // Importing the fixture into itself always clashes: both copies would name a
            // top-level field "person", which the rename below cannot reach (it renames a
            // clashing widget's own /T, and a hierarchical widget has none) whether or not the
            // linked PDFium can carry the hierarchy at all. Refused whole either way.
            check(megapdf_pages_import(h.doc, utf8(parents).c_str(), nullptr, nullptr, 0, 1, &imported) == MEGAPDF_ERR_FIELDS && imported == 0,
                  "pages: importing a clashing hierarchy is refused", megapdf_last_error_message());
            check(megapdf_page_count(h.doc) == 1, "pages: and nothing was imported");

            // Importing it into a document with no field named "person" does not clash, so
            // whether it succeeds depends only on whether the linked PDFium can carry the
            // hierarchy.
            const int before_import = megapdf_page_count(d.doc);
            int hierarchy_imported = 0;
            const int import_rc = megapdf_pages_import(d.doc, utf8(parents).c_str(), nullptr, nullptr, 0, 0, &hierarchy_imported);
#if MEGAPDF_PDFIUM_PATCHES >= 33
            check(import_rc == MEGAPDF_OK && hierarchy_imported == 1 && megapdf_page_count(d.doc) == before_import + 1,
                  "pages: importing a non-clashing hierarchy now succeeds", megapdf_last_error_message());
            if (import_rc == MEGAPDF_OK) {
                Page imported_page(d.doc, 0);
                check(names_str(field_names(imported_page.page)) == "person.first, person.last",
                      "pages: the imported hierarchy keeps its own names", names_str(field_names(imported_page.page)));
                check(same_fields(field_shots(imported_page.page), hierarchy),
                      "pages: and its values and rects", shots_str(field_shots(imported_page.page)));
                const auto saved = save_bytes(d.doc, "pages-import-hierarchy");
                OpenDoc again0(saved);
                Page q0(again0.doc, 0);
                check(same_fields(field_shots(q0.page), hierarchy),
                      "pages: the imported hierarchy survives a save and reopen", shots_str(field_shots(q0.page)));
            }
#else
            check(import_rc == MEGAPDF_ERR_FIELDS && hierarchy_imported == 0 && megapdf_page_count(d.doc) == before_import,
                  "pages: importing a non-clashing hierarchy is still refused below patch 33",
                  std::to_string(import_rc) + " " + megapdf_last_error_message());
#endif

            // Extract: the page whose fields refuse whole on stock PDFium (#452, #174) copies
            // clean once the patch is linked, reopens with the same names, types and values,
            // and is still fillable -- a field that merely survives structurally but has lost
            // its value or name is not a pass.
            const fs::path parents_out = dir / "parents-out.pdf";
            const int extract_rc = megapdf_pages_extract(h.doc, nullptr, 0, utf8(parents_out).c_str(), nullptr);
#if MEGAPDF_PDFIUM_PATCHES >= 33
            check(extract_rc == MEGAPDF_OK, "pages: extracting a page with fields in a hierarchy now succeeds",
                  megapdf_last_error_message());
            check(fs::exists(parents_out, ec), "pages: and the file was written");
            if (extract_rc == MEGAPDF_OK) {
                keep_saved("pages-extract-hierarchy", read_file(utf8(parents_out)));
                megapdf_document* extracted = megapdf_open_file(utf8(parents_out).c_str(), nullptr);
                check(extracted != nullptr && megapdf_page_count(extracted) == 1,
                      "pages: the extract opens with its one page", megapdf_last_error_message());
                if (extracted) {
                    {
                        Page e0(extracted, 0);
                        check(names_str(field_names(e0.page)) == "person.first, person.last",
                              "pages: the extracted page's fields are named correctly", names_str(field_names(e0.page)));
                        check(same_fields(field_shots(e0.page), hierarchy),
                              "pages: and keep their values and rects", shots_str(field_shots(e0.page)));
                        // Still fillable: typing into "person.last" through the same
                        // click-to-focus path every other text field in this file is edited
                        // with, and having that survive a save and reopen, is what "fillable"
                        // means here.
                        auto extracted_fields = field_shots(e0.page);
                        check(extracted_fields.size() == 2, "pages: two widgets on the extracted page", shots_str(extracted_fields));
                        if (extracted_fields.size() == 2) {
                            const megapdf_rect r = extracted_fields[1].bounds;
                            const U16 new_value = u16("Byron");
                            check(megapdf_form_set_text(e0.page, (r.left + r.right) / 2, (r.bottom + r.top) / 2, new_value.data()) == MEGAPDF_OK,
                                  "pages: the extracted hierarchical field can still be typed into");
                            megapdf_form_commit(extracted);
                            extracted_fields = field_shots(e0.page);
                            check(extracted_fields.size() == 2 && show(extracted_fields[1].name) == "person.last" &&
                                      show(extracted_fields[1].value) == "Byron",
                                  "pages: the new value reads back under the same name", shots_str(extracted_fields));
                        }
                    }
                    const auto refilled = save_bytes(extracted, "pages-extract-hierarchy-refill");
                    megapdf_close(extracted);
                    OpenDoc again1(refilled);
                    Page f0(again1.doc, 0);
                    const auto after = field_shots(f0.page);
                    check(after.size() == 2 && show(after[1].name) == "person.last" && show(after[1].value) == "Byron" &&
                              show(after[0].name) == "person.first" && show(after[0].value) == "Ada",
                          "pages: the edit survives a save and reopen, the untouched sibling too", shots_str(after));
                }
            }
#else
            check(extract_rc == MEGAPDF_ERR_FIELDS, "pages: extracting such a page is still refused below patch 33",
                  megapdf_last_error_message());
            check(!fs::exists(parents_out, ec), "pages: and nothing was written");
#endif

            check(megapdf_page_insert_blank(h.doc, 1, 612, 792) == MEGAPDF_OK, "pages: a blank page after the form page");
            megapdf_removed_page* removed = nullptr;
            check(megapdf_page_delete(h.doc, 0, &removed) == MEGAPDF_OK && removed != nullptr, "pages: the form page is deleted with an undo");
            check(megapdf_page_restore(h.doc, removed, 0) == MEGAPDF_OK, "pages: and put back");
            Page back(h.doc, 0);
            check(same_fields(field_shots(back.page), hierarchy), "pages: the restored page keeps its hierarchy of fields, values included",
                  shots_str(field_shots(back.page)) + " wanted " + shots_str(hierarchy));
            const auto saved = save_bytes(h.doc, "pages-restore-parents");
            OpenDoc again2(saved);
            Page g0(again2.doc, 0);
            check(megapdf_page_count(again2.doc) == 2 && same_fields(field_shots(g0.page), hierarchy),
                  "pages: after a reopen the restored hierarchy is still there", shots_str(field_shots(g0.page)));
        }

        // A field edited after the undo of its page's delete: the value goes to the widget
        // that is on the page, and is saved.
        {
            Doc f(forms_path);
            check(megapdf_page_insert_blank(f.doc, 1, 612, 792) == MEGAPDF_OK, "pages: forms.pdf plus a blank page");
            megapdf_removed_page* removed = nullptr;
            check(megapdf_page_delete(f.doc, 0, &removed) == MEGAPDF_OK && megapdf_page_restore(f.doc, removed, 0) == MEGAPDF_OK,
                  "pages: the checkbox page is deleted and put back");
            Page p0(f.doc, 0);
            auto fields = field_shots(p0.page);
            check(fields.size() == 1 && show(fields[0].name) == "agree" && fields[0].checked == 0, "pages: the restored checkbox is listed, unchecked",
                  shots_str(fields));
            if (fields.size() == 1) {
                check(megapdf_form_click(p0.page, (fields[0].bounds.left + fields[0].bounds.right) / 2,
                                         (fields[0].bounds.bottom + fields[0].bounds.top) / 2) == MEGAPDF_OK,
                      "pages: the restored checkbox is clicked");
                fields = field_shots(p0.page);
                check(fields.size() == 1 && fields[0].checked == 1, "pages: it reads back checked", shots_str(fields));
                const auto saved = save_bytes(f.doc, "pages-restore-edit");
                OpenDoc again2(saved);
                Page g0(again2.doc, 0);
                const auto after = field_shots(g0.page);
                check(after.size() == 1 && after[0].checked == 1 && show(after[0].name) == "agree",
                      "pages: the edit made after the undo is in the saved file", shots_str(after));
            }
        }
    }

    // Import keeps the other file's fonts: subset-font.pdf's page, brought into fixture.pdf,
    // reads the same runs in the same (subset) font and renders the same.
    std::vector<U16> subset_texts, subset_fonts;
    std::vector<unsigned char> subset_render;
    int subset_w = 0, subset_h = 0;
    {
        Doc s(subset_path);
        check(s.doc != nullptr, "pages: subset-font.pdf opens");
        if (!s.doc) return;
        Page sp(s.doc, 0);
        subset_texts = texts_of(sp.page);
        subset_fonts = fonts_of(sp.page);
        subset_w = static_cast<int>(std::lround(megapdf_page_width(sp.page)));
        subset_h = static_cast<int>(std::lround(megapdf_page_height(sp.page)));
        subset_render = render_at(sp.page, subset_w, subset_h);
        check(!subset_texts.empty(), "pages: subset-font.pdf reads its runs", std::to_string(subset_texts.size()));
    }
    std::vector<unsigned char> combined;
    std::vector<U16> fixture_t0;
    {
        Doc d(fixture_path);
        {
            Page p0(d.doc, 0);
            fixture_t0 = texts_of(p0.page);
        }
        int imported = 0;
        check(megapdf_pages_import(d.doc, subset_path.c_str(), nullptr, nullptr, 0, 2, &imported) == MEGAPDF_OK && imported == 1,
              "pages: subset-font.pdf is appended to fixture.pdf", megapdf_last_error_message());
        check(megapdf_page_count(d.doc) == 3, "pages: three pages");
        Page p2(d.doc, 2);
        check(texts_of(p2.page) == subset_texts, "pages: the imported page reads the same runs");
        check(fonts_of(p2.page) == subset_fonts, "pages: the imported page keeps its fonts",
              fonts_of(p2.page).empty() ? "none" : show(fonts_of(p2.page)[0]));
        check(static_cast<int>(std::lround(megapdf_page_width(p2.page))) == subset_w && static_cast<int>(std::lround(megapdf_page_height(p2.page))) == subset_h,
              "pages: the imported page keeps its size");
        const size_t diff = differing(render_at(p2.page, subset_w, subset_h), subset_render);
        check(diff == 0, "pages: the imported page renders as it did in its own file", std::to_string(diff) + " pixels differ");
        combined = save_bytes(d.doc, "pages-import-font");
        check(contains(combined, "ABCDEF+DejaVuSans") && contains(combined, "/FontFile2"),
              "pages: the saved document carries the imported page's embedded subset font");
        OpenDoc again(combined);
        Page q2(again.doc, 2);
        check(texts_of(q2.page) == subset_texts && fonts_of(q2.page) == subset_fonts, "pages: after a reopen the imported page keeps its runs and fonts");
        check(differing(render_at(q2.page, subset_w, subset_h), subset_render) == 0, "pages: after a reopen it renders the same");
    }

    // Extract: pages [2, 0] of the combined document to a new file, read back through the
    // file open, kept for qpdf; a raised cancel flag leaves nothing behind.
    {
        OpenDoc d(combined);
        const int pick[2] = {2, 0};
        const fs::path out = dir / fs::u8path("extract \xC3\xA9.pdf");
        check(megapdf_pages_extract(d.doc, pick, 2, utf8(out).c_str(), nullptr) == MEGAPDF_OK, "pages: two pages are extracted",
              megapdf_last_error_message());
        megapdf_document* e = megapdf_open_file(utf8(out).c_str(), nullptr);
        check(e != nullptr && megapdf_page_count(e) == 2, "pages: the extract opens with two pages", megapdf_last_error_message());
        if (e) {
            {
                Page e0(e, 0);
                Page e1(e, 1);
                check(texts_of(e0.page) == subset_texts && fonts_of(e0.page) == subset_fonts, "pages: the extract's first page is the subset page, fonts and all");
                check(texts_of(e1.page) == fixture_t0, "pages: the extract's second page is fixture.pdf's first");
                check(differing(render_at(e0.page, subset_w, subset_h), subset_render) == 0, "pages: the extracted page renders as its source did");
            }
            megapdf_close(e);
        }
        keep_saved("pages-extract", read_file(utf8(out)));
        check(megapdf_page_count(d.doc) == 3, "pages: extracting changed nothing");
        const fs::path all = dir / "all.pdf";
        check(megapdf_pages_extract(d.doc, nullptr, 0, utf8(all).c_str(), nullptr) == MEGAPDF_OK, "pages: every page extracted");
        megapdf_document* a = megapdf_open_file(utf8(all).c_str(), nullptr);
        check(a != nullptr && megapdf_page_count(a) == 3, "pages: the whole-document extract has three pages");
        megapdf_close(a);
        keep_saved("pages-extract", read_file(utf8(all)));
        // Over an existing file: replaced, not appended to.
        check(megapdf_pages_extract(d.doc, pick, 1, utf8(all).c_str(), nullptr) == MEGAPDF_OK, "pages: extracting over an existing file");
        a = megapdf_open_file(utf8(all).c_str(), nullptr);
        check(a != nullptr && megapdf_page_count(a) == 1, "pages: the file was replaced");
        megapdf_close(a);
        megapdf_cancel* cancel = megapdf_cancel_new();
        megapdf_cancel_raise(cancel);
        const fs::path never = dir / "never.pdf";
        check(megapdf_pages_extract(d.doc, pick, 2, utf8(never).c_str(), cancel) == MEGAPDF_ERR_CANCELLED, "pages: a raised flag cancels the extract");
        check(!fs::exists(never, ec), "pages: a cancelled extract leaves no file");
        megapdf_cancel_free(cancel);
        check(megapdf_pages_extract(d.doc, pick, 2, utf8(dir / "no-such-dir" / "x.pdf").c_str(), nullptr) == MEGAPDF_ERR_FILE,
              "pages: a path that cannot be written is MEGAPDF_ERR_FILE");
        size_t leftovers = 0;
        for (const auto& entry : fs::directory_iterator(dir, ec)) {
            if (entry.path().filename().u8string().find(".megapdf-tmp") != std::string::npos) leftovers++;
        }
        check(leftovers == 0, "pages: no temporary file is left behind", std::to_string(leftovers));
    }

    // A blank page.
    {
        Doc d(fixture_path);
        check(megapdf_page_insert_blank(d.doc, 1, 300, 400) == MEGAPDF_OK && megapdf_page_count(d.doc) == 3, "pages: a blank page at 1",
              megapdf_last_error_message());
        Page p1(d.doc, 1);
        check(close_to(megapdf_page_width(p1.page), 300) && close_to(megapdf_page_height(p1.page), 400), "pages: the blank page has its size");
        const auto px = render_at(p1.page, 300, 400);
        check(ink_box(px, 300, 400).l == -1, "pages: the blank page renders white");
        check(texts_of(p1.page).empty(), "pages: the blank page has no text");
        const auto saved = save_bytes(d.doc, "pages-blank");
        OpenDoc again(saved);
        Page q1(again.doc, 1);
        check(megapdf_page_count(again.doc) == 3 && close_to(megapdf_page_width(q1.page), 300), "pages: the blank page survives a save");
        Page q2(again.doc, 2);
        check(!texts_of(q2.page).empty(), "pages: the page after it is fixture.pdf's second");
    }

    // Redaction marks and layout verdicts follow their page; a deleted page's are dropped.
    {
        Doc d(fixture_path);
        Page p1(d.doc, 1);
        const megapdf_rect area{100, 100, 200, 120};
        int mark = 0;
        check(megapdf_redaction_mark(p1.page, &area, &mark) == MEGAPDF_OK, "pages: a mark on page 1");
        megapdf_removed_page* removed = nullptr;
        check(megapdf_page_delete(d.doc, 0, &removed) == MEGAPDF_OK, "pages: page 0 deleted under the mark");
        check(megapdf_redaction_marks(p1.page, nullptr, 0) == 1 && megapdf_redaction_mark_count(d.doc) == 1,
              "pages: the mark is still on its page, now page 0");
        check(megapdf_page_restore(d.doc, removed, 0) == MEGAPDF_OK, "pages: page 0 restored");
        check(megapdf_redaction_marks(p1.page, nullptr, 0) == 1, "pages: the mark is still on its page, page 1 again");
        check(megapdf_page_delete(d.doc, 1, nullptr) == MEGAPDF_OK, "pages: the marked page deleted");
        check(megapdf_redaction_mark_count(d.doc) == 0, "pages: the deleted page's mark is gone");
        check(megapdf_page_index(p1.page) == -1, "pages: its handle says -1");
    }

    // Security (ADR-004): a restricted open may not assemble, and may not extract.
    {
        const auto bytes = read_file(security_fixtures + "/owner-only.pdf");
        megapdf_document* d = megapdf_open(bytes.data(), bytes.size(), nullptr);
        check(d != nullptr, "pages: owner-only.pdf opens without a password");
        if (d) {
            megapdf_security s{};
            megapdf_security_info(d, &s);
            const bool may_assemble = (s.permissions & (MEGAPDF_PERMIT_ASSEMBLE | MEGAPDF_PERMIT_MODIFY)) != 0;
            const int rotated = megapdf_page_rotate(d, 0, 1);
            check(rotated == (may_assemble ? MEGAPDF_OK : MEGAPDF_ERR_RESTRICTED), "pages: rotating a restricted document follows its permissions",
                  std::to_string(rotated));
            check((s.permissions & MEGAPDF_PERMIT_COPY) == 0, "pages: owner-only.pdf forbids copying");
            check(megapdf_pages_extract(d, nullptr, 0, utf8(dir / "restricted.pdf").c_str(), nullptr) == MEGAPDF_ERR_RESTRICTED,
                  "pages: extracting from it is refused");
            check(!fs::exists(dir / "restricted.pdf", ec), "pages: and nothing was written");
            Doc plain(fixture_path);
            check(megapdf_pages_import(plain.doc, (security_fixtures + "/owner-only.pdf").c_str(), nullptr, nullptr, 0, 0, nullptr) ==
                      MEGAPDF_ERR_RESTRICTED,
                  "pages: importing from it is refused too", megapdf_last_error_message());
            check(megapdf_page_count(plain.doc) == 2, "pages: the refused import changed nothing");

            // #558 (ADR-004 decision 11): the person was told what the author asked and chose
            // to continue, so the same calls go through — without the owner password, and
            // without anything about the document's own permissions changing.
            check(megapdf_security_override(d, 1) == MEGAPDF_OK, "pages: the override is recorded");
            check(megapdf_page_rotate(d, 0, 1) == MEGAPDF_OK, "pages: rotating goes ahead after the override",
                  megapdf_last_error_message());
            check(megapdf_pages_extract(d, nullptr, 0, utf8(dir / "overridden.pdf").c_str(), nullptr) == MEGAPDF_OK,
                  "pages: so does extracting", megapdf_last_error_message());
            check(fs::exists(dir / "overridden.pdf", ec), "pages: and the file is there");
            megapdf_security sa{};
            megapdf_security_info(d, &sa);
            check(sa.permissions == s.permissions && sa.full_access == 0,
                  "pages: the override does not touch what the document says its author asked");
            // It is a statement about *this* document, not about a second file handed to it.
            check(megapdf_pages_import(d, (security_fixtures + "/owner-only.pdf").c_str(), nullptr, nullptr, 0, 0, nullptr) ==
                      MEGAPDF_ERR_RESTRICTED,
                  "pages: the override does not reach an import source's own copy bit");
            // And it is per open: another open of the same bytes starts where this one did.
            megapdf_document* fresh = megapdf_open(bytes.data(), bytes.size(), nullptr);
            check(fresh != nullptr && megapdf_page_rotate(fresh, 0, 1) == MEGAPDF_ERR_RESTRICTED,
                  "pages: a second open of the same document is restricted again");
            megapdf_close(fresh);
            check(megapdf_security_override(d, 0) == MEGAPDF_OK && megapdf_page_rotate(d, 0, 1) == MEGAPDF_ERR_RESTRICTED,
                  "pages: and the override can be put back");
            megapdf_close(d);
        }
        megapdf_document* owner = megapdf_open(bytes.data(), bytes.size(), "o-restricted");
        check(owner != nullptr, "pages: the owner opens owner-only.pdf");
        if (owner) {
            check(megapdf_page_rotate(owner, 0, 1) == MEGAPDF_OK, "pages: the owner may rotate");
            check(megapdf_pages_extract(owner, nullptr, 0, utf8(dir / "owner.pdf").c_str(), nullptr) == MEGAPDF_OK, "pages: the owner may extract",
                  megapdf_last_error_message());
            megapdf_document* e = megapdf_open_file(utf8(dir / "owner.pdf").c_str(), nullptr);
            check(e != nullptr && megapdf_page_count(e) == megapdf_page_count(owner), "pages: the owner's extract opens with no password");
            megapdf_close(e);
            megapdf_close(owner);
        }
    }
    fs::remove_all(dir, ec);
}

// #439: one coordinate space. Every rect the core reports — a field's, a text run's, a search
// hit's — is in the space the render draws in and megapdf_page_width/height measure, on a
// rotated page as much as an upright one. Before this, a rotated page rendered and measured
// rotated while every rect came back in unrotated user space, so a tap landed in the wrong
// place and a search hit highlighted the wrong region.
void test_rotation_coordinates(const std::string& fixtures) {
    struct Shot {
        double w = 0, h = 0;
        megapdf_rect field{}, run{}, hit{};
        bool has_field = false, has_run = false, has_hit = false;
        size_t field_ink = 0, run_ink = 0, hit_ink = 0;
    };

    // The ink inside a crop-space rect. The render is one pixel per point with its origin at
    // the top left, so a rect's pixel box is the rect with y flipped through the page height;
    // a pixel of slack each way absorbs the rasteriser's edges.
    auto ink_in = [](const std::vector<unsigned char>& px, int w, int h, const megapdf_rect& r, double page_h) {
        const int x0 = (std::max)(0, static_cast<int>(std::floor(r.left)) - 1);
        const int x1 = (std::min)(w - 1, static_cast<int>(std::ceil(r.right)) + 1);
        const int y0 = (std::max)(0, static_cast<int>(std::floor(page_h - r.top)) - 1);
        const int y1 = (std::min)(h - 1, static_cast<int>(std::ceil(page_h - r.bottom)) + 1);
        size_t n = 0;
        for (int y = y0; y <= y1; y++) {
            for (int x = x0; x <= x1; x++) {
                const unsigned char* q = &px[(static_cast<size_t>(y) * w + x) * 4];
                if (q[0] > 240 && q[1] > 240 && q[2] > 240) continue;
                n++;
            }
        }
        return n;
    };

    // What a quarter turn clockwise does to a rect, from the unrotated page's size: the same
    // arithmetic the core's transform does, written out independently so a sign error in one
    // does not hide in the other.
    auto turned = [](const megapdf_rect& r, int quarter, double w0, double h0) {
        switch (quarter & 3) {
            case 1: return megapdf_rect{r.bottom, w0 - r.right, r.top, w0 - r.left};
            case 2: return megapdf_rect{w0 - r.right, h0 - r.top, w0 - r.left, h0 - r.bottom};
            case 3: return megapdf_rect{h0 - r.top, r.left, h0 - r.bottom, r.right};
            default: return r;
        }
    };
    auto same_rect = [](const megapdf_rect& a, const megapdf_rect& b, double tol = 0.75) {
        return close_to(a.left, b.left, tol) && close_to(a.bottom, b.bottom, tol)
            && close_to(a.right, b.right, tol) && close_to(a.top, b.top, tol);
    };
    auto rect_str = [](const megapdf_rect& r) {
        return "(" + std::to_string(r.left) + "," + std::to_string(r.bottom) + ")-("
             + std::to_string(r.right) + "," + std::to_string(r.top) + ")";
    };
    auto on_page = [](const megapdf_rect& r, double w, double h) {
        return r.left >= -0.75 && r.bottom >= -0.75 && r.right <= w + 0.75 && r.top <= h + 0.75
            && r.right > r.left && r.top > r.bottom;
    };

    // Everything the page reports at a rotation, with the ink each rect frames in the render.
    auto shot = [&](const std::string& path, const char* term, int quarter, bool rotate_after_open) -> Shot {
        Shot s;
        Doc d(path);
        if (d.doc == nullptr) return s;
        if (!rotate_after_open && quarter != 0 && megapdf_page_rotate(d.doc, 0, quarter) != MEGAPDF_OK) return s;
        Page p(d.doc, 0);
        if (p.page == nullptr) return s;
        // With rotate_after_open the handle is older than the rotation: the transform reads
        // /Rotate live, so the rects must follow it without the page being reopened.
        if (rotate_after_open && quarter != 0 && megapdf_page_rotate(d.doc, 0, quarter) != MEGAPDF_OK) return s;
        s.w = megapdf_page_width(p.page);
        s.h = megapdf_page_height(p.page);
        if (megapdf_form_fields* fields = megapdf_form_fields_load(p.page)) {
            megapdf_form_field f{};
            if (megapdf_form_field_count(fields) > 0 && megapdf_form_field_get(fields, 0, &f) == MEGAPDF_OK) {
                s.field = f.bounds;
                s.has_field = true;
            }
            megapdf_form_fields_free(fields);
        }
        if (megapdf_text* text = megapdf_text_load(p.page, 0)) {
            megapdf_text_run r{};
            if (megapdf_text_run_count(text) > 0 && megapdf_text_run_get(text, 0, &r) == MEGAPDF_OK) {
                s.run = r.bounds;
                s.has_run = true;
            }
            megapdf_text_free(text);
        }
        auto t = utf16(term);
        std::vector<double> packed(megapdf_search_page(p.page, t.data(), nullptr, 0));
        if (packed.size() >= 5) {
            megapdf_search_page(p.page, t.data(), packed.data(), packed.size());
            if (packed[0] >= 1) {
                s.hit = megapdf_rect{packed[1], packed[2], packed[3], packed[4]};
                s.has_hit = true;
            }
        }
        const int pw = static_cast<int>(std::lround(s.w));
        const int ph = static_cast<int>(std::lround(s.h));
        const auto px = pages::render_at(p.page, pw, ph);   // the render helper the page-tool tests use
        if (px.size() == static_cast<size_t>(pw) * static_cast<size_t>(ph) * 4) {
            if (s.has_field) s.field_ink = ink_in(px, pw, ph, s.field, s.h);
            if (s.has_run) s.run_ink = ink_in(px, pw, ph, s.run, s.h);
            if (s.has_hit) s.hit_ink = ink_in(px, pw, ph, s.hit, s.h);
        }
        return s;
    };

    struct Case { const char* name; std::string path; const char* term; };
    const Case cases[] = {
        {"forms.pdf", (std::filesystem::path(fixtures) / "forms.pdf").string(), "Name"},
        {"fixture.pdf", (std::filesystem::path(fixtures) / "fixture.pdf").string(), "fixture"},
    };

    for (const Case& c : cases) {
        const std::string who = std::string("rotation: ") + c.name + ": ";
        const Shot up = shot(c.path, c.term, 0, false);
        if (!(up.w > 0 && up.h > 0)) { check(false, who + "opens upright"); continue; }
        check(up.has_run || up.has_hit || up.has_field, who + "reports something with a rect");

        // Ink framed by a rect is the same ink whichever way the page is turned, so a count
        // that moves by more than a fifth means the rect is no longer round the same thing.
        auto ink_holds = [&](size_t now, size_t was) {
            if (was == 0) return now == 0;
            const double ratio = static_cast<double>(now) / static_cast<double>(was);
            return ratio > 0.8 && ratio < 1.25;
        };

        for (int q = 1; q <= 3; q++) {
            const std::string at = who + "at " + std::to_string(q * 90) + "deg: ";
            for (bool after_open : {false, true}) {
                const Shot s = shot(c.path, c.term, q, after_open);
                const std::string when = at + (after_open ? "(handle open across the turn) " : "");
                const bool swapped = (q & 1) != 0;
                if (!(s.w > 0 && s.h > 0)) { check(false, when + "opens"); continue; }
                check(close_to(s.w, swapped ? up.h : up.w) && close_to(s.h, swapped ? up.w : up.h),
                      when + "the page measures rotated",
                      std::to_string(s.w) + "x" + std::to_string(s.h));

                if (up.has_run) {
                    check(s.has_run, when + "still reports its first text run");
                    const megapdf_rect want = turned(up.run, q, up.w, up.h);
                    check(same_rect(s.run, want), when + "the text run's rect turns with the page",
                          rect_str(s.run) + " wanted " + rect_str(want));
                    check(on_page(s.run, s.w, s.h), when + "the text run's rect is on the rotated page",
                          rect_str(s.run) + " in " + std::to_string(s.w) + "x" + std::to_string(s.h));
                    check(s.run_ink > 20 && ink_holds(s.run_ink, up.run_ink),
                          when + "the text run's rect is where the render drew it",
                          std::to_string(s.run_ink) + " ink px, upright " + std::to_string(up.run_ink));
                }
                if (up.has_hit) {
                    check(s.has_hit, when + "still finds the search term");
                    const megapdf_rect want = turned(up.hit, q, up.w, up.h);
                    check(same_rect(s.hit, want), when + "the search hit's rect turns with the page",
                          rect_str(s.hit) + " wanted " + rect_str(want));
                    check(on_page(s.hit, s.w, s.h), when + "the search hit's rect is on the rotated page", rect_str(s.hit));
                    check(s.hit_ink > 10 && ink_holds(s.hit_ink, up.hit_ink),
                          when + "the search hit's rect is where the render drew it",
                          std::to_string(s.hit_ink) + " ink px, upright " + std::to_string(up.hit_ink));
                }
                if (up.has_field) {
                    check(s.has_field, when + "still reports its first field");
                    const megapdf_rect want = turned(up.field, q, up.w, up.h);
                    check(same_rect(s.field, want), when + "the field's rect turns with the page",
                          rect_str(s.field) + " wanted " + rect_str(want));
                    check(on_page(s.field, s.w, s.h), when + "the field's rect is on the rotated page", rect_str(s.field));
                    check(ink_holds(s.field_ink, up.field_ink),
                          when + "the field's rect is where the render drew it",
                          std::to_string(s.field_ink) + " ink px, upright " + std::to_string(up.field_ink));
                }
            }
        }

        // Four quarter turns are no turn at all: the cheap check that catches a sign error.
        {
            Doc d(c.path);
            if (d.doc != nullptr) {
                bool ok = true;
                for (int i = 0; i < 4; i++) ok = ok && megapdf_page_rotate(d.doc, 0, 1) == MEGAPDF_OK;
                check(ok && megapdf_page_rotation(d.doc, 0) == 0, who + "four quarter turns come back to 0");
                Page p(d.doc, 0);
                if (p.page != nullptr && up.has_run) {
                    megapdf_text* text = megapdf_text_load(p.page, 0);
                    megapdf_text_run r{};
                    const bool got = text != nullptr && megapdf_text_run_count(text) > 0
                                  && megapdf_text_run_get(text, 0, &r) == MEGAPDF_OK;
                    check(got && same_rect(r.bounds, up.run, 0.01),
                          who + "four quarter turns leave the rects exactly as they were",
                          got ? rect_str(r.bounds) + " wanted " + rect_str(up.run) : "no run");
                    megapdf_text_free(text);
                }
            }
        }
    }
}

// #446: content the core writes onto a rotated page is drawn the way the person placing it sees
// the page — the right way up, the right shape, in the rectangle they asked for. #439 put every
// coordinate in the rotated space the render draws; this is about the artwork itself, which used
// to be built axis-aligned in unrotated user space, so a stamp appeared turned inside its
// correctly-placed box and a text box read sideways.
//
// The invariant, and what these assert: at every rotation, the patch of the render inside the
// rectangle the caller asked for looks the same as it does on an upright page. That fails for a
// turn, a mirror, a squeeze or an offset, which is the whole list of ways this can go wrong.
void test_rotated_content() {
    const std::string helvetica = "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>";

    // A 2:1 image with one dark quadrant: a square image could not show a squeeze, and a
    // symmetric one could not show a turn.
    const int img_w = 24, img_h = 12;
    std::vector<unsigned char> image(static_cast<size_t>(img_w) * img_h * 4, 0xFF);
    for (int y = 0; y < img_h; y++) {
        for (int x = 0; x < img_w; x++) {
            unsigned char* q = &image[(static_cast<size_t>(y) * img_w + x) * 4];
            const bool dark = x < img_w / 2 && y < img_h / 2;   // the bitmap's own top-left
            q[0] = q[1] = q[2] = dark ? 0x10 : 0xFF;
            q[3] = 0xFF;
        }
    }

    // Where the content goes, in crop space. Inside 612 × 612, so the same rectangle is on the
    // page at every rotation of a 612 × 792 page, and not square, so a swapped aspect cannot pass.
    const megapdf_rect stamp_box{80, 300, 240, 380};
    const double text_x = 80, text_baseline = 200;
    const megapdf_rect text_box{75, 186, 275, 230};
    // The tick is the sharpest probe of the three: it runs from the left edge down to 38% across
    // and up to the far corner, so its emptiest quarter is the top left and a turn moves which.
    const megapdf_rect mark_box{330, 300, 410, 380};

    // The pixels a render put inside a crop-space rect, as an upright patch in the caller's own
    // frame: one pixel per point, y flipped. The same rect at two rotations gives two patches
    // that compare pixel for pixel.
    auto patch = [](const std::vector<unsigned char>& px, int w, int h, const megapdf_rect& r, double page_h) {
        const int pw = static_cast<int>(std::lround(r.right - r.left));
        const int ph = static_cast<int>(std::lround(r.top - r.bottom));
        std::vector<int> out(static_cast<size_t>((std::max)(pw, 0)) * static_cast<size_t>((std::max)(ph, 0)), 255);
        for (int j = 0; j < ph; j++) {
            for (int i = 0; i < pw; i++) {
                const int x = static_cast<int>(std::lround(r.left + i + 0.5));
                const int y = static_cast<int>(std::lround(page_h - (r.top - j - 0.5)));
                if (x < 0 || x >= w || y < 0 || y >= h) continue;
                const unsigned char* q = &px[(static_cast<size_t>(y) * w + x) * 4];
                out[static_cast<size_t>(j) * pw + i] = (q[0] + q[1] + q[2]) / 3;
            }
        }
        return out;
    };

    struct Shot {
        std::vector<int> stamp, text, mark;
        double w = 0, h = 0;
        bool ok = false;
    };

    auto shot = [&](int quarter, bool arrives_rotated) {
        Shot s;
        const std::string page_extra =
            arrives_rotated && quarter != 0 ? "/Rotate " + std::to_string(quarter * 90) : std::string();
        OpenDoc d(one_page_pdf("", helvetica, "", "", {}, page_extra));
        if (d.doc == nullptr) return s;
        if (!arrives_rotated && quarter != 0 && megapdf_page_rotate(d.doc, 0, quarter) != MEGAPDF_OK) return s;
        Page p(d.doc, 0);
        if (p.page == nullptr) return s;
        U16 stamp_id = u16("sig:446"), box_id = u16("text:446"), words = u16("Upright"), mark_id = u16("mark:446");
        if (megapdf_add_image_stamp(p.page, image.data(), img_w, img_h, &stamp_box, stamp_id.data()) != MEGAPDF_OK) return s;
        int object_index = -1;
        if (megapdf_add_text_box(p.page, 0, words.data(), "Helvetica", 18.0, text_x, text_baseline,
                                 box_id.data(), &object_index) != MEGAPDF_OK) {
            return s;
        }
        if (megapdf_add_check_mark(p.page, &mark_box, MEGAPDF_MARK_CHECK, mark_id.data()) != MEGAPDF_OK) return s;
        s.w = megapdf_page_width(p.page);
        s.h = megapdf_page_height(p.page);
        const int pw = static_cast<int>(std::lround(s.w)), ph = static_cast<int>(std::lround(s.h));
        const auto px = pages::render_at(p.page, pw, ph);
        if (px.size() != static_cast<size_t>(pw) * static_cast<size_t>(ph) * 4) return s;
        s.stamp = patch(px, pw, ph, stamp_box, s.h);
        s.text = patch(px, pw, ph, text_box, s.h);
        s.mark = patch(px, pw, ph, mark_box, s.h);
        s.ok = true;
        return s;
    };

    // How much two patches disagree, measured against the ink in the upright one rather than
    // against the patch: a few hundred glyph pixels in a 200 x 44 patch of paper stay under any
    // sane share of the patch however wrong they are, so a share of the patch would pass text
    // that reads straight down. Antialiasing differs a little between rotations, hence a ratio
    // and not a count.
    auto disagreement = [](const std::vector<int>& a, const std::vector<int>& b) {
        if (a.empty() || a.size() != b.size()) return 99.0;
        size_t differing = 0;
        size_t ink = 0;
        for (size_t i = 0; i < a.size(); i++) {
            if (std::abs(a[i] - b[i]) > 60) differing++;
            if (b[i] < 200) ink++;
        }
        if (ink == 0) return 99.0;   // nothing drawn upright: the patch is in the wrong place
        return static_cast<double>(differing) / static_cast<double>(ink);
    };
    auto mean_of = [](const std::vector<int>& patch_, int pw, int ph, bool right_half, bool bottom_half) {
        long total = 0;
        long count = 0;
        for (int j = 0; j < ph; j++) {
            const bool lower = j >= ph / 2;
            if (lower != bottom_half) continue;
            for (int i = 0; i < pw; i++) {
                const bool righter = i >= pw / 2;
                if (righter != right_half) continue;
                total += patch_[static_cast<size_t>(j) * pw + i];
                count++;
            }
        }
        return count > 0 ? static_cast<int>(total / count) : 255;
    };
    // The ink's box inside a patch, for the text's shape.
    auto ink_of = [](const std::vector<int>& patch_, int pw, int ph) {
        int l = pw, r = -1, t = ph, b = -1;
        for (int j = 0; j < ph; j++) {
            for (int i = 0; i < pw; i++) {
                if (patch_[static_cast<size_t>(j) * pw + i] > 200) continue;
                l = (std::min)(l, i);
                r = (std::max)(r, i);
                t = (std::min)(t, j);
                b = (std::max)(b, j);
            }
        }
        return std::tuple<int, int, int, int>{l, t, r, b};
    };

    const int stamp_w = static_cast<int>(std::lround(stamp_box.right - stamp_box.left));
    const int stamp_h = static_cast<int>(std::lround(stamp_box.top - stamp_box.bottom));
    const int text_w = static_cast<int>(std::lround(text_box.right - text_box.left));
    const int text_h = static_cast<int>(std::lround(text_box.top - text_box.bottom));
    const int mark_w = static_cast<int>(std::lround(mark_box.right - mark_box.left));
    const int mark_h = static_cast<int>(std::lround(mark_box.top - mark_box.bottom));
    // The tick's emptiest quarter, which says which way up it is drawn.
    auto emptiest_quarter = [&](const std::vector<int>& patch_, int pw, int ph) {
        const int tl = mean_of(patch_, pw, ph, false, false), tr = mean_of(patch_, pw, ph, true, false);
        const int bl = mean_of(patch_, pw, ph, false, true), br = mean_of(patch_, pw, ph, true, true);
        const int lightest = (std::max)((std::max)(tl, tr), (std::max)(bl, br));
        if (lightest == tl) return std::string("top left");
        if (lightest == tr) return std::string("top right");
        if (lightest == bl) return std::string("bottom left");
        return std::string("bottom right");
    };

    const Shot up = shot(0, false);
    if (!up.ok) { check(false, "rotated content: an upright page takes a stamp and a text box"); return; }

    // Upright, absolutely: the stamp's dark quadrant is up and to the left, the other three are
    // paper, and the text is wider than it is tall and starts at its left edge. Everything below
    // compares against this, so it is the anchor rather than a self-consistency check.
    check(mean_of(up.stamp, stamp_w, stamp_h, false, false) < 120,
          "rotated content: upright, the stamp's dark quarter is the top left",
          std::to_string(mean_of(up.stamp, stamp_w, stamp_h, false, false)));
    check(mean_of(up.stamp, stamp_w, stamp_h, true, false) > 200 &&
          mean_of(up.stamp, stamp_w, stamp_h, false, true) > 200 &&
          mean_of(up.stamp, stamp_w, stamp_h, true, true) > 200,
          "rotated content: upright, the stamp's other three quarters are paper",
          std::to_string(mean_of(up.stamp, stamp_w, stamp_h, true, false)) + "," +
          std::to_string(mean_of(up.stamp, stamp_w, stamp_h, false, true)) + "," +
          std::to_string(mean_of(up.stamp, stamp_w, stamp_h, true, true)));
    {
        const auto [l, t, r, b] = ink_of(up.text, text_w, text_h);
        check(r > l && b > t && (r - l) > (b - t) * 2,
              "rotated content: upright, the text reads across rather than down",
              std::to_string(r - l) + "x" + std::to_string(b - t));
        check(l < text_w / 4, "rotated content: upright, the text starts at the box's left", std::to_string(l));
    }
    check(emptiest_quarter(up.mark, mark_w, mark_h) == "top left",
          "rotated content: upright, the tick leaves its top left quarter empty",
          emptiest_quarter(up.mark, mark_w, mark_h));

    for (int q = 1; q <= 3; q++) {
        for (bool arrives : {false, true}) {
            const std::string at = "rotated content: at " + std::to_string(q * 90) + "deg" +
                                   (arrives ? " (arrived rotated)" : " (turned by the core)") + ": ";
            const Shot s = shot(q, arrives);
            if (!s.ok) { check(false, at + "takes a stamp and a text box"); continue; }
            const bool swapped = (q & 1) != 0;
            check(close_to(s.w, swapped ? up.h : up.w) && close_to(s.h, swapped ? up.w : up.h),
                  at + "the page measures rotated", std::to_string(s.w) + "x" + std::to_string(s.h));

            const double stamp_diff = disagreement(s.stamp, up.stamp);
            check(stamp_diff < 0.08, at + "the stamp is the same picture, the same way up",
                  std::to_string(static_cast<int>(stamp_diff * 100)) + "% of its ink differs");
            check(mean_of(s.stamp, stamp_w, stamp_h, false, false) < 120 &&
                  mean_of(s.stamp, stamp_w, stamp_h, true, true) > 200,
                  at + "the stamp's dark quarter is still the top left",
                  std::to_string(mean_of(s.stamp, stamp_w, stamp_h, false, false)) + " vs " +
                  std::to_string(mean_of(s.stamp, stamp_w, stamp_h, true, true)));

            const double text_diff = disagreement(s.text, up.text);
            check(text_diff < 0.25, at + "the text is the same words, the same way up",
                  std::to_string(static_cast<int>(text_diff * 100)) + "% of its ink differs");
            const auto [l, t, r, b] = ink_of(s.text, text_w, text_h);
            check(r > l && b > t && (r - l) > (b - t) * 2, at + "the text still reads across",
                  std::to_string(r - l) + "x" + std::to_string(b - t));

            const double mark_diff = disagreement(s.mark, up.mark);
            check(mark_diff < 0.25, at + "the tick is the same tick, the same way up",
                  std::to_string(static_cast<int>(mark_diff * 100)) + "% of its ink differs");
            check(emptiest_quarter(s.mark, mark_w, mark_h) == "top left",
                  at + "the tick still leaves its top left quarter empty",
                  emptiest_quarter(s.mark, mark_w, mark_h));
        }
    }

    // Four quarter turns are no turn at all, and the content placed after them is where the
    // content placed before them would be: the cheap catch for a sign error.
    {
        OpenDoc d(one_page_pdf("", helvetica));
        if (d.doc != nullptr) {
            bool turned = true;
            for (int i = 0; i < 4; i++) turned = turned && megapdf_page_rotate(d.doc, 0, 1) == MEGAPDF_OK;
            check(turned && megapdf_page_rotation(d.doc, 0) == 0, "rotated content: four quarter turns come back to 0");
            Page p(d.doc, 0);
            U16 stamp_id = u16("sig:446"), box_id = u16("text:446"), words = u16("Upright");
            int object_index = -1;
            const bool placed = p.page != nullptr &&
                megapdf_add_image_stamp(p.page, image.data(), img_w, img_h, &stamp_box, stamp_id.data()) == MEGAPDF_OK &&
                megapdf_add_text_box(p.page, 0, words.data(), "Helvetica", 18.0, text_x, text_baseline,
                                     box_id.data(), &object_index) == MEGAPDF_OK;
            const int pw = static_cast<int>(std::lround(megapdf_page_width(p.page)));
            const int ph = static_cast<int>(std::lround(megapdf_page_height(p.page)));
            const auto px = placed ? pages::render_at(p.page, pw, ph) : std::vector<unsigned char>();
            if (px.size() == static_cast<size_t>(pw) * static_cast<size_t>(ph) * 4) {
                const double d_stamp = disagreement(patch(px, pw, ph, stamp_box, megapdf_page_height(p.page)), up.stamp);
                const double d_text = disagreement(patch(px, pw, ph, text_box, megapdf_page_height(p.page)), up.text);
                check(d_stamp < 0.08 && d_text < 0.25,
                      "rotated content: after four turns the content is exactly as upright",
                      std::to_string(static_cast<int>(d_stamp * 100)) + "% / " +
                      std::to_string(static_cast<int>(d_text * 100)) + "% of their ink differs");
            } else {
                check(false, "rotated content: the page renders after four turns");
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Contract 11: text selection (#710). selection.pdf is tools/gen_selection_fixture.py's: page 1
// a title and two columns, page 2 ligatures and line-end hyphens. rotated-pages.pdf, scan.pdf
// and empty-page.pdf are the contract 9 fixtures of the same names; doubled.pdf and
// owner-only.pdf are the hidden-copy (#136) and security (#131) fixtures.
// ---------------------------------------------------------------------------

std::string sel_text(const megapdf_selectable* s, int a, int b) {
    const size_t n = megapdf_selectable_text(s, a, b, nullptr, 0);
    std::vector<unsigned short> buf(n);
    if (n > 0) megapdf_selectable_text(s, a, b, buf.data(), n);
    std::string out;
    for (unsigned short u : buf) {
        if (u >= 0x20 && u < 0x7F) out += static_cast<char>(u);
        else if (u == '\n') out += '\n';
        else { char hex[12]; std::snprintf(hex, sizeof hex, "<U+%04X>", u); out += hex; }
    }
    return out;
}

std::vector<megapdf_rect> sel_rects(const megapdf_selectable* s, int a, int b) {
    const size_t n = megapdf_selectable_rects(s, a, b, nullptr, 0);
    std::vector<megapdf_rect> out(n);
    if (n > 0) megapdf_selectable_rects(s, a, b, out.data(), n);
    return out;
}

// The caret range of the first occurrence of `needle` in the page's whole copied text; only
// meaningful while the text up to it has no separators the caret count does not have, so the
// callers below search within one line. Returns -1 when absent.
int sel_find(const megapdf_selectable* s, const std::string& needle) {
    const int n = megapdf_selectable_length(s);
    // Walk carets rather than string offsets: a separator is in the text but not a character.
    for (int a = 0; a + static_cast<int>(needle.size()) <= n; a++) {
        if (sel_text(s, a, a + static_cast<int>(needle.size())) == needle) return a;
    }
    return -1;
}

double cx(const megapdf_rect& r) { return (r.left + r.right) / 2; }
double cy(const megapdf_rect& r) { return (r.bottom + r.top) / 2; }

void test_selection_columns(const std::string& repo) {
    Doc d(repo + "/structure/selection.pdf");
    if (!d.doc) { check(false, "selection: selection.pdf opens"); return; }
    Page p(d.doc, 0);
    megapdf_selectable* s = megapdf_selectable_load(p.page);
    check(s != nullptr, "selection columns: loads");
    if (s == nullptr) return;
    const int n = megapdf_selectable_length(s);

    // Reading order: the title, then all of the left column, then all of the right one.
    const std::string whole = sel_text(s, 0, n);
    const std::string expected_whole =
        "Selection Columns\n"
        "Left one alpha\nLeft two bravo and more\nLeft three charlie\nLeft four delta\nLeft five echo\n"
        "Right one golf\nRight two hotel\nRight three india\nRight four juliet\nRight five kilo";
    check(whole == expected_whole, "selection columns: the whole page reads down each column in turn", whole);
    check(sel_text(s, n, 0) == whole, "selection columns: carets may come in either order");
    check(sel_text(s, -5, n + 5) == whole, "selection columns: carets are clamped to the page");
    check(sel_text(s, 3, 3).empty() && sel_rects(s, 3, 3).empty(), "selection columns: an empty range is empty");

    // One rect per line, in reading order, the title's first.
    const auto all_rects = sel_rects(s, 0, n);
    check(all_rects.size() == 11, "selection columns: one rect per line", std::to_string(all_rects.size()));
    if (all_rects.size() != 11) { megapdf_selectable_free(s); return; }
    const megapdf_rect left1 = all_rects[1], left2 = all_rects[2], right1 = all_rects[6], right2 = all_rects[7];
    check(close_to(left1.left, 72, 1.0) && close_to(right1.left, 330, 1.0),
          "selection columns: the columns' rects start where their text does",
          std::to_string(left1.left) + " / " + std::to_string(right1.left));
    // A line's rect is its full height, whatever glyphs are selected: "Left one alpha" is the
    // 12 pt line at baseline 680, so it covers the descent below 680 and the ascent above it.
    check(left1.bottom < 680 && left1.top > 688, "selection columns: a line's rect is the line's height",
          std::to_string(left1.bottom) + ".." + std::to_string(left1.top));

    // A drag from the start of "Left two" to past the end of "Right two hotel" runs down the
    // left column and into the right one -- not across both rows.
    const int anchor = megapdf_selectable_caret_at(s, left2.left + 0.5, cy(left2), 4);
    const int focus = megapdf_selectable_caret_at(s, right2.right + 30, cy(right2), MEGAPDF_SELECT_ANYWHERE);
    const std::string dragged = sel_text(s, anchor, focus);
    check(dragged == "Left two bravo and more\nLeft three charlie\nLeft four delta\nLeft five echo\n"
                     "Right one golf\nRight two hotel",
          "selection columns: a drag across the columns follows the columns", dragged);
    check(sel_rects(s, anchor, focus).size() == 6, "selection columns: and is drawn as six line rects",
          std::to_string(sel_rects(s, anchor, focus).size()));
    check(sel_text(s, focus, anchor) == dragged, "selection columns: a drag upwards selects the same text");

    // Past the end of a short line, inside its column, the caret stays on that line: "Left one
    // alpha" is shorter than "Left two bravo and more" below it, and the nearest glyph to this
    // point is on the longer line.
    const double ragged_x = (left1.right + left2.right) / 2;
    const int end_of_one = megapdf_selectable_caret_at(s, ragged_x, cy(left1), MEGAPDF_SELECT_ANYWHERE);
    const int start_two = megapdf_selectable_caret_at(s, left2.left + 0.2, cy(left2), 4);
    check(end_of_one == start_two && sel_text(s, 0, end_of_one) == "Selection Columns\nLeft one alpha",
          "selection columns: past the end of a short line, the caret is at that line's end",
          std::to_string(end_of_one) + " vs " + std::to_string(start_two));

    // Between two lines: inside the tolerance it resolves to one of them, outside it to nothing.
    const double gap_y = (left1.bottom + left2.top) / 2;
    check(left2.top < left1.bottom, "selection columns: the fixture's lines have a gap between them");
    const int between = megapdf_selectable_caret_at(s, 100, gap_y, 4);
    check(between >= 0, "selection columns: a point between lines resolves within a tolerance");
    check(megapdf_selectable_caret_at(s, 100, gap_y, 0) == -1,
          "selection columns: and resolves to nothing with no tolerance");

    // Off the text altogether.
    check(megapdf_selectable_caret_at(s, 300, 200, 4) == -1 && megapdf_selectable_char_at(s, 300, 200, 4) == -1,
          "selection columns: a point far from any text is not on it");
    int ws = 7, we = 7;
    check(megapdf_selectable_word_at(s, 300, 200, 4, &ws, &we) == 0 && ws == 0 && we == 0,
          "selection columns: and has no word");
    const int anywhere = megapdf_selectable_caret_at(s, 300, 200, MEGAPDF_SELECT_ANYWHERE);
    check(anywhere >= 0 && anywhere <= n, "selection columns: but a drag that reaches it still has a caret");

    // A word, a line.
    const int bravo = sel_find(s, "bravo");
    if (bravo >= 0) {
        const auto r = sel_rects(s, bravo + 2, bravo + 3);   // the "a" of "bravo"
        const int len = r.size() == 1 ? megapdf_selectable_word_at(s, cx(r[0]), cy(r[0]), 4, &ws, &we) : 0;
        check(len == 5 && sel_text(s, ws, we) == "bravo", "selection columns: the word at a point",
              sel_text(s, ws, we));
        check(megapdf_selectable_char_at(s, cx(r[0]), cy(r[0]), 4) == bravo + 2,
              "selection columns: the character at a point");
    } else {
        check(false, "selection columns: 'bravo' is on the page");
    }
    const auto three = all_rects[3];
    check(megapdf_selectable_line_at(s, cx(three), cy(three), 4, &ws, &we) > 0 &&
              sel_text(s, ws, we) == "Left three charlie",
          "selection columns: the line at a point", sel_text(s, ws, we));
    megapdf_selectable_free(s);
}

// #836: a clause's number is selected and copied on the line it stands on.
void test_selection_hanging_marker(const std::string& repo) {
    Doc d(repo + "/structure/hanging-markers.pdf");
    if (!d.doc) { check(false, "selection: hanging-markers.pdf opens"); return; }
    Page p(d.doc, 0);
    megapdf_selectable* s = megapdf_selectable_load(p.page);
    check(s != nullptr, "selection hanging marker: loads");
    if (s == nullptr) return;
    int ws = 0, we = 0;
    const int at = sel_find(s, "resign");
    const auto r = at >= 0 ? sel_rects(s, at, at + 1) : std::vector<megapdf_rect>();
    check(r.size() == 1, "selection hanging marker: the clause is on the page");
    if (r.size() == 1) megapdf_selectable_line_at(s, cx(r[0]), cy(r[0]), 4, &ws, &we);
    check(sel_text(s, ws, we) == "4. any trustee may resign on thirty days of notice given",
          "selection hanging marker: the number is on its clause's line", sel_text(s, ws, we));
    megapdf_selectable_free(s);
}

void test_selection_ligatures_and_hyphens(const std::string& repo) {
    Doc d(repo + "/structure/selection.pdf");
    if (!d.doc) { check(false, "selection: selection.pdf opens"); return; }
    Page p(d.doc, 1);
    megapdf_selectable* s = megapdf_selectable_load(p.page);
    check(s != nullptr, "selection ligatures: loads");
    if (s == nullptr) return;
    const int n = megapdf_selectable_length(s);
    // Both ligatures expand ("fi" drawn as one glyph mapped to two characters, "fl" mapped to
    // U+FB02); every line-end hyphen stays, soft or hard, with the line break after it.
    const std::string whole = sel_text(s, 0, n);
    check(whole == "The final flow test\nWe test hyphen-\nation here.\nA well-\nknown word.",
          "selection ligatures: ligatures expand, line-end hyphens and line breaks are kept", whole);

    // The "fi" glyph is two characters with one box between them, split evenly: a point in its
    // right half is after the "i", one in its left half is between the "f" and the "i".
    const int f = sel_find(s, "fi");
    if (f >= 0) {
        const auto glyph = sel_rects(s, f, f + 2);
        check(glyph.size() == 1, "selection ligatures: the ligature is one rect");
        if (glyph.size() == 1) {
            const double w = glyph[0].right - glyph[0].left;
            const int mid = megapdf_selectable_caret_at(s, glyph[0].left + w * 0.4, cy(glyph[0]), 4);
            const int after = megapdf_selectable_caret_at(s, glyph[0].left + w * 0.9, cy(glyph[0]), 4);
            check(mid == f + 1, "selection ligatures: a caret can sit inside a ligature",
                  sel_text(s, 0, mid));
            check(after == f + 2, "selection ligatures: and after it", sel_text(s, 0, after));
            const auto f_alone = sel_rects(s, f, f + 1);
            check(f_alone.size() == 1 && close_to(f_alone[0].right - f_alone[0].left, w / 2, 0.05),
                  "selection ligatures: half the glyph is the f's");
        }
        int ws = 0, we = 0;
        const auto i_box = sel_rects(s, f + 1, f + 2);
        if (i_box.size() == 1) {
            megapdf_selectable_word_at(s, cx(i_box[0]), cy(i_box[0]), 4, &ws, &we);
            check(sel_text(s, ws, we) == "final", "selection ligatures: the word through a ligature",
                  sel_text(s, ws, we));
        }
    } else {
        check(false, "selection ligatures: 'fi' is in the text", whole);
    }

    // Punctuation at the end of a word is not part of it, unless the point is on it.
    const int here = sel_find(s, "here.");
    if (here >= 0) {
        int ws = 0, we = 0;
        const auto e_box = sel_rects(s, here + 1, here + 2);
        const auto dot_box = sel_rects(s, here + 4, here + 5);
        if (e_box.size() == 1 && dot_box.size() == 1) {
            megapdf_selectable_word_at(s, cx(e_box[0]), cy(e_box[0]), 4, &ws, &we);
            check(sel_text(s, ws, we) == "here", "selection ligatures: a word leaves its full stop out",
                  sel_text(s, ws, we));
            megapdf_selectable_word_at(s, cx(dot_box[0]), cy(dot_box[0]), 4, &ws, &we);
            check(sel_text(s, ws, we) == ".", "selection ligatures: unless the point is on it",
                  sel_text(s, ws, we));
        }
    } else {
        check(false, "selection ligatures: 'here.' is in the text", whole);
    }
    // Across a hyphenated line break: both halves, hyphen and line break included.
    const int well = sel_find(s, "well-");
    const int known = sel_find(s, "known");
    if (well >= 0 && known >= 0) {
        check(sel_text(s, well, known + 5) == "well-\nknown", "selection ligatures: a hard hyphen is not joined",
              sel_text(s, well, known + 5));
    }
    megapdf_selectable_free(s);
}

void test_selection_rotated(const std::string& repo) {
    // Every /Rotate reads the same words, in order, and a point back on a word's own rect finds
    // that word: the hit test goes through the same frame the rects come out of (#472).
    const int kRotations[4] = {0, 90, 180, 270};
    Doc d(repo + "/structure/rotated-pages.pdf");
    if (!d.doc) { check(false, "selection rotated: opens"); return; }
    for (int page = 0; page < 4; page++) {
        const std::string what = "selection rotated: /Rotate " + std::to_string(kRotations[page]);
        Page p(d.doc, page);
        megapdf_selectable* s = megapdf_selectable_load(p.page);
        check(s != nullptr, what + " loads");
        if (s == nullptr) continue;
        const int n = megapdf_selectable_length(s);
        check(sel_text(s, 0, n) == "Alpha Bravo Charlie Delta", what + " reads in order", sel_text(s, 0, n));
        const int bravo = sel_find(s, "Bravo");
        const auto r = bravo >= 0 ? sel_rects(s, bravo, bravo + 5) : std::vector<megapdf_rect>{};
        check(r.size() == 1, what + " has one rect for one word");
        if (r.size() == 1) {
            const double w = megapdf_page_width(p.page), h = megapdf_page_height(p.page);
            check(r[0].left >= 0 && r[0].right <= w && r[0].bottom >= 0 && r[0].top <= h,
                  what + ": the rect is on the page");
            int ws = 0, we = 0;
            megapdf_selectable_word_at(s, cx(r[0]), cy(r[0]), 2, &ws, &we);
            check(sel_text(s, ws, we) == "Bravo", what + ": the word under the word's own rect",
                  sel_text(s, ws, we));
            // The first character's rect must hold the first caret's character, whichever way
            // round the page is: a drag over "Br" selects "Br", not "vo".
            const auto b = sel_rects(s, bravo, bravo + 1);
            if (b.size() == 1) {
                check(megapdf_selectable_char_at(s, cx(b[0]), cy(b[0]), 2) == bravo,
                      what + ": the character under its own rect");
            }
        }
        megapdf_selectable_free(s);
    }
}

void test_selection_nothing_to_select(const std::string& repo) {
    // A blank page and a scan load, and answer nothing, cleanly.
    for (const char* name : {"empty-page", "scan"}) {
        const std::string what = std::string("selection ") + name;
        Doc d(repo + "/structure/" + name + ".pdf");
        if (!d.doc) { check(false, what + ": opens"); continue; }
        Page p(d.doc, 0);
        megapdf_selectable* s = megapdf_selectable_load(p.page);
        check(s != nullptr, what + ": loads");
        if (s == nullptr) continue;
        int ws = 3, we = 3;
        check(megapdf_selectable_length(s) == 0, what + ": has nothing to select");
        check(megapdf_selectable_caret_at(s, 100, 100, MEGAPDF_SELECT_ANYWHERE) == -1 &&
                  megapdf_selectable_char_at(s, 100, 100, MEGAPDF_SELECT_ANYWHERE) == -1,
              what + ": no caret anywhere");
        check(megapdf_selectable_word_at(s, 100, 100, MEGAPDF_SELECT_ANYWHERE, &ws, &we) == 0 && ws == 0 && we == 0,
              what + ": no word");
        check(megapdf_selectable_line_at(s, 100, 100, MEGAPDF_SELECT_ANYWHERE, &ws, &we) == 0, what + ": no line");
        check(megapdf_selectable_text(s, 0, 10, nullptr, 0) == 0 && megapdf_selectable_rects(s, 0, 10, nullptr, 0) == 0,
              what + ": no text and no rects");
        megapdf_selectable_free(s);
    }
}

void test_selection_handles_and_permissions(const std::string& fixtures, const std::string& repo) {
    // NULL everywhere is harmless.
    check(megapdf_selectable_load(nullptr) == nullptr, "selection: NULL page loads nothing");
    megapdf_selectable_free(nullptr);
    int ws = 0, we = 0;
    check(megapdf_selectable_length(nullptr) == 0 && megapdf_selectable_caret_at(nullptr, 0, 0, -1) == -1 &&
              megapdf_selectable_char_at(nullptr, 0, 0, -1) == -1 &&
              megapdf_selectable_word_at(nullptr, 0, 0, -1, &ws, &we) == MEGAPDF_ERR_ARGUMENT &&
              megapdf_selectable_line_at(nullptr, 0, 0, -1, &ws, &we) == MEGAPDF_ERR_ARGUMENT &&
              megapdf_selectable_text(nullptr, 0, 1, nullptr, 0) == 0 &&
              megapdf_selectable_rects(nullptr, 0, 1, nullptr, 0) == 0,
          "selection: NULL snapshots answer nothing");
    check(megapdf_selectable_caret_at(nullptr, NAN, 0, -1) == -1, "selection: NaN is not a point");

    // A count-then-fill buffer smaller than the text is filled to its capacity, never past it.
    {
        Doc d(repo + "/structure/selection.pdf");
        Page p(d.doc, 0);
        megapdf_selectable* s = megapdf_selectable_load(p.page);
        if (s != nullptr) {
            const size_t total = megapdf_selectable_text(s, 0, megapdf_selectable_length(s), nullptr, 0);
            std::vector<unsigned short> small(5, 0xBEEF);
            check(megapdf_selectable_text(s, 0, megapdf_selectable_length(s), small.data(), 4) == total &&
                      small[4] == 0xBEEF && small[0] == 'S',
                  "selection: a short buffer is filled to its capacity and the total returned");
            megapdf_rect one[2] = {};
            one[1].left = 12345;
            check(megapdf_selectable_rects(s, 0, megapdf_selectable_length(s), one, 1) == 11 && one[1].left == 12345,
                  "selection: rects fill to capacity");
            megapdf_selectable_free(s);
        }
    }

    // The dead-handle contract (#551): a page whose document has closed loads nothing and says
    // why, and a snapshot taken before the close keeps answering -- it holds no PDFium state.
    {
        auto bytes = read_file(repo + "/structure/selection.pdf");
        megapdf_document* doc = megapdf_open(bytes.data(), bytes.size(), nullptr);
        megapdf_page* page = doc ? megapdf_load_page(doc, 0) : nullptr;
        megapdf_selectable* before = page ? megapdf_selectable_load(page) : nullptr;
        check(before != nullptr, "selection dead page: a live page loads");
        megapdf_close(doc);
        check(megapdf_selectable_load(page) == nullptr && megapdf_last_error() == MEGAPDF_LAST_ERR_CLOSED,
              "selection dead page: a page whose document closed is refused, with MEGAPDF_LAST_ERR_CLOSED");
        check(before != nullptr && sel_text(before, 0, 16) == "Selection Columns",   // 16 characters: a space is a separator, not a character
              "selection dead page: a snapshot outlives its document");
        megapdf_selectable_free(before);
        megapdf_close_page(page);
    }

    // PDFium's hidden-copy removal (#136) reaches a copy too: fake-bold text copies once.
    {
        Doc d(fixtures + "/doubled.pdf");
        if (d.doc) {
            std::string all;
            for (int i = 0; i < megapdf_page_count(d.doc); i++) {
                Page p(d.doc, i);
                megapdf_selectable* s = megapdf_selectable_load(p.page);
                if (s == nullptr) continue;
                all += sel_text(s, 0, megapdf_selectable_length(s)) + "\n";
                megapdf_selectable_free(s);
            }
            for (const char* needle : {"Fake bold heading", "Filled then stroked", "Two runs"}) {
                size_t count = 0;
                for (size_t at = all.find(needle); at != std::string::npos; at = all.find(needle, at + 1)) count++;
                check(count == 1, std::string("selection doubled: '") + needle + "' copies once", all);
            }
        } else {
            check(false, "selection doubled: doubled.pdf opens");
        }
    }

    // Copy's gate: MEGAPDF_PERMIT_COPY as this open acts on it.
    check(megapdf_permissions_in_effect(nullptr) == 0, "permissions in effect: NULL is nothing");
    {
        Doc plain(fixtures + "/fixture.pdf");
        check(plain.doc && megapdf_permissions_in_effect(plain.doc) == MEGAPDF_PERMIT_ALL,
              "permissions in effect: an unprotected document allows everything");
    }
    {
        const std::string path = std::string(MEGAPDF_SECURITY_FIXTURES) + "/owner-only.pdf";
        Doc restricted(path);
        if (restricted.doc) {
            check((megapdf_permissions_in_effect(restricted.doc) & MEGAPDF_PERMIT_COPY) == 0,
                  "permissions in effect: owner-only.pdf does not allow copying");
            // It still selects: the gate is Copy's, not the selection's.
            Page p(restricted.doc, 0);
            megapdf_selectable* s = megapdf_selectable_load(p.page);
            check(s != nullptr && megapdf_selectable_length(s) > 0,
                  "permissions in effect: a document that forbids copying still selects");
            megapdf_selectable_free(s);
            megapdf_security_override(restricted.doc, 1);
            check((megapdf_permissions_in_effect(restricted.doc) & MEGAPDF_PERMIT_COPY) != 0,
                  "permissions in effect: the person's override reaches Copy");
            megapdf_security info{};
            megapdf_security_info(restricted.doc, &info);
            check((info.permissions & MEGAPDF_PERMIT_COPY) == 0,
                  "permissions in effect: while megapdf_security_info still reports the file's bits");
        } else {
            check(false, "permissions in effect: owner-only.pdf opens");
        }
        Doc owner(path, "o-restricted");
        check(owner.doc && megapdf_permissions_in_effect(owner.doc) == MEGAPDF_PERMIT_ALL,
              "permissions in effect: the owner password allows everything");
    }
}

int main(int argc, char** argv) {
    if (argc < 5) {
        std::fprintf(stderr,
                     "usage: %s <fixtures-dir> <schematic.pdf> <text_runs.txt> <structure-expected-dir> "
                     "[megapdf-cli path]\n",
                     argv[0]);
        return 2;
    }
    // Optional (#355): the built megapdf-cli binary, for the subprocess tests that need real
    // exit codes and stderr, not just the writer's return value. core/CMakeLists.txt's `core`
    // ctest always passes it; a manual run without it just skips those tests, printed as such.
    const std::string cli_path = argc > 5 ? argv[5] : std::string();
    test_null_handles();
    test_open_failures(argv[1]);
    test_document_and_geometry(argv[1]);
    test_dynamic_xfa(argv[1]);
    test_signature_detection(argv[1]);
    test_signature_naming_and_removal(argv[1]);
    test_signature_detection_corpus();
    test_lifecycle(argv[1]);
    test_dead_handles(argv[1]);
    test_open_from_file(argv[1]);
    test_read_from_copy(argv[1]);
    test_fixture_square(argv[1]);
    test_search(argv[1]);
    test_schematic(argv[2]);
    test_text_runs(argv[1], argv[2], argv[3]);
    test_form_fields(argv[1]);
    test_form_field_flags(argv[1]);
    test_stamps(argv[1]);
    test_whiteouts_and_text_boxes(argv[1]);
    test_save_flatten_images(argv[1]);
    test_shrink_progress_and_cancel();
    test_protected_save(argv[1]);
    test_security(argv[1]);
    test_remove_protection();
    test_protect_names_the_dictionary_it_wrote(argv[1]);
    test_subset_font_glyphs();
    test_cid_font_glyphs();
    test_render();
    test_render_page(argv[1]);
    test_render_tints(argv[1]);
    test_render_tint_over_form_fields(argv[1]);
    test_render_clip(argv[1]);
    test_text_editing(argv[1]);
    test_rewrite_fidelity();
    test_edit_scenarios();
    test_edit_beside_fields_and_annotations();
    test_form_xobject_text();
    test_hidden_copies(argv[1]);
    test_far_hidden_copies(argv[1]);
    test_scaled_jpeg_render();
    test_text_in_one_pass(argv[1], argv[2]);
    test_large_image_stand_ins();
    test_huge_image_render_cache();
    test_verdicts_follow_changes();
    test_layout_verdicts();
    test_page_regeneration_verdict();
    test_page_check_cancel_and_concurrency();
    test_user_unit(argv[1]);
    test_redaction_marks(argv[1]);
    test_redaction_fixtures(argv[1]);
    test_redaction_fails_closed(argv[1]);
    test_redaction_xfa(argv[1]);
    test_redaction_clears_undo(argv[1]);
    test_xref_entries_are_findable(argv[1]);
    test_large_file_xref();
    test_large_xref_stream_opens_from_its_table();
    test_structure_goldens(argv[1], argv[2], std::string(MEGAPDF_REPO_FIXTURES), argv[4]);
    test_structure_findability(argv[2]);
    test_structure_no_doubled_copies(argv[1]);
    test_structure_xobject_text(std::string(MEGAPDF_REPO_FIXTURES));
    test_structure_fields(argv[1]);
    test_structure_furniture(std::string(MEGAPDF_REPO_FIXTURES));
    test_structure_reading_order_jump(std::string(MEGAPDF_REPO_FIXTURES));
    test_structure_symbol_bullets(std::string(MEGAPDF_REPO_FIXTURES));
    test_structure_symbol_bullets_document(std::string(MEGAPDF_REPO_FIXTURES));
    test_structure_cancel(argv[2]);
    test_structure_rotated_pages(std::string(MEGAPDF_REPO_FIXTURES));
    test_structure_no_stray_control_characters(argv[1], argv[2], std::string(MEGAPDF_REPO_FIXTURES));
    test_structure_tm_scaled_size(std::string(MEGAPDF_REPO_FIXTURES));
    test_lower_letters();
    test_heavy_weight_names(std::string(MEGAPDF_REPO_FIXTURES));
    test_structure_wrap_hyphen_across_indent();
    test_structure_cross_block_hyphen();
    test_structure_span_font(std::string(MEGAPDF_REPO_FIXTURES));
    test_structure_tagged(std::string(MEGAPDF_REPO_FIXTURES));
    test_structure_tiny_font_size(std::string(MEGAPDF_REPO_FIXTURES));
    test_structure_tagged_mutations(std::string(MEGAPDF_REPO_FIXTURES));
    test_write_text_goldens(std::string(MEGAPDF_REPO_FIXTURES), argv[4]);
    test_write_layout(std::string(MEGAPDF_REPO_FIXTURES), argv[1], argv[4]);
    test_page_numbers_and_page_ends(std::string(MEGAPDF_REPO_FIXTURES));
    test_write_text_nonembedded_fonts(argv[1], argv[4]);
    test_write_text_findability(argv[2]);
    test_write_markdown_goldens(std::string(MEGAPDF_REPO_FIXTURES), argv[4]);
    test_write_text_recognised(std::string(MEGAPDF_REPO_FIXTURES), argv[4]);
    test_image_notes(std::string(MEGAPDF_REPO_FIXTURES), argv[1]);
    test_image_jpx_not_decoded(std::string(MEGAPDF_REPO_FIXTURES));
    test_markdown_round_trips(std::string(MEGAPDF_REPO_FIXTURES), argv[4]);
    test_page_tools(argv[1], std::string(MEGAPDF_REPO_FIXTURES), std::string(MEGAPDF_SECURITY_FIXTURES));
    test_rotation_coordinates(argv[1]);
    test_rotated_content();
    test_selection_columns(std::string(MEGAPDF_REPO_FIXTURES));
    test_selection_hanging_marker(std::string(MEGAPDF_REPO_FIXTURES));
    test_selection_ligatures_and_hyphens(std::string(MEGAPDF_REPO_FIXTURES));
    test_selection_rotated(std::string(MEGAPDF_REPO_FIXTURES));
    test_selection_nothing_to_select(std::string(MEGAPDF_REPO_FIXTURES));
    test_selection_handles_and_permissions(argv[1], std::string(MEGAPDF_REPO_FIXTURES));
    if (cli_path.empty()) {
        std::printf("cli tests: skipped (no megapdf-cli path given on the command line)\n");
    } else {
        test_cli_smoke(argv[1], cli_path);
        test_cli_password(std::string(MEGAPDF_SECURITY_FIXTURES), cli_path);
        test_cli_scan_mixed(std::string(MEGAPDF_REPO_FIXTURES), cli_path);
        test_cli_markdown_smoke(std::string(MEGAPDF_REPO_FIXTURES), cli_path);
        test_cli_pages(argv[1], cli_path);
        test_cli_unreadable_document(argv[1], cli_path);
    }
    if (failures == 0) std::printf("core tests: all passed\n");
    else std::fprintf(stderr, "core tests: %d failure(s)\n", failures);
    return failures == 0 ? 0 : 1;
}
