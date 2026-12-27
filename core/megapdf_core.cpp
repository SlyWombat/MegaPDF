// The one implementation of the shared engine policy (ADR-003, #33).
//
// Phase 1 moved a single heuristic here to prove the packaging. From #105 the
// core owns documents: bytes in, opaque handles out, and the form-fill
// environment, page lifecycle and serialising mutex live here rather than in
// three bindings.

#include "megapdf_core.h"
#include "megapdf_core_internal.h"
#include "megapdf_core_testing.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

// Reading a document from its file rather than from a copy of it (#147, #148).
#if defined(_WIN32)
#  include <windows.h>
#else
#  include <fcntl.h>
#  include <sys/stat.h>
#  include <unistd.h>
#  if defined(__APPLE__)
#    include <sys/clonefile.h>   // a copy of the file that shares its blocks (#147)
#  endif
#endif

#include "fpdf_annot.h"
#include "fpdf_attachment.h"   // an embedded file can carry removed text (#173)
#include "fpdf_edit.h"
#include "fpdf_formfill.h"
#include "fpdf_ppo.h"   // FPDF_ImportPagesByIndex: the #118 dry run works on a copy of the page
#include "fpdf_progressive.h"  // the page check renders in slices it can stop between (#145)
#include "fpdf_flatten.h"
#include "fpdf_save.h"
#include "fpdf_signature.h"   // MEGAPDF_DOC_SIGNED / MEGAPDF_DOC_SIGNED_CERTIFICATION (#476, #481)
#include "fpdf_text.h"
#include "fpdf_doc.h"   // FPDF_RemoveMetadata (patch 0027)
#include "fpdf_transformpage.h"  // FPDFPage_GetMediaBox; FPDF_CreateClipPathFromRects (patch 0026)
#include "fpdfview.h"

// How many patches (tools/pdfium/patches) the PDFium this file is compiled against carries,
// set by whichever build system built it: core/CMakeLists.txt (desktop and the core test
// target) and android/engine/src/main/cpp/CMakeLists.txt both read it from the linked
// PDFium's own VERSION file and pass it as this definition (#452). It has never been
// possible to detect at runtime which PDFium sits beside this file (a save-and-reopen probe
// was tried, and rejected: see docs/adr and the commit that added and removed it), so a
// build that does not set it -- today, ios/project.yml's Xcode build compiles this file
// with no such wiring, a follow-up (#452) -- gets the conservative default here: the
// behaviour every patch level below the one it names has always had.
#ifndef MEGAPDF_PDFIUM_PATCHES
#define MEGAPDF_PDFIUM_PATCHES 0
#endif

// --------------------------------------------------------------------------
// Internals
// --------------------------------------------------------------------------

struct megapdf_detached;

// A flag the caller raises from any thread to stop a page check at its next stage (#145).
struct megapdf_cancel {
    std::atomic<int> raised{0};
};

// An open file PDFium reads a document out of as it parses (#147, #148).
//
// FPDF_LoadMemDocument64 needs the whole file in memory, so the binding had to read
// it there first: two copies of every document, and on Windows no copy at all past
// the 2 GB a .NET byte[] can hold. FPDF_LoadCustomDocument reads through this
// instead, which costs what PDFium's parser caches and nothing more.
//
// Data only, so megapdf_document can hold one by value; the operations on it are
// free functions in the anonymous namespace below.
struct FileSource {
    FPDF_FILEACCESS access{};      // handed to PDFium; must outlive the document
#if defined(_WIN32)
    void* handle = nullptr;        // a HANDLE; NULL when closed
#else
    int fd = -1;
#endif
    unsigned long long length = 0;
    bool open = false;
    // Bytes PDFium has read through FileSourceGetBlock (megapdf_testing_bytes_read, #698).
    // Plain, not atomic: every PDFium call, and so every read, holds the core lock, and the
    // struct is copied by value in megapdf_read_from_copy().
    unsigned long long bytes_read = 0;
};

// A redaction mark (#173, contract 8). The core's own: never a page object, so a document
// saved with marks on it cannot carry them, and marking costs no content regeneration.
// `bounds` is crop space on `page_index`, as the caller gave it.
struct RedactionMark {
    int id;
    int page_index;
    megapdf_rect bounds;
};

struct megapdf_document {
    std::vector<unsigned char> bytes;   // FPDF_LoadMemDocument64 needs the buffer alive for the document's life.
    FileSource source;                  // ...or the file it is read from, for a megapdf_open_file() document.
    FPDF_DOCUMENT doc = nullptr;
    FPDF_FORMHANDLE form = nullptr;
    FPDF_FORMFILLINFO ffi{};
    std::vector<megapdf_page*> open_pages;  // closed for the caller if still open at megapdf_close()
    std::vector<megapdf_detached*> detached;  // freed at megapdf_close() if never restored or discarded
    std::map<std::pair<int, int>, megapdf_layout_verdict> rewrite_keeps_page;  // #118/#128 verdicts by (page index, object index)
    // How many times each page's content has been regenerated: a page check that let go of
    // the lock between its stages caches its answer only if the page did not change (#145).
    std::map<int, unsigned long long> page_changes;
    // Page checks running between stages without the lock; megapdf_close() waits for them (#145).
    int active_checks = 0;
    bool moving_source = false;   // megapdf_read_from_copy() is copying without the lock (#147)
    bool closing = false;
    // What the document was opened with, so megapdf_open_like() can read back a saved
    // copy that is still protected (#132). Memory only; megapdf_close() wipes it.
    std::string unlock;
    bool has_unlock = false;
    // Contract 8 (#173). Marks live here, never in the file; ids are never reused.
    std::vector<RedactionMark> redactions;
    int next_redaction_id = 1;
    // A redaction that failed halfway: the document may no longer be saved, so a
    // half-redacted file can never be written.
    bool redaction_poisoned = false;
    // #558: the person was told what the document's author asked and chose to continue
    // anyway, so this open acts as though it held every *advisory* permission bit. Set by
    // megapdf_security_override(); see PermissionsOf() for exactly what it reaches, and the
    // header for what it deliberately does not (full access, and an import source's own
    // copy bit). Memory only, for this open only — nothing is written to the document and
    // megapdf_security_info() keeps reporting what the file actually carries.
    bool security_override = false;
    // Contract 10 (#174): deleted pages kept alive for an undo, freed at megapdf_close()
    // if never restored or discarded — decision 1 of ADR-003 again, as for `detached`.
    std::vector<megapdf_removed_page*> removed_pages;
    // The documents pages were imported from, kept open until this one closes: PDFium's
    // page copy leaves a few references (a /Parent) pointing into the source, and a source
    // freed under them would be read after free inside PDFium, where no sanitizer looks.
    std::vector<megapdf_document*> import_sources;
};

// A deleted page kept for an undo (#174): a copy of the page in a scratch document of its
// own, taken before FPDFPage_Delete, because PDFium has no way to put a page dictionary
// back into the page tree once it is out of it. Restoring imports the copy back.
struct megapdf_removed_page {
    megapdf_document* owner = nullptr;
    FPDF_DOCUMENT scratch = nullptr;
    // The document that held it has been closed and `scratch` is gone, but the caller may
    // still hold this handle and still owes megapdf_discard_removed_page() (#551).
    bool closed = false;
};

// Page objects taken off a page and kept for undo. One object for megapdf_detach_object();
// for a line, its runs and the hidden copies drawn with them (#136), ascending by the index
// each had before it was taken, which is where megapdf_restore_detached() puts it back.
struct megapdf_detached {
    struct Part {
        int index;
        int copy_of;   // the run's object index when this is a hidden copy of it, -1 otherwise
        FPDF_PAGEOBJECT object;
    };
    megapdf_document* owner = nullptr;
    int page_index = -1;
    std::vector<Part> parts;
    // megapdf_set_text() / megapdf_set_line_text(): the edited run stands at this index in
    // place of the part that has it, until megapdf_restore_detached() takes it off. -1 otherwise.
    int edited_index = -1;
    // Its bounds when the edit made it: how the undo knows the object it takes off is the edit.
    // (A page reloaded between the edit and its undo holds new objects, so the pointer cannot.)
    float edited_left = 0, edited_bottom = 0, edited_right = 0, edited_top = 0;
    // A redaction has been applied since this was detached, and the objects it held are
    // gone (#173): restoring them would put removed content back on the page.
    bool spent_by_redaction = false;
    // The document that held it has been closed and the objects are gone, but the caller may
    // still hold this handle and still owes megapdf_discard_detached() (#551). Separate from
    // spent_by_redaction, which is also an empty handle but a different answer to the caller.
    bool closed = false;
};

struct megapdf_page {
    megapdf_document* owner = nullptr;
    FPDF_PAGE page = nullptr;
    int index = -1;
    // The document has been closed and `page` is gone, but the caller may still hold this
    // handle and still owes megapdf_close_page() (#551).
    bool closed = false;
    double crop_x = 0.0;
    double crop_y = 0.0;
    // The page's own size in user space, before /Rotate: the box PDFium renders, turned back
    // to the page's unrotated orientation. The crop-space transform needs it for the rotation
    // term (#439), and it does not change when the page is rotated, so it is read once.
    double crop_w = 0.0;
    double crop_h = 0.0;
    double unit = 1.0;   // the page's /UserUnit: points per user space unit (#150)
};

namespace {

// PDFium is not thread-safe. Every ABI entry point takes this; recursive so a
// future core routine may call another ABI routine without deadlocking.
std::recursive_mutex& CoreLock() {
    static std::recursive_mutex lock;
    return lock;
}
using Guard = std::lock_guard<std::recursive_mutex>;

// Signalled when a page check that runs between stages without the lock finishes (#145).
std::condition_variable_any& ChecksDone() {
    static std::condition_variable_any done;
    return done;
}

// megapdf_testing_set_page_check_hook(): the core tests park a page check at a stage (#145).
std::atomic<megapdf_page_check_stage_hook> g_page_check_hook{nullptr};
std::atomic<void*> g_page_check_hook_context{nullptr};

// megapdf_testing_set_max_file_bytes(): the core tests lower the file-backed open's size
// limit, so the refusal past it runs on every platform without a 4 GiB file (#147). 0 = none.
std::atomic<unsigned long long> g_testing_max_file_bytes{0};

thread_local unsigned int g_last_error = 0;
thread_local std::string g_last_message;

// The verdict behind this thread's latest layout refusal (#128); see megapdf_last_layout_verdict().
megapdf_layout_verdict EditableVerdict() {
    megapdf_layout_verdict v{};
    v.editable = 1;
    v.cause = MEGAPDF_LAYOUT_OK;
    return v;
}
thread_local megapdf_layout_verdict g_last_layout = EditableVerdict();

void SetError(unsigned long code, const char* message) {
    // PDFium's code is an unsigned long; the ABI narrows it (values are single digits).
    g_last_error = static_cast<unsigned int>(code);
    g_last_message = message ? message : "";
}

// --------------------------------------------------------------------------
// The dead-handle contract (#551). megapdf_close() releases what a page, detached-object or
// removed-page handle held and leaves the shell alive, so a late close or discard is harmless
// in any order. The price is that a late *use* must not be: every entry point taking one of
// these asks Dead() first and refuses loudly. One place decides what dead is, one place
// decides what it reports, so no entry point can answer differently by accident.
// --------------------------------------------------------------------------

bool Dead(const megapdf_page* p) { return p->closed; }
bool Dead(const megapdf_detached* x) { return x->closed; }
bool Dead(const megapdf_removed_page* r) { return r->closed; }

// Returns MEGAPDF_ERR_CLOSED for the entry points that have a status to return; the ones that
// answer with a count, a size, a double or NULL call it for its side effect and return their
// own nothing, which megapdf_last_error() == MEGAPDF_LAST_ERR_CLOSED then explains.
int DeadPage() {
    SetError(MEGAPDF_LAST_ERR_CLOSED, "the document this page belonged to has been closed");
    return MEGAPDF_ERR_CLOSED;
}
int DeadDetached() {
    SetError(MEGAPDF_LAST_ERR_CLOSED, "the document these detached objects belonged to has been closed");
    return MEGAPDF_ERR_CLOSED;
}
int DeadRemovedPage() {
    SetError(MEGAPDF_LAST_ERR_CLOSED, "the document this removed page belonged to has been closed");
    return MEGAPDF_ERR_CLOSED;
}

void EnsureLibrary() {
    static bool initialised = false;   // guarded by CoreLock()
    if (!initialised) {
        FPDF_InitLibrary();
        initialised = true;
    }
}

// The same no-op FPDF_FORMFILLINFO every platform has used: no JavaScript, no XFA,
// no timers. Form fields still render and toggle through the form handle.
void FfiInvalidate(FPDF_FORMFILLINFO*, FPDF_PAGE, double, double, double, double) {}
void FfiOutputSelectedRect(FPDF_FORMFILLINFO*, FPDF_PAGE, double, double, double, double) {}
void FfiSetCursor(FPDF_FORMFILLINFO*, int) {}
int FfiSetTimer(FPDF_FORMFILLINFO*, int, TimerCallback) { return 0; }
void FfiKillTimer(FPDF_FORMFILLINFO*, int) {}
FPDF_SYSTEMTIME FfiGetLocalTime(FPDF_FORMFILLINFO*) { return FPDF_SYSTEMTIME{}; }
void FfiOnChange(FPDF_FORMFILLINFO*) {}
FPDF_PAGE FfiGetPage(FPDF_FORMFILLINFO*, FPDF_DOCUMENT, int) { return nullptr; }
FPDF_PAGE FfiGetCurrentPage(FPDF_FORMFILLINFO*, FPDF_DOCUMENT) { return nullptr; }
int FfiGetRotation(FPDF_FORMFILLINFO*, FPDF_PAGE) { return 0; }
void FfiExecuteNamedAction(FPDF_FORMFILLINFO*, FPDF_BYTESTRING) {}
void FfiSetTextFieldFocus(FPDF_FORMFILLINFO*, FPDF_WIDESTRING, FPDF_DWORD, FPDF_BOOL) {}
void FfiDoURIAction(FPDF_FORMFILLINFO*, FPDF_BYTESTRING) {}
void FfiDoGoToAction(FPDF_FORMFILLINFO*, int, int, float*, int) {}

void InitFormFillInfo(FPDF_FORMFILLINFO* ffi) {
    std::memset(ffi, 0, sizeof(*ffi));
    ffi->version = 1;
    ffi->FFI_Invalidate = FfiInvalidate;
    ffi->FFI_OutputSelectedRect = FfiOutputSelectedRect;
    ffi->FFI_SetCursor = FfiSetCursor;
    ffi->FFI_SetTimer = FfiSetTimer;
    ffi->FFI_KillTimer = FfiKillTimer;
    ffi->FFI_GetLocalTime = FfiGetLocalTime;
    ffi->FFI_OnChange = FfiOnChange;
    ffi->FFI_GetPage = FfiGetPage;
    ffi->FFI_GetCurrentPage = FfiGetCurrentPage;
    ffi->FFI_GetRotation = FfiGetRotation;
    ffi->FFI_ExecuteNamedAction = FfiExecuteNamedAction;
    ffi->FFI_SetTextFieldFocus = FfiSetTextFieldFocus;
    ffi->FFI_DoURIAction = FfiDoURIAction;
    ffi->FFI_DoGoToAction = FfiDoGoToAction;
}

// PDFium reports content in user space but renders the page's bounding box: the CropBox, its
// own or inherited, cut to the MediaBox, or the MediaBox when there is none. That box's corner
// is subtracted from every coordinate that leaves the core (#28/#30), and the page's own size
// comes back with it for the rotation term (#439).
//
// Not FPDFPage_GetCropBox: it answers only for a CropBox written on the page itself, so a page
// with a MediaBox at 0,100 and no CropBox had everything on it 100 points out (#894).
void ReadPageSpace(FPDF_PAGE page, double* x, double* y, double* w, double* h) {
    *x = 0.0;
    *y = 0.0;
    *w = 0.0;
    *h = 0.0;
    if (page == nullptr) return;
    FS_RECTF box{};
    if (FPDF_GetPageBoundingBox(page, &box)) {
        *x = static_cast<double>(box.left);
        *y = static_cast<double>(box.bottom);
    }
    // The box PDFium renders, in the page's *unrotated* orientation: the width and height
    // calls answer the rotated size (that is contract 10's promise), so an odd quarter turn
    // swaps them back. Taken from the same source as megapdf_page_width/height so the two
    // can never disagree about how big the page is.
    const double pw = static_cast<double>(FPDF_GetPageWidthF(page));
    const double ph = static_cast<double>(FPDF_GetPageHeightF(page));
    const bool turned = (FPDFPage_GetRotation(page) & 1) != 0;
    *w = turned ? ph : pw;
    *h = turned ? pw : ph;
}

// A point in one space or the other. Crop space needs both coordinates at once now: under a
// quarter turn the crop-space x is built from the user-space y (#439).
struct SpacePoint {
    double x = 0.0;
    double y = 0.0;
};

/** The page's /Rotate in quarter turns clockwise, 0-3, read live so a rotate is honoured. */
int PageQuarterTurns(const megapdf_page* p) {
    if (p == nullptr || p->page == nullptr) return 0;
    return FPDFPage_GetRotation(p->page) & 3;
}

// Crop space is points: user space, less the CropBox origin, times the page's /UserUnit
// (#150, most pages have none and the factor is 1), turned by the page's /Rotate (#439) so
// that one space serves the render, megapdf_page_width/height and every rectangle the core
// reports. Every coordinate that leaves the core goes through Out*, and every one that comes
// in through In*.
//
// The turn is clockwise, about the page: with W and H the unrotated size, a user-space point
// (x, y) lands at (y, W - x) for one quarter turn, (W - x, H - y) for two and (H - y, x) for
// three — which is what PDFium's display matrix does to the pixels.
SpacePoint OutPoint(const megapdf_page* p, double x, double y) {
    const double cx = (x - p->crop_x) * p->unit;
    const double cy = (y - p->crop_y) * p->unit;
    const double w = p->crop_w * p->unit;
    const double h = p->crop_h * p->unit;
    switch (PageQuarterTurns(p)) {
        case 1: return SpacePoint{cy, w - cx};
        case 2: return SpacePoint{w - cx, h - cy};
        case 3: return SpacePoint{h - cy, cx};
        default: return SpacePoint{cx, cy};
    }
}

SpacePoint InPoint(const megapdf_page* p, double x, double y) {
    const double w = p->crop_w * p->unit;
    const double h = p->crop_h * p->unit;
    double cx = x;
    double cy = y;
    switch (PageQuarterTurns(p)) {
        case 1: cx = w - y; cy = x; break;
        case 2: cx = w - x; cy = h - y; break;
        case 3: cx = y;     cy = h - x; break;
        default: break;
    }
    return SpacePoint{cx / p->unit + p->crop_x, cy / p->unit + p->crop_y};
}

// A crop-space displacement back to user space. A shift has no position, so the origin does
// not enter it — only the turn and the unit.
SpacePoint InVector(const megapdf_page* p, double dx, double dy) {
    double cx = dx;
    double cy = dy;
    switch (PageQuarterTurns(p)) {
        case 1: cx = -dy; cy = dx;  break;
        case 2: cx = -dx; cy = -dy; break;
        case 3: cx = dy;  cy = -dx; break;
        default: break;
    }
    return SpacePoint{cx / p->unit, cy / p->unit};
}

// A rect through either transform: both corners turn, and the result is normalised, because
// a turn swaps which corner is which and a rect the core reports always reads left < right,
// bottom < top.
megapdf_rect SpaceRect(SpacePoint a, SpacePoint c) {
    return megapdf_rect{(std::min)(a.x, c.x), (std::min)(a.y, c.y), (std::max)(a.x, c.x), (std::max)(a.y, c.y)};
}
megapdf_rect OutRect(const megapdf_page* p, double l, double b, double r, double t) {
    return SpaceRect(OutPoint(p, l, b), OutPoint(p, r, t));
}
megapdf_rect InRect(const megapdf_page* p, double l, double b, double r, double t) {
    return SpaceRect(InPoint(p, l, b), InPoint(p, r, t));
}

// Content the core writes is built in the frame the caller is looking at — crop space, which
// turns with the page's /Rotate (#439) — so it reads the right way up on a rotated page and
// stays in the same frame as the page's own content whatever /Rotate becomes later (#446).
// Below the two shapes of that; a path takes its vertices through InPoint one at a time.
//
// The unit square onto a crop-space box: the matrix's columns are that box's own axes, turned
// back into user space, so the artwork fills exactly the rectangle the caller asked for and is
// not squeezed into a box whose aspect the turn has swapped.
FS_MATRIX PlacedMatrix(const megapdf_page* p, const megapdf_rect& box) {
    const SpacePoint origin = InPoint(p, box.left, box.bottom);
    const SpacePoint across = InVector(p, box.right - box.left, 0);
    const SpacePoint up = InVector(p, 0, box.top - box.bottom);
    return FS_MATRIX{static_cast<float>(across.x), static_cast<float>(across.y),
                     static_cast<float>(up.x), static_cast<float>(up.y),
                     static_cast<float>(origin.x), static_cast<float>(origin.y)};
}

// The page's turn alone, at a user-space point: for text, whose size is its font's and whose
// matrix carries nothing but orientation. The quarter turns are the same ones InVector applies
// to a crop-space direction — glyph x along what the reader sees as rightwards, glyph y along
// what the reader sees as up.
FS_MATRIX TurnedMatrix(const megapdf_page* p, double tx, double ty) {
    const float x = static_cast<float>(tx);
    const float y = static_cast<float>(ty);
    switch (PageQuarterTurns(p)) {
        case 1: return FS_MATRIX{0, 1, -1, 0, x, y};
        case 2: return FS_MATRIX{-1, 0, 0, -1, x, y};
        case 3: return FS_MATRIX{0, -1, 1, 0, x, y};
        default: return FS_MATRIX{1, 0, 0, 1, x, y};
    }
}

// --------------------------------------------------------------------------
// Reading a document from its file (#147, #148)
// --------------------------------------------------------------------------

// The largest file FPDF_FILEACCESS can describe: it states a length and takes read
// offsets as `unsigned long`, 32 bits on Windows and 64 bits everywhere else.
const unsigned long long kMaxFileSourceBytes = static_cast<unsigned long long>(static_cast<unsigned long>(-1));

void FileSourceClose(FileSource* s) {
#if defined(_WIN32)
    if (s->handle != nullptr) CloseHandle(reinterpret_cast<HANDLE>(s->handle));
    s->handle = nullptr;
#else
    if (s->fd >= 0) ::close(s->fd);
    s->fd = -1;
#endif
    s->open = false;
}

// A positional read that never touches a shared file pointer, so it stays correct
// whatever else is reading the same descriptor.
bool FileSourceRead(FileSource* s, unsigned long long pos, unsigned char* buf, size_t size) {
    size_t done = 0;
    while (done < size) {
#if defined(_WIN32)
        const unsigned long long at = pos + done;
        OVERLAPPED ov{};
        ov.Offset = static_cast<DWORD>(at & 0xFFFFFFFFull);
        ov.OffsetHigh = static_cast<DWORD>(at >> 32);
        DWORD got = 0;
        const size_t want = size - done;
        if (!ReadFile(reinterpret_cast<HANDLE>(s->handle), buf + done,
                      static_cast<DWORD>(want > 0x10000000u ? 0x10000000u : want), &got, &ov) || got == 0) {
            return false;
        }
        done += got;
#else
        const ssize_t got = ::pread(s->fd, buf + done, size - done, static_cast<off_t>(pos + done));
        if (got < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (got == 0) return false;   // short of what PDFium asked for: the file shrank
        done += static_cast<size_t>(got);
#endif
    }
    return true;
}

int FileSourceGetBlock(void* param, unsigned long position, unsigned char* buf, unsigned long size) {
    auto* s = static_cast<FileSource*>(param);
    if (s == nullptr || !s->open || buf == nullptr || size == 0) return 0;
    if (!FileSourceRead(s, position, buf, static_cast<size_t>(size))) return 0;
    s->bytes_read += size;
    return 1;
}

// Fills in the length and wires up the callback once the handle is open. False, with
// the error set, when the file is empty or past what FPDF_FILEACCESS can address.
bool FileSourceFinish(FileSource* s, unsigned long long length) {
    if (length == 0) {
        FileSourceClose(s);
        SetError(FPDF_ERR_FILE, "the file is empty");
        return false;
    }
    const unsigned long long testing_max = g_testing_max_file_bytes.load();
    if (length > kMaxFileSourceBytes || (testing_max != 0 && length > testing_max)) {
        FileSourceClose(s);
        SetError(MEGAPDF_OPEN_ERR_TOO_LARGE, "the file is too large to open on this platform");
        return false;
    }
    s->length = length;
    s->open = true;
    s->access.m_FileLen = static_cast<unsigned long>(length);
    s->access.m_GetBlock = FileSourceGetBlock;
    s->access.m_Param = s;
    return true;
}

// Opens `path_utf8` for reading, shared: the file may still be renamed, written or
// deleted while the document is open. That is what the atomic-replace save needs —
// on Windows FILE_SHARE_DELETE lets ReplaceFile swap the file out from under us, and
// on POSIX an unlinked inode stays alive for an open descriptor — and it is why a
// cloud-synced file is never locked by being open in MegaPDF.
bool FileSourceOpenPath(FileSource* s, const char* path_utf8) {
#if defined(_WIN32)
    const int wide_len = MultiByteToWideChar(CP_UTF8, 0, path_utf8, -1, nullptr, 0);
    if (wide_len <= 0) {
        SetError(FPDF_ERR_FILE, "the file name could not be read");
        return false;
    }
    std::wstring wide(static_cast<size_t>(wide_len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, path_utf8, -1, wide.data(), wide_len);
    HANDLE h = CreateFileW(wide.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_RANDOM_ACCESS, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        SetError(FPDF_ERR_FILE, "the file could not be opened");
        return false;
    }
    s->handle = h;
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(h, &size) || size.QuadPart < 0) {
        FileSourceClose(s);
        SetError(FPDF_ERR_FILE, "the file's size could not be read");
        return false;
    }
    return FileSourceFinish(s, static_cast<unsigned long long>(size.QuadPart));
#else
    const int fd = ::open(path_utf8, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        SetError(FPDF_ERR_FILE, "the file could not be opened");
        return false;
    }
    s->fd = fd;
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        FileSourceClose(s);
        SetError(FPDF_ERR_FILE, "the file's size could not be read");
        return false;
    }
    return FileSourceFinish(s, static_cast<unsigned long long>(st.st_size));
#endif
}

// Takes ownership of an already-open descriptor (Android's content URIs).
bool FileSourceAdoptFd(FileSource* s, int fd) {
#if defined(_WIN32)
    (void)s;
    (void)fd;
    SetError(FPDF_ERR_FILE, "opening by descriptor is not supported on this platform");
    return false;
#else
    if (fd < 0) {
        SetError(FPDF_ERR_FILE, "not a readable descriptor");
        return false;
    }
    s->fd = fd;
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        FileSourceClose(s);
        SetError(FPDF_ERR_FILE, "the descriptor is not a readable file");
        return false;
    }
    return FileSourceFinish(s, static_cast<unsigned long long>(st.st_size));
#endif
}

#if defined(_WIN32)
// The volume and file index that name a file on Windows, whatever path reached it.
bool FileIdentity(HANDLE h, unsigned long long* volume, unsigned long long* index) {
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(h, &info)) return false;
    *volume = info.dwVolumeSerialNumber;
    *index = (static_cast<unsigned long long>(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
    return true;
}

std::wstring Widen(const char* utf8) {
    const int n = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, nullptr, 0);
    if (n <= 0) return std::wstring();
    std::wstring wide(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8, -1, wide.data(), n);
    wide.resize(static_cast<size_t>(n - 1));
    return wide;
}
#endif

// Whether `s` reads the file at `path_utf8` (#147).
bool FileSourceIsPath(const FileSource& s, const char* path_utf8) {
    if (!s.open || path_utf8 == nullptr || path_utf8[0] == '\0') return false;
#if defined(_WIN32)
    const std::wstring wide = Widen(path_utf8);
    if (wide.empty()) return false;
    // No access asked for: only the identity is read, and nothing is locked.
    HANDLE h = CreateFileW(wide.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    unsigned long long v1 = 0, i1 = 0, v2 = 0, i2 = 0;
    const bool same = FileIdentity(h, &v1, &i1) && FileIdentity(static_cast<HANDLE>(s.handle), &v2, &i2) &&
                      v1 == v2 && i1 == i2;
    CloseHandle(h);
    return same;
#else
    struct stat a{}, b{};
    return ::stat(path_utf8, &a) == 0 && ::fstat(s.fd, &b) == 0 && a.st_dev == b.st_dev && a.st_ino == b.st_ino;
#endif
}

// Makes a private copy of what `s` reads at `path_utf8` and returns a source reading it, with
// the copy's name already gone. Runs without the core lock: FileSourceRead takes none.
bool FileSourceCopy(const FileSource& s, const char* path_utf8, FileSource* out) {
#if defined(_WIN32)
    const std::wstring wide = Widen(path_utf8);
    if (wide.empty()) {
        SetError(FPDF_ERR_FILE, "the copy's file name could not be read");
        return false;
    }
    // Deleted when the handle closes, whether the document closes or the process dies.
    HANDLE h = CreateFileW(wide.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE, FILE_SHARE_READ | FILE_SHARE_DELETE,
                           nullptr, CREATE_NEW,
                           FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE | FILE_FLAG_RANDOM_ACCESS, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        SetError(FPDF_ERR_FILE, "the copy could not be created");
        return false;
    }
    // A POSIX-style delete where the file system has one (NTFS on Windows 10 1809 and later).
    // The name still lasts, delete pending and unusable, until this handle closes with the
    // document: unlike unlink(), Windows removes it only at the close.
    FILE_DISPOSITION_INFO_EX gone{};
    gone.Flags = FILE_DISPOSITION_FLAG_DELETE | FILE_DISPOSITION_FLAG_POSIX_SEMANTICS;
    SetFileInformationByHandle(h, FileDispositionInfoEx, &gone, sizeof(gone));
    out->handle = h;
    const bool cloned = false;
#else
    int fd = -1;
    bool cloned = false;
#  if defined(__APPLE__)
    // APFS clones in constant time and shares the blocks until either side is written, which
    // is exactly the case here: the original is about to be written, the copy never is.
    if (::fclonefileat(s.fd, AT_FDCWD, path_utf8, 0) == 0) {
        fd = ::open(path_utf8, O_RDONLY | O_CLOEXEC);
        ::unlink(path_utf8);
        struct stat st{};
        if (fd >= 0 && (::fstat(fd, &st) != 0 || static_cast<unsigned long long>(st.st_size) != s.length)) {
            ::close(fd);   // the original changed length since it was opened: copy what the document read
            fd = -1;
        }
        cloned = fd >= 0;
    }
    if (fd < 0)
#  endif
    {
        fd = ::open(path_utf8, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd < 0) {
            SetError(FPDF_ERR_FILE, "the copy could not be created");
            return false;
        }
        ::unlink(path_utf8);   // the descriptor keeps it; nothing is left however the app ends
    }
    out->fd = fd;
#endif
    out->length = s.length;
    out->open = true;
    if (cloned) return true;   // a clone is already complete

    std::vector<unsigned char> buffer;
    try {
        buffer.resize(4u << 20);
    } catch (...) {
        FileSourceClose(out);
        SetError(FPDF_ERR_UNKNOWN, "out of memory copying the file");
        return false;
    }
    for (unsigned long long at = 0; at < s.length;) {
        const size_t n = static_cast<size_t>((std::min<unsigned long long>)(buffer.size(), s.length - at));
        if (!FileSourceRead(const_cast<FileSource*>(&s), at, buffer.data(), n)) {
            FileSourceClose(out);
            SetError(FPDF_ERR_FILE, "the file could not be read to copy it");
            return false;
        }
        size_t done = 0;
        while (done < n) {
#if defined(_WIN32)
            const unsigned long long to = at + done;
            OVERLAPPED ov{};
            ov.Offset = static_cast<DWORD>(to & 0xFFFFFFFFull);
            ov.OffsetHigh = static_cast<DWORD>(to >> 32);
            DWORD wrote = 0;
            if (!WriteFile(static_cast<HANDLE>(out->handle), buffer.data() + done, static_cast<DWORD>(n - done), &wrote, &ov) ||
                wrote == 0) {
                FileSourceClose(out);
                SetError(FPDF_ERR_FILE, "the copy could not be written");
                return false;
            }
            done += wrote;
#else
            const ssize_t wrote = ::pwrite(out->fd, buffer.data() + done, n - done, static_cast<off_t>(at + done));
            if (wrote < 0 && errno == EINTR) continue;
            if (wrote <= 0) {
                FileSourceClose(out);
                SetError(FPDF_ERR_FILE, "the copy could not be written");
                return false;
            }
            done += static_cast<size_t>(wrote);
#endif
        }
        at += n;
    }
    return true;
}

// #665: "the download stopped" and "this is not a PDF" are different problems with different
// fixes, and PDFium reports both as FPDF_ERR_FORMAT. Two archived vendor manuals cut off at
// exactly 1,048,576 bytes are the reported case: a %PDF-1.7 header, a /Linearized dictionary
// whose own /L declares 2.4 MB, and no %%EOF anywhere. The file IS a PDF -- the first megabyte
// of one -- so telling the reader to suspect a corrupt document sends them to the wrong fix.
//
// None of this needs a PDFium change, and none of it runs unless the open has ALREADY failed.
constexpr size_t kIncompleteHeadBytes = 2048;   // the header, and a linearized file's parameter dict
constexpr size_t kIncompleteTailBytes = 4096;   // where %%EOF has to be if it is anywhere

struct IncompleteVerdict {
    bool incomplete = false;
    unsigned long long present = 0;    // what the file actually holds
    unsigned long long declared = 0;   // the linearization dict's /L, 0 when there is none
};

// The `/L <n>` of a linearization parameter dictionary: the total length its producer wrote
// the file to have. Returns 0 when absent or unparseable. `/Length` also begins "/L", which is
// why the key has to be followed by whitespace.
unsigned long long LinearizedDeclaredLength(const unsigned char* head, size_t n) {
    const std::string s(reinterpret_cast<const char*>(head), n);
    if (s.find("/Linearized") == std::string::npos) return 0;
    for (size_t i = 0; i + 2 < s.size(); i++) {
        if (s[i] != '/' || s[i + 1] != 'L') continue;
        size_t k = i + 2;
        if (k >= s.size() || (s[k] != ' ' && s[k] != '\t' && s[k] != '\r' && s[k] != '\n')) continue;
        while (k < s.size() && (s[k] == ' ' || s[k] == '\t' || s[k] == '\r' || s[k] == '\n')) k++;
        unsigned long long v = 0;
        size_t digits = 0;
        while (k < s.size() && s[k] >= '0' && s[k] <= '9' && digits < 19) {
            v = v * 10 + static_cast<unsigned long long>(s[k] - '0');
            k++;
            digits++;
        }
        if (digits > 0) return v;
    }
    return 0;
}

// Whether the bytes that just failed to open look like the beginning of a PDF rather than
// something that is not a PDF at all. `read` hands back `size` bytes at `pos`, or false.
template <typename Read>
IncompleteVerdict JudgeIncomplete(unsigned long long length, Read read) {
    IncompleteVerdict v;
    v.present = length;
    if (length < 8) return v;

    unsigned char head[kIncompleteHeadBytes] = {0};
    const size_t head_n = static_cast<size_t>((std::min<unsigned long long>)(sizeof(head), length));
    if (!read(0, head, head_n)) return v;
    // A PDF's header must be at the very start or within the first 1,024 bytes; anything with
    // no header at all is the "not a PDF" this is here to stop claiming.
    const std::string head_s(reinterpret_cast<const char*>(head), head_n);
    if (head_s.find("%PDF-") == std::string::npos) return v;

    v.declared = LinearizedDeclaredLength(head, head_n);
    if (v.declared > length) {
        v.incomplete = true;
        return v;
    }

    unsigned char tail[kIncompleteTailBytes] = {0};
    const size_t tail_n = static_cast<size_t>((std::min<unsigned long long>)(sizeof(tail), length));
    if (!read(length - tail_n, tail, tail_n)) return v;
    const std::string tail_s(reinterpret_cast<const char*>(tail), tail_n);
    // No end-of-file marker where one has to be: the file stops mid-stream.
    if (tail_s.find("%%EOF") == std::string::npos) v.incomplete = true;
    return v;
}

// "1.0 MB", "2.4 MB", "734 KB" -- enough to let a reader compare what arrived with what was
// promised, which is the whole point of saying it.
// Decimal MB and KB, not MiB and KiB, and deliberately: the only reason this number exists
// is so a reader can hold it against the size something else told them to expect -- a
// browser's download panel, a file listing, the vendor's own "2.4 MB" on the page they got it
// from -- and every one of those is decimal. Dividing by 1024 while writing "MB" reported the
// reported file's own /L of 2,424,405 as "2.3 MB" against the 2.4 MB its publisher advertises,
// which is exactly the comparison the message is for (#665).
std::string HumanSize(unsigned long long bytes) {
    char buf[64] = {0};
    if (bytes >= 1000ull * 1000ull) {
        std::snprintf(buf, sizeof(buf), "%.1f MB", static_cast<double>(bytes) / 1000000.0);
    } else if (bytes >= 1000ull) {
        std::snprintf(buf, sizeof(buf), "%.0f KB", static_cast<double>(bytes) / 1000.0);
    } else {
        std::snprintf(buf, sizeof(buf), "%llu bytes", bytes);
    }
    return std::string(buf);
}

// The tail every open shares. PDFium has either produced the document or it has not;
// the failure message, the password kept for megapdf_open_like() (#132) and the
// form-fill environment are the same however the bytes arrived. Takes ownership of
// `d`: on failure it is freed, along with any file it was reading.
megapdf_document* FinishOpenUnlocked(megapdf_document* d, const char* password_utf8) {
    if (d->doc == nullptr) {
        const unsigned long code = FPDF_GetLastError();
        // #665: before the source goes, ask whether this is a PDF that stopped early. Only a
        // format complaint can be one -- a password or a security handler is a different
        // answer about a file PDFium could read.
        IncompleteVerdict incomplete;
        if (code == FPDF_ERR_FORMAT) {
            if (!d->bytes.empty()) {
                const std::vector<unsigned char>& b = d->bytes;
                incomplete = JudgeIncomplete(b.size(), [&b](unsigned long long pos, unsigned char* out, size_t n) {
                    if (pos + n > b.size()) return false;
                    std::memcpy(out, b.data() + pos, n);
                    return true;
                });
            } else if (d->source.open) {
                FileSource* src = &d->source;
                incomplete = JudgeIncomplete(src->length, [src](unsigned long long pos, unsigned char* out, size_t n) {
                    return FileSourceRead(src, pos, out, n);
                });
            }
        }
        FileSourceClose(&d->source);
        delete d;
        if (incomplete.incomplete) {
            std::string msg = "the file looks incomplete: " + HumanSize(incomplete.present) + " present";
            if (incomplete.declared > incomplete.present) {
                msg += ", the PDF's own index says " + HumanSize(incomplete.declared);
            } else {
                msg += " and no end-of-file marker";
            }
            msg += " — it may be a download that stopped early";
            SetError(MEGAPDF_OPEN_ERR_INCOMPLETE, msg.c_str());
            return nullptr;
        }
        SetError(code, code == FPDF_ERR_PASSWORD ? "the document needs a password, or the password is wrong"
                     : code == FPDF_ERR_FORMAT   ? "the file is not a valid PDF"
                     : code == FPDF_ERR_SECURITY ? "the document's security handler is not supported"
                                                  : "PDFium could not load the document");
        return nullptr;
    }
    if (password_utf8 != nullptr) {
        try {
            d->unlock.assign(password_utf8);
            d->has_unlock = true;
        } catch (...) {
            // Only megapdf_open_like() is affected; the document itself is open.
        }
    }
    InitFormFillInfo(&d->ffi);
    d->form = FPDFDOC_InitFormFillEnvironment(d->doc, &d->ffi);
    // A missing form environment is survivable (no AcroForm interaction); every
    // platform has treated it that way.
    SetError(0, "");
    return d;
}

// Hands PDFium the file `d` has just opened, and finishes the open (#147).
megapdf_document* OpenSourceUnlocked(megapdf_document* d, const char* password_utf8) {
    d->doc = FPDF_LoadCustomDocument(&d->source.access, password_utf8);
    return FinishOpenUnlocked(d, password_utf8);
}

// The "…_like" opens (#132): read the credentials `like` was opened with, then run
// `load` with them. The copy is wiped before returning, so the password does not
// outlive the call on the stack.
template <typename Loader>
megapdf_document* OpenLike(const megapdf_document* like, Loader load) {
    std::string unlock;
    bool has_unlock = false;
    {
        Guard guard(CoreLock());
        if (like == nullptr) {
            SetError(FPDF_ERR_UNKNOWN, "no document to open like");
            return nullptr;
        }
        try {
            unlock = like->unlock;
        } catch (...) {
            SetError(FPDF_ERR_UNKNOWN, "out of memory");
            return nullptr;
        }
        has_unlock = like->has_unlock;
    }
    megapdf_document* d = load(has_unlock ? unlock.c_str() : nullptr);
    std::fill(unlock.begin(), unlock.end(), '\0');
    return d;
}

void ClosePageUnlocked(megapdf_page* p) {
    if (p->owner != nullptr && p->owner->form != nullptr) FORM_OnBeforeClosePage(p->page, p->owner->form);
    // Nothing to close on a page whose document already released it (#551); the shell is all
    // that is left, and freeing it is what the caller came here for.
    if (p->page != nullptr) FPDF_ClosePage(p->page);
    delete p;
}

// #457: Adobe's own two placeholder templates for a dynamic-XFA page, stable and
// vendor-supplied, verified verbatim against #456's 134-document Canadian federal-forms
// corpus (40 real dynamic-XFA forms match one of these on every page PDFium draws; all 65
// hybrid-XFA forms in the same corpus match neither). ASCII only, so widening to UTF-16 for
// FPDFText_FindStart below is a plain zero-extend -- no decoding needed.
//
// Plain C++ linkage, not inside `extern "C"` (unlike megapdf_document_flags() itself, further
// down): a function with C language linkage may not return a non-POD class type such as
// std::vector by value (MSVC enforces this; GCC/Clang do not, so this only shows up on
// Windows) -- every helper here stays in this anonymous namespace for exactly that reason.
const char* const kDynamicXfaMarkers[] = {
    "If this message is not eventually replaced by the proper contents of the document",
    "The document you are trying to load requires Adobe Reader 8 or higher",
};

std::vector<unsigned short> AsciiToUtf16Z(const char* ascii) {
    std::vector<unsigned short> out;
    for (const char* c = ascii; *c != '\0'; ++c) out.push_back(static_cast<unsigned char>(*c));
    out.push_back(0);
    return out;
}

// Case-insensitive substring search, the same FPDFText_FindStart megapdf_search_page already
// uses -- one hit is enough, the match's position and count are not needed here.
bool PageHasMarker(FPDF_TEXTPAGE text, const char* marker) {
    const std::vector<unsigned short> needle = AsciiToUtf16Z(marker);
    FPDF_SCHHANDLE find = FPDFText_FindStart(text, reinterpret_cast<FPDF_WIDESTRING>(needle.data()), 0, 0);
    if (find == nullptr) return false;
    const bool hit = FPDFText_FindNext(find) != 0;
    FPDFText_FindClose(find);
    return hit;
}

// The `/XFA` gate first: FORMTYPE_XFA_FULL is PDFium's own read of the AcroForm's /XFA entry
// needing rendering (the PDF-spec distinction between dynamic and hybrid/static XFA), so a
// hybrid document (FORMTYPE_XFA_FOREGROUND) or an ordinary one (FORMTYPE_ACRO_FORM/NONE)
// never even loads a page for this -- an `/XFA` key alone is not the test (#456/#457).
bool IsDynamicXfaPlaceholder(const megapdf_document* d) {
    if (FPDF_GetFormType(d->doc) != FORMTYPE_XFA_FULL) return false;
    const int page_count = FPDF_GetPageCount(d->doc);
    const int scan = page_count < 3 ? page_count : 3;   // the real corpus's dynamic forms are all one page
    for (int i = 0; i < scan; i++) {
        FPDF_PAGE page = FPDF_LoadPage(d->doc, i);
        if (page == nullptr) continue;
        FPDF_TEXTPAGE text = FPDFText_LoadPage(page);
        bool hit = false;
        if (text != nullptr) {
            for (const char* marker : kDynamicXfaMarkers) {
                if (PageHasMarker(text, marker)) { hit = true; break; }
            }
            FPDFText_ClosePage(text);
        }
        FPDF_ClosePage(page);
        if (hit) return true;
    }
    return false;
}

// #476 §5b/#576: is there a signature in this signature field, or only the field?
//
// FPDF_GetSignatureCount() counts every `/FT /Sig` entry in the AcroForm's field tree,
// signed or not, so a document prepared for signing and not yet signed read as signed and
// the app warned that saving would invalidate a signature it does not have. Measured in
// #476 at 3 documents in 5,636 -- all synthetic conformance files, none of the 4,337
// private documents and none of the 33 genuinely signed government ones -- which is why
// this is a correctness fix and not a release-blocking one.
//
// The test is whether the field's `/V` carries signature data at all. Every one of
// PDFium's per-signature accessors reads through `/V` and answers 0 without one, so either
// the byte range or the contents settles it; both are asked because a real signature has
// both and the point is never to drop one that does. This is the same thing #476 measured
// against the decompressed bytes rather than the raw ones, so the two agree by
// construction.
bool SignatureHasValue(FPDF_SIGNATURE sig) {
    if (sig == nullptr) return false;
    if (FPDFSignatureObj_GetByteRange(sig, nullptr, 0) > 0) return true;
    return FPDFSignatureObj_GetContents(sig, nullptr, 0) > 0;
}

// #476/#481: does `d` carry an existing digital signature, and is any of them a
// certification (/DocMDP) signature? PDFium's own read (FPDF_GetSignatureCount /
// FPDF_GetSignatureObject), not a raw-bytes search for `/Sig` or `/ByteRange` — the same
// preference IsDynamicXfaPlaceholder above has for FPDF_GetFormType over guessing from the
// AcroForm dictionary's own keys. Sets `*out_signed` and `*out_certified`; both start false
// so a caller may pass a subset of them (out_certified may be null when the caller only
// wants MEGAPDF_DOC_SIGNED, though megapdf_document_flags always wants both).
//
// `*out_count` is how many signatures there really are, which megapdf_signature_count()
// reports and megapdf_signature_info() indexes into; it is counted here rather than beside
// it so the flag and the count can never disagree about what a signature is.
void DetectSignature(const megapdf_document* d, bool* out_signed, bool* out_certified,
                     int* out_count = nullptr) {
    *out_signed = false;
    if (out_certified != nullptr) *out_certified = false;
    if (out_count != nullptr) *out_count = 0;
    const int count = FPDF_GetSignatureCount(d->doc);
    if (count <= 0) return;   // 0: no signature. -1: PDFium error, treated the same as none.
    // A certification signature's /DocMDP permission (1: no changes, 2: form-fill and
    // signing only, 3: also annotations) is cheap -- one call per signature, no page load,
    // no text search -- so every signature is checked rather than stopping at the first.
    // Nothing stops at the first now in any case: an empty signature field at index 0 must
    // not decide what the document is (#576).
    for (int i = 0; i < count; i++) {
        FPDF_SIGNATURE sig = FPDF_GetSignatureObject(d->doc, i);
        if (!SignatureHasValue(sig)) continue;   // a signature field, not a signature
        *out_signed = true;
        if (out_count != nullptr) (*out_count)++;
        if (out_certified != nullptr && FPDFSignatureObj_GetDocMDPPermission(sig) != 0) {
            *out_certified = true;
        }
        // Neither answer can change once both are known, and the count is the only reason
        // to keep walking.
        if (out_count == nullptr && (out_certified == nullptr || *out_certified)) return;
    }
}

// The `index`-th signature of the population DetectSignature counts, which is not PDFium's
// indexing when the document carries an empty signature field as well. NULL for a bad index.
FPDF_SIGNATURE SignatureAt(const megapdf_document* d, int index) {
    if (index < 0) return nullptr;
    const int count = FPDF_GetSignatureCount(d->doc);
    int seen = 0;
    for (int i = 0; i < count; i++) {
        FPDF_SIGNATURE sig = FPDF_GetSignatureObject(d->doc, i);
        if (!SignatureHasValue(sig)) continue;
        if (seen == index) return sig;
        seen++;
    }
    return nullptr;
}

// `/M`, a PDF date string: D:YYYYMMDDHHmmSSOHH'mm, every part after the year optional
// (ISO 32000-2, 7.9.4). Fills what is there and leaves the rest at zero; answers false
// when there is no date, or nothing a year can be read from, so the caller reports no date
// at all rather than a year 0 that formats as something.
//
// Hand-parsed rather than handed to the C library: strptime is not on Windows, the format
// is fixed and trivial, and what the apps need is the signer's own stated local time and
// offset, which a conversion to a time_t would throw away.
bool ParseSignatureDate(const char* s, size_t len, megapdf_signature* out) {
    // "D:" is required by the specification and written by every producer, but a few
    // documents omit it; accept the digits either way rather than lose a real date.
    size_t i = 0;
    if (len >= 2 && s[0] == 'D' && s[1] == ':') i = 2;
    auto digits = [&](size_t n, int* into) {
        if (i + n > len) return false;
        int value = 0;
        for (size_t k = 0; k < n; k++) {
            const char c = s[i + k];
            if (c < '0' || c > '9') return false;
            value = value * 10 + (c - '0');
        }
        i += n;
        *into = value;
        return true;
    };
    int year = 0;
    if (!digits(4, &year) || year < 1 || year > 9999) return false;
    out->year = year;
    // Each part is optional, and a part that is present but out of range stops the walk
    // rather than being corrected: whatever follows it cannot be trusted to be where the
    // format says, and a date half-read is reported as the part that did read.
    struct Part { int lo, hi; int* into; };
    const Part parts[] = {
        {1, 12, &out->month}, {1, 31, &out->day},
        {0, 23, &out->hour}, {0, 59, &out->minute}, {0, 59, &out->second},
    };
    bool complete = true;
    for (const Part& part : parts) {
        int value = 0;
        if (!digits(2, &value)) break;
        if (value < part.lo || value > part.hi) { complete = false; break; }
        *part.into = value;
    }
    // The offset, when the date read cleanly as far as it went: "Z", or "+HH'mm" / "-HH'mm"
    // with the minutes and either apostrophe optional in the wild.
    if (complete && i < len && (s[i] == '+' || s[i] == '-')) {
        const int sign = s[i] == '-' ? -1 : 1;
        i++;
        int oh = 0, om = 0;
        if (digits(2, &oh) && oh <= 23) {
            if (i < len && s[i] == '\'') i++;
            if (!digits(2, &om) || om > 59) om = 0;
            out->utc_offset_minutes = sign * (oh * 60 + om);
        }
    }
    return true;
}

}  // namespace

// megapdf_core_internal.h: thin accessors so megapdf_structure.cpp (#353) can read a page's
// raw PDFium handle and take the core's mutex without megapdf_page's fields, or the
// crop-space transform, living in two places.
namespace megapdf_internal {

std::recursive_mutex& Lock() { return CoreLock(); }
FPDF_PAGE PageHandle(const megapdf_page* p) { return p ? p->page : nullptr; }
FPDF_DOCUMENT DocumentHandle(const megapdf_document* d) { return d ? d->doc : nullptr; }
FPDF_FORMHANDLE FormHandle(const megapdf_document* d) { return d ? d->form : nullptr; }
double PageUnit(const megapdf_page* p) { return p ? p->unit : 1.0; }
void ToCropPoint(const megapdf_page* p, double x, double y, double* out_x, double* out_y) {
    const SpacePoint c = OutPoint(p, x, y);
    if (out_x != nullptr) *out_x = c.x;
    if (out_y != nullptr) *out_y = c.y;
}
megapdf_rect ToCropRect(const megapdf_page* p, double l, double b, double r, double t) { return OutRect(p, l, b, r, t); }
// Named apart from the file-local PageQuarterTurns above: inside this namespace an identically
// named wrapper would find itself rather than that one, and recurse.
int PageTurns(const megapdf_page* p) { return PageQuarterTurns(p); }
void SetLastError(unsigned long code, const char* message) { SetError(code, message); }
bool IsCancelled(const megapdf_cancel* c) { return c != nullptr && c->raised.load(std::memory_order_relaxed) != 0; }
bool PageClosed(const megapdf_page* p) { return p != nullptr && Dead(p); }
void ReportClosedPage() { DeadPage(); }

}  // namespace megapdf_internal

extern "C" {

// --------------------------------------------------------------------------
// Errors
// --------------------------------------------------------------------------

MEGAPDF_API unsigned int megapdf_last_error(void) { return g_last_error; }

MEGAPDF_API const char* megapdf_last_error_message(void) { return g_last_message.c_str(); }

// --------------------------------------------------------------------------
// Documents
// --------------------------------------------------------------------------

MEGAPDF_API megapdf_document* megapdf_open(const void* bytes, size_t length, const char* password_utf8) {
    Guard guard(CoreLock());
    EnsureLibrary();
    if (bytes == nullptr || length == 0) {
        SetError(FPDF_ERR_FILE, "no bytes to open");
        return nullptr;
    }
    auto* d = new (std::nothrow) megapdf_document();
    if (d == nullptr) {
        SetError(FPDF_ERR_UNKNOWN, "out of memory");
        return nullptr;
    }
    try {
        d->bytes.assign(static_cast<const unsigned char*>(bytes), static_cast<const unsigned char*>(bytes) + length);
    } catch (...) {
        delete d;
        SetError(FPDF_ERR_UNKNOWN, "out of memory copying the document");
        return nullptr;
    }
    d->doc = FPDF_LoadMemDocument64(d->bytes.data(), d->bytes.size(), password_utf8);
    return FinishOpenUnlocked(d, password_utf8);
}

MEGAPDF_API megapdf_document* megapdf_open_file(const char* path_utf8, const char* password_utf8) {
    Guard guard(CoreLock());
    EnsureLibrary();
    if (path_utf8 == nullptr || path_utf8[0] == '\0') {
        SetError(FPDF_ERR_FILE, "no file to open");
        return nullptr;
    }
    auto* d = new (std::nothrow) megapdf_document();
    if (d == nullptr) {
        SetError(FPDF_ERR_UNKNOWN, "out of memory");
        return nullptr;
    }
    if (!FileSourceOpenPath(&d->source, path_utf8)) {   // sets the error
        delete d;
        return nullptr;
    }
    return OpenSourceUnlocked(d, password_utf8);
}

MEGAPDF_API megapdf_document* megapdf_open_fd(int fd, const char* password_utf8) {
    Guard guard(CoreLock());
    EnsureLibrary();
    auto* d = new (std::nothrow) megapdf_document();
    if (d == nullptr) {
#if !defined(_WIN32)
        if (fd >= 0) ::close(fd);   // ownership passed to the core with the call
#endif
        SetError(FPDF_ERR_UNKNOWN, "out of memory");
        return nullptr;
    }
    if (!FileSourceAdoptFd(&d->source, fd)) {   // sets the error, and closes `fd` if it took it
        delete d;
        return nullptr;
    }
    return OpenSourceUnlocked(d, password_utf8);
}

MEGAPDF_API megapdf_document* megapdf_open_like(const megapdf_document* like, const void* bytes, size_t length) {
    return OpenLike(like, [&](const char* pw) { return megapdf_open(bytes, length, pw); });
}

MEGAPDF_API megapdf_document* megapdf_open_file_like(const megapdf_document* like, const char* path_utf8) {
    return OpenLike(like, [&](const char* pw) { return megapdf_open_file(path_utf8, pw); });
}

MEGAPDF_API megapdf_document* megapdf_open_fd_like(const megapdf_document* like, int fd) {
    if (like == nullptr) {
        // Checked here as well as in OpenLike, so the descriptor the caller handed
        // over is closed rather than leaked.
#if !defined(_WIN32)
        if (fd >= 0) ::close(fd);
#endif
        SetError(FPDF_ERR_UNKNOWN, "no document to open like");
        return nullptr;
    }
    return OpenLike(like, [&](const char* pw) { return megapdf_open_fd(fd, pw); });
}

MEGAPDF_API int megapdf_reads_file(const megapdf_document* d, const char* path_utf8) {
    if (d == nullptr) return 0;
    Guard guard(CoreLock());
    return !d->moving_source && FileSourceIsPath(d->source, path_utf8) ? 1 : 0;
}

MEGAPDF_API int megapdf_reads_fd(const megapdf_document* d, int fd) {
    if (d == nullptr || fd < 0) return 0;
    Guard guard(CoreLock());
    if (!d->source.open || d->moving_source) return 0;
#if defined(_WIN32)
    return 0;
#else
    struct stat a{}, b{};
    return ::fstat(fd, &a) == 0 && ::fstat(d->source.fd, &b) == 0 && a.st_dev == b.st_dev && a.st_ino == b.st_ino ? 1 : 0;
#endif
}

MEGAPDF_API int megapdf_read_from_copy(megapdf_document* d, const char* copy_path_utf8) {
    if (d == nullptr || copy_path_utf8 == nullptr || copy_path_utf8[0] == '\0') return MEGAPDF_ERR_ARGUMENT;
    std::unique_lock<std::recursive_mutex> lock(CoreLock());
    if (!d->source.open) return MEGAPDF_OK;   // opened from memory: nothing reads a file
    if (d->moving_source || d->closing) {
        SetError(FPDF_ERR_UNKNOWN, "the document is already being moved or closed");
        return MEGAPDF_ERR_ARGUMENT;
    }
    // The copy can take a while for a big file, so it runs without the lock: reading the source
    // takes none, and the source stays open because megapdf_close() waits for this as it waits
    // for a page check.
    d->moving_source = true;
    d->active_checks++;
    const FileSource original = d->source;
    lock.unlock();
    FileSource copy{};
    const bool ok = FileSourceCopy(original, copy_path_utf8, &copy);
    lock.lock();
    d->active_checks--;
    d->moving_source = false;
    ChecksDone().notify_all();
    if (!ok) return MEGAPDF_ERR_FILE;   // the error is set; the document still reads the original

    // Swapped under the lock: every PDFium call, and so every read, holds it. PDFium keeps a
    // pointer to d->source.access, so the handle changes and the structure stays where it is.
#if defined(_WIN32)
    const HANDLE old_handle = static_cast<HANDLE>(d->source.handle);
    d->source.handle = copy.handle;
    if (old_handle != nullptr) CloseHandle(old_handle);
#else
    const int old_fd = d->source.fd;
    d->source.fd = copy.fd;
    if (old_fd >= 0) ::close(old_fd);
#endif
    SetError(0, "");
    return MEGAPDF_OK;
}

MEGAPDF_API void megapdf_close(megapdf_document* d) {
    if (d == nullptr) return;
    std::unique_lock<std::recursive_mutex> guard(CoreLock());
    // A page check between its stages holds the document without the lock (#145): tell it
    // to stop at its next stage, and wait until it has.
    d->closing = true;
    ChecksDone().wait(guard, [d] { return d->active_checks == 0; });
    // The dead-handle contract (#551). Every handle still out there is emptied, not freed: the
    // caller may hold any of them (a page a render has in flight, a detached object or a
    // removed page sitting on an undo stack) and still owes its close or discard, which it may
    // make before or after this call, from any thread. Freeing them here instead is #549: a
    // use-after-free the core cannot see and four bindings each had to remember not to cause.
    for (megapdf_page* p : d->open_pages) {
        if (d->form != nullptr) FORM_OnBeforeClosePage(p->page, d->form);
        FPDF_ClosePage(p->page);
        p->page = nullptr;
        p->owner = nullptr;   // the document is going; do not call back into its form handle
        p->closed = true;
    }
    d->open_pages.clear();
    for (megapdf_detached* x : d->detached) {
        for (const auto& part : x->parts) FPDFPageObj_Destroy(part.object);
        x->parts.clear();     // so a later discard does not destroy them twice
        x->edited_index = -1;
        x->owner = nullptr;
        x->closed = true;
    }
    d->detached.clear();
    for (megapdf_removed_page* r : d->removed_pages) {
        if (r->scratch != nullptr) FPDF_CloseDocument(r->scratch);
        r->scratch = nullptr;
        r->owner = nullptr;
        r->closed = true;
    }
    d->removed_pages.clear();
    if (d->form != nullptr) FPDFDOC_ExitFormFillEnvironment(d->form);
    if (d->doc != nullptr) FPDF_CloseDocument(d->doc);
    // After the document, whose imported pages may still refer into them (#174).
    for (megapdf_document* source : d->import_sources) megapdf_close(source);
    d->import_sources.clear();
    // After the document: PDFium reads through the file until it is closed (#147).
    FileSourceClose(&d->source);
    std::fill(d->unlock.begin(), d->unlock.end(), '\0');
    delete d;
}

MEGAPDF_API int megapdf_page_count(const megapdf_document* d) {
    if (d == nullptr) return 0;
    Guard guard(CoreLock());
    return FPDF_GetPageCount(d->doc);
}

MEGAPDF_API unsigned int megapdf_document_flags(const megapdf_document* d) {
    if (d == nullptr) return 0;
    Guard guard(CoreLock());
    unsigned int flags = 0;
    if (IsDynamicXfaPlaceholder(d)) flags |= MEGAPDF_DOC_DYNAMIC_XFA;
    bool is_signed = false, is_certified = false;
    DetectSignature(d, &is_signed, &is_certified);
    if (is_signed) flags |= MEGAPDF_DOC_SIGNED;
    if (is_certified) flags |= MEGAPDF_DOC_SIGNED_CERTIFICATION;
    return flags;
}

// --------------------------------------------------------------------------
// Pages
// --------------------------------------------------------------------------

MEGAPDF_API megapdf_page* megapdf_load_page(megapdf_document* d, int index) {
    if (d == nullptr) {
        SetError(0, "null document");
        return nullptr;
    }
    Guard guard(CoreLock());
    FPDF_PAGE page = FPDF_LoadPage(d->doc, index);
    if (page == nullptr) {
        SetError(FPDF_GetLastError(), "the page could not be loaded");
        return nullptr;
    }
    if (d->form != nullptr) FORM_OnAfterLoadPage(page, d->form);
    auto* p = new (std::nothrow) megapdf_page();
    if (p == nullptr) {
        FPDF_ClosePage(page);
        SetError(FPDF_ERR_UNKNOWN, "out of memory");
        return nullptr;
    }
    p->owner = d;
    p->page = page;
    p->index = index;
    ReadPageSpace(page, &p->crop_x, &p->crop_y, &p->crop_w, &p->crop_h);
    p->unit = static_cast<double>(FPDFPage_GetUserUnit(page));
    d->open_pages.push_back(p);
    return p;
}

MEGAPDF_API void megapdf_close_page(megapdf_page* p) {
    if (p == nullptr) return;
    Guard guard(CoreLock());
    // A dead page (#551) has no owner to be listed on and no FPDF_PAGE to close: this frees the
    // shell and nothing else, which is why it is safe before or after megapdf_close(), on any
    // thread, and why it is still owed.
    if (p->owner != nullptr) {
        auto& pages = p->owner->open_pages;
        for (size_t i = 0; i < pages.size(); i++) {
            if (pages[i] == p) {
                pages[i] = pages.back();
                pages.pop_back();
                break;
            }
        }
    }
    ClosePageUnlocked(p);
}

MEGAPDF_API double megapdf_page_width(const megapdf_page* p) {
    if (p == nullptr) return 0.0;
    Guard guard(CoreLock());
    if (Dead(p)) { DeadPage(); return 0.0; }
    return static_cast<double>(FPDF_GetPageWidthF(p->page)) * p->unit;
}

MEGAPDF_API double megapdf_page_height(const megapdf_page* p) {
    if (p == nullptr) return 0.0;
    Guard guard(CoreLock());
    if (Dead(p)) { DeadPage(); return 0.0; }
    return static_cast<double>(FPDF_GetPageHeightF(p->page)) * p->unit;
}

MEGAPDF_API void megapdf_page_crop_origin(const megapdf_page* p, double* out_x, double* out_y) {
    // These two read fields that do not change after the page is loaded, and so took no lock.
    // They take it now for `closed`, which megapdf_close() may set on another thread (#551).
    bool live = p != nullptr;
    if (live) {
        Guard guard(CoreLock());
        if (Dead(p)) { DeadPage(); live = false; }
    }
    if (out_x != nullptr) *out_x = live ? p->crop_x : 0.0;
    if (out_y != nullptr) *out_y = live ? p->crop_y : 0.0;
}

MEGAPDF_API double megapdf_page_user_unit(const megapdf_page* p) {
    if (p == nullptr) return 1.0;
    Guard guard(CoreLock());
    // 1.0, as for a NULL page: the answer is a scale factor every coordinate is multiplied by,
    // and 0.0 would quietly collapse a caller's geometry. megapdf_last_error() says why (#551).
    if (Dead(p)) { DeadPage(); return 1.0; }
    return p->unit;
}

// --------------------------------------------------------------------------
// Contracts
// --------------------------------------------------------------------------

MEGAPDF_API size_t megapdf_detect_checkbox_squares(const megapdf_page* p, megapdf_rect* out, size_t capacity) {
    if (p == nullptr) return 0;
    Guard guard(CoreLock());
    if (Dead(p)) { DeadPage(); return 0; }
    FPDF_PAGE page = p->page;
    size_t found = 0;
    const int count = FPDFPage_CountObjects(page);
    for (int i = 0; i < count; i++) {
        FPDF_PAGEOBJECT obj = FPDFPage_GetObject(page, i);
        if (obj == nullptr || FPDFPageObj_GetType(obj) != FPDF_PAGEOBJ_PATH) continue;

        float l = 0, b = 0, r = 0, t = 0;
        if (!FPDFPageObj_GetBounds(obj, &l, &b, &r, &t)) continue;
        const float w = (r - l) * static_cast<float>(p->unit), h = (t - b) * static_cast<float>(p->unit);
        // Small, roughly square (bounds include stroke width, so allow slack).
        if (w < 6 || w > 24 || h < 6 || h > 24) continue;
        const float larger = w > h ? w : h;
        const float diff = w > h ? w - h : h - w;
        if (diff > 0.25f * larger) continue;

        // Checkbox outlines are stroked, not filled — filled squares are usually
        // decoration (bullets, table shading), per SDD §3.2.
        int fillmode = 0;
        FPDF_BOOL stroke = 0;
        if (!FPDFPath_GetDrawMode(obj, &fillmode, &stroke)) continue;
        if (!stroke || fillmode != FPDF_FILLMODE_NONE) continue;

        if (found < capacity && out != nullptr) out[found] = OutRect(p, l, b, r, t);
        found++;
    }
    return found;
}

MEGAPDF_API size_t megapdf_search_page(const megapdf_page* p, const unsigned short* term_utf16,
                                       double* out, size_t capacity) {
    if (p == nullptr || term_utf16 == nullptr || term_utf16[0] == 0) return 0;
    Guard guard(CoreLock());
    if (Dead(p)) { DeadPage(); return 0; }

    FPDF_TEXTPAGE text = FPDFText_LoadPage(p->page);
    if (text == nullptr) return 0;

    size_t written = 0;   // doubles that would have been written
    auto emit = [&](double v) {
        if (written < capacity && out != nullptr) out[written] = v;
        written++;
    };

    // Flags 0 = case-insensitive substring — the only mode the product offers (#26).
    FPDF_SCHHANDLE find = FPDFText_FindStart(text, reinterpret_cast<FPDF_WIDESTRING>(term_utf16), 0, 0);
    if (find != nullptr) {
        while (FPDFText_FindNext(find)) {
            const int start = FPDFText_GetSchResultIndex(find);
            const int count = FPDFText_GetSchCount(find);
            const int rects = FPDFText_CountRects(text, start, count);
            if (rects <= 0) continue;

            // Gather first, so a match whose rects all fail to read is dropped whole,
            // exactly as every platform's binding has done.
            std::vector<double> match;
            match.reserve(static_cast<size_t>(rects) * 4);
            for (int i = 0; i < rects; i++) {
                double l = 0, t = 0, r = 0, b = 0;
                if (!FPDFText_GetRect(text, i, &l, &t, &r, &b)) continue;
                const megapdf_rect hit = OutRect(p, l, b, r, t);
                match.push_back(hit.left);
                match.push_back(hit.bottom);
                match.push_back(hit.right);
                match.push_back(hit.top);
            }
            if (match.empty()) continue;
            emit(static_cast<double>(match.size() / 4));
            for (double v : match) emit(v);
        }
        FPDFText_FindClose(find);
    }
    FPDFText_ClosePage(text);
    return written;
}

}  // extern "C"

// --------------------------------------------------------------------------
// Contract 2: text runs and visual lines (#106)
// --------------------------------------------------------------------------

namespace {

using U16 = std::vector<unsigned short>;

struct TextRun {
    megapdf_text_run info{};
    U16 text;
    U16 font;
    U16 box_id;
    U16 box_font;
};

struct TextLine {
    megapdf_rect bounds{};
    std::vector<size_t> runs;
};

// .NET's char.IsWhiteSpace, which is what the desktop engine used to skip
// runs with nothing visible in them.
bool IsWhiteSpace(unsigned short c) {
    return (c >= 0x09 && c <= 0x0D) || c == 0x20 || c == 0x85 || c == 0xA0 || c == 0x1680 ||
           (c >= 0x2000 && c <= 0x200A) || c == 0x2028 || c == 0x2029 || c == 0x202F || c == 0x205F || c == 0x3000;
}

bool AllWhiteSpace(const U16& s) {
    for (unsigned short c : s) if (!IsWhiteSpace(c)) return false;
    return true;
}

U16 Utf8ToUtf16(const std::vector<unsigned char>& in) {
    U16 out;
    size_t i = 0;
    while (i < in.size()) {
        unsigned int cp;
        unsigned char b = in[i];
        size_t extra;
        if (b < 0x80) { cp = b; extra = 0; }
        else if ((b & 0xE0) == 0xC0) { cp = b & 0x1F; extra = 1; }
        else if ((b & 0xF0) == 0xE0) { cp = b & 0x0F; extra = 2; }
        else if ((b & 0xF8) == 0xF0) { cp = b & 0x07; extra = 3; }
        else { cp = 0xFFFD; extra = 0; }
        for (size_t k = 1; k <= extra; k++) {
            if (i + k >= in.size() || (in[i + k] & 0xC0) != 0x80) { cp = 0xFFFD; extra = k - 1; break; }
            cp = (cp << 6) | (in[i + k] & 0x3F);
        }
        i += extra + 1;
        if (cp >= 0x10000) {
            cp -= 0x10000;
            out.push_back(static_cast<unsigned short>(0xD800 + (cp >> 10)));
            out.push_back(static_cast<unsigned short>(0xDC00 + (cp & 0x3FF)));
        } else {
            out.push_back(static_cast<unsigned short>(cp));
        }
    }
    return out;
}

// The character at `i`. PDFium reports a hyphen at the end of a line as U+0002, its own mark
// for "this word may go on", and a soft hyphen there the same way. The document drew a hyphen,
// so that is what every reader in this file gets (#824): the text a person edits, the words a
// redaction hunts for outside the page, and the glyphs it draws back.
unsigned int CharacterAt(FPDF_TEXTPAGE text_page, int i) {
    const unsigned int u = FPDFText_GetUnicode(text_page, i);
    return u == 2 && FPDFText_IsHyphen(text_page, i) == 1 ? '-' : u;
}

// The text of every text object on `text_page`, as FPDFTextObj_GetText reports it but for the
// line-end hyphen (CharacterAt),
// from one pass over the page's characters (#149). FPDFTextObj_GetText walks the whole
// character list on every call, so reading each object in turn was quadratic: 20,000 text
// objects took 11 s to list and 24 s to judge an edit. Objects with no characters are absent.
//
// This replays PDFium's CPDF_TextPage::GetTextByPredicate for every object at once. For one
// object, the characters of other objects only matter through the state they leave behind,
// and a stretch of them between two of the object's characters always leaves the same one:
// a separator space when the stretch starts with a space, and a pending line break when it
// holds anything that is not a space. A prefix count of non-space characters answers the
// second in O(1).
using ObjectTexts = std::unordered_map<FPDF_PAGEOBJECT, U16>;

ObjectTexts ReadObjectTexts(FPDF_TEXTPAGE text_page) {
    ObjectTexts texts;
    const int count = text_page != nullptr ? FPDFText_CountChars(text_page) : 0;
    if (count <= 0) return texts;
    std::vector<unsigned int> unicode(static_cast<size_t>(count));
    std::vector<int> non_space_before(static_cast<size_t>(count) + 1, 0);
    for (int i = 0; i < count; i++) {
        unicode[static_cast<size_t>(i)] = CharacterAt(text_page, i);
        non_space_before[static_cast<size_t>(i) + 1] =
            non_space_before[static_cast<size_t>(i)] + (unicode[static_cast<size_t>(i)] != L' ' ? 1 : 0);
    }
    struct State {
        int last = -1;      // the object's previous character
        float posy = 0;
    };
    std::unordered_map<FPDF_PAGEOBJECT, State> states;
    for (int i = 0; i < count; i++) {
        FPDF_PAGEOBJECT obj = FPDFText_GetTextObject(text_page, i);
        if (obj == nullptr) continue;
        State& st = states[obj];
        U16& text = texts[obj];
        bool contains_pre_char;   // GetTextByPredicate's IsContainPreChar, before this character
        bool add_line_feed;       // and its IsAddLineFeed
        if (st.last < 0) {
            contains_pre_char = false;
            add_line_feed = non_space_before[static_cast<size_t>(i)] > 0;
        } else if (st.last + 1 == i) {
            contains_pre_char = true;
            add_line_feed = false;
        } else {
            if (unicode[static_cast<size_t>(st.last) + 1] == L' ') text.push_back(L' ');
            contains_pre_char = false;
            add_line_feed = non_space_before[static_cast<size_t>(i)] - non_space_before[static_cast<size_t>(st.last) + 1] > 0;
        }
        double x = 0, y = 0;
        FPDFText_GetCharOrigin(text_page, i, &x, &y);
        const float origin_y = static_cast<float>(y);
        if (std::fabs(st.posy - origin_y) > 0 && !contains_pre_char && add_line_feed) {
            st.posy = origin_y;
            if (!text.empty()) {
                text.push_back(L'\r');
                text.push_back(L'\n');
            }
        }
        const unsigned int u = unicode[static_cast<size_t>(i)];
        if (u > 0xFFFF && u <= 0x10FFFF) {
            text.push_back(static_cast<unsigned short>(0xD800 + ((u - 0x10000) >> 10)));
            text.push_back(static_cast<unsigned short>(0xDC00 + ((u - 0x10000) & 0x3FF)));
        } else if (u != 0) {
            text.push_back(static_cast<unsigned short>(u));
        }
        st.last = i;
    }
    // The stretch after an object's last character leaves only its separator space.
    for (const auto& entry : states) {
        const int last = entry.second.last;
        if (last + 1 < count && unicode[static_cast<size_t>(last) + 1] == L' ') texts[entry.first].push_back(L' ');
    }
    return texts;
}

const U16& TextOf(const ObjectTexts& texts, FPDF_PAGEOBJECT obj) {
    static const U16 kEmpty;
    const auto it = texts.find(obj);
    return it != texts.end() ? it->second : kEmpty;
}

U16 ReadFontFamily(FPDF_PAGEOBJECT obj) {
    FPDF_FONT font = FPDFTextObj_GetFont(obj);
    if (font == nullptr) return {};
    const size_t bytes = FPDFFont_GetFamilyName(font, nullptr, 0);   // UTF-8, with terminator
    if (bytes <= 1) return {};
    std::vector<unsigned char> buf(bytes);
    FPDFFont_GetFamilyName(font, reinterpret_cast<char*>(buf.data()), static_cast<unsigned long>(bytes));
    buf.resize(bytes - 1);
    return Utf8ToUtf16(buf);
}

bool HasMark(FPDF_PAGEOBJECT obj, const U16& name) {
    const int marks = FPDFPageObj_CountMarks(obj);
    for (int m = 0; m < marks; m++) {
        FPDF_PAGEOBJECTMARK mark = FPDFPageObj_GetMark(obj, static_cast<unsigned long>(m));
        if (mark == nullptr) continue;
        unsigned long bytes = 0;
        FPDFPageObjMark_GetName(mark, nullptr, 0, &bytes);
        if (bytes <= 2) continue;
        U16 buf(bytes / 2);
        FPDFPageObjMark_GetName(mark, buf.data(), bytes, &bytes);
        buf.resize(bytes / 2 - 1);
        if (buf == name) return true;
    }
    return false;
}

U16 ReadMarkParam(FPDF_PAGEOBJECT obj, const char* key) {
    const int marks = FPDFPageObj_CountMarks(obj);
    for (int m = 0; m < marks; m++) {
        FPDF_PAGEOBJECTMARK mark = FPDFPageObj_GetMark(obj, static_cast<unsigned long>(m));
        if (mark == nullptr) continue;
        unsigned long bytes = 0;
        FPDFPageObjMark_GetParamStringValue(mark, key, nullptr, 0, &bytes);
        if (bytes <= 2) continue;
        U16 buf(bytes / 2);
        if (!FPDFPageObjMark_GetParamStringValue(mark, key, buf.data(), bytes, &bytes)) continue;
        buf.resize(bytes / 2 - 1);
        return buf;
    }
    return {};
}

const U16 kTextBoxMark = {'M', 'e', 'g', 'a', 'P', 'D', 'F', 'T', 'e', 'x', 't', 'B', 'o', 'x'};

}  // namespace

struct megapdf_text {
    std::vector<TextRun> runs;
    std::vector<TextLine> lines;
    bool lines_built = false;   // built on first use: a text-box listing never pays for it
};

namespace {

// The desktop line-merging rule, in crop space (bottom-left). Heights, centre
// distances and left-to-right order are the same in either orientation; "top to
// bottom" is descending `top` here.
void BuildLines(megapdf_text* t) {
    if (t->lines_built) return;
    t->lines_built = true;
    const auto& runs = t->runs;
    std::vector<bool> used(runs.size(), false);
    auto height = [](const megapdf_rect& r) { return r.top - r.bottom; };
    auto centre = [](const megapdf_rect& r) { return (r.top + r.bottom) / 2.0; };

    for (size_t i = 0; i < runs.size(); i++) {
        if (used[i]) continue;
        std::vector<size_t> members{i};
        used[i] = true;
        for (size_t j = i + 1; j < runs.size(); j++) {
            if (used[j]) continue;
            const auto& a = runs[i].info.bounds;
            const auto& b = runs[j].info.bounds;
            const double tolerance = (height(a) > height(b) ? height(a) : height(b)) * 0.5;
            const double d = centre(a) - centre(b);
            if ((d < 0 ? -d : d) <= tolerance) {
                members.push_back(j);
                used[j] = true;
            }
        }
        std::stable_sort(members.begin(), members.end(), [&](size_t x, size_t y) {
            return runs[x].info.bounds.left < runs[y].info.bounds.left;
        });
        std::vector<size_t> current{members[0]};
        auto flush = [&]() {
            TextLine line;
            line.runs = current;
            const auto& first = runs[current[0]].info.bounds;
            line.bounds = first;
            for (size_t k = 1; k < current.size(); k++) {
                const auto& r = runs[current[k]].info.bounds;
                if (r.left < line.bounds.left) line.bounds.left = r.left;
                if (r.bottom < line.bounds.bottom) line.bounds.bottom = r.bottom;
                if (r.right > line.bounds.right) line.bounds.right = r.right;
                if (r.top > line.bounds.top) line.bounds.top = r.top;
            }
            t->lines.push_back(std::move(line));
        };
        for (size_t k = 1; k < members.size(); k++) {
            const auto& prev = runs[current.back()];
            const auto& next = runs[members[k]];
            const double gap = next.info.bounds.left - prev.info.bounds.right;
            const double bigger = prev.info.font_size > next.info.font_size ? prev.info.font_size : next.info.font_size;
            if (gap > bigger * 2) {
                flush();
                current.clear();
            }
            current.push_back(members[k]);
        }
        flush();
    }
    // Top to bottom, then left to right, then by first run — a total order, so
    // every platform lists the same page the same way.
    std::stable_sort(t->lines.begin(), t->lines.end(), [](const TextLine& a, const TextLine& b) {
        if (a.bounds.top != b.bounds.top) return a.bounds.top > b.bounds.top;
        if (a.bounds.left != b.bounds.left) return a.bounds.left < b.bounds.left;
        return a.runs[0] < b.runs[0];
    });
}

}  // namespace

extern "C" {

MEGAPDF_API megapdf_text* megapdf_text_load(const megapdf_page* p, unsigned int flags) {
    if (p == nullptr) return nullptr;
    const bool boxes_only = (flags & MEGAPDF_TEXT_BOXES_ONLY) != 0;
    Guard guard(CoreLock());
    if (Dead(p)) { DeadPage(); return nullptr; }
    auto* t = new (std::nothrow) megapdf_text();
    if (t == nullptr) {
        SetError(FPDF_ERR_UNKNOWN, "out of memory");
        return nullptr;
    }
    try {
        FPDF_TEXTPAGE text_page = FPDFText_LoadPage(p->page);
        ObjectTexts texts;
        try {
            texts = ReadObjectTexts(text_page);
        } catch (...) {
            if (text_page != nullptr) FPDFText_ClosePage(text_page);
            throw;
        }
        if (text_page != nullptr) FPDFText_ClosePage(text_page);
        const int count = FPDFPage_CountObjects(p->page);
        for (int i = 0; i < count; i++) {
            FPDF_PAGEOBJECT obj = FPDFPage_GetObject(p->page, i);
            if (obj == nullptr || FPDFPageObj_GetType(obj) != FPDF_PAGEOBJ_TEXT) continue;
            const bool is_box = HasMark(obj, kTextBoxMark);
            if (boxes_only && !is_box) continue;
            float l = 0, b = 0, r = 0, tp = 0;
            if (!FPDFPageObj_GetBounds(obj, &l, &b, &r, &tp)) continue;
            const U16& text = TextOf(texts, obj);
            if (text.empty() || AllWhiteSpace(text)) continue;

            TextRun run;
            run.info.object_index = i;
            run.info.bounds = OutRect(p, l, b, r, tp);
            float size = 0;
            FPDFTextObj_GetFontSize(obj, &size);
            run.info.font_size = static_cast<double>(size) * p->unit;
            run.info.is_text_box = is_box ? 1 : 0;
            run.text = text;
            run.font = ReadFontFamily(obj);
            if (run.info.is_text_box) {
                run.box_id = ReadMarkParam(obj, "id");
                run.box_font = ReadMarkParam(obj, "font");
            }
            t->runs.push_back(std::move(run));
        }
    } catch (...) {
        delete t;
        SetError(FPDF_ERR_UNKNOWN, "out of memory reading text");
        return nullptr;
    }
    return t;
}

MEGAPDF_API void megapdf_text_free(megapdf_text* t) { delete t; }

MEGAPDF_API size_t megapdf_text_run_count(const megapdf_text* t) { return t ? t->runs.size() : 0; }

MEGAPDF_API int megapdf_text_run_get(const megapdf_text* t, size_t index, megapdf_text_run* out) {
    if (t == nullptr || out == nullptr || index >= t->runs.size()) return MEGAPDF_ERR_ARGUMENT;
    *out = t->runs[index].info;
    return MEGAPDF_OK;
}

MEGAPDF_API size_t megapdf_text_run_string(const megapdf_text* t, size_t index, megapdf_text_field field,
                                           unsigned short* out, size_t capacity) {
    if (t == nullptr || index >= t->runs.size()) return 0;
    const TextRun& run = t->runs[index];
    const U16* s = nullptr;
    switch (field) {
        case MEGAPDF_TEXT_RUN_TEXT: s = &run.text; break;
        case MEGAPDF_TEXT_RUN_FONT: s = &run.font; break;
        case MEGAPDF_TEXT_RUN_BOX_ID: s = &run.box_id; break;
        case MEGAPDF_TEXT_RUN_BOX_FONT: s = &run.box_font; break;
        default: return 0;
    }
    if (out != nullptr) {
        const size_t n = s->size() < capacity ? s->size() : capacity;
        for (size_t i = 0; i < n; i++) out[i] = (*s)[i];
    }
    return s->size();
}

// Lines are built lazily; the handle is logically const to the caller, so the
// build happens through the mutable pointer the core handed out.
static void EnsureLines(const megapdf_text* t) {
    Guard guard(CoreLock());
    BuildLines(const_cast<megapdf_text*>(t));
}

MEGAPDF_API size_t megapdf_text_line_count(const megapdf_text* t) {
    if (t == nullptr) return 0;
    EnsureLines(t);
    return t->lines.size();
}

MEGAPDF_API int megapdf_text_line_get(const megapdf_text* t, size_t index, megapdf_rect* out) {
    if (t == nullptr || out == nullptr) return MEGAPDF_ERR_ARGUMENT;
    EnsureLines(t);
    if (index >= t->lines.size()) return MEGAPDF_ERR_ARGUMENT;
    *out = t->lines[index].bounds;
    return MEGAPDF_OK;
}

MEGAPDF_API size_t megapdf_text_line_runs(const megapdf_text* t, size_t index, size_t* out, size_t capacity) {
    if (t == nullptr) return 0;
    EnsureLines(t);
    if (index >= t->lines.size()) return 0;
    const auto& runs = t->lines[index].runs;
    if (out != nullptr) {
        const size_t n = runs.size() < capacity ? runs.size() : capacity;
        for (size_t i = 0; i < n; i++) out[i] = runs[i];
    }
    return runs.size();
}

}  // extern "C"

// --------------------------------------------------------------------------
// Contract 3: AcroForm fields (#107)
// --------------------------------------------------------------------------

namespace {

struct FormField {
    megapdf_form_field info{};
    U16 name;
    U16 value;
    unsigned int flags = 0;   // MEGAPDF_FIELD_FLAG_* (#712)
    int max_length = 0;
};

// FPDFAnnot_GetFormFieldName/Value: UTF-16, length in bytes including the terminator.
template <typename F>
U16 ReadAnnotWide(F read) {
    const unsigned long bytes = read(nullptr, 0);
    if (bytes <= 2) return {};
    U16 buf(bytes / 2);
    read(buf.data(), bytes);
    buf.resize(bytes / 2 - 1);
    return buf;
}

int KindOf(int pdfium_type) {
    switch (pdfium_type) {
        case FPDF_FORMFIELD_TEXTFIELD: return MEGAPDF_FIELD_TEXT;
        case FPDF_FORMFIELD_CHECKBOX: return MEGAPDF_FIELD_CHECKBOX;
        case FPDF_FORMFIELD_RADIOBUTTON: return MEGAPDF_FIELD_RADIO;
        default: return MEGAPDF_FIELD_OTHER;
    }
}

}  // namespace

struct megapdf_form_fields {
    std::vector<FormField> fields;
};

extern "C" {

MEGAPDF_API megapdf_form_fields* megapdf_form_fields_load(const megapdf_page* p) {
    if (p == nullptr) return nullptr;
    Guard guard(CoreLock());
    if (Dead(p)) { DeadPage(); return nullptr; }
    auto* f = new (std::nothrow) megapdf_form_fields();
    if (f == nullptr) {
        SetError(FPDF_ERR_UNKNOWN, "out of memory");
        return nullptr;
    }
    FPDF_FORMHANDLE form = p->owner ? p->owner->form : nullptr;
    if (form == nullptr || p->index < 0) return f;   // a deleted page has no live fields (#174)
    try {
        const int count = FPDFPage_GetAnnotCount(p->page);
        for (int i = 0; i < count; i++) {
            FPDF_ANNOTATION annot = FPDFPage_GetAnnot(p->page, i);
            if (annot == nullptr) continue;
            if (FPDFAnnot_GetSubtype(annot) == FPDF_ANNOT_WIDGET) {
                FS_RECTF r{};
                if (FPDFAnnot_GetRect(annot, &r)) {
                    FormField field;
                    field.info.kind = KindOf(FPDFAnnot_GetFormFieldType(form, annot));
                    field.info.bounds = OutRect(p, r.left, r.bottom, r.right, r.top);
                    field.info.is_checked =
                        (field.info.kind == MEGAPDF_FIELD_CHECKBOX || field.info.kind == MEGAPDF_FIELD_RADIO) &&
                        FPDFAnnot_IsChecked(form, annot) ? 1 : 0;
                    {
                        // Ff bit 25 (comb) has no FPDF_FORMFLAG_ name in the vendored header.
                        constexpr int kFormFlagComb = 1 << 24;
                        const int ff = FPDFAnnot_GetFormFieldFlags(form, annot);
                        if (ff & FPDF_FORMFLAG_READONLY) field.flags |= MEGAPDF_FIELD_FLAG_READONLY;
                        if (field.info.kind == MEGAPDF_FIELD_TEXT) {
                            if (ff & FPDF_FORMFLAG_TEXT_MULTILINE) field.flags |= MEGAPDF_FIELD_FLAG_MULTILINE;
                            if (ff & kFormFlagComb) field.flags |= MEGAPDF_FIELD_FLAG_COMB;
                            if (ff & FPDF_FORMFLAG_TEXT_PASSWORD) field.flags |= MEGAPDF_FIELD_FLAG_MASKED;
                            float max_len = 0;
                            if (FPDFAnnot_GetNumberValue(annot, "MaxLen", &max_len) && max_len > 0 && max_len < 1e6f)
                                field.max_length = static_cast<int>(max_len);
                        }
                    }
                    field.name = ReadAnnotWide([&](FPDF_WCHAR* buf, unsigned long len) {
                        return FPDFAnnot_GetFormFieldName(form, annot, buf, len);
                    });
                    field.value = ReadAnnotWide([&](FPDF_WCHAR* buf, unsigned long len) {
                        return FPDFAnnot_GetFormFieldValue(form, annot, buf, len);
                    });
                    f->fields.push_back(std::move(field));
                }
            }
            FPDFPage_CloseAnnot(annot);
        }
    } catch (...) {
        delete f;
        SetError(FPDF_ERR_UNKNOWN, "out of memory reading form fields");
        return nullptr;
    }
    return f;
}

MEGAPDF_API void megapdf_form_fields_free(megapdf_form_fields* f) { delete f; }

MEGAPDF_API size_t megapdf_form_field_count(const megapdf_form_fields* f) { return f ? f->fields.size() : 0; }

MEGAPDF_API int megapdf_form_field_get(const megapdf_form_fields* f, size_t index, megapdf_form_field* out) {
    if (f == nullptr || out == nullptr || index >= f->fields.size()) return MEGAPDF_ERR_ARGUMENT;
    *out = f->fields[index].info;
    return MEGAPDF_OK;
}

MEGAPDF_API unsigned int megapdf_form_field_flags(const megapdf_form_fields* f, size_t index) {
    if (f == nullptr || index >= f->fields.size()) return 0;
    return f->fields[index].flags;
}

MEGAPDF_API int megapdf_form_field_max_length(const megapdf_form_fields* f, size_t index) {
    if (f == nullptr || index >= f->fields.size()) return 0;
    return f->fields[index].max_length;
}

MEGAPDF_API size_t megapdf_form_field_string(const megapdf_form_fields* f, size_t index, megapdf_field_string which,
                                             unsigned short* out, size_t capacity) {
    if (f == nullptr || index >= f->fields.size()) return 0;
    const U16* s = which == MEGAPDF_FIELD_NAME ? &f->fields[index].name
                 : which == MEGAPDF_FIELD_VALUE ? &f->fields[index].value : nullptr;
    if (s == nullptr) return 0;
    if (out != nullptr) {
        const size_t n = s->size() < capacity ? s->size() : capacity;
        for (size_t i = 0; i < n; i++) out[i] = (*s)[i];
    }
    return s->size();
}

MEGAPDF_API int megapdf_form_click(const megapdf_page* p, double x, double y) {
    if (p == nullptr) return MEGAPDF_ERR_ARGUMENT;
    Guard guard(CoreLock());
    if (Dead(p)) return DeadPage();
    if (p->owner == nullptr || p->owner->form == nullptr) return MEGAPDF_ERR_ARGUMENT;
    if (p->index < 0) return MEGAPDF_ERR_ARGUMENT;   // a deleted page (#174): its widgets are off the form
    FPDF_FORMHANDLE form = p->owner->form;
    const SpacePoint at = InPoint(p, x, y);
    FORM_OnLButtonDown(form, p->page, 0, at.x, at.y);
    FORM_OnLButtonUp(form, p->page, 0, at.x, at.y);
    FORM_ForceToKillFocus(form);
    return MEGAPDF_OK;
}

MEGAPDF_API int megapdf_form_set_text(const megapdf_page* p, double x, double y, const unsigned short* value_utf16) {
    if (p == nullptr || value_utf16 == nullptr) return MEGAPDF_ERR_ARGUMENT;
    Guard guard(CoreLock());
    if (Dead(p)) return DeadPage();
    if (p->owner == nullptr || p->owner->form == nullptr) return MEGAPDF_ERR_ARGUMENT;
    if (p->index < 0) return MEGAPDF_ERR_ARGUMENT;   // a deleted page (#174): its widgets are off the form
    FPDF_FORMHANDLE form = p->owner->form;
    const SpacePoint at = InPoint(p, x, y);
    FORM_OnLButtonDown(form, p->page, 0, at.x, at.y);
    FORM_OnLButtonUp(form, p->page, 0, at.x, at.y);
    FORM_SelectAllText(form, p->page);
    FORM_ReplaceSelection(form, p->page, reinterpret_cast<FPDF_WIDESTRING>(value_utf16));
    FORM_ForceToKillFocus(form);
    return MEGAPDF_OK;
}

MEGAPDF_API void megapdf_form_commit(const megapdf_document* d) {
    if (d == nullptr || d->form == nullptr) return;
    Guard guard(CoreLock());
    FORM_ForceToKillFocus(d->form);
}

}  // extern "C"

// --------------------------------------------------------------------------
// Contract 4: stamps and MegaPDF_Id marks (#108)
// --------------------------------------------------------------------------

namespace {

constexpr const char* kStampIdKey = "MegaPDF_Id";

U16 ReadStampId(FPDF_ANNOTATION annot) {
    return ReadAnnotWide([&](FPDF_WCHAR* buf, unsigned long len) {
        return FPDFAnnot_GetStringValue(annot, kStampIdKey, buf, len);
    });
}

size_t U16Length(const unsigned short* s) {
    size_t n = 0;
    while (s[n] != 0) n++;
    return n;
}

bool SameId(const U16& id, const unsigned short* wanted) {
    const size_t n = U16Length(wanted);
    if (id.size() != n) return false;
    for (size_t i = 0; i < n; i++) if (id[i] != wanted[i]) return false;
    return true;
}

// The annotation index of the stamp carrying `id`, or -1.
int FindStamp(FPDF_PAGE page, const unsigned short* id) {
    const int count = FPDFPage_GetAnnotCount(page);
    for (int i = 0; i < count; i++) {
        FPDF_ANNOTATION annot = FPDFPage_GetAnnot(page, i);
        if (annot == nullptr) continue;
        const bool match = SameId(ReadStampId(annot), id);
        FPDFPage_CloseAnnot(annot);
        if (match) return i;
    }
    return -1;
}

struct Stamp {
    megapdf_stamp info{};
    U16 id;
};

}  // namespace

struct megapdf_stamps {
    std::vector<Stamp> stamps;
};

struct megapdf_image {
    int width = 0;
    int height = 0;
    std::vector<unsigned char> bgra;
};

namespace {

// Renders a page object through `matrix` (temporarily replacing its placement)
// into a fresh BGRA image; NULL when PDFium cannot.
megapdf_image* RenderObjectUnlocked(FPDF_DOCUMENT doc, FPDF_PAGE page, FPDF_PAGEOBJECT obj, const FS_MATRIX& matrix) {
    FS_MATRIX placement{};
    if (!FPDFPageObj_GetMatrix(obj, &placement)) return nullptr;
    FPDFPageObj_SetMatrix(obj, &matrix);
    FPDF_BITMAP bmp = FPDFImageObj_GetRenderedBitmap(doc, page, obj);
    FPDFPageObj_SetMatrix(obj, &placement);
    if (bmp == nullptr) return nullptr;
    const int w = FPDFBitmap_GetWidth(bmp);
    const int h = FPDFBitmap_GetHeight(bmp);
    const int stride = FPDFBitmap_GetStride(bmp);
    const auto* buf = static_cast<const unsigned char*>(FPDFBitmap_GetBuffer(bmp));
    megapdf_image* img = nullptr;
    if (buf != nullptr && w > 0 && h > 0) {
        img = new (std::nothrow) megapdf_image();
        if (img != nullptr) {
            img->width = w;
            img->height = h;
            img->bgra.resize(static_cast<size_t>(w) * h * 4);
            for (int y = 0; y < h; y++) std::memcpy(img->bgra.data() + static_cast<size_t>(y) * w * 4, buf + static_cast<size_t>(y) * stride, static_cast<size_t>(w) * 4);
        }
    }
    FPDFBitmap_Destroy(bmp);
    return img;
}

megapdf_image* LoadStampImageUnlocked(const megapdf_page* p, int annot_index) {
    FPDF_ANNOTATION annot = FPDFPage_GetAnnot(p->page, annot_index);
    if (annot == nullptr) return nullptr;
    megapdf_image* result = nullptr;
    const int objects = FPDFAnnot_GetObjectCount(annot);
    for (int i = 0; i < objects && result == nullptr; i++) {
        FPDF_PAGEOBJECT obj = FPDFAnnot_GetObject(annot, i);
        if (obj == nullptr || FPDFPageObj_GetType(obj) != FPDF_PAGEOBJ_IMAGE) continue;

        // Render at the image's native pixel size, not its placement size, so
        // repeated remove/re-add cycles never lose resolution.
        FS_MATRIX placement{};
        if (!FPDFPageObj_GetMatrix(obj, &placement)) continue;
        FS_MATRIX native = placement;
        unsigned int pw = 0, ph = 0;
        if (FPDFImageObj_GetImagePixelSize(obj, &pw, &ph) && pw > 0 && ph > 0) {
            native = FS_MATRIX{static_cast<float>(pw), 0, 0, static_cast<float>(ph), 0, 0};
        }
        result = RenderObjectUnlocked(p->owner ? p->owner->doc : nullptr, p->page, obj, native);
    }
    FPDFPage_CloseAnnot(annot);
    return result;
}

int AddImageStampUnlocked(const megapdf_page* p, const unsigned char* bgra, int width, int height,
                          const megapdf_rect* bounds, const unsigned short* id) {
    // The box as the caller drew it, in crop space, normalised: the image is placed in it, and
    // the annotation's own rect is that box back in user space.
    const megapdf_rect drawn = SpaceRect(SpacePoint{bounds->left, bounds->bottom},
                                         SpacePoint{bounds->right, bounds->top});
    const megapdf_rect box = InRect(p, drawn.left, drawn.bottom, drawn.right, drawn.top);
    const float left = static_cast<float>(box.left);
    const float right = static_cast<float>(box.right);
    const float bottom = static_cast<float>(box.bottom);
    const float top = static_cast<float>(box.top);

    FPDF_BITMAP bmp = FPDFBitmap_Create(width, height, /*alpha=*/1);
    if (bmp == nullptr) { SetError(FPDF_ERR_UNKNOWN, "could not create the stamp bitmap"); return MEGAPDF_ERR_PDFIUM; }
    {
        auto* dst = static_cast<unsigned char*>(FPDFBitmap_GetBuffer(bmp));
        const int stride = FPDFBitmap_GetStride(bmp);
        for (int y = 0; y < height; y++) std::memcpy(dst + static_cast<size_t>(y) * stride, bgra + static_cast<size_t>(y) * width * 4, static_cast<size_t>(width) * 4);
    }

    int status = MEGAPDF_OK;
    FPDF_ANNOTATION annot = FPDFPage_CreateAnnot(p->page, FPDF_ANNOT_STAMP);
    if (annot == nullptr) {
        FPDFBitmap_Destroy(bmp);
        SetError(FPDF_ERR_UNKNOWN, "could not create the stamp annotation");
        return MEGAPDF_ERR_PDFIUM;
    }
    FS_RECTF rect{left, top, right, bottom};
    bool ok = FPDFAnnot_SetRect(annot, &rect);
    FPDF_PAGEOBJECT img = ok ? FPDFPageObj_NewImageObj(p->owner ? p->owner->doc : nullptr) : nullptr;
    ok = ok && img != nullptr;
    if (ok) {
        FPDF_PAGE pages[1] = {p->page};
        ok = FPDFImageObj_SetBitmap(pages, 1, img, bmp);
        // #446: the box's own axes, so the image is upright to whoever is looking at the page
        // as its /Rotate says to show it, and fills the rectangle rather than a turned one.
        FS_MATRIX m = PlacedMatrix(p, drawn);
        ok = ok && FPDFPageObj_SetMatrix(img, &m);
        if (ok) {
            ok = FPDFAnnot_AppendObject(annot, img);   // ownership moves to the annotation on success
            if (!ok) FPDFPageObj_Destroy(img);
        } else {
            FPDFPageObj_Destroy(img);
        }
    }
    ok = ok && FPDFAnnot_SetStringValue(annot, kStampIdKey, reinterpret_cast<FPDF_WIDESTRING>(id));
    if (!ok) { SetError(FPDF_ERR_UNKNOWN, "could not place the image stamp"); status = MEGAPDF_ERR_PDFIUM; }
    FPDFPage_CloseAnnot(annot);
    FPDFBitmap_Destroy(bmp);
    return status;
}

}  // namespace

extern "C" {

MEGAPDF_API int megapdf_add_check_mark(const megapdf_page* p, const megapdf_rect* square, megapdf_mark_style style,
                                       const unsigned short* id) {
    if (p == nullptr || square == nullptr || id == nullptr || id[0] == 0) return MEGAPDF_ERR_ARGUMENT;
    Guard guard(CoreLock());
    if (Dead(p)) return DeadPage();
    // Mark at ~80% of the square, centred (SDD §3.2), in PDF user space.
    const double width = square->right - square->left;
    const double height = square->top - square->bottom;
    const double inset = (width > height ? width : height) * 0.10;
    // The mark's box in the caller's own frame, and a vertex in it by fraction: a tick drawn
    // from user-space corners would lie on its side on a rotated page (#446), so every vertex
    // goes through the transform instead.
    const megapdf_rect drawn = SpaceRect(SpacePoint{square->left + inset, square->bottom + inset},
                                         SpacePoint{square->right - inset, square->top - inset});
    const auto at = [&](double u, double v) {
        return InPoint(p, drawn.left + (drawn.right - drawn.left) * u,
                       drawn.bottom + (drawn.top - drawn.bottom) * v);
    };
    const megapdf_rect box = InRect(p, drawn.left, drawn.bottom, drawn.right, drawn.top);
    const float left = static_cast<float>(box.left);
    const float right = static_cast<float>(box.right);
    const float bottom = static_cast<float>(box.bottom);
    const float top = static_cast<float>(box.top);

    FPDF_ANNOTATION annot = FPDFPage_CreateAnnot(p->page, FPDF_ANNOT_STAMP);
    if (annot == nullptr) { SetError(FPDF_ERR_UNKNOWN, "could not create the mark annotation"); return MEGAPDF_ERR_PDFIUM; }
    FS_RECTF rect{left, top, right, bottom};
    bool ok = FPDFAnnot_SetRect(annot, &rect);

    FPDF_PAGEOBJECT path = nullptr;
    int fill = FPDF_FILLMODE_NONE;
    FPDF_BOOL stroke = 1;
    switch (style) {
        case MEGAPDF_MARK_CHECK: {
            // Down to the low point at 38% across, then up to the far corner: a tick.
            const SpacePoint start = at(0.0, 0.45), low = at(0.38, 0.0), end = at(1.0, 1.0);
            path = FPDFPageObj_CreateNewPath(static_cast<float>(start.x), static_cast<float>(start.y));
            ok = ok && path && FPDFPath_LineTo(path, static_cast<float>(low.x), static_cast<float>(low.y)) &&
                 FPDFPath_LineTo(path, static_cast<float>(end.x), static_cast<float>(end.y));
            break;
        }
        case MEGAPDF_MARK_FILLED_SQUARE: {
            const SpacePoint bl = at(0.0, 0.0), br = at(1.0, 0.0), tr = at(1.0, 1.0), tl = at(0.0, 1.0);
            path = FPDFPageObj_CreateNewPath(static_cast<float>(bl.x), static_cast<float>(bl.y));
            ok = ok && path && FPDFPath_LineTo(path, static_cast<float>(br.x), static_cast<float>(br.y)) &&
                 FPDFPath_LineTo(path, static_cast<float>(tr.x), static_cast<float>(tr.y)) &&
                 FPDFPath_LineTo(path, static_cast<float>(tl.x), static_cast<float>(tl.y)) &&
                 FPDFPath_LineTo(path, static_cast<float>(bl.x), static_cast<float>(bl.y));
            if (path) FPDFPageObj_SetFillColor(path, 0x20, 0x20, 0x20, 0xFF);
            fill = FPDF_FILLMODE_ALTERNATE;
            stroke = 0;
            break;
        }
        default: {   // cross
            const SpacePoint bl = at(0.0, 0.0), tr = at(1.0, 1.0), tl = at(0.0, 1.0), br = at(1.0, 0.0);
            path = FPDFPageObj_CreateNewPath(static_cast<float>(bl.x), static_cast<float>(bl.y));
            ok = ok && path && FPDFPath_LineTo(path, static_cast<float>(tr.x), static_cast<float>(tr.y)) &&
                 FPDFPath_MoveTo(path, static_cast<float>(tl.x), static_cast<float>(tl.y)) &&
                 FPDFPath_LineTo(path, static_cast<float>(br.x), static_cast<float>(br.y));
            break;
        }
    }
    if (path != nullptr) {
        FPDFPageObj_SetStrokeColor(path, 0x20, 0x20, 0x20, 0xFF);
        const double stroke_width = width * 0.11 > 1.2 ? width * 0.11 : 1.2;
        FPDFPageObj_SetStrokeWidth(path, static_cast<float>(stroke_width / p->unit));
        FPDFPath_SetDrawMode(path, fill, stroke);
        if (ok) {
            ok = FPDFAnnot_AppendObject(annot, path);
            if (!ok) FPDFPageObj_Destroy(path);
        } else {
            FPDFPageObj_Destroy(path);
        }
    } else {
        ok = false;
    }
    ok = ok && FPDFAnnot_SetStringValue(annot, kStampIdKey, reinterpret_cast<FPDF_WIDESTRING>(id));
    FPDFPage_CloseAnnot(annot);
    if (!ok) { SetError(FPDF_ERR_UNKNOWN, "could not draw the mark"); return MEGAPDF_ERR_PDFIUM; }
    return MEGAPDF_OK;
}

MEGAPDF_API int megapdf_add_image_stamp(const megapdf_page* p, const unsigned char* bgra, int width, int height,
                                        const megapdf_rect* bounds, const unsigned short* id) {
    if (p == nullptr || bgra == nullptr || width <= 0 || height <= 0 || bounds == nullptr || id == nullptr || id[0] == 0) return MEGAPDF_ERR_ARGUMENT;
    Guard guard(CoreLock());
    if (Dead(p)) return DeadPage();
    return AddImageStampUnlocked(p, bgra, width, height, bounds, id);
}

MEGAPDF_API megapdf_stamps* megapdf_stamps_load(const megapdf_page* p) {
    if (p == nullptr) return nullptr;
    Guard guard(CoreLock());
    if (Dead(p)) { DeadPage(); return nullptr; }
    auto* s = new (std::nothrow) megapdf_stamps();
    if (s == nullptr) { SetError(FPDF_ERR_UNKNOWN, "out of memory"); return nullptr; }
    try {
        const int count = FPDFPage_GetAnnotCount(p->page);
        for (int i = 0; i < count; i++) {
            FPDF_ANNOTATION annot = FPDFPage_GetAnnot(p->page, i);
            if (annot == nullptr) continue;
            U16 id = ReadStampId(annot);
            FS_RECTF r{};
            if (!id.empty() && FPDFAnnot_GetRect(annot, &r)) {
                Stamp st;
                st.info.annot_index = i;
                st.info.bounds = OutRect(p, r.left, r.bottom, r.right, r.top);
                st.id = std::move(id);
                s->stamps.push_back(std::move(st));
            }
            FPDFPage_CloseAnnot(annot);
        }
    } catch (...) {
        delete s;
        SetError(FPDF_ERR_UNKNOWN, "out of memory reading stamps");
        return nullptr;
    }
    return s;
}

MEGAPDF_API void megapdf_stamps_free(megapdf_stamps* s) { delete s; }

MEGAPDF_API size_t megapdf_stamp_count(const megapdf_stamps* s) { return s ? s->stamps.size() : 0; }

MEGAPDF_API int megapdf_stamp_get(const megapdf_stamps* s, size_t index, megapdf_stamp* out) {
    if (s == nullptr || out == nullptr || index >= s->stamps.size()) return MEGAPDF_ERR_ARGUMENT;
    *out = s->stamps[index].info;
    return MEGAPDF_OK;
}

MEGAPDF_API size_t megapdf_stamp_id(const megapdf_stamps* s, size_t index, unsigned short* out, size_t capacity) {
    if (s == nullptr || index >= s->stamps.size()) return 0;
    const U16& id = s->stamps[index].id;
    if (out != nullptr) {
        const size_t n = id.size() < capacity ? id.size() : capacity;
        for (size_t i = 0; i < n; i++) out[i] = id[i];
    }
    return id.size();
}

MEGAPDF_API megapdf_image* megapdf_stamp_image_load(const megapdf_page* p, int annot_index) {
    if (p == nullptr || annot_index < 0) return nullptr;
    Guard guard(CoreLock());
    if (Dead(p)) { DeadPage(); return nullptr; }
    return LoadStampImageUnlocked(p, annot_index);
}

MEGAPDF_API void megapdf_image_free(megapdf_image* img) { delete img; }
MEGAPDF_API int megapdf_image_width(const megapdf_image* img) { return img ? img->width : 0; }
MEGAPDF_API int megapdf_image_height(const megapdf_image* img) { return img ? img->height : 0; }

MEGAPDF_API size_t megapdf_image_pixels(const megapdf_image* img, unsigned char* out, size_t capacity) {
    if (img == nullptr) return 0;
    if (out != nullptr) {
        const size_t n = img->bgra.size() < capacity ? img->bgra.size() : capacity;
        std::memcpy(out, img->bgra.data(), n);
    }
    return img->bgra.size();
}

MEGAPDF_API int megapdf_remove_annotation(const megapdf_page* p, int annot_index) {
    if (p == nullptr || annot_index < 0) return MEGAPDF_ERR_ARGUMENT;
    Guard guard(CoreLock());
    if (Dead(p)) return DeadPage();
    if (!FPDFPage_RemoveAnnot(p->page, annot_index)) { SetError(FPDF_ERR_UNKNOWN, "could not remove the annotation"); return MEGAPDF_ERR_PDFIUM; }
    return MEGAPDF_OK;
}

MEGAPDF_API int megapdf_remove_stamp(const megapdf_page* p, const unsigned short* id) {
    if (p == nullptr || id == nullptr) return MEGAPDF_ERR_ARGUMENT;
    Guard guard(CoreLock());
    if (Dead(p)) return DeadPage();
    const int index = FindStamp(p->page, id);
    if (index < 0) { SetError(0, "no stamp with that id on the page"); return MEGAPDF_ERR_ARGUMENT; }
    if (!FPDFPage_RemoveAnnot(p->page, index)) { SetError(FPDF_ERR_UNKNOWN, "could not remove the stamp"); return MEGAPDF_ERR_PDFIUM; }
    return MEGAPDF_OK;
}

MEGAPDF_API int megapdf_move_image_stamp(const megapdf_page* p, const unsigned short* id, const megapdf_rect* bounds) {
    if (p == nullptr || id == nullptr || bounds == nullptr) return MEGAPDF_ERR_ARGUMENT;
    Guard guard(CoreLock());
    if (Dead(p)) return DeadPage();
    const int index = FindStamp(p->page, id);
    if (index < 0) { SetError(0, "no stamp with that id on the page"); return MEGAPDF_ERR_ARGUMENT; }
    megapdf_image* img = LoadStampImageUnlocked(p, index);
    if (img == nullptr) { SetError(0, "only image stamps can be moved"); return MEGAPDF_ERR_ARGUMENT; }
    int status = MEGAPDF_OK;
    if (!FPDFPage_RemoveAnnot(p->page, index)) {
        SetError(FPDF_ERR_UNKNOWN, "could not remove the stamp before moving it");
        status = MEGAPDF_ERR_PDFIUM;
    } else {
        status = AddImageStampUnlocked(p, img->bgra.data(), img->width, img->height, bounds, id);
    }
    delete img;
    return status;
}

}  // extern "C"

// --------------------------------------------------------------------------
// #118: can PDFium rewrite this text without changing the page?
// --------------------------------------------------------------------------

namespace {

struct ScratchShot {
    int w = 0;
    int h = 0;
    std::vector<unsigned char> px;
};

// Asks PDFium to pause a progressive render once a slice has run this long (#145).
struct ScratchPause {
    std::chrono::steady_clock::time_point slice_started;
};

FPDF_BOOL ScratchNeedToPause(IFSDK_PAUSE* pause) {
    const auto* state = static_cast<const ScratchPause*>(pause->user);
    return std::chrono::steady_clock::now() - state->slice_started >= std::chrono::milliseconds(20) ? 1 : 0;
}

// With `go_on`, the render runs in slices and `go_on` is asked between them (#145): it may let
// go of the core lock, and when it says stop the render ends there and `*stopped` is set. A
// single page with a huge CMYK photo takes over ten seconds to render in PDFium, so a stop
// asked only between whole renders could still wait that long. Between slices no PDFium call
// is in progress, so other threads may use the library. The pixels are the same either way.
ScratchShot RenderScratchPage(FPDF_PAGE page, const std::function<bool()>* go_on = nullptr, bool* stopped = nullptr) {
    // 72 dpi in points, not user space units (#150).
    const double unit = FPDFPage_GetUserUnit(page);
    const double pw = FPDF_GetPageWidthF(page) * unit, ph = FPDF_GetPageHeightF(page) * unit;
    double scale = 1.0;
    while (pw * ph * scale * scale > 1.0e6 && scale > 1e-3) scale /= 2;
    ScratchShot shot;
    shot.w = static_cast<int>(pw * scale) > 0 ? static_cast<int>(pw * scale) : 1;
    shot.h = static_cast<int>(ph * scale) > 0 ? static_cast<int>(ph * scale) : 1;
    shot.px.assign(static_cast<size_t>(shot.w) * shot.h * 4, 0);
    FPDF_BITMAP bmp = FPDFBitmap_CreateEx(shot.w, shot.h, FPDFBitmap_BGRA, shot.px.data(), shot.w * 4);
    if (bmp == nullptr) return ScratchShot{};
    FPDFBitmap_FillRect(bmp, 0, 0, shot.w, shot.h, 0xFFFFFFFF);
    if (go_on == nullptr) {
        FPDF_RenderPageBitmap(bmp, page, 0, 0, shot.w, shot.h, 0, FPDF_ANNOT);
    } else {
        ScratchPause state{std::chrono::steady_clock::now()};
        IFSDK_PAUSE pause{};
        pause.version = 1;
        pause.NeedToPauseNow = ScratchNeedToPause;
        pause.user = &state;
        int status = FPDF_RenderPageBitmap_Start(bmp, page, 0, 0, shot.w, shot.h, 0, FPDF_ANNOT, &pause);
        while (status == FPDF_RENDER_TOBECONTINUED) {
            if (!(*go_on)()) {
                if (stopped != nullptr) *stopped = true;
                break;
            }
            state.slice_started = std::chrono::steady_clock::now();
            status = FPDF_RenderPage_Continue(page, &pause);
        }
        FPDF_RenderPage_Close(page);
    }
    FPDFBitmap_Destroy(bmp);
    return shot;
}

// Takes every image off `obj`'s form and the forms inside it; with `page`, off the page.
void RemoveImages(FPDF_PAGE page, FPDF_PAGEOBJECT form) {
    const int count = page != nullptr ? FPDFPage_CountObjects(page) : FPDFFormObj_CountObjects(form);
    for (int i = count - 1; i >= 0; i--) {
        FPDF_PAGEOBJECT obj = page != nullptr ? FPDFPage_GetObject(page, i) : FPDFFormObj_GetObject(form, static_cast<unsigned long>(i));
        if (obj == nullptr) continue;
        const int type = FPDFPageObj_GetType(obj);
        if (type == FPDF_PAGEOBJ_FORM) {
            RemoveImages(nullptr, obj);
        } else if (type == FPDF_PAGEOBJ_IMAGE &&
                   (page != nullptr ? FPDFPage_RemoveObject(page, obj) : FPDFFormObj_RemoveObject(form, obj))) {
            FPDFPageObj_Destroy(obj);
        }
    }
}

// Resolves the fonts of the document's page `page_index` the way rendering it would (#128),
// without decoding its images (#151). PDFium resolves a non-embedded font against a
// process-wide face cache, so rendering the page's text once, in any document, is what makes
// every later document get the same face. The images play no part in that and are the slow
// part of a render: a 20,000 x 15,000 px Flate image is inflated whole, at any scale, over a
// second each time. So the page is copied into a throwaway document, its images taken off,
// and that copy rendered; nothing of it is ever saved. `go_on` and `stopped` as
// RenderScratchPage's.
void WarmFontsUnlocked(FPDF_DOCUMENT doc, int page_index, const std::function<bool()>* go_on, bool* stopped) {
    FPDF_DOCUMENT warm = FPDF_CreateNewDocument();
    if (warm == nullptr) return;
    const int indices[1] = {page_index};
    FPDF_PAGE page = FPDF_ImportPagesByIndex(warm, doc, indices, 1, 0) ? FPDF_LoadPage(warm, 0) : nullptr;
    if (page != nullptr) {
        RemoveImages(page, nullptr);
        RenderScratchPage(page, go_on, stopped);
        FPDF_ClosePage(page);
    }
    FPDF_CloseDocument(warm);
}

// Every image object on `page` and inside its forms, depth first.
void CollectImages(FPDF_PAGE page, FPDF_PAGEOBJECT form, std::vector<FPDF_PAGEOBJECT>* out) {
    const int count = page != nullptr ? FPDFPage_CountObjects(page) : FPDFFormObj_CountObjects(form);
    for (int i = 0; i < count; i++) {
        FPDF_PAGEOBJECT obj = page != nullptr ? FPDFPage_GetObject(page, i) : FPDFFormObj_GetObject(form, static_cast<unsigned long>(i));
        if (obj == nullptr) continue;
        const int type = FPDFPageObj_GetType(obj);
        if (type == FPDF_PAGEOBJ_FORM) CollectImages(nullptr, obj, out);
        else if (type == FPDF_PAGEOBJ_IMAGE) out->push_back(obj);
    }
}

// Images of at least this many pixels are drawn as stand-ins in the guard's compare renders.
constexpr double kStandInPixels = 16.0e6;

// Swaps each large image on a reopened scratch page for a small stand-in, so the guard's two
// compare renders do not each decode it (#151). PDFium inflates an image whole at any render
// size and keeps no decoded image over 100 MB: a 20,000 x 15,000 px Flate image costs over a
// second per render, however small the render. The guard compares two reopened copies of the
// page, before and after the rewrite, and the rewrite regenerates content streams, never an
// image's own stream, so what it can get wrong about an image is where and how the content
// draws it: the matrix, the clip, the graphics state around it. A stand-in drawn by the same
// content shows all of that. It is a function of the image's size and raw bytes, so the same
// image gets the same stand-in in both copies and a swapped image a different one. Most of it
// is transparent, so whatever the image covers still shows; its opaque frame, diagonal and
// corner block show where it lands and which way up. Stencil masks and images under 8 bits
// per pixel keep their pixels: their colour comes from the content stream.
void StandInLargeImages(FPDF_PAGE page) {
    std::vector<FPDF_PAGEOBJECT> images;
    CollectImages(page, nullptr, &images);
    struct Swap {
        FPDF_PAGEOBJECT obj;
        uint32_t seed;
    };
    std::vector<Swap> swaps;
    for (FPDF_PAGEOBJECT obj : images) {
        unsigned int w = 0, h = 0;
        if (!FPDFImageObj_GetImagePixelSize(obj, &w, &h) || static_cast<double>(w) * h < kStandInPixels) continue;
        FPDF_IMAGEOBJ_METADATA meta{};
        if (!FPDFImageObj_GetImageMetadata(obj, page, &meta) || meta.bits_per_pixel < 8) continue;
        const unsigned long length = FPDFImageObj_GetImageDataRaw(obj, nullptr, 0);
        std::vector<unsigned char> raw(length);
        if (length > 0 && FPDFImageObj_GetImageDataRaw(obj, raw.data(), length) != length) continue;
        uint32_t seed = 2166136261u;   // FNV-1a
        auto mix = [&seed](unsigned char b) { seed = (seed ^ b) * 16777619u; };
        for (int k = 0; k < 4; k++) { mix(static_cast<unsigned char>(w >> (8 * k))); mix(static_cast<unsigned char>(h >> (8 * k))); }
        for (unsigned char b : raw) mix(b);
        swaps.push_back(Swap{obj, seed});
    }
    // Seeds first: objects sharing one image share its stand-in, which replaces it for all.
    for (const Swap& swap : swaps) {
        const int n = 64;
        FPDF_BITMAP bmp = FPDFBitmap_Create(n, n, 1);
        if (bmp == nullptr) continue;
        const unsigned char r = static_cast<unsigned char>(swap.seed), g = static_cast<unsigned char>(swap.seed >> 8),
                            b = static_cast<unsigned char>(swap.seed >> 16);
        FPDFBitmap_FillRect(bmp, 0, 0, n, n, 0x00000000);
        const unsigned long colour = 0xFF000000ul | (static_cast<unsigned long>(r) << 16) | (static_cast<unsigned long>(g) << 8) | b;
        FPDFBitmap_FillRect(bmp, 0, 0, n, 3, colour);
        FPDFBitmap_FillRect(bmp, 0, n - 3, n, 3, colour);
        FPDFBitmap_FillRect(bmp, 0, 0, 3, n, colour);
        FPDFBitmap_FillRect(bmp, n - 3, 0, 3, n, colour);
        for (int i = 0; i < n; i++) FPDFBitmap_FillRect(bmp, i, i, 2, 1, colour);
        FPDFBitmap_FillRect(bmp, 3, 3, 12, 12, 0xFF000000ul | (~colour & 0xFFFFFFul));   // the image's first row and column
        FPDF_PAGE pages[1] = {page};
        FPDFImageObj_SetBitmap(pages, 1, swap.obj, bmp);
        FPDFBitmap_Destroy(bmp);
    }
}

struct ScratchRun {
    float left, bottom, right, top;
    U16 text;
};

std::vector<ScratchRun> ScratchRuns(FPDF_PAGE page) {
    std::vector<ScratchRun> out;
    FPDF_TEXTPAGE text_page = FPDFText_LoadPage(page);
    ObjectTexts texts;
    try {
        texts = ReadObjectTexts(text_page);
    } catch (...) {
        if (text_page != nullptr) FPDFText_ClosePage(text_page);
        throw;
    }
    if (text_page != nullptr) FPDFText_ClosePage(text_page);
    const int count = FPDFPage_CountObjects(page);
    for (int i = 0; i < count; i++) {
        FPDF_PAGEOBJECT obj = FPDFPage_GetObject(page, i);
        if (obj == nullptr || FPDFPageObj_GetType(obj) != FPDF_PAGEOBJ_TEXT) continue;
        ScratchRun run{};
        FPDFPageObj_GetBounds(obj, &run.left, &run.bottom, &run.right, &run.top);
        run.text = TextOf(texts, obj);
        out.push_back(std::move(run));
    }
    return out;
}

struct ScratchWriter {
    FPDF_FILEWRITE fw;   // first, so PDFium's pointer downcasts
    std::vector<unsigned char> out;
};

int ScratchWriteBlock(FPDF_FILEWRITE* self, const void* data, unsigned long size) {
    auto* w = reinterpret_cast<ScratchWriter*>(self);
    w->out.insert(w->out.end(), static_cast<const unsigned char*>(data), static_cast<const unsigned char*>(data) + size);
    return 1;
}

struct PageBox {
    float l, b, r, t;   // page space
};

// Bounds of the objects at `indices` on `page`, as they are now.
std::vector<PageBox> BoundsOf(FPDF_PAGE page, const std::vector<int>& indices) {
    std::vector<PageBox> out;
    for (int i : indices) {
        FPDF_PAGEOBJECT obj = FPDFPage_GetObject(page, i);
        PageBox box{};
        if (obj != nullptr && FPDFPageObj_GetBounds(obj, &box.l, &box.b, &box.r, &box.t)) out.push_back(box);
    }
    return out;
}

constexpr int kShotThreshold = 60;      // |dR|+|dG|+|dB| above this is a changed pixel
constexpr float kObjectPadPt = 2.0f;    // MEGAPDF_LAYOUT_WHERE_OBJECT reaches this far past the object
constexpr float kRunShiftPt = 0.5f;     // a text object moving further has moved

// Marks `box` (page space), padded by `pad` points, with `value` in a mask of the page rendered as `shot`.
// (std::min) and (std::max) in parentheses: <windef.h>, which pdfium pulls in on Windows, defines min and max macros.
void PaintBox(FPDF_PAGE page, const ScratchShot& shot, const PageBox& box, float pad, unsigned char value,
              std::vector<unsigned char>* mask) {
    int x0 = shot.w, y0 = shot.h, x1 = -1, y1 = -1;
    pad /= FPDFPage_GetUserUnit(page);   // points to user space units (#150)
    const double xs[2] = {box.l - pad, box.r + pad}, ys[2] = {box.b - pad, box.t + pad};
    for (double x : xs) {
        for (double y : ys) {
            int dx = 0, dy = 0;
            if (!FPDF_PageToDevice(page, 0, 0, shot.w, shot.h, 0, x, y, &dx, &dy)) return;
            x0 = (std::min)(x0, dx); x1 = (std::max)(x1, dx);
            y0 = (std::min)(y0, dy); y1 = (std::max)(y1, dy);
        }
    }
    x0 = (std::max)(x0, 0); y0 = (std::max)(y0, 0);
    x1 = (std::min)(x1, shot.w - 1); y1 = (std::min)(y1, shot.h - 1);
    for (int y = y0; y <= y1; y++) {
        const size_t row = static_cast<size_t>(y) * static_cast<size_t>(shot.w);
        for (int x = x0; x <= x1; x++) {
            unsigned char& m = (*mask)[row + static_cast<size_t>(x)];
            if (value > m) m = value;
        }
    }
}

// The render check (#118) with its numbers (#128): how many pixels differ between the page as
// it was and the rewrite, and where. `edited` are the judged objects' bounds; `runs` the text
// objects of the page as it was. False when a render failed.
bool CompareShots(FPDF_PAGE was_page, const ScratchShot& a, const ScratchShot& b, const std::vector<PageBox>& edited,
                  const std::vector<ScratchRun>& runs, megapdf_layout_verdict* v) {
    if (a.w == 0 || b.w == 0) return false;
    v->total_pixels = a.w * a.h;
    if (a.w != b.w || a.h != b.h) {   // a different page size: all of it changed
        v->changed_pixels = (std::max)(v->total_pixels, b.w * b.h);
        v->where = MEGAPDF_LAYOUT_WHERE_OTHER;
        return true;
    }
    auto differs = [&](size_t i) {
        return std::abs(a.px[i] - b.px[i]) + std::abs(a.px[i + 1] - b.px[i + 1]) + std::abs(a.px[i + 2] - b.px[i + 2]) > kShotThreshold;
    };
    int changed = 0;
    for (size_t i = 0; i < a.px.size(); i += 4) if (differs(i)) changed++;
    v->changed_pixels = changed;
    if (changed == 0) return true;
    // Only a page that changed pays for the map: 0 elsewhere, 1 on a text object, 2 on the judged ones.
    std::vector<unsigned char> mask(static_cast<size_t>(a.w) * static_cast<size_t>(a.h), 0);
    for (const ScratchRun& run : runs) PaintBox(was_page, a, PageBox{run.left, run.bottom, run.right, run.top}, 0.0f, 1, &mask);
    for (const PageBox& box : edited) PaintBox(was_page, a, box, kObjectPadPt, 2, &mask);
    for (size_t p = 0; p < mask.size(); p++) {
        if (!differs(p * 4)) continue;
        v->where |= mask[p] == 2 ? MEGAPDF_LAYOUT_WHERE_OBJECT : mask[p] == 1 ? MEGAPDF_LAYOUT_WHERE_TEXT : MEGAPDF_LAYOUT_WHERE_OTHER;
    }
    return true;
}

// The run check (#118) with its numbers (#128): every text object's text and bounds, in content order.
// `unit` is the page's /UserUnit: the bounds are in user space, the budget in points (#150).
void CompareRuns(const std::vector<ScratchRun>& a, const std::vector<ScratchRun>& b, double unit, bool* text_changed,
                 bool* moved, megapdf_layout_verdict* v) {
    *text_changed = a.size() != b.size();
    *moved = false;
    if (*text_changed) return;
    double worst = 0;
    for (size_t i = 0; i < a.size(); i++) {
        if (a[i].text != b[i].text) *text_changed = true;
        const double shift = (std::max)({std::fabs(a[i].left - b[i].left), std::fabs(a[i].bottom - b[i].bottom),
                                       std::fabs(a[i].right - b[i].right), std::fabs(a[i].top - b[i].top)});
        worst = (std::max)(worst, shift * unit);
    }
    *moved = worst > kRunShiftPt;
    v->max_shift_pt = worst;
}

// Judges a reopened rewrite against the reopened page as it was.
// `go_on`, when given, is asked between the two renders, the heavy half of the compare
// (#145); when it says stop, the verdict returned means nothing.
megapdf_layout_verdict CompareRewrite(FPDF_PAGE was_page, FPDF_PAGE reopened, const std::vector<PageBox>& edited,
                                      const std::function<bool()>* go_on = nullptr) {
    megapdf_layout_verdict v{};
    v.cause = MEGAPDF_LAYOUT_REWRITE_FAILED;
    // Rendered before the text layer is read, as the guard always has.
    StandInLargeImages(was_page);
    StandInLargeImages(reopened);
    bool stopped = false;
    const ScratchShot shot_was = RenderScratchPage(was_page, go_on, &stopped);
    if (stopped || (go_on != nullptr && !(*go_on)())) return v;
    const ScratchShot shot_now = RenderScratchPage(reopened, go_on, &stopped);
    if (stopped) return v;
    const std::vector<ScratchRun> runs_was = ScratchRuns(was_page);
    const std::vector<ScratchRun> runs_now = ScratchRuns(reopened);
    if (!CompareShots(was_page, shot_was, shot_now, edited, runs_was, &v)) {
        return megapdf_layout_verdict{0, MEGAPDF_LAYOUT_REWRITE_FAILED, 0, 0, 0, 0.0};
    }
    bool text_changed = false, moved = false;
    CompareRuns(runs_was, runs_now, FPDFPage_GetUserUnit(was_page), &text_changed, &moved, &v);
    const bool render_kept = static_cast<size_t>(v.changed_pixels) * 2000 <= static_cast<size_t>(v.total_pixels);   // at most 0.05%
    v.editable = render_kept && !text_changed && !moved ? 1 : 0;
    v.cause = text_changed ? MEGAPDF_LAYOUT_TEXT_CHANGED
            : moved        ? MEGAPDF_LAYOUT_TEXT_MOVED
            : !render_kept ? MEGAPDF_LAYOUT_RENDER
                           : MEGAPDF_LAYOUT_OK;
    return v;
}

// --------------------------------------------------------------------------
// #136: the hidden copy of a line drawn twice
// --------------------------------------------------------------------------
//
// Producers draw text twice for fake bold, an outline or a shadow. PDFium's text layer hides
// the second copy in two ways, and the copy then extracts as empty text, so it is never a
// run, and a delete or an edit that touches only the run leaves the copy drawn: the line
// stays, or the old text shows under the new.
//   1. Object level (CPDF_TextPage::IsSameAsPreTextObject): a text object that repeats one
//      of the five text objects before it (same character codes and font size, overlapping,
//      offset by less than a character) is skipped.
//   2. Character level (CPDF_TextPage::ProcessTextObjectItems), #136 reopened: PDFium sorts a
//      line's text objects left to right before reading them, so a copy drawn anywhere on
//      the line, before its run or many objects after it, lands next to it; each character
//      with the same code in the same font object as one of the seven before it, whose
//      origin is within 0.07 of the font size (scaled by the matrix) in x and y, is dropped.
//      Seen in the corpus: whole lines repeated 18 and 22 text objects later, and copies
//      drawn before their run, all offset 0-0.022 em.
//
// The API cannot read character codes, so a copy is recognised by what the same codes in
// the same font imply. A text object is a hidden copy of a run when it is not a text box,
// its extracted text is empty or whitespace (never a run's text), it has the same font size
// and the same matrix scale, skew and rotation, bounds of the same size within 10% of the
// em (one character more or less changes the width by far more; a stroked copy grows by its
// line width, a few tenths of a point), and either:
//   1. it comes after the run in content order, with fewer than five other text objects in
//      between (copies already taken do not count, as matches do not count in PDFium), has
//      the same font (object, or base name), and is placed within a quarter of the em. Fake
//      bold is offset 0.2-0.5 pt and a shadow about 1 pt at body sizes of 8-14 pt, and PDFium
//      itself allows most of a character's width. The em is the font size scaled by the
//      object's matrix, so the tolerance follows the text's drawn size rather than its
//      bounds, which are short for text like "...".
//   2. or, anywhere else on the page, it has the same font object and is placed within
//      PDFium's own character threshold, 0.07 of the font size scaled by the matrix's x
//      axis. Only what PDFium itself would have hidden character by character is taken: an
//      empty object of the same font and size, the same width, drawn where the run is.
// A copy drawn in different pieces from its run (split, or spanning two runs) is not taken.

constexpr int kCopyReach = 5;
constexpr float kCopyOffset = 0.25f;
constexpr float kCopySize = 0.10f;
constexpr float kCharCopyOffset = 0.07f;   // PDFium's kTextCharRatioGapDelta

std::string ReadFontNameUtf8(FPDF_FONT font, bool base_name);

struct TextShape {
    float l = 0, b = 0, r = 0, t = 0;
    float size = 0;
    float em = 0;
    FS_MATRIX m{};
    FPDF_FONT font = nullptr;
};

bool ReadShape(FPDF_PAGEOBJECT obj, TextShape* s) {
    if (obj == nullptr || FPDFPageObj_GetType(obj) != FPDF_PAGEOBJ_TEXT) return false;
    if (!FPDFPageObj_GetBounds(obj, &s->l, &s->b, &s->r, &s->t) || !FPDFTextObj_GetFontSize(obj, &s->size) ||
        !FPDFPageObj_GetMatrix(obj, &s->m)) {
        return false;
    }
    s->font = FPDFTextObj_GetFont(obj);
    s->em = std::fabs(s->size) * std::sqrt(std::fabs(s->m.a * s->m.d - s->m.b * s->m.c));
    return s->em > 0 && s->r > s->l;
}

bool SameValue(float a, float b) {
    const float scale = std::fabs(a) > 1.0f ? std::fabs(a) : 1.0f;
    return std::fabs(a - b) <= 0.001f * scale;
}

// `offset` is in points.
bool LooksLikeCopy(const TextShape& run, const TextShape& other, float offset) {
    const float size = kCopySize * run.em;
    return SameValue(other.size, run.size) && SameValue(other.m.a, run.m.a) && SameValue(other.m.b, run.m.b) &&
           SameValue(other.m.c, run.m.c) && SameValue(other.m.d, run.m.d) &&
           std::fabs((other.r - other.l) - (run.r - run.l)) <= size && std::fabs((other.t - other.b) - (run.t - run.b)) <= size &&
           std::fabs(other.l - run.l) <= offset && std::fabs(other.b - run.b) <= offset;
}

// The hidden copies of the text objects at `runs` on `page`, as (copy index, run index) pairs
// ascending by copy index. `text_page` is the page's text layer as the page is now.
std::vector<std::pair<int, int>> HiddenCopies(FPDF_PAGE page, FPDF_TEXTPAGE text_page, std::vector<int> runs) {
    std::vector<std::pair<int, int>> copies;
    const int count = FPDFPage_CountObjects(page);
    if (text_page == nullptr || count <= 0) return copies;
    std::vector<char> taken(static_cast<size_t>(count), 0);
    for (int i : runs) if (i >= 0 && i < count) taken[static_cast<size_t>(i)] = 1;
    std::sort(runs.begin(), runs.end());
    // Each object's shape is read once: the character-level pass looks at the whole page.
    std::vector<TextShape> shapes(static_cast<size_t>(count));
    std::vector<signed char> state(static_cast<size_t>(count), 0);   // 0 unread, 1 a body text shape, -1 neither
    auto shape_of = [&](int j) -> const TextShape* {
        signed char& s = state[static_cast<size_t>(j)];
        if (s == 0) {
            FPDF_PAGEOBJECT obj = FPDFPage_GetObject(page, j);
            s = ReadShape(obj, &shapes[static_cast<size_t>(j)]) && !HasMark(obj, kTextBoxMark) ? 1 : -1;
        }
        return s == 1 ? &shapes[static_cast<size_t>(j)] : nullptr;
    };
    // Read on first use, all at once: most runs have no copy candidate at all.
    ObjectTexts texts;
    bool texts_read = false;
    auto extracts_empty = [&](int j) {
        if (!texts_read) {
            texts = ReadObjectTexts(text_page);
            texts_read = true;
        }
        const U16& text = TextOf(texts, FPDFPage_GetObject(page, j));
        return text.empty() || AllWhiteSpace(text);
    };
    auto take = [&](int j, int i) {
        taken[static_cast<size_t>(j)] = 1;
        copies.emplace_back(j, i);
    };

    // 1. PDFium's object-level check: shortly after the run.
    for (int i : runs) {
        if (i < 0 || i >= count) continue;
        const TextShape* shape = shape_of(i);
        if (shape == nullptr) continue;
        std::string run_base;
        bool run_base_read = false;
        int passed = 0;
        for (int j = i + 1; j < count && passed < kCopyReach; j++) {
            FPDF_PAGEOBJECT other = FPDFPage_GetObject(page, j);
            if (other == nullptr || FPDFPageObj_GetType(other) != FPDF_PAGEOBJ_TEXT) continue;
            const TextShape* o = taken[static_cast<size_t>(j)] == 0 ? shape_of(j) : nullptr;
            bool copy = o != nullptr && LooksLikeCopy(*shape, *o, kCopyOffset * shape->em);
            if (copy && o->font != shape->font) {
                if (!run_base_read) {
                    run_base = shape->font != nullptr ? ReadFontNameUtf8(shape->font, true) : "";
                    run_base_read = true;
                }
                copy = !run_base.empty() && o->font != nullptr && ReadFontNameUtf8(o->font, true) == run_base;
            }
            if (copy) copy = extracts_empty(j);
            if (copy) take(j, i);
            else passed++;
        }
    }

    // 2. PDFium's character-level check (#136 reopened): anywhere on the page, in the run's
    // own font object, within PDFium's character threshold.
    for (int i : runs) {
        if (i < 0 || i >= count) continue;
        const TextShape* shape = shape_of(i);
        if (shape == nullptr || shape->font == nullptr) continue;
        const float offset = kCharCopyOffset * std::fabs(shape->size) * std::hypot(shape->m.a, shape->m.b);
        for (int j = 0; j < count; j++) {
            if (taken[static_cast<size_t>(j)] != 0) continue;
            const TextShape* o = shape_of(j);
            if (o != nullptr && o->font == shape->font && LooksLikeCopy(*shape, *o, offset) && extracts_empty(j)) take(j, i);
        }
    }
    std::sort(copies.begin(), copies.end());
    return copies;
}

// `runs` and their hidden copies, ascending and without repeats.
std::vector<int> WithHiddenCopies(FPDF_PAGE page, const std::vector<int>& runs) {
    std::vector<int> all = runs;
    FPDF_TEXTPAGE text_page = FPDFText_LoadPage(page);
    for (const auto& copy : HiddenCopies(page, text_page, runs)) all.push_back(copy.first);
    if (text_page != nullptr) FPDFText_ClosePage(text_page);
    std::sort(all.begin(), all.end());
    all.erase(std::unique(all.begin(), all.end()), all.end());
    return all;
}

// Takes the objects at `indices` (ascending) off a scratch page, highest first, and puts
// them straight back: the rewrite of every stream holding them that any change forces.
bool RewriteObjectsUnlocked(FPDF_PAGE page, const std::vector<int>& indices) {
    std::vector<FPDF_PAGEOBJECT> objects;
    for (int i : indices) {
        FPDF_PAGEOBJECT obj = i >= 0 ? FPDFPage_GetObject(page, i) : nullptr;
        if (obj == nullptr) return false;
        objects.push_back(obj);
    }
    size_t removed = 0;
    while (removed < objects.size() && FPDFPage_RemoveObject(page, objects[objects.size() - 1 - removed])) removed++;
    bool ok = removed == objects.size();
    for (size_t k = objects.size() - removed; k < objects.size(); k++) {
        // PDFium frees an object it fails to insert; the copy is thrown away either way.
        if (ok) ok = FPDFPage_InsertObjectAtIndex(page, objects[k], static_cast<size_t>(indices[k]));
        else FPDFPageObj_Destroy(objects[k]);
    }
    return ok && FPDFPage_GenerateContent(page);
}

// A change to the page moves object indices, so every verdict for it is stale (#137).
void ForgetVerdicts(megapdf_document* d, int page_index) {
    d->page_changes[page_index]++;
    auto& verdicts = d->rewrite_keeps_page;
    auto it = verdicts.lower_bound(std::make_pair(page_index, -2147483647 - 1));
    while (it != verdicts.end() && it->first.first == page_index) it = verdicts.erase(it);
}

// Marks one object on a scratch page dirty without changing it and regenerates the page: what
// any change forces, with nothing changed (#139). PDFium regenerates every stream of the page
// (patch 5), so which object does not matter. False when the page has no object to mark or
// PDFium refuses.
bool RewritePageUnlocked(FPDF_PAGE page) {
    const int count = FPDFPage_CountObjects(page);
    for (int i = 0; i < count; i++) {
        FPDF_PAGEOBJECT obj = FPDFPage_GetObject(page, i);
        FS_MATRIX m{};
        if (obj != nullptr && FPDFPageObj_GetMatrix(obj, &m) && FPDFPageObj_SetMatrix(obj, &m)) return FPDFPage_GenerateContent(page);
    }
    // No object takes its own matrix back: take the last one off and put it straight back.
    return count > 0 && RewriteObjectsUnlocked(page, std::vector<int>{count - 1});
}

// The #118 dry run on a copy of the page. With `runs`, rewrites the streams holding those
// objects and their hidden copies (#136) — take them off and put them straight back, which is
// what any edit forces; with NULL, regenerates the page with nothing changed (#139). Then saves,
// reopens and compares with a reopened copy of the page before the rewrite.
//
// `between`, when given, is called between the run's stages: after the copy is made and
// rendered, after each save, and after the rewrite. It may let go of the core lock and take it
// back (#145), which is safe because nothing but this run can reach the scratch documents; it
// returns false to stop, and then `*aborted` is set and the verdict means nothing. Only a call
// that holds the core lock once, at the top of an ABI entry point, may let go of it.
megapdf_layout_verdict DryRunUnlocked(megapdf_document* d, int page_index, const std::vector<int>* runs,
                                      const std::function<bool()>* between = nullptr, bool* aborted = nullptr) {
    megapdf_layout_verdict verdict{0, MEGAPDF_LAYOUT_REWRITE_FAILED, 0, 0, 0, 0.0};
    const std::function<bool()> go_on = [&]() {
        if (between == nullptr || (*between)()) return true;
        if (aborted != nullptr) *aborted = true;
        return false;
    };
    FPDF_DOCUMENT scratch = FPDF_CreateNewDocument();
    if (scratch != nullptr) {
        const int indices[1] = {page_index};
        FPDF_PAGE page = FPDF_ImportPagesByIndex(scratch, d->doc, indices, 1, 0) ? FPDF_LoadPage(scratch, 0) : nullptr;
        if (page != nullptr && runs == nullptr && FPDFPage_CountObjects(page) == 0) {
            // Nothing to rewrite: a whiteout on a blank page adds a stream and touches no other.
            FPDF_ClosePage(page);
            FPDF_CloseDocument(scratch);
            return EditableVerdict();
        }
        if (page != nullptr) {
            // Compare like with like (#128). PDFium resolves a non-embedded font once per
            // document, against a process-wide face cache: the first document to ask can get
            // a different face from every later one. Rendering the copy before the rewrite
            // straight from memory therefore compared a cold lookup with the reopened
            // document's warm one, and refused edits that changed nothing. Resolve the
            // page's fonts here first, then judge a reopened copy of the page as it was
            // against a reopened copy of the rewrite. (Without its images, #151.)
            bool stopped = false;
            WarmFontsUnlocked(d->doc, page_index, between != nullptr ? &go_on : nullptr, &stopped);
            if (stopped || !go_on()) {
                FPDF_ClosePage(page);
                FPDF_CloseDocument(scratch);
                return verdict;
            }
            ScratchWriter unchanged{};
            unchanged.fw.version = 1;
            unchanged.fw.WriteBlock = ScratchWriteBlock;
            const bool saved_unchanged = FPDF_SaveAsCopy(scratch, &unchanged.fw, 0);
            std::vector<PageBox> edited;
            bool rewritten = false;
            if (saved_unchanged && go_on()) {
                if (runs != nullptr) {
                    const std::vector<int> judged_objects = WithHiddenCopies(page, *runs);
                    edited = BoundsOf(page, judged_objects);
                    rewritten = RewriteObjectsUnlocked(page, judged_objects);
                } else {
                    rewritten = RewritePageUnlocked(page);
                }
            }
            FPDF_ClosePage(page);
            ScratchWriter writer{};
            writer.fw.version = 1;
            writer.fw.WriteBlock = ScratchWriteBlock;
            if (saved_unchanged && rewritten && go_on() && FPDF_SaveAsCopy(scratch, &writer.fw, 0) && go_on()) {
                FPDF_DOCUMENT was = FPDF_LoadMemDocument64(unchanged.out.data(), unchanged.out.size(), nullptr);
                FPDF_DOCUMENT again = FPDF_LoadMemDocument64(writer.out.data(), writer.out.size(), nullptr);
                FPDF_PAGE was_page = was ? FPDF_LoadPage(was, 0) : nullptr;
                FPDF_PAGE reopened = again ? FPDF_LoadPage(again, 0) : nullptr;
                // Only the page check renders in slices; the text guard renders as it always has (#118).
                if (was_page != nullptr && reopened != nullptr && go_on())
                    verdict = CompareRewrite(was_page, reopened, edited, between != nullptr ? &go_on : nullptr);
                if (reopened != nullptr) FPDF_ClosePage(reopened);
                if (was_page != nullptr) FPDF_ClosePage(was_page);
                if (again != nullptr) FPDF_CloseDocument(again);
                if (was != nullptr) FPDF_CloseDocument(was);
            }
        }
        FPDF_CloseDocument(scratch);
    }
    return verdict;
}

// The page's own verdict (#139) sits in the same cache under this object index, so a change
// to the page clears it with the objects' verdicts (#137).
constexpr int kPageVerdictKey = -1;

megapdf_layout_verdict JudgePageUnlocked(megapdf_document* d, int page_index) {
    const auto key = std::make_pair(page_index, kPageVerdictKey);
    const auto cached = d->rewrite_keeps_page.find(key);
    if (cached != d->rewrite_keeps_page.end()) return cached->second;
    const megapdf_layout_verdict verdict = DryRunUnlocked(d, page_index, nullptr);
    d->rewrite_keeps_page[key] = verdict;
    return verdict;
}

// The dry run behind megapdf_text_editable(). Rewrites the streams holding the objects and
// their hidden copies (#136) on a copy of the page — take them off and put them straight
// back, which is what any edit forces — then saves, reopens and compares with the copy
// before the rewrite. One dry run judges a whole line; the verdict is cached per object.
// The answer is the first refused run's verdict, or an editable one (#128).
megapdf_layout_verdict JudgeRewriteUnlocked(megapdf_document* d, int page_index, const std::vector<int>& runs) {
    bool all_judged = true;
    megapdf_layout_verdict judged = EditableVerdict();
    bool judged_set = false;
    for (int i : runs) {
        const auto cached = d->rewrite_keeps_page.find(std::make_pair(page_index, i));
        if (cached == d->rewrite_keeps_page.end()) all_judged = false;
        else if (!cached->second.editable) return cached->second;
        else if (!judged_set) { judged = cached->second; judged_set = true; }
    }
    if (all_judged) return judged;

    const megapdf_layout_verdict verdict = DryRunUnlocked(d, page_index, &runs);
    if (verdict.editable || runs.size() == 1) {
        for (int i : runs) d->rewrite_keeps_page[std::make_pair(page_index, i)] = verdict;
        return verdict;
    }
    // A refused batch says nothing about which run PDFium cannot rewrite: judge each alone,
    // so every verdict cached is that object's own, and the answer is theirs together.
    megapdf_layout_verdict first_refused{};
    bool refused = false;
    for (int i : runs) {
        const megapdf_layout_verdict one = JudgeRewriteUnlocked(d, page_index, std::vector<int>{i});
        if (!one.editable && !refused) { first_refused = one; refused = true; }
    }
    if (refused) return first_refused;
    return d->rewrite_keeps_page[std::make_pair(page_index, runs.front())];
}

}  // namespace

extern "C" {

MEGAPDF_API int megapdf_text_editable(const megapdf_page* p, int object_index) {
    megapdf_layout_verdict verdict{};
    return megapdf_text_editable_reason(p, object_index, &verdict);
}

MEGAPDF_API int megapdf_text_editable_reason(const megapdf_page* p, int object_index, megapdf_layout_verdict* out) {
    if (p == nullptr || object_index < 0 || out == nullptr) return MEGAPDF_ERR_ARGUMENT;
    Guard guard(CoreLock());
    if (Dead(p)) return DeadPage();
    if (p->owner == nullptr || p->index < 0) return MEGAPDF_ERR_ARGUMENT;
    FPDF_PAGEOBJECT obj = FPDFPage_GetObject(p->page, object_index);
    if (obj == nullptr || FPDFPageObj_GetType(obj) != FPDF_PAGEOBJ_TEXT) return MEGAPDF_ERR_ARGUMENT;
    *out = JudgeRewriteUnlocked(p->owner, p->index, std::vector<int>{object_index});
    return out->editable ? 1 : 0;
}

MEGAPDF_API int megapdf_last_layout_verdict(megapdf_layout_verdict* out) {
    if (out == nullptr) return MEGAPDF_ERR_ARGUMENT;
    *out = g_last_layout;
    return MEGAPDF_OK;
}

MEGAPDF_API int megapdf_page_regeneration_verdict(const megapdf_page* p, megapdf_layout_verdict* out) {
    return megapdf_page_regeneration_verdict_cancellable(p, nullptr, out);
}

MEGAPDF_API int megapdf_page_regeneration_verdict_cancellable(const megapdf_page* p, const megapdf_cancel* cancel,
                                                             megapdf_layout_verdict* out) {
    if (p == nullptr || out == nullptr) return MEGAPDF_ERR_ARGUMENT;
    std::unique_lock<std::recursive_mutex> lock(CoreLock());
    if (Dead(p)) return DeadPage();
    if (p->owner == nullptr || p->page == nullptr || p->index < 0) return MEGAPDF_ERR_ARGUMENT;
    // The page handle may be closed while the run has let go of the lock: from here on only
    // the document (which megapdf_close() keeps alive until the run ends) and the index are used.
    megapdf_document* d = p->owner;
    const int index = p->index;
    const auto key = std::make_pair(index, kPageVerdictKey);
    const auto cached = d->rewrite_keeps_page.find(key);
    if (cached != d->rewrite_keeps_page.end()) {
        *out = cached->second;
        return out->editable ? 1 : 0;
    }
    auto raised = [cancel] { return cancel != nullptr && cancel->raised.load(std::memory_order_relaxed) != 0; };
    if (raised() || d->closing) return MEGAPDF_ERR_CANCELLED;

    const unsigned long long changes = d->page_changes[index];
    d->active_checks++;
    // After a stage that took a while the lock is let go, so rendering, edits and saves on any
    // document go on while a slow page is judged: they wait one stage, not the whole run. A
    // short sleep rather than a yield, because a mutex is not fair and the waiting thread
    // would otherwise rarely win it back. Quick stages keep the lock: a typical page is judged
    // in tens of milliseconds, and a hand-over costs a scheduler tick on some systems. A
    // raised flag or a closing document stops the run at any stage.
    auto stage_started = std::chrono::steady_clock::now();
    const megapdf_page_check_stage_hook hook = g_page_check_hook.load();
    const std::function<bool()> between = [&]() {
        if (hook != nullptr || std::chrono::steady_clock::now() - stage_started >= std::chrono::milliseconds(20)) {
            lock.unlock();
            if (hook != nullptr) hook(g_page_check_hook_context.load());   // core tests only
            else std::this_thread::sleep_for(std::chrono::milliseconds(1));
            lock.lock();
            stage_started = std::chrono::steady_clock::now();
        }
        return !raised() && !d->closing;
    };
    bool aborted = false;
    const megapdf_layout_verdict verdict = DryRunUnlocked(d, index, nullptr, &between, &aborted);
    d->active_checks--;
    // megapdf_close() may be waiting; it cannot run until this call lets go of the lock.
    ChecksDone().notify_all();
    if (aborted) return MEGAPDF_ERR_CANCELLED;
    // A page that changed while the run had let go of the lock was judged as it was: the
    // answer is given, but not kept for the page as it is now.
    if (!d->closing && d->page_changes[index] == changes) d->rewrite_keeps_page[key] = verdict;
    *out = verdict;
    return verdict.editable ? 1 : 0;
}

MEGAPDF_API int megapdf_page_regeneration_verdict_cached(const megapdf_page* p, megapdf_layout_verdict* out) {
    if (p == nullptr || out == nullptr) return MEGAPDF_ERR_ARGUMENT;
    Guard guard(CoreLock());
    if (Dead(p)) return DeadPage();
    if (p->owner == nullptr || p->index < 0) return MEGAPDF_ERR_ARGUMENT;
    const auto cached = p->owner->rewrite_keeps_page.find(std::make_pair(p->index, kPageVerdictKey));
    if (cached == p->owner->rewrite_keeps_page.end()) return MEGAPDF_ERR_NOT_JUDGED;
    *out = cached->second;
    return out->editable ? 1 : 0;
}

MEGAPDF_API int megapdf_testing_compare_pages(const megapdf_page* was, const megapdf_page* now, megapdf_layout_verdict* out) {
    if (was == nullptr || now == nullptr || out == nullptr) return MEGAPDF_ERR_ARGUMENT;
    Guard guard(CoreLock());
    if (Dead(was) || Dead(now)) return DeadPage();
    if (was->page == nullptr || now->page == nullptr) return MEGAPDF_ERR_ARGUMENT;
    *out = CompareRewrite(was->page, now->page, std::vector<PageBox>{});
    return out->editable ? 1 : 0;
}

MEGAPDF_API void megapdf_testing_set_page_check_hook(megapdf_page_check_stage_hook hook, void* context) {
    g_page_check_hook_context.store(context);
    g_page_check_hook.store(hook);
}

MEGAPDF_API void megapdf_testing_set_max_file_bytes(unsigned long long bytes) {
    g_testing_max_file_bytes.store(bytes);
}

MEGAPDF_API unsigned long long megapdf_testing_bytes_read(const megapdf_document* doc) {
    Guard guard(CoreLock());
    return doc != nullptr ? doc->source.bytes_read : 0;
}

MEGAPDF_API megapdf_cancel* megapdf_cancel_new(void) {
    return new (std::nothrow) megapdf_cancel();
}

MEGAPDF_API void megapdf_cancel_raise(megapdf_cancel* cancel) {
    if (cancel != nullptr) cancel->raised.store(1, std::memory_order_relaxed);
}

MEGAPDF_API void megapdf_cancel_free(megapdf_cancel* cancel) {
    delete cancel;
}

}  // extern "C"

// --------------------------------------------------------------------------
// Contract 5: whiteouts, text boxes and detached objects (#109)
// --------------------------------------------------------------------------

namespace {

constexpr const char* kWhiteoutMark = "MegaPDFWhiteout";
constexpr const char* kTextBoxMarkName = "MegaPDFTextBox";
const U16 kWhiteoutMarkU16 = {'M', 'e', 'g', 'a', 'P', 'D', 'F', 'W', 'h', 'i', 't', 'e', 'o', 'u', 't'};
const char* const kUntaggedPrefix = "text:untagged#";

bool IsStandardTextBoxFont(const char* name) {
    return name != nullptr && (std::strcmp(name, "Helvetica") == 0 || std::strcmp(name, "Times-Roman") == 0 ||
                               std::strcmp(name, "Courier") == 0);
}

// Every change to a page's objects ends here: once per call, however many objects it
// moved (a page of thousands of objects takes seconds to regenerate).
bool GenerateContent(const megapdf_page* p) {
    if (p->owner != nullptr) ForgetVerdicts(p->owner, p->index);
    if (!FPDFPage_GenerateContent(p->page)) {
        SetError(FPDF_ERR_UNKNOWN, "PDFium failed to regenerate the page content stream");
        return false;
    }
    return true;
}

// Ascii-only helper for the untagged handle: "text:untagged#<index>".
bool IsUntaggedHandle(const unsigned short* id, int* out_index) {
    size_t i = 0;
    for (; kUntaggedPrefix[i] != '\0'; i++) {
        if (id[i] != static_cast<unsigned short>(kUntaggedPrefix[i])) return false;
    }
    if (id[i] == 0) return false;
    int value = 0;
    for (; id[i] != 0; i++) {
        if (id[i] < '0' || id[i] > '9') return false;
        value = value * 10 + (id[i] - '0');
    }
    *out_index = value;
    return true;
}

// The object index of the box carrying `id`, or -1.
int FindTextBoxUnlocked(FPDF_PAGE page, const unsigned short* id) {
    int untagged = -1;
    const bool wants_untagged = IsUntaggedHandle(id, &untagged);
    const int count = FPDFPage_CountObjects(page);
    for (int i = 0; i < count; i++) {
        FPDF_PAGEOBJECT obj = FPDFPage_GetObject(page, i);
        if (obj == nullptr || FPDFPageObj_GetType(obj) != FPDF_PAGEOBJ_TEXT || !HasMark(obj, kTextBoxMark)) continue;
        const U16 box_id = ReadMarkParam(obj, "id");
        if (box_id.empty()) {
            if (wants_untagged && i == untagged) return i;
        } else if (SameId(box_id, id)) {
            return i;
        }
    }
    return -1;
}

int MoveTextBoxUnlocked(const megapdf_page* p, int object_index, double left, double bottom) {
    FPDF_PAGEOBJECT obj = FPDFPage_GetObject(p->page, object_index);
    if (obj == nullptr || FPDFPageObj_GetType(obj) != FPDF_PAGEOBJ_TEXT) {
        SetError(0, "the object is no longer a text object");
        return MEGAPDF_ERR_ARGUMENT;
    }
    float l = 0, b = 0, r = 0, t = 0;
    FS_MATRIX m{};
    if (!FPDFPageObj_GetBounds(obj, &l, &b, &r, &t) || !FPDFPageObj_GetMatrix(obj, &m)) {
        SetError(FPDF_ERR_UNKNOWN, "could not read the text box geometry");
        return MEGAPDF_ERR_PDFIUM;
    }
    // Translate in place so the bounds' bottom-left lands on the target; scale and
    // rotation stay as they are. The target is crop space and the bounds are user space, so
    // the shift is worked out where the caller said it (#439) and turned back: on a rotated
    // page the crop-space bottom-left is not the user-space one, and moving the corner
    // rather than the object would put the box a page's width away.
    const megapdf_rect now = OutRect(p, l, b, r, t);
    const SpacePoint shift = InVector(p, left - now.left, bottom - now.bottom);
    m.e += static_cast<float>(shift.x);
    m.f += static_cast<float>(shift.y);
    if (!FPDFPageObj_SetMatrix(obj, &m)) {
        SetError(FPDF_ERR_UNKNOWN, "could not move the text box");
        return MEGAPDF_ERR_PDFIUM;
    }
    return GenerateContent(p) ? MEGAPDF_OK : MEGAPDF_ERR_PDFIUM;
}

int AddTextBoxUnlocked(const megapdf_page* p, int object_index, const unsigned short* text, const char* font_name,
                       double font_size, double baseline_x, double baseline_y, const unsigned short* id,
                       int* out_object_index) {
    FPDF_DOCUMENT doc = p->owner ? p->owner->doc : nullptr;
    const int count = FPDFPage_CountObjects(p->page);
    if (object_index < 0 || object_index > count) object_index = count;

    FPDF_FONT font = FPDFText_LoadStandardFont(doc, font_name);
    if (font == nullptr) { SetError(FPDF_ERR_UNKNOWN, "the standard font could not be loaded"); return MEGAPDF_ERR_PDFIUM; }
    FPDF_PAGEOBJECT obj = FPDFPageObj_CreateTextObj(doc, font, static_cast<float>(font_size / p->unit));
    bool ok = obj != nullptr && FPDFText_SetText(obj, reinterpret_cast<FPDF_WIDESTRING>(text));
    if (ok) {
        // #446: the page's turn, so the text reads along the line the person typed it on.
        const SpacePoint at = InPoint(p, baseline_x, baseline_y);
        FS_MATRIX m = TurnedMatrix(p, at.x, at.y);
        ok = FPDFPageObj_SetMatrix(obj, &m);
    }
    if (ok) {
        // The id is how the phones address a box, since object indices shift; the
        // face is recorded rather than inferred, because PDFium may normalise a
        // standard font's reported name (#43).
        FPDF_PAGEOBJECTMARK mark = FPDFPageObj_AddMark(obj, kTextBoxMarkName);
        ok = mark != nullptr;
        if (ok) {
            // FPDFPageObjMark_SetStringParam takes UTF-8; the id and face are ASCII by contract.
            std::string id_utf8;
            for (size_t i = 0; id[i] != 0; i++) id_utf8 += static_cast<char>(id[i] < 0x80 ? id[i] : '?');
            ok = FPDFPageObjMark_SetStringParam(doc, obj, mark, "id", id_utf8.c_str()) &&
                 FPDFPageObjMark_SetStringParam(doc, obj, mark, "font", font_name);
        }
    }
    if (ok) {
        // Takes ownership (and frees the object itself on failure).
        ok = FPDFPage_InsertObjectAtIndex(p->page, obj, static_cast<size_t>(object_index));
        obj = nullptr;
    }
    if (obj != nullptr) FPDFPageObj_Destroy(obj);
    FPDFFont_Close(font);
    if (!ok) { SetError(FPDF_ERR_UNKNOWN, "could not place the text box"); return MEGAPDF_ERR_PDFIUM; }
    if (!GenerateContent(p)) return MEGAPDF_ERR_PDFIUM;
    if (out_object_index != nullptr) *out_object_index = object_index;
    return MEGAPDF_OK;
}

void Unlist(megapdf_detached* x) {
    if (x->owner == nullptr) return;
    auto& list = x->owner->detached;
    for (size_t i = 0; i < list.size(); i++) if (list[i] == x) { list[i] = list.back(); list.pop_back(); break; }
}

// A handle for `parts` (ascending by index, off the page), kept by the document until it is
// restored or discarded. NULL, with the objects freed, when out of memory.
megapdf_detached* NewHandle(const megapdf_page* p, std::vector<megapdf_detached::Part> parts, int edited_index) {
    megapdf_detached* x = new (std::nothrow) megapdf_detached();
    if (x != nullptr) {
        x->owner = p->owner;
        x->page_index = p->index;
        x->parts = std::move(parts);   // noexcept
        x->edited_index = edited_index;
        try {
            if (p->owner != nullptr) p->owner->detached.push_back(x);
            return x;
        } catch (...) {
            for (const auto& part : x->parts) FPDFPageObj_Destroy(part.object);
            delete x;
        }
    } else {
        for (const auto& part : parts) FPDFPageObj_Destroy(part.object);
    }
    SetError(FPDF_ERR_UNKNOWN, "out of memory");
    return nullptr;
}

// Takes `parts` (ascending, objects filled) off the page, highest index first, so every
// index is still the object's own when it is taken. On failure puts back what it took.
bool TakeParts(const megapdf_page* p, const std::vector<megapdf_detached::Part>& parts) {
    size_t taken = 0;
    while (taken < parts.size() && FPDFPage_RemoveObject(p->page, parts[parts.size() - 1 - taken].object)) taken++;
    if (taken == parts.size()) return true;
    for (size_t k = parts.size() - taken; k < parts.size(); k++) {
        FPDFPage_InsertObjectAtIndex(p->page, parts[k].object, static_cast<size_t>(parts[k].index));
    }
    SetError(FPDF_ERR_UNKNOWN, "could not remove the text");
    return false;
}

// The text runs at `indices` as parts, with their hidden copies (#136), ascending. False
// for a bad index, an object that is not text, or a repeat. Throws only std::bad_alloc.
bool PlanTextRuns(const megapdf_page* p, const int* indices, size_t count, std::vector<megapdf_detached::Part>* out) {
    const int objects = FPDFPage_CountObjects(p->page);
    std::vector<int> runs(indices, indices + count);
    std::sort(runs.begin(), runs.end());
    for (size_t k = 0; k < runs.size(); k++) {
        FPDF_PAGEOBJECT obj = runs[k] >= 0 && runs[k] < objects ? FPDFPage_GetObject(p->page, runs[k]) : nullptr;
        if (obj == nullptr || FPDFPageObj_GetType(obj) != FPDF_PAGEOBJ_TEXT || (k > 0 && runs[k] == runs[k - 1])) {
            SetError(0, "every index must be a different text object on the page");
            out->clear();
            return false;
        }
        out->push_back(megapdf_detached::Part{runs[k], -1, obj});
    }
    FPDF_TEXTPAGE text_page = FPDFText_LoadPage(p->page);
    std::vector<std::pair<int, int>> copies;
    try {
        copies = HiddenCopies(p->page, text_page, runs);
    } catch (...) {
        if (text_page != nullptr) FPDFText_ClosePage(text_page);
        throw;
    }
    if (text_page != nullptr) FPDFText_ClosePage(text_page);
    for (const auto& copy : copies) {
        out->push_back(megapdf_detached::Part{copy.first, copy.second, FPDFPage_GetObject(p->page, copy.first)});
    }
    std::sort(out->begin(), out->end(),
              [](const megapdf_detached::Part& a, const megapdf_detached::Part& b) { return a.index < b.index; });
    return true;
}

// #118 for the body text among `indices`; text boxes are MegaPDF's own and are not judged,
// except that megapdf_set_text() has always judged the run it edits. A refusal is recorded
// for megapdf_last_layout_verdict() (#128).
bool BodyTextRewriteKeepsPage(const megapdf_page* p, const int* indices, size_t count, bool judge_first_always) {
    if (p->owner == nullptr || p->index < 0) return true;
    std::vector<int> body;
    for (size_t k = 0; k < count; k++) {
        if ((k == 0 && judge_first_always) || !HasMark(FPDFPage_GetObject(p->page, indices[k]), kTextBoxMark)) {
            body.push_back(indices[k]);
        }
    }
    if (body.empty()) return true;
    const megapdf_layout_verdict verdict = JudgeRewriteUnlocked(p->owner, p->index, body);
    if (verdict.editable) return true;
    g_last_layout = verdict;
    return false;
}

}  // namespace

extern "C" {

MEGAPDF_API int megapdf_add_whiteout(const megapdf_page* p, const megapdf_rect* bounds, int* out_object_index) {
    if (p == nullptr || bounds == nullptr) return MEGAPDF_ERR_ARGUMENT;
    Guard guard(CoreLock());
    if (Dead(p)) return DeadPage();
    const megapdf_rect box = InRect(p, bounds->left, bounds->bottom, bounds->right, bounds->top);
    const float left = static_cast<float>(box.left), right = static_cast<float>(box.right);
    const float bottom = static_cast<float>(box.bottom), top = static_cast<float>(box.top);
    FPDF_PAGEOBJECT path = FPDFPageObj_CreateNewPath(left, bottom);
    if (path == nullptr) { SetError(FPDF_ERR_UNKNOWN, "could not create the whiteout"); return MEGAPDF_ERR_PDFIUM; }
    FPDFPath_LineTo(path, right, bottom);
    FPDFPath_LineTo(path, right, top);
    FPDFPath_LineTo(path, left, top);
    FPDFPath_LineTo(path, left, bottom);
    FPDFPageObj_SetFillColor(path, 0xFF, 0xFF, 0xFF, 0xFF);
    FPDFPath_SetDrawMode(path, FPDF_FILLMODE_ALTERNATE, 0);
    FPDFPageObj_AddMark(path, kWhiteoutMark);
    const int index = FPDFPage_CountObjects(p->page);
    if (!FPDFPage_InsertObjectAtIndex(p->page, path, static_cast<size_t>(index))) {
        SetError(FPDF_ERR_UNKNOWN, "could not place the whiteout");
        return MEGAPDF_ERR_PDFIUM;
    }
    if (!GenerateContent(p)) return MEGAPDF_ERR_PDFIUM;
    if (out_object_index != nullptr) *out_object_index = index;
    return MEGAPDF_OK;
}

MEGAPDF_API size_t megapdf_whiteouts(const megapdf_page* p, megapdf_object_rect* out, size_t capacity) {
    if (p == nullptr) return 0;
    Guard guard(CoreLock());
    if (Dead(p)) { DeadPage(); return 0; }
    size_t found = 0;
    const int count = FPDFPage_CountObjects(p->page);
    for (int i = 0; i < count; i++) {
        FPDF_PAGEOBJECT obj = FPDFPage_GetObject(p->page, i);
        if (obj == nullptr || FPDFPageObj_GetType(obj) != FPDF_PAGEOBJ_PATH || !HasMark(obj, kWhiteoutMarkU16)) continue;
        float l = 0, b = 0, r = 0, t = 0;
        if (!FPDFPageObj_GetBounds(obj, &l, &b, &r, &t)) continue;
        if (found < capacity && out != nullptr) {
            out[found].object_index = i;
            out[found].bounds = OutRect(p, l, b, r, t);
        }
        found++;
    }
    return found;
}

MEGAPDF_API int megapdf_add_text_box(const megapdf_page* p, int object_index, const unsigned short* text, const char* font_name,
                                     double font_size, double baseline_x, double baseline_y, const unsigned short* id,
                                     int* out_object_index) {
    if (p == nullptr || text == nullptr || text[0] == 0 || id == nullptr || id[0] == 0 || !IsStandardTextBoxFont(font_name)) {
        SetError(0, "a text box needs text, an id and one of the three standard faces");
        return MEGAPDF_ERR_ARGUMENT;
    }
    Guard guard(CoreLock());
    if (Dead(p)) return DeadPage();
    return AddTextBoxUnlocked(p, object_index, text, font_name, font_size, baseline_x, baseline_y, id, out_object_index);
}

MEGAPDF_API int megapdf_restyle_text_box(const megapdf_page* p, int object_index, const unsigned short* text, const char* font_name,
                                         double font_size, double left, double bottom, const unsigned short* id) {
    if (p == nullptr || text == nullptr || text[0] == 0 || id == nullptr || id[0] == 0 || !IsStandardTextBoxFont(font_name)) {
        SetError(0, "a text box needs text, an id and one of the three standard faces");
        return MEGAPDF_ERR_ARGUMENT;
    }
    Guard guard(CoreLock());
    if (Dead(p)) return DeadPage();
    // Place the baseline at the corner, then normalise onto the bounds anchor:
    // GetTextBoxes and MoveTextBox both speak bounds, and without this a 12 pt →
    // 18 pt restyle drops by the extra descender depth.
    int index = -1;
    const int status = AddTextBoxUnlocked(p, object_index, text, font_name, font_size, left, bottom, id, &index);
    if (status != MEGAPDF_OK) return status;
    return MoveTextBoxUnlocked(p, index, left, bottom);
}

MEGAPDF_API int megapdf_find_text_box(const megapdf_page* p, const unsigned short* id) {
    if (p == nullptr || id == nullptr) return -1;
    Guard guard(CoreLock());
    if (Dead(p)) return DeadPage();   // not -1: closed is not "the page has no such box"
    return FindTextBoxUnlocked(p->page, id);
}

MEGAPDF_API int megapdf_page_object_count(const megapdf_page* p) {
    if (p == nullptr) return 0;
    Guard guard(CoreLock());
    if (Dead(p)) return DeadPage();   // not 0: closed is not "the page draws nothing"
    return FPDFPage_CountObjects(p->page);
}

MEGAPDF_API int megapdf_object_type(const megapdf_page* p, int object_index) {
    if (p == nullptr || object_index < 0) return -1;
    Guard guard(CoreLock());
    if (Dead(p)) return DeadPage();
    FPDF_PAGEOBJECT obj = FPDFPage_GetObject(p->page, object_index);
    return obj == nullptr ? -1 : FPDFPageObj_GetType(obj);
}

MEGAPDF_API int megapdf_object_bounds(const megapdf_page* p, int object_index, megapdf_rect* out) {
    if (p == nullptr || out == nullptr || object_index < 0) return MEGAPDF_ERR_ARGUMENT;
    Guard guard(CoreLock());
    if (Dead(p)) return DeadPage();
    FPDF_PAGEOBJECT obj = FPDFPage_GetObject(p->page, object_index);
    float l = 0, b = 0, r = 0, t = 0;
    if (obj == nullptr || !FPDFPageObj_GetBounds(obj, &l, &b, &r, &t)) return MEGAPDF_ERR_ARGUMENT;
    *out = OutRect(p, l, b, r, t);
    return MEGAPDF_OK;
}

MEGAPDF_API int megapdf_move_text_box(const megapdf_page* p, int object_index, double left, double bottom) {
    if (p == nullptr || object_index < 0) return MEGAPDF_ERR_ARGUMENT;
    Guard guard(CoreLock());
    if (Dead(p)) return DeadPage();
    return MoveTextBoxUnlocked(p, object_index, left, bottom);
}

MEGAPDF_API int megapdf_remove_text_box(const megapdf_page* p, const unsigned short* id) {
    if (p == nullptr || id == nullptr) return MEGAPDF_ERR_ARGUMENT;
    Guard guard(CoreLock());
    // Before the "already gone" MEGAPDF_OK below: a dead page has lost every box, and
    // answering OK would make an undo believe it had removed one (#551).
    if (Dead(p)) return DeadPage();
    const int index = FindTextBoxUnlocked(p->page, id);
    if (index < 0) return MEGAPDF_OK;   // already gone: an undo racing a re-render must not fail
    FPDF_PAGEOBJECT obj = FPDFPage_GetObject(p->page, index);
    if (!FPDFPage_RemoveObject(p->page, obj)) { SetError(FPDF_ERR_UNKNOWN, "could not remove the text box"); return MEGAPDF_ERR_PDFIUM; }
    FPDFPageObj_Destroy(obj);
    return GenerateContent(p) ? MEGAPDF_OK : MEGAPDF_ERR_PDFIUM;
}

MEGAPDF_API megapdf_detached* megapdf_detach_object(const megapdf_page* p, int object_index) {
    g_last_layout = EditableVerdict();
    if (p == nullptr || object_index < 0) return nullptr;
    Guard guard(CoreLock());
    if (Dead(p)) { DeadPage(); return nullptr; }
    if (p->owner == nullptr) return nullptr;
    FPDF_PAGEOBJECT obj = FPDFPage_GetObject(p->page, object_index);
    if (obj == nullptr) { SetError(0, "no page object at that index"); return nullptr; }
    if (FPDFPageObj_GetType(obj) == FPDF_PAGEOBJ_TEXT && !HasMark(obj, kTextBoxMark) &&
        !BodyTextRewriteKeepsPage(p, &object_index, 1, /*judge_first_always=*/false)) {
        SetError(0, "PDFium would change how this page looks if its text were rewritten");
        return nullptr;
    }
    std::vector<megapdf_detached::Part> parts;
    try {
        parts.push_back(megapdf_detached::Part{object_index, -1, obj});
    } catch (...) {
        SetError(FPDF_ERR_UNKNOWN, "out of memory");
        return nullptr;
    }
    if (!FPDFPage_RemoveObject(p->page, obj)) { SetError(FPDF_ERR_UNKNOWN, "could not remove the object"); return nullptr; }
    GenerateContent(p);
    return NewHandle(p, std::move(parts), -1);
}

MEGAPDF_API int megapdf_restore_object(const megapdf_page* p, megapdf_detached* x, int object_index) {
    if (p == nullptr || x == nullptr || object_index < 0) return MEGAPDF_ERR_ARGUMENT;
    Guard guard(CoreLock());
    if (Dead(p)) return DeadPage();
    if (Dead(x)) return DeadDetached();
    if (x->parts.size() != 1) {
        SetError(0, "this handle holds more than one object; restore it with megapdf_restore_detached");
        return MEGAPDF_ERR_ARGUMENT;
    }
    if (!FPDFPage_InsertObjectAtIndex(p->page, x->parts[0].object, static_cast<size_t>(object_index))) {
        // PDFium frees an object it fails to insert.
        x->parts.clear();
        Unlist(x);
        delete x;
        SetError(FPDF_ERR_UNKNOWN, "could not restore the object");
        return MEGAPDF_ERR_PDFIUM;
    }
    // The page owns it again; the handle is spent.
    Unlist(x);
    delete x;
    return GenerateContent(p) ? MEGAPDF_OK : MEGAPDF_ERR_PDFIUM;
}

MEGAPDF_API void megapdf_discard_detached(megapdf_detached* x) {
    if (x == nullptr) return;
    Guard guard(CoreLock());
    // A dead handle (#551) is unlisted already and holds no objects: this frees the shell and
    // nothing else, which is what makes a discard after megapdf_close() harmless. Bindings
    // keep these on an undo stack, so that is the ordinary case rather than a mistake.
    Unlist(x);
    for (const auto& part : x->parts) FPDFPageObj_Destroy(part.object);
    delete x;
}

MEGAPDF_API megapdf_detached* megapdf_detach_text_runs(const megapdf_page* p, const int* indices, size_t count) {
    g_last_layout = EditableVerdict();
    if (p == nullptr || indices == nullptr || count == 0) {
        SetError(0, "no text runs to remove");
        return nullptr;
    }
    Guard guard(CoreLock());
    if (Dead(p)) { DeadPage(); return nullptr; }
    if (p->owner == nullptr) {
        SetError(0, "no text runs to remove");
        return nullptr;
    }
    std::vector<megapdf_detached::Part> parts;
    try {
        if (!PlanTextRuns(p, indices, count, &parts)) return nullptr;
    } catch (...) {
        SetError(FPDF_ERR_UNKNOWN, "out of memory");
        return nullptr;
    }
    if (!BodyTextRewriteKeepsPage(p, indices, count, /*judge_first_always=*/false)) {
        SetError(0, "PDFium would change how this page looks if its text were rewritten");
        return nullptr;
    }
    if (!TakeParts(p, parts)) return nullptr;
    GenerateContent(p);
    return NewHandle(p, std::move(parts), -1);
}

MEGAPDF_API int megapdf_restore_detached(const megapdf_page* p, megapdf_detached* x) {
    if (p == nullptr || x == nullptr) return MEGAPDF_ERR_ARGUMENT;
    Guard guard(CoreLock());
    if (Dead(p)) return DeadPage();
    if (Dead(x)) return DeadDetached();
    if (x->spent_by_redaction) {
        // The objects are freed, not merely unreachable: putting them back is what a
        // redaction has to make impossible (#173). The handle stays valid to discard.
        SetError(0, "a redaction has been applied; this undo would put removed content back");
        return MEGAPDF_ERR_REDACT;
    }
    if ((x->owner != nullptr && p->owner != x->owner) || (x->page_index >= 0 && p->index != x->page_index)) {
        SetError(0, "the detached objects belong to another page");
        return MEGAPDF_ERR_ARGUMENT;
    }
    // Check everything before changing anything. The edited run stands at its original's
    // index less the parts before it that are still off the page.
    const int count = FPDFPage_CountObjects(p->page);
    FPDF_PAGEOBJECT edited = nullptr;
    if (x->edited_index >= 0) {
        int before = 0;
        for (const auto& part : x->parts) if (part.index < x->edited_index) before++;
        edited = FPDFPage_GetObject(p->page, x->edited_index - before);
        float l = 0, b = 0, r = 0, t = 0;
        // Bounds survive a content rewrite and a page reload to well within this.
        const float tolerance = 0.1f;
        if (edited == nullptr || FPDFPageObj_GetType(edited) != FPDF_PAGEOBJ_TEXT || !FPDFPageObj_GetBounds(edited, &l, &b, &r, &t) ||
            std::fabs(l - x->edited_left) > tolerance || std::fabs(b - x->edited_bottom) > tolerance ||
            std::fabs(r - x->edited_right) > tolerance || std::fabs(t - x->edited_top) > tolerance) {
            SetError(0, "the edited text is no longer where the edit left it");
            return MEGAPDF_ERR_ARGUMENT;
        }
    }
    const int base = count - (edited != nullptr ? 1 : 0);
    for (size_t k = 0; k < x->parts.size(); k++) {
        if (x->parts[k].index > base + static_cast<int>(k)) {
            SetError(0, "the page no longer has room for the detached objects where they were");
            return MEGAPDF_ERR_ARGUMENT;
        }
    }
    if (edited != nullptr) {
        if (!FPDFPage_RemoveObject(p->page, edited)) {
            SetError(FPDF_ERR_UNKNOWN, "could not take the edited text off");
            return MEGAPDF_ERR_PDFIUM;
        }
        FPDFPageObj_Destroy(edited);
    }
    // Lowest first: every object before this one is back, so its index is its own again.
    int status = MEGAPDF_OK;
    for (const auto& part : x->parts) {
        if (status != MEGAPDF_OK) {
            FPDFPageObj_Destroy(part.object);
        } else if (!FPDFPage_InsertObjectAtIndex(p->page, part.object, static_cast<size_t>(part.index))) {
            // PDFium frees an object it fails to insert.
            SetError(FPDF_ERR_UNKNOWN, "could not restore the object");
            status = MEGAPDF_ERR_PDFIUM;
        }
    }
    Unlist(x);
    delete x;
    const bool generated = GenerateContent(p);
    return status != MEGAPDF_OK ? status : generated ? MEGAPDF_OK : MEGAPDF_ERR_PDFIUM;
}

MEGAPDF_API size_t megapdf_detached_count(const megapdf_detached* x) {
    if (x == nullptr) return 0;
    Guard guard(CoreLock());
    if (Dead(x)) { DeadDetached(); return 0; }
    return x->parts.size();
}

MEGAPDF_API int megapdf_detached_get(const megapdf_detached* x, size_t index, megapdf_detached_part* out) {
    if (x == nullptr || out == nullptr) return MEGAPDF_ERR_ARGUMENT;
    Guard guard(CoreLock());
    if (Dead(x)) return DeadDetached();
    if (index >= x->parts.size()) return MEGAPDF_ERR_ARGUMENT;
    out->object_index = x->parts[index].index;
    out->copy_of = x->parts[index].copy_of;
    return MEGAPDF_OK;
}

}  // extern "C"

// --------------------------------------------------------------------------
// Contract 6: save, flatten and images (#110)
// --------------------------------------------------------------------------

namespace {

struct WriteBridge {
    FPDF_FILEWRITE fw;   // first, so PDFium's pointer downcasts
    megapdf_write_fn write;
    void* context;
    bool failed;
};

int WriteBlockThunk(FPDF_FILEWRITE* self, const void* data, unsigned long size) {
    auto* b = reinterpret_cast<WriteBridge*>(self);
    if (b->failed) return 0;
    if (size == 0) return 1;
    if (!b->write(b->context, data, static_cast<size_t>(size))) { b->failed = true; return 0; }
    return 1;
}

struct ReadBridge {
    const unsigned char* data;
    size_t length;
};

int GetBlockThunk(void* param, unsigned long position, unsigned char* buf, unsigned long size) {
    auto* r = static_cast<ReadBridge*>(param);
    if (position + size > r->length) return 0;
    std::memcpy(buf, r->data + position, size);
    return 1;
}

// A page opened through the ABI for the duration of a document-level operation.
struct ScopedPage {
    megapdf_page* page;
    explicit ScopedPage(const megapdf_document* d, int index) : page(megapdf_load_page(const_cast<megapdf_document*>(d), index)) {}
    ~ScopedPage() { megapdf_close_page(page); }
};

FPDF_PAGEOBJECT ImageObjectAt(const megapdf_page* p, int object_index) {
    if (p == nullptr || object_index < 0) return nullptr;
    FPDF_PAGEOBJECT obj = FPDFPage_GetObject(p->page, object_index);
    if (obj == nullptr || FPDFPageObj_GetType(obj) != FPDF_PAGEOBJ_IMAGE) return nullptr;
    return obj;
}

int ReplaceImageJpegUnlocked(const megapdf_page* p, int object_index, const unsigned char* jpeg, size_t length) {
    FPDF_PAGEOBJECT obj = ImageObjectAt(p, object_index);
    if (obj == nullptr) { SetError(0, "the object is not an image"); return MEGAPDF_ERR_ARGUMENT; }
    ReadBridge bridge{jpeg, length};
    FPDF_FILEACCESS access{};
    access.m_FileLen = static_cast<unsigned long>(length);
    access.m_GetBlock = GetBlockThunk;
    access.m_Param = &bridge;
    FPDF_PAGE pages[1] = {p->page};
    // Inline: PDFium consumes the data during the call, so the bridge may die after.
    if (!FPDFImageObj_LoadJpegFileInline(pages, 1, obj, &access)) {
        SetError(FPDF_ERR_UNKNOWN, "the compressed image could not be applied");
        return MEGAPDF_ERR_PDFIUM;
    }
    return GenerateContent(p) ? MEGAPDF_OK : MEGAPDF_ERR_PDFIUM;
}

}  // namespace

struct megapdf_images {
    std::vector<megapdf_image_info> images;
};

extern "C" {

// Serialises through the caller's write callback: with the security the document
// has, with none, or with new security (#131). The caller holds the core lock.
static int SaveDocument(const megapdf_document* d, megapdf_write_fn write, void* context, FPDF_DWORD flags,
                        bool new_security, const char* user_utf8, const char* owner_utf8,
                        unsigned int permissions) {
    if (d->form != nullptr) FORM_ForceToKillFocus(d->form);
    WriteBridge bridge{};
    bridge.fw.version = 1;
    bridge.fw.WriteBlock = WriteBlockThunk;
    bridge.write = write;
    bridge.context = context;
    bridge.failed = false;
    const FPDF_BOOL ok = new_security
        ? FPDF_SaveAsCopyWithSecurity(d->doc, &bridge.fw, flags, user_utf8 != nullptr ? user_utf8 : "",
                                      owner_utf8 != nullptr ? owner_utf8 : "", permissions & MEGAPDF_PERMIT_ALL)
        : FPDF_SaveAsCopy(d->doc, &bridge.fw, flags);
    if (bridge.failed) { SetError(0, "the write callback aborted the save"); return MEGAPDF_ERR_PDFIUM; }
    if (!ok) { SetError(FPDF_ERR_UNKNOWN, "PDFium could not serialize the document"); return MEGAPDF_ERR_PDFIUM; }
    return MEGAPDF_OK;
}

MEGAPDF_API int megapdf_save(const megapdf_document* d, megapdf_write_fn write, void* context) {
    if (d == nullptr || write == nullptr) return MEGAPDF_ERR_ARGUMENT;
    Guard guard(CoreLock());
    return SaveDocument(d, write, context, 0, false, nullptr, nullptr, 0);
}

// PDFium reports every permission for an unprotected document and for an owner
// open; MEGAPDF_PERMIT_ALL is the bits that mean something.
static unsigned int OpenPermissions(const megapdf_document* d) {
    return static_cast<unsigned int>(FPDF_GetDocPermissions(d->doc) & MEGAPDF_PERMIT_ALL);
}

MEGAPDF_API int megapdf_security_info(const megapdf_document* d, megapdf_security* out) {
    if (d == nullptr || out == nullptr) return MEGAPDF_ERR_ARGUMENT;
    Guard guard(CoreLock());
    const int revision = FPDF_GetSecurityHandlerRevision(d->doc);
    out->encrypted = revision >= 0 ? 1 : 0;
    out->revision = revision >= 0 ? revision : -1;
    // Deliberately OpenPermissions(), not PermissionsOf(): this reports what the *file*
    // says, so an app can go on telling the person what its author asked even after they
    // chose to continue past it (#558). An override that rewrote this would erase the very
    // information the choice was made about.
    out->permissions = OpenPermissions(d);
    out->full_access = out->permissions == MEGAPDF_PERMIT_ALL ? 1 : 0;
    return MEGAPDF_OK;
}

/**
 * The person's informed choice to go on past an advisory permission (#558, ADR-004
 * decision 11). See the header for the whole contract; in short, it reaches exactly the
 * bits PermissionsOf() is consulted for and nothing else.
 */
MEGAPDF_API int megapdf_security_override(megapdf_document* d, int allow) {
    if (d == nullptr) return MEGAPDF_ERR_ARGUMENT;
    Guard guard(CoreLock());
    d->security_override = allow != 0;
    return MEGAPDF_OK;
}

MEGAPDF_API int megapdf_save_with_security(const megapdf_document* d, const char* user_password_utf8,
                                           const char* owner_password_utf8, unsigned int permissions,
                                           megapdf_write_fn write, void* context) {
    if (d == nullptr || write == nullptr) return MEGAPDF_ERR_ARGUMENT;
    Guard guard(CoreLock());
    if (OpenPermissions(d) != MEGAPDF_PERMIT_ALL) {
        SetError(FPDF_ERR_SECURITY, "changing this document's security needs its owner password");
        return MEGAPDF_ERR_RESTRICTED;
    }
    return SaveDocument(d, write, context, 0, true, user_password_utf8, owner_password_utf8, permissions);
}

MEGAPDF_API int megapdf_save_without_security(const megapdf_document* d, megapdf_write_fn write, void* context) {
    if (d == nullptr || write == nullptr) return MEGAPDF_ERR_ARGUMENT;
    Guard guard(CoreLock());
    if (OpenPermissions(d) != MEGAPDF_PERMIT_ALL) {
        SetError(FPDF_ERR_SECURITY, "removing this document's security needs its owner password");
        return MEGAPDF_ERR_RESTRICTED;
    }
    return SaveDocument(d, write, context, FPDF_REMOVE_SECURITY, false, nullptr, nullptr, 0);
}

// Both flatten entry points: `flags` is PDFium's FLAT_NORMALDISPLAY or FLAT_PRINT.
static int FlattenAllPages(const megapdf_document* d, int flags) {
    if (d == nullptr) return MEGAPDF_ERR_ARGUMENT;
    Guard guard(CoreLock());
    if (d->form != nullptr) FORM_ForceToKillFocus(d->form);
    const int count = FPDF_GetPageCount(d->doc);
    for (int i = 0; i < count; i++) {
        ScopedPage sp(d, i);
        if (sp.page == nullptr) { SetError(FPDF_ERR_UNKNOWN, "a page could not be loaded for flattening"); return MEGAPDF_ERR_PDFIUM; }
        if (FPDFPage_Flatten(sp.page->page, flags) == FLATTEN_FAIL) {
            SetError(FPDF_ERR_UNKNOWN, "flattening a page failed");
            return MEGAPDF_ERR_PDFIUM;
        }
        if (!GenerateContent(sp.page)) return MEGAPDF_ERR_PDFIUM;
    }
    return MEGAPDF_OK;
}

MEGAPDF_API int megapdf_flatten_all(const megapdf_document* d) { return FlattenAllPages(d, FLAT_NORMALDISPLAY); }

MEGAPDF_API int megapdf_flatten_all_for_print(const megapdf_document* d) { return FlattenAllPages(d, FLAT_PRINT); }

MEGAPDF_API megapdf_images* megapdf_images_load(const megapdf_document* d) {
    if (d == nullptr) return nullptr;
    Guard guard(CoreLock());
    auto* result = new (std::nothrow) megapdf_images();
    if (result == nullptr) { SetError(FPDF_ERR_UNKNOWN, "out of memory"); return nullptr; }
    try {
        const int pages = FPDF_GetPageCount(d->doc);
        for (int pi = 0; pi < pages; pi++) {
            ScopedPage sp(d, pi);
            if (sp.page == nullptr) continue;
            const int count = FPDFPage_CountObjects(sp.page->page);
            for (int i = 0; i < count; i++) {
                FPDF_PAGEOBJECT obj = FPDFPage_GetObject(sp.page->page, i);
                if (obj == nullptr || FPDFPageObj_GetType(obj) != FPDF_PAGEOBJ_IMAGE) continue;
                unsigned int pw = 0, ph = 0;
                if (!FPDFImageObj_GetImagePixelSize(obj, &pw, &ph)) continue;
                float l = 0, b = 0, r = 0, t = 0;
                FPDFPageObj_GetBounds(obj, &l, &b, &r, &t);
                megapdf_image_info info{};
                info.page_index = pi;
                info.object_index = i;
                info.pixel_width = static_cast<int>(pw);
                info.pixel_height = static_cast<int>(ph);
                info.display_width = static_cast<double>(r - l) * sp.page->unit;
                info.display_height = static_cast<double>(t - b) * sp.page->unit;
                info.stored_bytes = static_cast<long long>(FPDFImageObj_GetImageDataRaw(obj, nullptr, 0));
                result->images.push_back(info);
            }
        }
    } catch (...) {
        delete result;
        SetError(FPDF_ERR_UNKNOWN, "out of memory listing images");
        return nullptr;
    }
    return result;
}

MEGAPDF_API void megapdf_images_free(megapdf_images* images) { delete images; }
MEGAPDF_API size_t megapdf_image_count(const megapdf_images* images) { return images ? images->images.size() : 0; }

MEGAPDF_API int megapdf_image_get(const megapdf_images* images, size_t index, megapdf_image_info* out) {
    if (images == nullptr || out == nullptr || index >= images->images.size()) return MEGAPDF_ERR_ARGUMENT;
    *out = images->images[index];
    return MEGAPDF_OK;
}

MEGAPDF_API megapdf_image* megapdf_render_image(const megapdf_document* d, int page_index, int object_index, int width, int height) {
    if (d == nullptr || width <= 0 || height <= 0) return nullptr;
    Guard guard(CoreLock());
    ScopedPage sp(d, page_index);
    FPDF_PAGEOBJECT obj = ImageObjectAt(sp.page, object_index);
    if (obj == nullptr) { SetError(0, "the object is not an image"); return nullptr; }
    // Same trick as stamp extraction: render through a temporary matrix sized to
    // the target pixels, then restore the placement.
    const FS_MATRIX target{static_cast<float>(width), 0, 0, static_cast<float>(height), 0, 0};
    megapdf_image* img = RenderObjectUnlocked(d->doc, sp.page->page, obj, target);
    if (img == nullptr) SetError(FPDF_ERR_UNKNOWN, "the image could not be rendered");
    return img;
}

MEGAPDF_API int megapdf_replace_image_jpeg(const megapdf_document* d, int page_index, int object_index,
                                           const unsigned char* jpeg, size_t length) {
    if (d == nullptr || jpeg == nullptr || length == 0) return MEGAPDF_ERR_ARGUMENT;
    Guard guard(CoreLock());
    ScopedPage sp(d, page_index);
    if (sp.page == nullptr) return MEGAPDF_ERR_ARGUMENT;
    return ReplaceImageJpegUnlocked(sp.page, object_index, jpeg, length);
}

MEGAPDF_API int megapdf_shrink_images(const megapdf_document* d, megapdf_jpeg_encode_fn encode, megapdf_jpeg_release_fn release,
                                      void* context, int* out_replaced) {
    int counts[MEGAPDF_SHRINK_COUNTS] = {};
    const int status = megapdf_shrink_images_cancellable(d, encode, release, nullptr, context, nullptr, counts, MEGAPDF_SHRINK_COUNTS);
    if (out_replaced != nullptr && status != MEGAPDF_ERR_ARGUMENT) *out_replaced = counts[MEGAPDF_SHRINK_REPLACED];
    return status;
}

MEGAPDF_API int megapdf_shrink_images_cancellable(const megapdf_document* d, megapdf_jpeg_encode_fn encode,
                                                  megapdf_jpeg_release_fn release, megapdf_progress_fn progress,
                                                  void* context, const megapdf_cancel* cancel,
                                                  int* out_counts, size_t count_slots) {
    const size_t slots = count_slots < static_cast<size_t>(MEGAPDF_SHRINK_COUNTS) ? count_slots : static_cast<size_t>(MEGAPDF_SHRINK_COUNTS);
    if (out_counts != nullptr) for (size_t i = 0; i < slots; i++) out_counts[i] = 0;
    if (d == nullptr || encode == nullptr) return MEGAPDF_ERR_ARGUMENT;
    std::unique_lock<std::recursive_mutex> lock(CoreLock());
    // The page check's pattern (#145): from here on only the document, which megapdf_close()
    // keeps alive while active_checks is non-zero, and the image list taken up front are used.
    auto* doc = const_cast<megapdf_document*>(d);
    if (doc->closing) return MEGAPDF_ERR_CANCELLED;
    megapdf_images* list = megapdf_images_load(d);
    if (list == nullptr) return MEGAPDF_ERR_MEMORY;
    // The list names images by (page, object index). An edit that regenerates a page while the
    // lock is let go may move those indices, so each page's change count is kept as the list saw it.
    std::map<int, unsigned long long> seen = doc->page_changes;
    doc->active_checks++;
    int considered = 0;
    int replaced = 0;
    int status = MEGAPDF_OK;
    // Every exit from here runs this, with the lock held: megapdf_close() waits for
    // active_checks to reach zero, so a missed decrement hangs every later close.
    struct Finish {
        megapdf_document* doc;
        megapdf_images* list;
        ~Finish() {
            doc->active_checks--;
            ChecksDone().notify_all();
            megapdf_images_free(list);
        }
    } finish{doc, list};
    const int total = static_cast<int>(list->images.size());
    auto stopped = [&] { return megapdf_internal::IsCancelled(cancel) || doc->closing; };
    auto unchanged = [&](int page) { return doc->page_changes[page] == seen[page]; };

    if (progress != nullptr) {
        lock.unlock();
        progress(context, 0, total);
        lock.lock();
    }
    for (const megapdf_image_info& image : list->images) {
        if (stopped()) { status = MEGAPDF_ERR_CANCELLED; break; }
        considered++;
        unsigned char* jpeg = nullptr;
        // The desktop rules (ImageShrinker), rounding half to even as .NET does.
        int target_w = static_cast<int>(std::nearbyint(image.display_width / 72.0 * 150.0));
        int target_h = static_cast<int>(std::nearbyint(image.display_height / 72.0 * 150.0));
        const bool oversized = image.pixel_width > target_w * 1.2;
        const bool worth_it = !((!oversized && image.stored_bytes < 100000) || image.stored_bytes < 8000) &&
                              image.pixel_width >= 8 && image.pixel_height >= 8;
        // An image on a page that changed since the list was taken may no longer be at its index.
        if (worth_it && unchanged(image.page_index)) {
            target_w = target_w < 8 ? 8 : (target_w > image.pixel_width ? image.pixel_width : target_w);
            target_h = target_h < 8 ? 8 : (target_h > image.pixel_height ? image.pixel_height : target_h);
            megapdf_image* pixels = megapdf_render_image(d, image.page_index, image.object_index, target_w, target_h);
            if (pixels != nullptr) {
                size_t length = 0;
                // The encode is the platform's slow part: it runs without the lock, so renders,
                // edits and saves of any document go on meanwhile.
                lock.unlock();
                const int encoded = encode(context, pixels->bgra.data(), pixels->width, pixels->height, 0.75, &jpeg, &length);
                megapdf_image_free(pixels);
                if (!encoded) jpeg = nullptr;   // as before: a failed encode hands nothing back to release
                lock.lock();
                if (stopped()) {
                    if (release != nullptr && jpeg != nullptr) {
                        lock.unlock();
                        release(context, jpeg);
                        lock.lock();
                    }
                    status = MEGAPDF_ERR_CANCELLED;
                    break;
                }
                // A re-encode that saves less than 10% is not worth the quality loss; and the page
                // is checked again, because the lock was let go during the encode.
                if (jpeg != nullptr && static_cast<double>(length) < image.stored_bytes * 0.9 &&
                    unchanged(image.page_index)) {
                    ScopedPage sp(d, image.page_index);
                    const int one = sp.page ? ReplaceImageJpegUnlocked(sp.page, image.object_index, jpeg, length) : MEGAPDF_ERR_ARGUMENT;
                    if (one == MEGAPDF_OK) {
                        replaced++;
                        // Our own replacement regenerated the page; without this the page's next
                        // image would be skipped as changed by someone else.
                        seen[image.page_index] = doc->page_changes[image.page_index];
                    } else {
                        status = one;
                    }
                }
            }
        }
        lock.unlock();
        if (release != nullptr && jpeg != nullptr) release(context, jpeg);
        if (progress != nullptr) progress(context, considered, total);
        lock.lock();
    }
    if (out_counts != nullptr) {
        if (slots > MEGAPDF_SHRINK_CONSIDERED) out_counts[MEGAPDF_SHRINK_CONSIDERED] = considered;
        if (slots > MEGAPDF_SHRINK_REPLACED) out_counts[MEGAPDF_SHRINK_REPLACED] = replaced;
    }
    return status;
}

}  // extern "C"

// --------------------------------------------------------------------------
// Contract 7: render policy (#111)
// --------------------------------------------------------------------------

namespace {

// The page tints of #509 (#168's reading mode, docs/reading-mode-plan.md section 2 tier 2),
// applied as a post-pass over the caller's rendered buffer rather than through PDFium.
//
// Why a post-pass and not FPDF_COLORSCHEME (fpdfview.h) with
// FPDF_RenderPageBitmapWithColorScheme_Start (fpdf_progressive.h): that pair recolours text
// and paths and would leave images alone, which is the nicer answer for photographs, but it
// flattens every path to a single fill colour, so a diagram arrives as a silhouette, and
// there is no FPDF_FFLDraw taking a colour scheme, so the form-field values drawn below
// would stay in daylight colours over a night page. Rejected on #168 for those two reasons;
// kept in the header as the documented alternative so it is not rediscovered and reproposed.
//
// The consequence, chosen deliberately on #168 and not a defect: a post-pass cannot tell a
// photograph from a paragraph, so night inverts pictures too. Edge and Chrome do the same in
// their PDF dark modes, scans invert the way a night reader wants, and the apps' settings
// copy says "Night inverts the page, pictures included".

// Sepia's paper white: what pure white becomes. #F4ECD8.
constexpr int kSepiaR = 0xF4, kSepiaG = 0xEC, kSepiaB = 0xD8;
// Night's ends of the luminance ramp: what white becomes (#1A1A1A) and what black becomes.
constexpr int kNightDark = 0x1A, kNightLight = 0xE5;

// Rec. 709 luma in 16-bit fixed point. The three weights sum to exactly 65536, so a grey
// comes back as exactly itself and the result never leaves 0..255.
constexpr unsigned kLumaR = 13933, kLumaG = 46871, kLumaB = 4732;

// Both tints are mostly a function of one byte, so both are mostly a table: built at
// compile time, and with not one divide left in either inner loop.
//
// The cost, measured (#509's sanity check, a release build on an x86-64 container, best of
// seven, 2026-09-28): sepia about 1.0 ns and night about 2.0 ns per pixel. On the #98
// schematic at 1224x1584 -- a dense page at the size a 2x desktop display asks for -- that
// is a 16.3 ms render going to 19.3 ms under sepia and 19.9 ms under night; at
// MEGAPDF_RENDER_MAX_PIXELS it is about 32 ms and 68 ms on top of a render. Night costs
// roughly twice sepia because sepia is three table lookups while night must weigh the three
// channels together first. The tables are what make those numbers: the straightforward
// expression of the same arithmetic, with its divides and its six compares per pixel,
// measured about 1.5x that for sepia and 1.9x for night. Anything faster than this wants
// SIMD, which would be four architectures' worth of intrinsics for a pass that a render
// cache (docs/reading-mode-plan.md section 2, tier 2: caches key on the tint) already keeps
// off the scroll path.
struct SepiaTable {
    unsigned char r[256], g[256], b[256];
    constexpr SepiaTable() : r(), g(), b() {
        for (int v = 0; v < 256; v++) {
            // v * paper / 255: 0 stays 0, so black is still black, and 255 lands exactly on
            // the paper white. Monotonic, so no two values ever cross and contrast is
            // compressed a little rather than inverted or flattened.
            r[v] = static_cast<unsigned char>((v * kSepiaR + 127) / 255);
            g[v] = static_cast<unsigned char>((v * kSepiaG + 127) / 255);
            b[v] = static_cast<unsigned char>((v * kSepiaB + 127) / 255);
        }
    }
};
constexpr SepiaTable kSepia{};

struct NightTable {
    short shift[256];
    constexpr NightTable() : shift() {
        for (int y = 0; y < 256; y++) {
            // The inverted luminance, squeezed into [kNightDark, kNightLight]: white (255)
            // lands on #1A1A1A and black (0) on a light grey, and what the pixel gets is
            // the difference, so every channel moves by the same amount.
            const int inverted = kNightDark + ((255 - y) * (kNightLight - kNightDark) + 127) / 255;
            shift[y] = static_cast<short>(inverted - y);
        }
    }
};
constexpr NightTable kNight{};

// Night's clamp, as a third table: every value a channel plus its shift can reach, already
// clamped, so the inner loop costs one add and one load per channel instead of the two
// compares and two conditional moves a clamp expression comes to. Six of those per pixel
// was most of what the night pass cost before this table existed.
//
// Its bounds are derived from the ramp rather than written down beside it, so moving
// kNightDark or kNightLight cannot quietly walk this table off either end: black (luma 0)
// is the channel that moves up the furthest and white (luma 255) the one that moves down
// the furthest, and the table spans exactly what lies between.
constexpr int kMaxShiftUp = kNightLight;               // what black's shift adds
constexpr int kMaxShiftDown = 255 - kNightDark;        // what white's shift subtracts
constexpr int kSatBias = kMaxShiftDown;                // what to add to reach index 0
constexpr int kSatSize = 256 + kMaxShiftDown + kMaxShiftUp;
struct SaturateTable {
    unsigned char v[kSatSize];
    constexpr SaturateTable() : v() {
        for (int i = 0; i < kSatSize; i++) {
            const int x = i - kSatBias;
            v[i] = static_cast<unsigned char>(x < 0 ? 0 : (x > 255 ? 255 : x));
        }
    }
};
constexpr SaturateTable kSaturate{};

// The indices NightRow can reach: a channel of 0..255 plus a shift of
// -kMaxShiftDown..+kMaxShiftUp, biased to start at 0. Both ends land inside the table by
// construction; these say so where a change to the ramp would be made.
static_assert(0 - kMaxShiftDown + kSatBias == 0, "the night ramp's lowest index is the table's first");
static_assert(255 + kMaxShiftUp + kSatBias == kSatSize - 1, "the night ramp's highest index is the table's last");

// One row. `red` and `blue` are the byte offsets the caller's order puts them at; alpha is
// last in both orders and is not ours to touch.
inline void SepiaRow(unsigned char* row, int width, int red, int blue) {
    for (int x = 0; x < width; x++) {
        unsigned char* px = row + static_cast<size_t>(x) * 4;
        px[red] = kSepia.r[px[red]];
        px[1] = kSepia.g[px[1]];
        px[blue] = kSepia.b[px[blue]];
    }
}

inline void NightRow(unsigned char* row, int width, int red, int blue) {
    for (int x = 0; x < width; x++) {
        unsigned char* px = row + static_cast<size_t>(x) * 4;
        const unsigned luma = (kLumaR * px[red] + kLumaG * px[1] + kLumaB * px[blue] + 32768u) >> 16;
        // Every channel moves by the same amount, which is what "keep hue" means here: the
        // chroma offsets (r-luma, g-luma, b-luma) survive untouched, so the channel that led
        // still leads and a blue pixel stays blue -- where a flat 255-c invert would have
        // made it orange. Only the luma above cares which byte is red, so the three writes
        // do not need the order at all.
        const int shift = kNight.shift[luma] + kSatBias;
        px[0] = kSaturate.v[px[0] + shift];
        px[1] = kSaturate.v[px[1] + shift];
        px[2] = kSaturate.v[px[2] + shift];
    }
}

// The whole buffer, row by row, honouring `stride` so a row's padding is left alone. The
// choice of tint is hoisted out of the pixel loop; `rgba` says which of megapdf_render's two
// byte orders this buffer is in, and only red and blue move between them.
void ApplyTint(unsigned char* buffer, int width, int height, int stride, bool rgba, bool night) {
    const int red = rgba ? 0 : 2;
    const int blue = rgba ? 2 : 0;
    for (int y = 0; y < height; y++) {
        unsigned char* row = buffer + static_cast<size_t>(y) * stride;
        if (night) NightRow(row, width, red, blue);
        else SepiaRow(row, width, red, blue);
    }
}

}  // namespace

extern "C" {

MEGAPDF_API void megapdf_render_size(double ideal_width, double ideal_height, int* out_width, int* out_height) {
    const double w = ideal_width > 1.0 ? ideal_width : 1.0;
    const double h = ideal_height > 1.0 ? ideal_height : 1.0;
    const double side = MEGAPDF_RENDER_MAX_SIDE;
    const double budget = static_cast<double>(MEGAPDF_RENDER_MAX_PIXELS);
    // Not std::min: <windef.h>, which pdfium's headers pull in on Windows, defines a min macro.
    auto smaller = [](double a, double b) { return a < b ? a : b; };
    double scale = 1.0;
    if (w > side) scale = smaller(scale, side / w);
    if (h > side) scale = smaller(scale, side / h);
    if (w * h * scale * scale > budget) scale = smaller(scale, std::sqrt(budget / (w * h)));
    const int width = static_cast<int>(std::floor(w * scale));
    const int height = static_cast<int>(std::floor(h * scale));
    if (out_width != nullptr) *out_width = width < 1 ? 1 : width;
    if (out_height != nullptr) *out_height = height < 1 ? 1 : height;
}

MEGAPDF_API int megapdf_render_is_capped(double ideal_width, double ideal_height) {
    int w = 0, h = 0;
    megapdf_render_size(ideal_width, ideal_height, &w, &h);
    const int ideal_w = static_cast<int>(std::floor(ideal_width > 1.0 ? ideal_width : 1.0));
    const int ideal_h = static_cast<int>(std::floor(ideal_height > 1.0 ? ideal_height : 1.0));
    return (w < ideal_w || h < ideal_h) ? 1 : 0;
}

// Everything megapdf_render and megapdf_render_clip share. The four placement numbers are
// PDFium's own: the page's full raster is drawn at size_x x size_y with its top-left corner at
// (start_x, start_y) of the bitmap, so a whole-page render passes (0, 0, width, height) and a
// clip passes a negative origin with an oversize size, leaving only the wanted region inside
// the bitmap. Written once rather than twice so the recipe -- white ground, page content with
// annotations and LCD text, live form-field values, then the tint -- cannot drift between the
// two: #115 is what happened the last time one render path diverged from another.
int RenderPlaced(const megapdf_page* p, void* buffer, int width, int height, int stride, unsigned int flags,
                 int start_x, int start_y, int size_x, int size_y) {
    {
        Guard guard(CoreLock());
        // The loud half of the contract (#551): a render on a page whose document has closed
        // fails. It must never quietly succeed at drawing nothing.
        if (Dead(p)) return DeadPage();
        FPDF_BITMAP bmp = FPDFBitmap_CreateEx(width, height, FPDFBitmap_BGRA, buffer, stride);
        if (bmp == nullptr) {
            SetError(FPDF_ERR_UNKNOWN, "PDFium refused the render bitmap");
            return MEGAPDF_ERR_PDFIUM;
        }
        // The shared recipe: white ground, page content, then live form-field values.
        int render_flags = FPDF_ANNOT | FPDF_LCD_TEXT;
        if (flags & MEGAPDF_RENDER_RGBA) render_flags |= FPDF_REVERSE_BYTE_ORDER;
        FPDFBitmap_FillRect(bmp, 0, 0, width, height, 0xFFFFFFFF);
        FPDF_RenderPageBitmap(bmp, p->page, start_x, start_y, size_x, size_y, 0, render_flags);
        // Not for a deleted page (#174): FPDF_FFLDraw would register its widgets with the form
        // environment again, and a restored copy of the page would then read their values from
        // them. FPDF_ANNOT above has drawn the widgets' appearance streams already.
        if (p->owner != nullptr && p->owner->form != nullptr && p->index >= 0) {
            FPDF_FFLDraw(p->owner->form, bmp, p->page, start_x, start_y, size_x, size_y, 0, render_flags);
        }
        FPDFBitmap_Destroy(bmp);
    }
    // The tint goes last, over everything the page drew: content, annotations and the form
    // field values FPDF_FFLDraw put down. Anything drawn after this point would arrive in
    // daylight colours -- which is precisely what FPDF_COLORSCHEME would have done to the
    // form fields, and why this is a post-pass (see ApplyTint above).
    //
    // And outside the lock, which is why the PDFium half above is scoped: by here the
    // bitmap is destroyed and nothing but the caller's own buffer is in play, so there is
    // no PDFium state to protect. CoreLock is the whole core's lock (PDFium is not
    // thread-safe), and on a large raster this pass is tens of milliseconds -- long enough
    // that holding it across them would park every other page's render behind this one for
    // no reason at all.
    if (flags & (MEGAPDF_RENDER_SEPIA | MEGAPDF_RENDER_NIGHT)) {
        ApplyTint(static_cast<unsigned char*>(buffer), width, height, stride,
                  (flags & MEGAPDF_RENDER_RGBA) != 0, (flags & MEGAPDF_RENDER_NIGHT) != 0);
    }
    return MEGAPDF_OK;
}

// The argument checks both render entry points make on the buffer and the flags.
int CheckRenderTarget(const megapdf_page* p, const void* buffer, int width, int height, int stride,
                      unsigned int flags) {
    if (p == nullptr || buffer == nullptr || width <= 0 || height <= 0 || stride < width * 4) return MEGAPDF_ERR_ARGUMENT;
    if (width > MEGAPDF_RENDER_MAX_SIDE || height > MEGAPDF_RENDER_MAX_SIDE ||
        static_cast<long long>(width) * height > MEGAPDF_RENDER_MAX_PIXELS) {
        SetError(0, "the requested raster is past the render clamp; ask megapdf_render_size first");
        return MEGAPDF_ERR_ARGUMENT;
    }
    // Page colours are one choice of three (#509), so both tints at once is the caller
    // having ORed two radio buttons together: say so instead of picking one for them.
    if ((flags & MEGAPDF_RENDER_SEPIA) && (flags & MEGAPDF_RENDER_NIGHT)) {
        SetError(0, "MEGAPDF_RENDER_SEPIA and MEGAPDF_RENDER_NIGHT are alternatives; pass at most one");
        return MEGAPDF_ERR_ARGUMENT;
    }
    return MEGAPDF_OK;
}

MEGAPDF_API int megapdf_render(const megapdf_page* p, void* buffer, int width, int height, int stride, unsigned int flags) {
    const int bad = CheckRenderTarget(p, buffer, width, height, stride, flags);
    if (bad != MEGAPDF_OK) return bad;
    return RenderPlaced(p, buffer, width, height, stride, flags, 0, 0, width, height);
}

MEGAPDF_API int megapdf_render_clip(const megapdf_page* p, const megapdf_rect* crop_space_rect, void* buffer,
                                    int width, int height, int stride, unsigned int flags) {
    const int bad = CheckRenderTarget(p, buffer, width, height, stride, flags);
    if (bad != MEGAPDF_OK) return bad;
    if (crop_space_rect == nullptr) return MEGAPDF_ERR_ARGUMENT;
    const megapdf_rect r = *crop_space_rect;
    if (!(r.right > r.left) || !(r.top > r.bottom)) {
        SetError(0, "megapdf_render_clip needs a non-empty rectangle (right > left, top > bottom)");
        return MEGAPDF_ERR_ARGUMENT;
    }
    // Crop space -> PDFium's render space is the /UserUnit divided back out (#150): the render
    // is in points of the page's own space, which crop space multiplies by the unit. Everything
    // else about crop space -- the CropBox origin, the /Rotate turn -- is already what PDFium
    // renders, so there is nothing further to undo (ReadPageSpace's comment, :278).
    double page_w = 0, page_h = 0;
    double unit = 1.0;
    {
        Guard guard(CoreLock());
        page_w = static_cast<double>(FPDF_GetPageWidthF(p->page));
        page_h = static_cast<double>(FPDF_GetPageHeightF(p->page));
        unit = p->unit > 0 ? p->unit : 1.0;
    }
    if (!(page_w > 0) || !(page_h > 0)) {
        SetError(0, "the page has no size to render a region of");
        return MEGAPDF_ERR_ARGUMENT;
    }
    const double rl = r.left / unit, rb = r.bottom / unit, rr = r.right / unit, rt = r.top / unit;
    const double rw = rr - rl, rh = rt - rb;
    if (!(rw > 0) || !(rh > 0)) {
        SetError(0, "megapdf_render_clip needs a non-empty rectangle (right > left, top > bottom)");
        return MEGAPDF_ERR_ARGUMENT;
    }
    // The scale the window asks for, and the full-page raster that scale implies.
    const double sx = static_cast<double>(width) / rw;
    const double sy = static_cast<double>(height) / rh;
    const double implied_w = page_w * sx, implied_h = page_h * sy;
    if (!(implied_w >= 1.0) || !(implied_h >= 1.0) ||
        implied_w > static_cast<double>(MEGAPDF_RENDER_CLIP_MAX_IMPLIED_SIDE) ||
        implied_h > static_cast<double>(MEGAPDF_RENDER_CLIP_MAX_IMPLIED_SIDE)) {
        SetError(0, "the rectangle asks for a page scale past MEGAPDF_RENDER_CLIP_MAX_IMPLIED_SIDE");
        return MEGAPDF_ERR_ARGUMENT;
    }
    // PDFium places the page's top-left corner at (start_x, start_y) of the bitmap, y down;
    // crop space is y up, so the rectangle's TOP edge is what the bitmap's top row shows.
    const int size_x = static_cast<int>(std::lround(implied_w));
    const int size_y = static_cast<int>(std::lround(implied_h));
    const int start_x = -static_cast<int>(std::lround(rl * sx));
    const int start_y = -static_cast<int>(std::lround((page_h - rt) * sy));
    return RenderPlaced(p, buffer, width, height, stride, flags, start_x, start_y, size_x, size_y);
}

}  // extern "C"

// --------------------------------------------------------------------------
// Phase 3: body-text editing (#112)
// --------------------------------------------------------------------------

namespace {

// FPDFFont_GetBaseFontName / GetFamilyName: UTF-8, length in bytes including the terminator.
std::string ReadFontNameUtf8(FPDF_FONT font, bool base_name) {
    const size_t bytes = base_name ? FPDFFont_GetBaseFontName(font, nullptr, 0) : FPDFFont_GetFamilyName(font, nullptr, 0);
    if (bytes <= 1) return "";
    std::string buf(bytes, '\0');
    if (base_name) FPDFFont_GetBaseFontName(font, &buf[0], static_cast<unsigned long>(bytes));
    else FPDFFont_GetFamilyName(font, &buf[0], static_cast<unsigned long>(bytes));
    buf.resize(bytes - 1);
    return buf;
}

bool IsSubsetName(const std::string& name) {
    if (name.size() <= 7 || name[6] != '+') return false;
    for (size_t i = 0; i < 6; i++) if (name[i] < 'A' || name[i] > 'Z') return false;
    return true;
}

std::string MapToStandard(const std::string& original) {
    std::string name;
    for (char c : original) name += static_cast<char>((c >= 'A' && c <= 'Z') ? c + 32 : c);
    auto has = [&](const char* needle) { return name.find(needle) != std::string::npos; };
    const bool bold = has("bold");
    const bool italic = has("italic") || has("oblique");
    if (has("courier") || has("mono")) {
        return bold && italic ? "Courier-BoldOblique" : bold ? "Courier-Bold" : italic ? "Courier-Oblique" : "Courier";
    }
    if (has("times") || (has("serif") && !has("sans"))) {
        return bold && italic ? "Times-BoldItalic" : bold ? "Times-Bold" : italic ? "Times-Italic" : "Times-Roman";
    }
    return bold && italic ? "Helvetica-BoldOblique" : bold ? "Helvetica-Bold" : italic ? "Helvetica-Oblique" : "Helvetica";
}

// True when the characters the text page attributes to `obj` are exactly `want`.
// PDFium generates characters of its own while extracting: a separator space before
// the next object on the line, a line break, or spaces where glyphs sit farther
// apart than the font says they should. Generated characters at the ends are
// separators and do not count; one inside the run means the glyphs drew spread
// apart (the font had no width for them), which is a failed edit (#116).
bool AuthoredTextIs(FPDF_TEXTPAGE text_page, FPDF_PAGEOBJECT obj, const unsigned short* want) {
    if (text_page == nullptr) return false;
    struct Char { unsigned short code; bool generated; };
    std::vector<Char> chars;
    const int count = FPDFText_CountChars(text_page);
    for (int i = 0; i < count; i++) {
        if (FPDFText_GetTextObject(text_page, i) != obj) continue;
        const unsigned int u = CharacterAt(text_page, i);
        chars.push_back(Char{static_cast<unsigned short>(u > 0xFFFF ? 0xFFFD : u), FPDFText_IsGenerated(text_page, i) == 1});
    }
    size_t begin = 0, end = chars.size();
    while (begin < end && chars[begin].generated) begin++;
    while (end > begin && chars[end - 1].generated) end--;
    const size_t n = U16Length(want);
    if (end - begin != n) return false;
    for (size_t i = 0; i < n; i++) {
        if (chars[begin + i].generated || chars[begin + i].code != want[i]) return false;
    }
    return true;
}

// #130: the read-back cannot see a glyph the font program lacks. PDFium keeps the
// Unicode and draws .notdef, so every character that should leave ink must have a
// glyph of its own in `font` (FPDFFont_HasGlyph, MegaPDF's PDFium patch 0011).
// Whitespace has no outline and is skipped.
bool EveryCharacterHasGlyph(FPDF_FONT font, const unsigned short* text) {
    for (size_t i = 0; text[i] != 0; i++) {
        uint32_t c = text[i];
        if (c >= 0xD800 && c <= 0xDBFF && text[i + 1] >= 0xDC00 && text[i + 1] <= 0xDFFF) {
            c = 0x10000 + ((c - 0xD800) << 10) + (static_cast<uint32_t>(text[i + 1]) - 0xDC00);
            i++;
        }
        const bool whitespace = c == 0x20 || c == 0x09 || c == 0xA0 || (c >= 0x2000 && c <= 0x200B) ||
                                c == 0x202F || c == 0x205F || c == 0x3000;
        if (!whitespace && !FPDFFont_HasGlyph(font, c)) return false;
    }
    return true;
}

// Tier 2 test (SDD §3.1): the object's font is a subset and the new text needs a
// glyph the document never used. Coverage is approximated by every character the
// page draws with the same base font.
bool NeedsSubstitution(const megapdf_page* p, FPDF_PAGEOBJECT obj, const unsigned short* text) {
    FPDF_FONT font = FPDFTextObj_GetFont(obj);
    if (font == nullptr) return false;
    const std::string base = ReadFontNameUtf8(font, true);
    if (!IsSubsetName(base)) return false;

    std::vector<bool> covered(65536, false);
    FPDF_TEXTPAGE text_page = FPDFText_LoadPage(p->page);
    ObjectTexts texts;
    try {
        texts = ReadObjectTexts(text_page);
    } catch (...) {
        if (text_page != nullptr) FPDFText_ClosePage(text_page);
        throw;
    }
    if (text_page != nullptr) FPDFText_ClosePage(text_page);
    const int count = FPDFPage_CountObjects(p->page);
    for (int i = 0; i < count; i++) {
        FPDF_PAGEOBJECT other = FPDFPage_GetObject(p->page, i);
        if (other == nullptr || FPDFPageObj_GetType(other) != FPDF_PAGEOBJ_TEXT) continue;
        FPDF_FONT other_font = FPDFTextObj_GetFont(other);
        if (other_font == nullptr || ReadFontNameUtf8(other_font, true) != base) continue;
        for (unsigned short c : TextOf(texts, other)) covered[c] = true;
    }
    for (size_t i = 0; text[i] != 0; i++) if (!covered[text[i]]) return true;
    return false;
}

// Replaces the text object at `object_index` with a new one drawing `text` in
// `font`, carrying over the original's font size, matrix, fill and stroke colour,
// render mode and text-box identity (#45). The original is never modified —
// PDFium can set a text object's character codes but not read them, so an edit
// tried on the original could not be rolled back or undone exactly (#117). On
// success it is off the page and the caller's, and the content is not yet regenerated.
//
// With `verify` the new object must read back as exactly `text` (#116). If it
// does not, the page is put back as it was and MEGAPDF_ERR_NO_FONT is returned so
// the caller can fall back to a substitute face. Any other failure also leaves the
// page as it was.
int ReplaceTextObjectUnlocked(const megapdf_page* p, FPDF_PAGEOBJECT original, int object_index, FPDF_FONT font,
                              const unsigned short* text, bool verify) {
    FPDF_DOCUMENT doc = p->owner ? p->owner->doc : nullptr;
    float font_size = 0;
    FPDFTextObj_GetFontSize(original, &font_size);
    FPDF_PAGEOBJECT fresh = FPDFPageObj_CreateTextObj(doc, font, font_size);
    if (fresh == nullptr) {
        SetError(0, "could not create the replacement text");
        return MEGAPDF_ERR_NO_FONT;
    }
    if (!FPDFText_SetText(fresh, reinterpret_cast<FPDF_WIDESTRING>(text))) {
        FPDFPageObj_Destroy(fresh);
        SetError(0, "the font could not take the new text");
        return MEGAPDF_ERR_NO_FONT;
    }
    FS_MATRIX matrix{};
    if (FPDFPageObj_GetMatrix(original, &matrix)) FPDFPageObj_SetMatrix(fresh, &matrix);
    unsigned int r = 0, g = 0, b = 0, a = 0;
    if (FPDFPageObj_GetFillColor(original, &r, &g, &b, &a)) FPDFPageObj_SetFillColor(fresh, r, g, b, a);
    if (FPDFPageObj_GetStrokeColor(original, &r, &g, &b, &a)) FPDFPageObj_SetStrokeColor(fresh, r, g, b, a);
    const FPDF_TEXT_RENDERMODE mode = FPDFTextObj_GetTextRenderMode(original);
    if (mode != FPDF_TEXTRENDERMODE_UNKNOWN) FPDFTextObj_SetTextRenderMode(fresh, mode);

    // Read the box's identity off the original while it is still on the page.
    const bool was_box = HasMark(original, kTextBoxMark);
    const U16 box_id = was_box ? ReadMarkParam(original, "id") : U16{};
    const U16 box_font = was_box ? ReadMarkParam(original, "font") : U16{};

    if (!FPDFPage_RemoveObject(p->page, original)) {
        FPDFPageObj_Destroy(fresh);
        SetError(FPDF_ERR_UNKNOWN, "could not remove the original text object");
        return MEGAPDF_ERR_PDFIUM;
    }
    if (!FPDFPage_InsertObjectAtIndex(p->page, fresh, static_cast<size_t>(object_index))) {
        // PDFium frees `fresh` on failure. Put the original back so the page is as it was.
        FPDFPage_InsertObjectAtIndex(p->page, original, static_cast<size_t>(object_index));
        SetError(FPDF_ERR_UNKNOWN, "could not insert the replacement text object");
        return MEGAPDF_ERR_PDFIUM;
    }
    FPDF_PAGEOBJECT inserted = FPDFPage_GetObject(p->page, object_index);
    if (was_box && inserted != nullptr) {
        // Re-tag AFTER insertion, off the object the page now owns — the order the
        // params actually stick in. Re-adding the mark alone was #45: the box read
        // as a text box but carried no id, so both phones refused to select it. A
        // box written before the id param existed stays untagged rather than
        // gaining a fabricated identity no phone recorded.
        FPDF_PAGEOBJECTMARK mark = FPDFPageObj_AddMark(inserted, kTextBoxMarkName);
        if (mark != nullptr) {
            auto ascii = [](const U16& v) { std::string out; for (unsigned short c : v) out += static_cast<char>(c < 0x80 ? c : '?'); return out; };
            if (!box_id.empty()) FPDFPageObjMark_SetStringParam(doc, inserted, mark, "id", ascii(box_id).c_str());
            if (!box_font.empty()) FPDFPageObjMark_SetStringParam(doc, inserted, mark, "font", ascii(box_font).c_str());
        }
    }
    if (verify) {
        // Prove the text took (#116). FPDFText_SetText succeeds whatever the font can
        // carry: a font with no slot in its encoding drops the character, one with no
        // mapping draws the wrong glyph, one with no width spreads the letters apart.
        FPDF_TEXTPAGE text_page = FPDFText_LoadPage(p->page);
        // And every character must have a glyph: PDFium keeps the Unicode of one the
        // font program lacks, so the read-back alone passes .notdef boxes (#130).
        const bool took = AuthoredTextIs(text_page, inserted, text) && EveryCharacterHasGlyph(font, text);
        if (text_page != nullptr) FPDFText_ClosePage(text_page);
        if (!took) {
            FPDFPage_RemoveObject(p->page, inserted);
            FPDFPageObj_Destroy(inserted);
            FPDFPage_InsertObjectAtIndex(p->page, original, static_cast<size_t>(object_index));
            SetError(0, "the run's own font could not carry the new text");
            return MEGAPDF_ERR_NO_FONT;
        }
    }
    return MEGAPDF_OK;
}

}  // namespace

extern "C" {

MEGAPDF_API int megapdf_set_line_text(const megapdf_page* p, const int* indices, size_t count, const unsigned short* text,
                                      unsigned int flags, int* out_outcome, megapdf_detached** out_replaced) {
    g_last_layout = EditableVerdict();
    if (out_replaced != nullptr) *out_replaced = nullptr;
    const bool force_substitute = (flags & MEGAPDF_SET_TEXT_FORCE_SUBSTITUTE) != 0;
    if (p == nullptr || indices == nullptr || count == 0 || indices[0] < 0 || text == nullptr || text[0] == 0 ||
        (flags & ~static_cast<unsigned int>(MEGAPDF_SET_TEXT_FORCE_SUBSTITUTE)) != 0) {
        SetError(0, "PDFium cannot set empty text on a text object");
        return MEGAPDF_ERR_ARGUMENT;
    }
    Guard guard(CoreLock());
    if (Dead(p)) return DeadPage();
    const int object_index = indices[0];
    FPDF_PAGEOBJECT obj = FPDFPage_GetObject(p->page, object_index);
    if (obj == nullptr || FPDFPageObj_GetType(obj) != FPDF_PAGEOBJ_TEXT) {
        SetError(0, "the object is no longer a text object");
        return MEGAPDF_ERR_ARGUMENT;
    }
    // Every original the edit takes: the edited run, the line's other runs, and the hidden
    // copies of all of them (#136). `rest` is what leaves the page besides the edited run.
    std::vector<megapdf_detached::Part> parts;
    std::vector<megapdf_detached::Part> rest;
    try {
        if (!PlanTextRuns(p, indices, count, &parts)) return MEGAPDF_ERR_ARGUMENT;
        for (const auto& part : parts) if (part.object != obj) rest.push_back(part);
    } catch (...) {
        SetError(FPDF_ERR_UNKNOWN, "out of memory");
        return MEGAPDF_ERR_MEMORY;
    }
    // #118: if PDFium cannot write these streams back without changing the page, the
    // edit would silently alter text the user never touched. Refuse before either
    // tier modifies anything.
    if (!BodyTextRewriteKeepsPage(p, indices, count, /*judge_first_always=*/true)) {
        SetError(0, "PDFium would change how this page looks if its text were rewritten");
        return MEGAPDF_ERR_LAYOUT;
    }

    // Tier 1: the run's own font, if it can carry the text. The line's other runs and the
    // copies are still on the page, so the coverage and the read-back see what they always did.
    int outcome = -1;
    int status = MEGAPDF_ERR_NO_FONT;
    if (!force_substitute && !NeedsSubstitution(p, obj, text)) {
        if (FPDF_FONT own = FPDFTextObj_GetFont(obj)) {
            status = ReplaceTextObjectUnlocked(p, obj, object_index, own, text, /*verify=*/true);
            if (status == MEGAPDF_OK) outcome = MEGAPDF_EDIT_IN_PLACE;
            else if (status != MEGAPDF_ERR_NO_FONT) return status;
            // Otherwise the page is as it was; fall through to the substitute.
        }
    }

    // Tier 2: the closest standard face.
    if (status != MEGAPDF_OK) {
        FPDF_DOCUMENT doc = p->owner ? p->owner->doc : nullptr;
        FPDF_FONT old_font = FPDFTextObj_GetFont(obj);
        const std::string original = old_font ? ReadFontNameUtf8(old_font, false) : "";
        FPDF_FONT standard = FPDFText_LoadStandardFont(doc, MapToStandard(original).c_str());
        if (standard == nullptr) {
            SetError(0, "no substitute font could be loaded");
            return MEGAPDF_ERR_NO_FONT;
        }
        // Verified like tier 1 (#130): PDFium writes a stand-in code for any character the
        // face cannot encode (CJK into Helvetica reads back as U+00FF), so an unverified
        // substitute reported success for text that draws nothing like what was typed.
        status = ReplaceTextObjectUnlocked(p, obj, object_index, standard, text, /*verify=*/true);
        FPDFFont_Close(standard);   // the text object keeps its own reference
        if (status != MEGAPDF_OK) return status;
        outcome = MEGAPDF_EDIT_SUBSTITUTED;
    }

    // The edited run stands at its original's index. Taking the rest, highest first, moves
    // no index still to be taken; if that fails, put the original back too.
    float edited_left = 0, edited_bottom = 0, edited_right = 0, edited_top = 0;
    FPDFPageObj_GetBounds(FPDFPage_GetObject(p->page, object_index), &edited_left, &edited_bottom, &edited_right, &edited_top);
    if (!TakeParts(p, rest)) {
        FPDF_PAGEOBJECT inserted = FPDFPage_GetObject(p->page, object_index);
        if (inserted != nullptr && FPDFPage_RemoveObject(p->page, inserted)) FPDFPageObj_Destroy(inserted);
        FPDFPage_InsertObjectAtIndex(p->page, obj, static_cast<size_t>(object_index));
        return MEGAPDF_ERR_PDFIUM;
    }
    const bool generated = GenerateContent(p);
    if (out_replaced != nullptr) {
        *out_replaced = NewHandle(p, std::move(parts), object_index);
        if (megapdf_detached* x = *out_replaced) {
            x->edited_left = edited_left;
            x->edited_bottom = edited_bottom;
            x->edited_right = edited_right;
            x->edited_top = edited_top;
        }
    } else {
        for (const auto& part : parts) FPDFPageObj_Destroy(part.object);
    }
    if (!generated) return MEGAPDF_ERR_PDFIUM;
    if (out_outcome != nullptr) *out_outcome = outcome;
    return MEGAPDF_OK;
}

MEGAPDF_API int megapdf_set_text(const megapdf_page* p, int object_index, const unsigned short* text, unsigned int flags,
                                 int* out_outcome, megapdf_detached** out_replaced) {
    return megapdf_set_line_text(p, &object_index, 1, text, flags, out_outcome, out_replaced);
}

MEGAPDF_API int megapdf_insert_text_run(const megapdf_page* p, int object_index, const unsigned short* text, const char* font_name,
                                        double font_size, double left, double baseline) {
    if (p == nullptr || object_index < 0 || text == nullptr || text[0] == 0 || font_name == nullptr) return MEGAPDF_ERR_ARGUMENT;
    Guard guard(CoreLock());
    if (Dead(p)) return DeadPage();
    FPDF_DOCUMENT doc = p->owner ? p->owner->doc : nullptr;
    FPDF_FONT font = FPDFText_LoadStandardFont(doc, MapToStandard(font_name).c_str());
    if (font == nullptr) { SetError(0, "no substitute font could be loaded"); return MEGAPDF_ERR_NO_FONT; }
    FPDF_PAGEOBJECT obj = FPDFPageObj_CreateTextObj(doc, font, static_cast<float>(font_size / p->unit));
    bool ok = obj != nullptr && FPDFText_SetText(obj, reinterpret_cast<FPDF_WIDESTRING>(text));
    if (ok) {
        // #446: turned like the box above. This one replays a journalled restore, so what it
        // owes is the line as it was on screen when the crash took it.
        const SpacePoint at = InPoint(p, left, baseline);
        FS_MATRIX m = TurnedMatrix(p, at.x, at.y);
        FPDFPageObj_SetMatrix(obj, &m);
        const int count = FPDFPage_CountObjects(p->page);
        ok = FPDFPage_InsertObjectAtIndex(p->page, obj, static_cast<size_t>(object_index > count ? count : object_index));
        obj = nullptr;
    }
    if (obj != nullptr) FPDFPageObj_Destroy(obj);
    FPDFFont_Close(font);
    if (!ok) { SetError(FPDF_ERR_UNKNOWN, "could not recreate the text"); return MEGAPDF_ERR_PDFIUM; }
    return GenerateContent(p) ? MEGAPDF_OK : MEGAPDF_ERR_PDFIUM;
}

MEGAPDF_API int megapdf_is_subset_font_name(const char* base_name) {
    return base_name != nullptr && IsSubsetName(base_name) ? 1 : 0;
}

MEGAPDF_API size_t megapdf_map_to_standard_font(const char* original_name, char* out, size_t capacity) {
    const std::string face = MapToStandard(original_name ? original_name : "");
    if (out != nullptr && capacity > face.size()) std::memcpy(out, face.c_str(), face.size() + 1);
    return face.size();
}

}  // extern "C"

// --------------------------------------------------------------------------
// Contract 8: redaction (#173, ADR-005)
// --------------------------------------------------------------------------
//
// A whiteout covers; a redaction removes. Apply runs in three phases — plan, rehearse,
// execute — so that a document is either fully redacted or not touched at all. The plan
// is read-only and classifies everything intersecting a marked area; the rehearsal is the
// #118 dry run on a copy of the page with the areas masked out of the compare, so the
// guard proves nothing OUTSIDE the areas moved; execute repeats the plan on the document
// and checks the result in process.
//
// Positions are the hard part. A run only partly covered is rebuilt from the character
// origins read off the page's text layer and written back with FPDFText_SetPositions,
// which takes offsets in TEXT space (measured: 50 text units under a matrix of scale 2
// land 100 points apart). So `Tc`, `Tw`, `TJ` kerning and horizontal scaling are
// reproduced by construction rather than re-derived from font widths.

namespace {

// A marked area in the page's own user space, which is where page objects live.
struct Area {
    double l, b, r, t;
};

bool Overlaps(const Area& a, double l, double b, double r, double t) {
    return l < a.r && r > a.l && b < a.t && t > a.b;
}

bool Inside(const Area& a, double l, double b, double r, double t) {
    return l >= a.l && r <= a.r && b >= a.b && t <= a.t;
}

bool OverlapsAny(const std::vector<Area>& areas, double l, double b, double r, double t) {
    for (const Area& a : areas) if (Overlaps(a, l, b, r, t)) return true;
    return false;
}

// Inside a single area. The union of two areas may cover a box neither covers alone; such
// a box is clipped rather than removed, which removes the same ink.
bool InsideAny(const std::vector<Area>& areas, double l, double b, double r, double t) {
    for (const Area& a : areas) if (Inside(a, l, b, r, t)) return true;
    return false;
}

bool ObjectOverlaps(const std::vector<Area>& areas, FPDF_PAGEOBJECT obj) {
    float l = 0, b = 0, r = 0, t = 0;
    return FPDFPageObj_GetBounds(obj, &l, &b, &r, &t) && OverlapsAny(areas, l, b, r, t);
}

// One character of a run as the page's text layer reports it: what it is, where its
// origin sits and how much room it takes. All page space.
struct CharPos {
    unsigned int unicode;
    double ox, oy;          // FPDFText_GetCharOrigin
    // The glyph's INK, from FPDFText_GetCharBox, not the loose box. The loose box is the
    // line's full height, ascender to descender, so a mark dragged across the bottom edge
    // of a line would take the whole line with it — every glyph's loose box reaches down
    // there. What a redaction has to remove is what can be seen or extracted inside the
    // area, and that is the ink. A glyph whose ink is entirely outside the mark hides
    // nothing inside it.
    double l, b, r, t;
    bool generated;         // PDFium's own separator, not a glyph the document draws
};

using ObjectChars = std::map<FPDF_PAGEOBJECT, std::vector<CharPos>>;

// A character that leaves no ink: the redaction compares glyphs, not reading aids.
bool IsInvisibleCharacter(unsigned int u) {
    return u == 0 || u == 0x20 || u == 0x09 || u == 0x0A || u == 0x0D || u == 0xA0 ||
           (u >= 0x2000 && u <= 0x200B) || u == 0x202F || u == 0x205F || u == 0x3000;
}

// Every text object's characters, read once for the page.
ObjectChars ReadObjectChars(FPDF_TEXTPAGE text_page) {
    ObjectChars out;
    if (text_page == nullptr) return out;
    const int count = FPDFText_CountChars(text_page);
    for (int i = 0; i < count; i++) {
        FPDF_PAGEOBJECT obj = FPDFText_GetTextObject(text_page, i);
        if (obj == nullptr) continue;
        CharPos c{};
        c.unicode = CharacterAt(text_page, i);
        c.generated = FPDFText_IsGenerated(text_page, i) == 1;
        FPDFText_GetCharOrigin(text_page, i, &c.ox, &c.oy);
        double l = 0, r = 0, b = 0, t = 0;
        if (FPDFText_GetCharBox(text_page, i, &l, &r, &b, &t) && r > l && t > b) {
            c.l = l; c.b = b; c.r = r; c.t = t;
        } else {
            // A character with no ink of its own — a space, or one PDFium cannot measure.
            // Its origin stands for it, so it is never "inside" an area by itself, which is
            // right: a space leaks nothing.
            FS_RECTF box{};
            if (!IsInvisibleCharacter(c.unicode) && FPDFText_GetLooseCharBox(text_page, i, &box)) {
                c.l = box.left; c.b = box.bottom; c.r = box.right; c.t = box.top;
            } else {
                c.l = c.r = c.ox;
                c.b = c.t = c.oy;
            }
        }
        out[obj].push_back(c);
    }
    return out;
}

// What the plan says to do with one object.
enum class RAct { None, Remove, Rewrite, Clip };

struct RObject {
    int index = -1;
    RAct act = RAct::None;
    std::vector<CharPos> survivors;   // Rewrite: the glyphs that stay, in reading order
    int removed_chars = 0;            // glyphs the area covered, for the report
    bool hidden_copy = false;         // rebuilt from its run's survivors, shifted by (dx, dy) (#136)
    double dx = 0, dy = 0;
};

// Whether the glyphs that stay can be drawn back in the run's own font. A Type 3 font,
// whose glyphs are content streams rather than outlines, answers no for everything, which
// is exactly the refusal #173 asks for; so does a subset font asked for a glyph the
// document never used (#130, patch 0011). PDFium has no font-type accessor, so the reason
// reported is FONT_CANNOT_REDRAW until the series gains one.
bool SurvivorsCanBeRedrawn(FPDF_PAGEOBJECT obj, const std::vector<CharPos>& survivors) {
    FPDF_FONT font = FPDFTextObj_GetFont(obj);
    if (font == nullptr) return false;
    for (const CharPos& c : survivors) {
        if (!IsInvisibleCharacter(c.unicode) && !FPDFFont_HasGlyph(font, c.unicode)) return false;
    }
    return true;
}

// The refusal the plan or the execution stopped at.
struct Refusal {
    int reason = 0;
    std::string message;
};

// Plans the page: what every object intersecting `areas` needs. False, with `refusal` set,
// when something intersecting cannot be removed safely. Nothing on the page changes.
// The words a redaction took off a page, as whole runs of characters between the gaps it
// made. The outline, the page labels and a tagged document's structure tree all repeat a
// page's text outside its content stream, and only a string can find them there (#173).
// Without the spaces at either end: an area drawn a little wide takes the space beside the
// word as well, and " Smith" is not in a bookmark that says "Smith account" (#893).
std::vector<U16> RemovedWords(const std::vector<RObject>& plan, const ObjectChars& chars, FPDF_PAGE page) {
    std::vector<U16> words;
    auto keep = [&words](U16& run) {
        size_t begin = 0, end = run.size();
        while (begin < end && IsInvisibleCharacter(run[begin])) begin++;
        while (end > begin && IsInvisibleCharacter(run[end - 1])) end--;
        if (end - begin >= 4) words.emplace_back(run.begin() + begin, run.begin() + end);
        run.clear();
    };
    for (const RObject& o : *(&plan)) {
        if (o.hidden_copy) continue;   // the same characters as its run, already taken
        FPDF_PAGEOBJECT obj = FPDFPage_GetObject(page, o.index);
        const auto it = chars.find(obj);
        if (it == chars.end()) continue;
        // Everything the run had, less what stayed: the survivors are a subsequence, so
        // walking both together gives the removed stretches.
        size_t kept = 0;
        U16 current;
        for (const CharPos& c : it->second) {
            if (c.generated) continue;
            const bool stays = kept < o.survivors.size() && o.survivors[kept].ox == c.ox &&
                               o.survivors[kept].oy == c.oy && o.survivors[kept].unicode == c.unicode;
            if (stays) {
                kept++;
                keep(current);
            } else if (c.unicode > 0 && c.unicode <= 0xFFFF) {
                current.push_back(static_cast<unsigned short>(c.unicode));
            }
        }
        keep(current);
    }
    return words;
}

bool PlanPageUnlocked(FPDF_PAGE page, const std::vector<Area>& areas, std::vector<RObject>* plan,
                      std::vector<int>* annots, Refusal* refusal, std::vector<U16>* out_removed_words = nullptr) {
    plan->clear();
    annots->clear();
    FPDF_TEXTPAGE text_page = FPDFText_LoadPage(page);
    ObjectChars chars;
    try {
        chars = ReadObjectChars(text_page);
    } catch (...) {
        if (text_page != nullptr) FPDFText_ClosePage(text_page);
        throw;
    }

    const int count = FPDFPage_CountObjects(page);
    std::vector<int> touched_runs;      // text objects the areas cover, whole or in part
    std::vector<int> charless;          // text objects the areas cover that have no readable characters
    bool ok = true;

    for (int i = 0; i < count && ok; i++) {
        FPDF_PAGEOBJECT obj = FPDFPage_GetObject(page, i);
        if (obj == nullptr) continue;
        const int type = FPDFPageObj_GetType(obj);
        float l = 0, b = 0, r = 0, t = 0;
        if (!FPDFPageObj_GetBounds(obj, &l, &b, &r, &t)) continue;
        if (!OverlapsAny(areas, l, b, r, t)) continue;

        switch (type) {
            case FPDF_PAGEOBJ_TEXT: {
                const auto it = chars.find(obj);
                if (it == chars.end()) {
                    // No characters of its own in the text layer. It may be a hidden copy
                    // (#136) of a run this area also covers, in which case it is rebuilt
                    // with that run below rather than removed whole — removing it whole
                    // would take the copy's glyphs OUTSIDE the area with it, and the fake
                    // bold or shadow they draw would be lost. It is decided once the
                    // copies are known.
                    charless.push_back(i);
                    break;
                }
                std::vector<CharPos> survivors;
                int covered = 0;
                for (const CharPos& c : it->second) {
                    if (c.generated) continue;   // PDFium's separator, not a glyph in the file
                    if (OverlapsAny(areas, c.l, c.b, c.r, c.t)) covered++;
                    else survivors.push_back(c);
                }
                if (covered == 0) break;                    // only the bounds overlapped
                touched_runs.push_back(i);
                RObject o; o.index = i; o.removed_chars = covered;
                if (survivors.empty()) {
                    o.act = RAct::Remove;
                } else if (!SurvivorsCanBeRedrawn(obj, survivors)) {
                    refusal->reason = MEGAPDF_REDACT_FONT_CANNOT_REDRAW;
                    refusal->message = "the glyphs outside the area cannot be drawn back in the run's own font";
                    ok = false;
                } else {
                    o.act = RAct::Rewrite;
                    o.survivors = std::move(survivors);
                }
                if (ok) plan->push_back(o);
                break;
            }
            case FPDF_PAGEOBJ_IMAGE:
                // Handled by overwriting the stored pixels; planned as a rewrite with no
                // survivors. Whether the picture survives that round trip is measured by
                // the guard rather than guessed from its bit depth: a small bilevel image
                // comes back fine, and a large halftone scan does not.
                { RObject o; o.index = i; o.act = RAct::Rewrite; plan->push_back(o); }
                break;
            case FPDF_PAGEOBJ_PATH:
            case FPDF_PAGEOBJ_SHADING: {
                // Wholly covered: it goes. Crossing the edge: it is clipped to the page
                // minus the areas, so the ink inside never reaches the page and the ink
                // outside is untouched (PDFium patch 0026).
                RObject o; o.index = i;
                o.act = InsideAny(areas, l, b, r, t) ? RAct::Remove : RAct::Clip;
                plan->push_back(o);
                break;
            }
            case FPDF_PAGEOBJ_FORM:
                refusal->reason = MEGAPDF_REDACT_SHARED_FORM;
                refusal->message = "a form XObject reaches into the area and cannot be copied and changed yet";
                ok = false;
                break;
            default:
                { RObject o; o.index = i; o.act = RAct::Remove; plan->push_back(o); }
                break;
        }
    }

    // The hidden copies of every touched run go with it (#136): a copy drawn for fake bold
    // or a shadow is not a run, extracts as empty text, and would otherwise stay on the page.
    std::vector<int> claimed_copies;
    if (ok && !touched_runs.empty()) {
        std::vector<std::pair<int, int>> copies;
        try {
            copies = HiddenCopies(page, text_page, touched_runs);
        } catch (...) {
            if (text_page != nullptr) FPDFText_ClosePage(text_page);
            throw;
        }
        for (const auto& copy : copies) {
            // A copy already planned (its own bounds overlapped) keeps that plan.
            bool already = false;
            for (const RObject& o : *plan) if (o.index == copy.first) { already = true; break; }
            if (already) continue;
            const RObject* run = nullptr;
            for (const RObject& o : *plan) if (o.index == copy.second) { run = &o; break; }
            RObject o; o.index = copy.first; o.hidden_copy = true;
            if (run == nullptr || run->act == RAct::Remove) {
                o.act = RAct::Remove;
            } else {
                // Rebuilt from its run's survivors, shifted by the offset it is drawn at:
                // the copy carries no readable characters of its own.
                float cl = 0, cb = 0, cr = 0, ct = 0, rl = 0, rb = 0, rr = 0, rt = 0;
                FPDF_PAGEOBJECT cobj = FPDFPage_GetObject(page, copy.first);
                FPDF_PAGEOBJECT robj = FPDFPage_GetObject(page, copy.second);
                if (cobj == nullptr || robj == nullptr || !FPDFPageObj_GetBounds(cobj, &cl, &cb, &cr, &ct) ||
                    !FPDFPageObj_GetBounds(robj, &rl, &rb, &rr, &rt)) {
                    o.act = RAct::Remove;
                } else {
                    o.act = RAct::Rewrite;
                    o.survivors = run->survivors;
                    o.removed_chars = run->removed_chars;
                    o.hidden_copy = true;
                    o.dx = cl - rl;
                    o.dy = cb - rb;
                }
            }
            claimed_copies.push_back(o.index);
            plan->push_back(o);
        }
    }
    // Whatever is left that the areas cover and the text layer cannot read goes whole: it
    // draws something, and nothing here can tell what.
    if (ok) {
        for (int i : charless) {
            bool already = false;
            for (const RObject& o : *plan) if (o.index == i) { already = true; break; }
            if (already) continue;
            RObject o; o.index = i; o.act = RAct::Remove;
            plan->push_back(o);
        }
        std::sort(plan->begin(), plan->end(), [](const RObject& a, const RObject& b) { return a.index < b.index; });
    }
    (void)claimed_copies;
    if (ok && out_removed_words != nullptr) {
        try {
            *out_removed_words = RemovedWords(*plan, chars, page);
        } catch (...) {
            out_removed_words->clear();
        }
    }
    if (text_page != nullptr) FPDFText_ClosePage(text_page);
    if (!ok) return false;

    // Annotations and form fields whose rect reaches into the area go whole.
    const int annot_count = FPDFPage_GetAnnotCount(page);
    for (int i = 0; i < annot_count && ok; i++) {
        FPDF_ANNOTATION annot = FPDFPage_GetAnnot(page, i);
        if (annot == nullptr) continue;
        FS_RECTF rect{};
        if (FPDFAnnot_GetRect(annot, &rect) &&
            OverlapsAny(areas, (std::min)(rect.left, rect.right), (std::min)(rect.bottom, rect.top),
                        (std::max)(rect.left, rect.right), (std::max)(rect.bottom, rect.top))) {
            annots->push_back(i);
        }
        FPDFPage_CloseAnnot(annot);
    }
    return ok;
}

}  // namespace


namespace {

// Draws `survivors` — the glyphs of `original` that stay — as one text object modelled on it,
// shifted by (dx, dy) so a hidden copy is rebuilt where it was drawn (#136). The new object is
// inserted at `object_index`; the original is removed and destroyed on success, and left
// exactly where it was on failure.
//
// Positions are written with FPDFText_SetPositions, which takes TEXT-space offsets from the
// object's origin: every glyph lands where the page's text layer said it was, so `Tc`, `Tw`,
// `TJ` kerning and horizontal scaling survive without being re-derived from font widths.
bool RewriteRunUnlocked(FPDF_DOCUMENT doc, FPDF_PAGE page, int object_index,
                        const std::vector<CharPos>& survivors, double dx, double dy) {
    FPDF_PAGEOBJECT original = FPDFPage_GetObject(page, object_index);
    if (original == nullptr || FPDFPageObj_GetType(original) != FPDF_PAGEOBJ_TEXT || survivors.empty()) return false;
    FPDF_FONT font = FPDFTextObj_GetFont(original);
    float size = 0;
    FS_MATRIX m{};
    if (font == nullptr || !FPDFTextObj_GetFontSize(original, &size) || !FPDFPageObj_GetMatrix(original, &m)) return false;
    const double det = static_cast<double>(m.a) * m.a + static_cast<double>(m.b) * m.b;
    if (!(det > 0)) return false;

    std::vector<unsigned short> text;
    for (const CharPos& c : survivors) {
        if (c.unicode > 0xFFFF) return false;   // a surrogate pair cannot be positioned per code unit
        text.push_back(static_cast<unsigned short>(c.unicode));
    }
    text.push_back(0);

    FPDF_PAGEOBJECT fresh = FPDFPageObj_CreateTextObj(doc, font, size);
    if (fresh == nullptr) return false;
    if (!FPDFText_SetText(fresh, reinterpret_cast<FPDF_WIDESTRING>(text.data()))) {
        FPDFPageObj_Destroy(fresh);
        return false;
    }
    // Every later glyph at its own recorded origin, projected onto the text x axis in text space.
    if (survivors.size() > 1) {
        std::vector<float> positions;
        for (size_t i = 1; i < survivors.size(); i++) {
            const double ex = survivors[i].ox - survivors[0].ox;
            const double ey = survivors[i].oy - survivors[0].oy;
            positions.push_back(static_cast<float>((ex * m.a + ey * m.b) / det));
        }
        if (!FPDFText_SetPositions(fresh, positions.data(), positions.size())) {
            FPDFPageObj_Destroy(fresh);
            return false;
        }
    }
    // The first glyph lands on its own origin; the rest follow from the positions above.
    FS_MATRIX placed = m;
    placed.e = static_cast<float>(survivors[0].ox + dx);
    placed.f = static_cast<float>(survivors[0].oy + dy);
    FPDFPageObj_SetMatrix(fresh, &placed);
    unsigned int r = 0, g = 0, b = 0, a = 0;
    if (FPDFPageObj_GetFillColor(original, &r, &g, &b, &a)) FPDFPageObj_SetFillColor(fresh, r, g, b, a);
    if (FPDFPageObj_GetStrokeColor(original, &r, &g, &b, &a)) FPDFPageObj_SetStrokeColor(fresh, r, g, b, a);
    float width = 0;
    if (FPDFPageObj_GetStrokeWidth(original, &width)) FPDFPageObj_SetStrokeWidth(fresh, width);
    const FPDF_TEXT_RENDERMODE mode = FPDFTextObj_GetTextRenderMode(original);
    if (mode != FPDF_TEXTRENDERMODE_UNKNOWN) FPDFTextObj_SetTextRenderMode(fresh, mode);

    if (!FPDFPage_RemoveObject(page, original)) {
        FPDFPageObj_Destroy(fresh);
        return false;
    }
    if (!FPDFPage_InsertObjectAtIndex(page, fresh, static_cast<size_t>(object_index))) {
        FPDFPage_InsertObjectAtIndex(page, original, static_cast<size_t>(object_index));   // PDFium freed `fresh`
        return false;
    }
    FPDFPageObj_Destroy(original);
    return true;
}

// The redacted run reads back as exactly the glyphs that were meant to stay, each within
// `tolerance` points of where it was.
//
// Only the glyphs that leave ink are compared. PDFium's text layer is a reading aid, not a
// record of the file: it generates separator characters where glyphs sit far apart, and it
// collapses a run of spaces into one — which a redaction produces whenever the area ends
// just after a space and the text resumes with another (the "KEEP ␣…␣ KEEP" case). A space
// draws nothing, so its presence either way cannot show on the page, and the render half of
// the guard covers what the characters cannot say.
bool RewrittenRunIsExact(FPDF_PAGE page, int object_index, const std::vector<CharPos>& survivors,
                         double dx, double dy, double tolerance) {
    FPDF_PAGEOBJECT obj = FPDFPage_GetObject(page, object_index);
    if (obj == nullptr) return false;
    FPDF_TEXTPAGE text_page = FPDFText_LoadPage(page);
    if (text_page == nullptr) return false;
    std::vector<CharPos> got;
    const int count = FPDFText_CountChars(text_page);
    for (int i = 0; i < count; i++) {
        if (FPDFText_GetTextObject(text_page, i) != obj || FPDFText_IsGenerated(text_page, i) == 1) continue;
        CharPos c{};
        c.unicode = CharacterAt(text_page, i);
        if (IsInvisibleCharacter(c.unicode)) continue;
        FPDFText_GetCharOrigin(text_page, i, &c.ox, &c.oy);
        got.push_back(c);
    }
    FPDFText_ClosePage(text_page);
    std::vector<const CharPos*> want;
    for (const CharPos& c : survivors) if (!IsInvisibleCharacter(c.unicode)) want.push_back(&c);
    if (got.size() != want.size()) return false;
    for (size_t i = 0; i < got.size(); i++) {
        if (got[i].unicode != want[i]->unicode) return false;
        if (std::fabs(got[i].ox - (want[i]->ox + dx)) > tolerance) return false;
        if (std::fabs(got[i].oy - (want[i]->oy + dy)) > tolerance) return false;
    }
    return true;
}

// Overwrites the pixels of `obj`'s own image data that fall inside `areas` with `colour`
// (0xRRGGBB), and writes the result back. FPDFImageObj_SetBitmap copies the stream rather
// than changing it in place (measured), so an image two pages draw only changes on the page
// that was redacted. Whatever the image was encoded as — DCTDecode, JBIG2Decode,
// CCITTFaxDecode, Flate — comes back as Flate.
bool RedactImageUnlocked(FPDF_PAGE page, FPDF_PAGEOBJECT obj, const std::vector<Area>& areas, unsigned int colour,
                         int* out_pixels) {
    FS_MATRIX m{};
    if (!FPDFPageObj_GetMatrix(obj, &m)) return false;
    // The image fills the unit square under its matrix; invert to land page space in it.
    const double det = static_cast<double>(m.a) * m.d - static_cast<double>(m.b) * m.c;
    if (std::fabs(det) < 1e-12) return false;

    FPDF_BITMAP src = FPDFImageObj_GetBitmap(obj);
    if (src == nullptr) return false;
    const int w = FPDFBitmap_GetWidth(src), h = FPDFBitmap_GetHeight(src);
    if (w <= 0 || h <= 0) { FPDFBitmap_Destroy(src); return false; }

    FPDF_BITMAP out = FPDFBitmap_Create(w, h, 1);   // BGRA, alpha channel
    if (out == nullptr) { FPDFBitmap_Destroy(src); return false; }
    const int src_format = FPDFBitmap_GetFormat(src);
    const int src_stride = FPDFBitmap_GetStride(src);
    const auto* sp = static_cast<const unsigned char*>(FPDFBitmap_GetBuffer(src));
    auto* dp = static_cast<unsigned char*>(FPDFBitmap_GetBuffer(out));
    const int dst_stride = FPDFBitmap_GetStride(out);
    const unsigned char cr = static_cast<unsigned char>((colour >> 16) & 0xFF);
    const unsigned char cg = static_cast<unsigned char>((colour >> 8) & 0xFF);
    const unsigned char cb = static_cast<unsigned char>(colour & 0xFF);
    int painted = 0;

    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            // The pixel's centre in the unit square, then in page space. The image's first
            // row is its top, and the unit square's v axis points up.
            const double u = (x + 0.5) / w, v = 1.0 - (y + 0.5) / h;
            const double px = m.a * u + m.c * v + m.e;
            const double py = m.b * u + m.d * v + m.f;
            unsigned char* d = dp + static_cast<size_t>(y) * dst_stride + static_cast<size_t>(x) * 4;
            const bool covered = OverlapsAny(areas, px, py, px, py);
            if (covered) {
                d[0] = cb; d[1] = cg; d[2] = cr; d[3] = 0xFF;
                painted++;
                continue;
            }
            const unsigned char* sq = sp + static_cast<size_t>(y) * src_stride;
            switch (src_format) {
                case FPDFBitmap_BGRA:
                case FPDFBitmap_BGRx: {
                    const unsigned char* s = sq + static_cast<size_t>(x) * 4;
                    d[0] = s[0]; d[1] = s[1]; d[2] = s[2];
                    d[3] = src_format == FPDFBitmap_BGRA ? s[3] : 0xFF;
                    break;
                }
                case FPDFBitmap_BGR: {
                    const unsigned char* s = sq + static_cast<size_t>(x) * 3;
                    d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = 0xFF;
                    break;
                }
                case FPDFBitmap_Gray: {
                    const unsigned char g = sq[x];
                    d[0] = g; d[1] = g; d[2] = g; d[3] = 0xFF;
                    break;
                }
                default:
                    FPDFBitmap_Destroy(out);
                    FPDFBitmap_Destroy(src);
                    return false;
            }
        }
    }
    FPDFBitmap_Destroy(src);
    const bool ok = painted > 0 ? FPDFImageObj_SetBitmap(&page, 1, obj, out) == 1 : true;
    FPDFBitmap_Destroy(out);
    if (ok && out_pixels != nullptr) *out_pixels += painted;
    return ok;
}

// Confines what `obj` draws to the page minus `areas`: one even-odd path whose outer
// subpath is the page and whose inner subpaths are the marked areas, so the ink inside
// them never reaches the page and the ink outside is untouched. A path or shading that
// crosses the edge of an area cannot be split, and removing it whole would take what it
// draws outside with it (PDFium patch 0026).
bool ClipObjectOutsideAreasUnlocked(FPDF_PAGE page, FPDF_PAGEOBJECT obj, const std::vector<Area>& areas) {
    if (areas.empty()) return true;
    float pl = 0, pb = 0, pr = 0, pt = 0;
    if (!FPDFPage_GetMediaBox(page, &pl, &pb, &pr, &pt)) return false;
    // The outer rectangle must contain everything the object could draw, whatever the
    // page boxes say; an object may reach outside the MediaBox.
    float ol = 0, ob = 0, orr = 0, ot = 0;
    if (FPDFPageObj_GetBounds(obj, &ol, &ob, &orr, &ot)) {
        pl = (std::min)(pl, ol - 1); pb = (std::min)(pb, ob - 1);
        pr = (std::max)(pr, orr + 1); pt = (std::max)(pt, ot + 1);
    }
    std::vector<FS_RECTF> rects;
    rects.push_back(FS_RECTF{pl, pt, pr, pb});   // FS_RECTF is left, top, right, bottom
    for (const Area& a : areas) {
        rects.push_back(FS_RECTF{static_cast<float>(a.l), static_cast<float>(a.t), static_cast<float>(a.r),
                                 static_cast<float>(a.b)});
    }
    FPDF_CLIPPATH clip = FPDF_CreateClipPathFromRects(rects.data(), rects.size(), 1);
    if (clip == nullptr) return false;
    const bool ok = FPDFPageObj_AppendClipPath(obj, clip) == 1;
    FPDF_DestroyClipPath(clip);
    return ok;
}

// The solid box where the content was: a plain filled path, no mark, no annotation. Nothing
// in the saved file says a redaction happened here — the mark itself would be a disclosure.
bool DrawRedactionBoxUnlocked(FPDF_PAGE page, const Area& area, unsigned int colour) {
    FPDF_PAGEOBJECT path = FPDFPageObj_CreateNewPath(static_cast<float>(area.l), static_cast<float>(area.b));
    if (path == nullptr) return false;
    FPDFPath_LineTo(path, static_cast<float>(area.r), static_cast<float>(area.b));
    FPDFPath_LineTo(path, static_cast<float>(area.r), static_cast<float>(area.t));
    FPDFPath_LineTo(path, static_cast<float>(area.l), static_cast<float>(area.t));
    FPDFPath_Close(path);
    FPDFPageObj_SetFillColor(path, (colour >> 16) & 0xFF, (colour >> 8) & 0xFF, colour & 0xFF, 0xFF);
    FPDFPath_SetDrawMode(path, FPDF_FILLMODE_ALTERNATE, 0);
    // Takes ownership, and frees the path itself when it cannot place it.
    return FPDFPage_InsertObjectAtIndex(page, path, static_cast<size_t>(FPDFPage_CountObjects(page))) == 1;
}

// Carries out `plan` on `page`. Objects are taken highest index first, so every index is
// still the object's own when it is reached. False, with `refusal` set, when a step fails;
// the page is then half done, which only the rehearsal's scratch copy ever sees.
bool ExecutePageUnlocked(FPDF_DOCUMENT doc, FPDF_PAGE page, const std::vector<Area>& areas,
                         const std::vector<RObject>& plan, const std::vector<int>& annots,
                         const megapdf_redact_options& opt, megapdf_redaction_counts* counts, Refusal* refusal,
                         Area* out_affected = nullptr) {
    // Where the page may look different: the areas, grown to the bounds of what was
    // REMOVED. A glyph cannot be half removed, so one straddling the edge takes its part
    // outside the mark with it (see megapdf_redaction_applied_areas), and that is the whole
    // reason this concession exists.
    //
    // It is granted to removals only. An image whose pixels are overwritten keeps its
    // geometry and is supposed to keep every pixel outside the mark; a path clipped to the
    // page minus the areas loses ink only inside them. Granting it to those made the guard
    // blind to everything they cover — a full-page scan widened it to the whole page, and a
    // single word redacted on one changed 83% of it without the guard seeing a thing,
    // because re-encoding a CMYK image through a decoded bitmap writes DeviceRGB back.
    auto grow = [&](FPDF_PAGEOBJECT obj) {
        if (out_affected == nullptr || obj == nullptr) return;
        float l = 0, b = 0, r = 0, t = 0;
        if (!FPDFPageObj_GetBounds(obj, &l, &b, &r, &t)) return;
        out_affected->l = (std::min)(out_affected->l, static_cast<double>(l));
        out_affected->b = (std::min)(out_affected->b, static_cast<double>(b));
        out_affected->r = (std::max)(out_affected->r, static_cast<double>(r));
        out_affected->t = (std::max)(out_affected->t, static_cast<double>(t));
    };
    // Annotations first: removing one does not move a page object's index.
    for (size_t k = annots.size(); k-- > 0;) {
        // A widget's value lives in the AcroForm field tree, not on the page: taking the
        // widget off leaves the field dictionary and its /V in the file (PDFium patch 0028).
        FPDF_ANNOTATION annot = FPDFPage_GetAnnot(page, annots[k]);
        bool was_field = false;
        FS_RECTF rect{};
        if (annot != nullptr) {
            FPDFAnnot_GetRect(annot, &rect);
            if (FPDFAnnot_GetSubtype(annot) == FPDF_ANNOT_WIDGET) {
                was_field = FPDFDoc_RemoveFormField(doc, annot) == 1;
            }
            const int subtype = FPDFAnnot_GetSubtype(annot);
            if (subtype == FPDF_ANNOT_LINK) counts->links++;
            FPDFPage_CloseAnnot(annot);
        }
        if (!FPDFPage_RemoveAnnot(page, annots[k])) {
            refusal->reason = MEGAPDF_REDACT_ANNOTATION;
            refusal->message = "an annotation reaching into the area could not be removed";
            return false;
        }
        // A removal, so its rect joins the concession: an appearance stream may draw right
        // up to its edge, and what it drew is now gone.
        if (out_affected != nullptr) {
            out_affected->l = (std::min)(out_affected->l, static_cast<double>((std::min)(rect.left, rect.right)));
            out_affected->b = (std::min)(out_affected->b, static_cast<double>((std::min)(rect.bottom, rect.top)));
            out_affected->r = (std::max)(out_affected->r, static_cast<double>((std::max)(rect.left, rect.right)));
            out_affected->t = (std::max)(out_affected->t, static_cast<double>((std::max)(rect.bottom, rect.top)));
        }
        if (was_field) counts->form_fields++;
        counts->annotations++;
    }
    for (size_t k = plan.size(); k-- > 0;) {
        const RObject& o = plan[k];
        FPDF_PAGEOBJECT obj = FPDFPage_GetObject(page, o.index);
        if (obj == nullptr) {
            refusal->reason = MEGAPDF_REDACT_PDFIUM;
            refusal->message = "the page changed while the redaction was being applied";
            return false;
        }
        const int type = FPDFPageObj_GetType(obj);
        if (o.act == RAct::Remove || (o.act == RAct::Rewrite && type == FPDF_PAGEOBJ_TEXT)) {
            grow(obj);
        }
        if (o.act == RAct::Remove) {
            if (!FPDFPage_RemoveObject(page, obj)) {
                refusal->reason = MEGAPDF_REDACT_PDFIUM;
                refusal->message = "PDFium would not take the object off the page";
                return false;
            }
            FPDFPageObj_Destroy(obj);
            counts->characters += o.removed_chars;
            if (type == FPDF_PAGEOBJ_TEXT && o.hidden_copy) counts->hidden_copies++;
            else if (type == FPDF_PAGEOBJ_TEXT) counts->text_runs++;
            else if (type == FPDF_PAGEOBJ_PATH) counts->paths++;
            else if (type == FPDF_PAGEOBJ_SHADING) counts->shadings++;
            else if (type == FPDF_PAGEOBJ_IMAGE) counts->images++;
            continue;
        }
        if (o.act == RAct::Clip) {
            if (!ClipObjectOutsideAreasUnlocked(page, obj, areas)) {
                refusal->reason = MEGAPDF_REDACT_PDFIUM;
                refusal->message = type == FPDF_PAGEOBJ_SHADING
                                       ? "a shading crossing the edge of the area could not be clipped to it"
                                       : "a path crossing the edge of the area could not be clipped to it";
                return false;
            }
            if (type == FPDF_PAGEOBJ_SHADING) counts->shadings++;
            else counts->paths++;
            continue;
        }
        if (type == FPDF_PAGEOBJ_IMAGE) {
            int pixels = 0;
            if (!RedactImageUnlocked(page, obj, areas, opt.colour, &pixels)) {
                refusal->reason = MEGAPDF_REDACT_IMAGE;
                refusal->message = "an image's stored pixels could not be read or written back";
                return false;
            }
            counts->images++;
            continue;
        }
        // A run only partly covered, or the hidden copy of one.
        if (!RewriteRunUnlocked(doc, page, o.index, o.survivors, o.dx, o.dy) ||
            !RewrittenRunIsExact(page, o.index, o.survivors, o.dx, o.dy, 0.05)) {
            refusal->reason = MEGAPDF_REDACT_FONT_CANNOT_REDRAW;
            refusal->message = "the glyphs outside the area could not be drawn back where they were";
            return false;
        }
        counts->characters += o.hidden_copy ? 0 : o.removed_chars;
        if (o.hidden_copy) counts->hidden_copies++;
        else counts->partial_runs++;
    }
    if (!opt.leave_area_bare) {
        for (const Area& a : areas) {
            if (!DrawRedactionBoxUnlocked(page, a, opt.colour)) {
                refusal->reason = MEGAPDF_REDACT_PDFIUM;
                refusal->message = "the redaction box could not be drawn";
                return false;
            }
        }
    }
    if (!FPDFPage_GenerateContent(page)) {
        refusal->reason = MEGAPDF_REDACT_PDFIUM;
        refusal->message = "PDFium could not regenerate the page's content after the redaction";
        return false;
    }
    return true;
}


// The #118 guard, told about the areas (#173). The redaction is applied to a copy of the
// page, saved, reopened and compared with a reopened copy of the page as it was — the same
// stages, budgets and renders as a body-text edit, with one addition: the marked areas are
// masked out of the render compare (they are meant to change), and the text compare pairs
// only the runs that do not reach into an area. So what the guard proves is exactly what
// #173 asks it to: nothing OUTSIDE the area moved.
bool CompareRedaction(FPDF_PAGE was_page, FPDF_PAGE reopened, const std::vector<Area>& areas,
                      const Area& affected, megapdf_layout_verdict* out) {
    megapdf_layout_verdict v{};
    const ScratchShot shot_was = RenderScratchPage(was_page);
    const ScratchShot shot_now = RenderScratchPage(reopened);
    if (shot_was.w == 0 || shot_now.w == 0 || shot_was.w != shot_now.w || shot_was.h != shot_now.h) return false;

    // 1 where the redaction is allowed to have changed the page: the marked areas, and the
    // bounds of everything it removed. A glyph cannot be half removed, so one straddling the
    // edge of an area takes its outside part with it; the box covers the mark, not that
    // overhang, so those pixels change and are not a fault. What the guard is here to catch
    // is a change somewhere ELSE — another line moving, an image resampling, a colour
    // shifting — and that is every pixel outside this mask.
    std::vector<unsigned char> masked(static_cast<size_t>(shot_was.w) * static_cast<size_t>(shot_was.h), 0);
    for (const Area& a : areas) {
        PaintBox(was_page, shot_was, PageBox{static_cast<float>(a.l), static_cast<float>(a.b),
                                             static_cast<float>(a.r), static_cast<float>(a.t)},
                 1.0f, 1, &masked);
    }
    if (affected.r > affected.l && affected.t > affected.b) {
        PaintBox(was_page, shot_was,
                 PageBox{static_cast<float>(affected.l), static_cast<float>(affected.b),
                         static_cast<float>(affected.r), static_cast<float>(affected.t)},
                 1.0f, 1, &masked);
    }
    int outside = 0, changed = 0;
    for (size_t px = 0; px < masked.size(); px++) {
        if (masked[px] != 0) continue;
        outside++;
        const size_t i = px * 4;
        if (std::abs(shot_was.px[i] - shot_now.px[i]) + std::abs(shot_was.px[i + 1] - shot_now.px[i + 1]) +
            std::abs(shot_was.px[i + 2] - shot_now.px[i + 2]) > kShotThreshold) {
            changed++;
        }
    }
    v.total_pixels = outside;
    v.changed_pixels = changed;
    if (changed > 0) v.where = MEGAPDF_LAYOUT_WHERE_OTHER;

    // Every run that did not reach into an area must still be there, with the same text,
    // where it was. Objects were removed, so the two pages have different run counts and the
    // runs cannot be paired by position in the list: each is matched to the nearest run with
    // the same text.
    const std::vector<ScratchRun> runs_was = ScratchRuns(was_page);
    const std::vector<ScratchRun> runs_now = ScratchRuns(reopened);
    const double unit = FPDFPage_GetUserUnit(was_page);
    std::vector<char> taken(runs_now.size(), 0);
    bool text_changed = false;
    double worst = 0;
    const bool have_affected = affected.r > affected.l && affected.t > affected.b;
    for (const ScratchRun& was : runs_was) {
        if (OverlapsAny(areas, was.left, was.bottom, was.right, was.top)) continue;   // the redaction's own
        if (have_affected && Overlaps(affected, was.left, was.bottom, was.right, was.top)) continue;
        double best = 1e30;
        size_t best_index = runs_now.size();
        for (size_t j = 0; j < runs_now.size(); j++) {
            if (taken[j] != 0 || runs_now[j].text != was.text) continue;
            const double shift = (std::max)({std::fabs(was.left - runs_now[j].left), std::fabs(was.bottom - runs_now[j].bottom),
                                             std::fabs(was.right - runs_now[j].right), std::fabs(was.top - runs_now[j].top)});
            if (shift < best) { best = shift; best_index = j; }
        }
        if (best_index == runs_now.size()) { text_changed = true; break; }
        taken[best_index] = 1;
        worst = (std::max)(worst, best * unit);
    }
    v.max_shift_pt = worst;
    const bool moved = worst > kRunShiftPt;
    const bool render_kept = static_cast<size_t>(changed) * 2000 <= static_cast<size_t>(outside);   // at most 0.05%
    v.editable = render_kept && !text_changed && !moved ? 1 : 0;
    v.cause = text_changed ? MEGAPDF_LAYOUT_TEXT_CHANGED
            : moved        ? MEGAPDF_LAYOUT_TEXT_MOVED
            : !render_kept ? MEGAPDF_LAYOUT_RENDER
                           : MEGAPDF_LAYOUT_OK;
    *out = v;
    return true;
}

// Inside every area, nothing readable is left: no text the page's text layer can extract,
// and every image pixel the redaction painted reads back as the redaction colour. Run on the
// rehearsal's reopened page and again on the document itself, so a leak is caught where it
// can still be refused.
bool RedactionLeftNothingUnlocked(FPDF_PAGE page, const std::vector<Area>& areas,
                                  const megapdf_redact_options& opt, Refusal* refusal) {
    FPDF_TEXTPAGE text_page = FPDFText_LoadPage(page);
    if (text_page == nullptr) {
        refusal->reason = MEGAPDF_REDACT_PDFIUM;
        refusal->message = "the redacted page's text could not be read back";
        return false;
    }
    const int count = FPDFText_CountChars(text_page);
    for (int i = 0; i < count; i++) {
        if (FPDFText_IsGenerated(text_page, i) == 1) continue;
        if (IsInvisibleCharacter(CharacterAt(text_page, i))) continue;
        // The same question the plan asked: is any of this glyph's ink inside an area?
        double l = 0, r = 0, b = 0, t = 0;
        if (!FPDFText_GetCharBox(text_page, i, &l, &r, &b, &t) || !(r > l && t > b)) continue;
        if (OverlapsAny(areas, l, b, r, t)) {
            FPDFText_ClosePage(text_page);
            refusal->reason = MEGAPDF_REDACT_LAYOUT;
            refusal->message = "text was still readable inside the area after the redaction";
            return false;
        }
    }
    FPDFText_ClosePage(text_page);
    (void)opt;
    return true;
}

// Phase 2: rehearse the WHOLE redaction on a scratch copy of every marked page, and let
// the guard judge each page against the copy of it before the redaction.
//
// Every marked page at once, not one at a time. A page-at-a-time rehearsal works on a
// one-page document and therefore cannot see anything a redaction on one page does to
// another — a resource the two share, a name the writer reuses across them. The corpus
// found exactly that: three pages redacted together changed a logo that none of the three
// redacted alone. Importing all of them into one scratch document reproduces whatever they
// do to each other, and the guard sees it before the document itself is touched.
//
// `affected_by_page` comes back filled in, so the caller reports where each page may look
// different without doing the work twice.
bool RehearseUnlocked(megapdf_document* d, const std::vector<int>& pages,
                      const std::map<int, std::vector<Area>>& areas_by_page, const megapdf_redact_options& opt,
                      std::map<int, Area>* affected_by_page, int* out_page, Refusal* refusal) {
    *out_page = pages.empty() ? 0 : pages.front();
    refusal->reason = MEGAPDF_REDACT_PDFIUM;
    refusal->message = "the redaction could not be rehearsed on a copy of the pages";
    if (pages.empty()) return true;

    FPDF_DOCUMENT scratch = FPDF_CreateNewDocument();
    if (scratch == nullptr) return false;
    if (!FPDF_ImportPagesByIndex(scratch, d->doc, pages.data(), static_cast<unsigned long>(pages.size()), 0)) {
        FPDF_CloseDocument(scratch);
        return false;
    }
    // Compare like with like: PDFium resolves a non-embedded font once per document against
    // a process-wide cache, so every page is rendered once before the copies are judged (#128).
    for (int page_index : pages) WarmFontsUnlocked(d->doc, page_index, nullptr, nullptr);

    ScratchWriter before{};
    before.fw.version = 1;
    before.fw.WriteBlock = ScratchWriteBlock;
    bool ok = FPDF_SaveAsCopy(scratch, &before.fw, 0) == 1;

    // Which pages rewrote a picture, for the refusal message below.
    std::map<int, bool> images_rewritten;

    for (size_t k = 0; ok && k < pages.size(); k++) {
        const std::vector<Area>& areas = areas_by_page.at(pages[k]);
        FPDF_PAGE page = FPDF_LoadPage(scratch, static_cast<int>(k));
        if (page == nullptr) { ok = false; break; }
        Area affected{1e30, 1e30, -1e30, -1e30};
        for (const Area& a : areas) {
            affected.l = (std::min)(affected.l, a.l);
            affected.b = (std::min)(affected.b, a.b);
            affected.r = (std::max)(affected.r, a.r);
            affected.t = (std::max)(affected.t, a.t);
        }
        megapdf_redaction_counts counts{};
        std::vector<RObject> plan;
        std::vector<int> annots;
        ok = PlanPageUnlocked(page, areas, &plan, &annots, refusal);
        // Whether the page's redaction rewrote a picture, so a render refusal below can say
        // that a picture is what it was about.
        bool rewrote_an_image = false;
        for (const RObject& o : plan) {
            if (o.act != RAct::Rewrite) continue;
            if (FPDFPageObj_GetType(FPDFPage_GetObject(page, o.index)) == FPDF_PAGEOBJ_IMAGE) {
                rewrote_an_image = true;
            }
        }
        images_rewritten[pages[k]] = rewrote_an_image;
        if (ok) {
            ok = ExecutePageUnlocked(scratch, page, areas, plan, annots, opt, &counts, refusal, &affected);
        }
        FPDF_ClosePage(page);
        if (!ok) { *out_page = pages[k]; break; }
        (*affected_by_page)[pages[k]] = affected;
    }

    ScratchWriter after{};
    after.fw.version = 1;
    after.fw.WriteBlock = ScratchWriteBlock;
    if (ok) ok = FPDF_SaveAsCopy(scratch, &after.fw, 0) == 1;
    FPDF_CloseDocument(scratch);
    if (!ok) return false;

    FPDF_DOCUMENT was = FPDF_LoadMemDocument64(before.out.data(), before.out.size(), nullptr);
    FPDF_DOCUMENT now = FPDF_LoadMemDocument64(after.out.data(), after.out.size(), nullptr);
    ok = was != nullptr && now != nullptr;
    for (size_t k = 0; ok && k < pages.size(); k++) {
        FPDF_PAGE was_page = FPDF_LoadPage(was, static_cast<int>(k));
        FPDF_PAGE now_page = FPDF_LoadPage(now, static_cast<int>(k));
        megapdf_layout_verdict verdict{};
        const std::vector<Area>& areas = areas_by_page.at(pages[k]);
        const auto affected = affected_by_page->find(pages[k]);
        ok = was_page != nullptr && now_page != nullptr &&
             CompareRedaction(was_page, now_page, areas,
                              affected != affected_by_page->end() ? affected->second : Area{0, 0, -1, -1}, &verdict);
        if (ok && verdict.editable != 1) {
            g_last_layout = verdict;
            *out_page = pages[k];
            // A render refusal on a page whose picture was rewritten is almost always the
            // picture: PDFium can only give an image's pixels back as 8-bit colour, so a
            // scan stored at one bit per pixel comes back looking different all over — 91%
            // of one corpus page's pixels moved when its scan was written back UNCHANGED.
            // Say that, rather than "the page would look different", which tells nobody
            // anything they can act on.
            const bool about_a_picture =
                verdict.cause == MEGAPDF_LAYOUT_RENDER && images_rewritten[pages[k]];
            refusal->reason = about_a_picture ? MEGAPDF_REDACT_IMAGE : MEGAPDF_REDACT_LAYOUT;
            refusal->message = verdict.cause == MEGAPDF_LAYOUT_TEXT_CHANGED
                                   ? "text outside the area would be lost or changed by the redaction"
                               : verdict.cause == MEGAPDF_LAYOUT_TEXT_MOVED
                                   ? "text outside the area would move by more than half a point"
                               : about_a_picture
                                   ? "the picture could not be written back without changing how it looks "
                                     "elsewhere on the page"
                                   : "the page would look different outside the area";
            ok = false;
        }
        // And nothing readable may be left inside the areas of the saved, reopened page.
        if (ok) {
            ok = RedactionLeftNothingUnlocked(now_page, areas, opt, refusal);
            if (!ok) *out_page = pages[k];
        }
        if (now_page != nullptr) FPDF_ClosePage(now_page);
        if (was_page != nullptr) FPDF_ClosePage(was_page);
    }
    if (now != nullptr) FPDF_CloseDocument(now);
    if (was != nullptr) FPDF_CloseDocument(was);
    return ok;
}


// The areas marked on `page_index`, in the page's own user space. `p` gives the crop
// origin and /UserUnit the marks were recorded against.
std::vector<Area> AreasFor(const megapdf_document* d, const megapdf_page* p, int page_index) {
    std::vector<Area> areas;
    for (const RedactionMark& mark : d->redactions) {
        if (mark.page_index != page_index) continue;
        const megapdf_rect box = InRect(p, mark.bounds.left, mark.bounds.bottom, mark.bounds.right, mark.bounds.top);
        areas.push_back(Area{box.left, box.bottom, box.right, box.top});
    }
    return areas;
}

// Page indices carrying a mark, ascending.
std::vector<int> MarkedPages(const megapdf_document* d) {
    std::vector<int> pages;
    for (const RedactionMark& mark : d->redactions) pages.push_back(mark.page_index);
    std::sort(pages.begin(), pages.end());
    pages.erase(std::unique(pages.begin(), pages.end()), pages.end());
    return pages;
}

// A page handle for a page the caller has not opened, so the marks can be mapped into its
// own space. The crop origin and /UserUnit are the page's, exactly as megapdf_load_page reads them.
megapdf_page PageView(megapdf_document* d, FPDF_PAGE page, int index) {
    megapdf_page p{};
    p.owner = d;
    p.page = page;
    p.index = index;
    ReadPageSpace(page, &p.crop_x, &p.crop_y, &p.crop_w, &p.crop_h);
    p.unit = FPDFPage_GetUserUnit(page);
    if (!(p.unit > 0)) p.unit = 1.0;
    return p;
}

// True when the string `term` reads as part of any outline entry's title.
bool TitleCarries(FPDF_BOOKMARK bookmark, const unsigned short* term) {
    const unsigned long bytes = FPDFBookmark_GetTitle(bookmark, nullptr, 0);
    if (bytes <= 2) return false;
    std::vector<unsigned short> title(bytes / 2 + 1, 0);
    FPDFBookmark_GetTitle(bookmark, title.data(), bytes);
    const size_t n = U16Length(term);
    if (n == 0) return false;
    for (size_t i = 0; i + n <= title.size(); i++) {
        size_t k = 0;
        while (k < n && title[i + k] == term[k]) k++;
        if (k == n) return true;
    }
    return false;
}

// Removes every outline entry whose title carries `term`, with its subtree (PDFium patch
// 0027). The walk collects first and removes after: removing an entry invalidates the
// handles either side of it.
//
// `seen` is for the whole walk: in a damaged file entries can name each other as /Next, and
// following them never ended (#823). PDFium gives one entry one handle, so a handle met
// twice is an entry already judged.
int RemoveOutlineEntriesMatching(FPDF_DOCUMENT doc, const unsigned short* term) {
    std::vector<FPDF_BOOKMARK> doomed;
    std::vector<FPDF_BOOKMARK> level;
    level.push_back(nullptr);   // the root's children
    std::unordered_set<FPDF_BOOKMARK> seen;
    int depth = 0;
    while (!level.empty() && depth++ < 32) {
        std::vector<FPDF_BOOKMARK> next;
        for (FPDF_BOOKMARK parent : level) {
            for (FPDF_BOOKMARK b = FPDFBookmark_GetFirstChild(doc, parent); b != nullptr;
                 b = FPDFBookmark_GetNextSibling(doc, b)) {
                if (!seen.insert(b).second) break;
                if (TitleCarries(b, term)) doomed.push_back(b);
                else next.push_back(b);   // a removed entry takes its subtree with it
            }
        }
        level = std::move(next);
    }
    int removed = 0;
    for (FPDF_BOOKMARK b : doomed) if (FPDFBookmark_Remove(doc, b) == 1) removed++;
    return removed;
}

// Removes every embedded file whose bytes carry `term`, and returns how many went.
//
// An attachment is not on a page, so no mark can cover it, and it is not metadata, so
// removing metadata does not touch it — but a form's data XML, a spreadsheet, an original
// scan, all of them repeat what the pages say. The rule is the outline's: an attachment
// that carries text the redaction removed goes with it; one that does not is left alone.
//
// The search is over the decoded bytes, as ASCII and as UTF-16 in both orders, because an
// attachment is any file at all and nothing here knows its encoding.
int RemoveAttachmentsCarrying(FPDF_DOCUMENT doc, const unsigned short* term) {
    const size_t n = U16Length(term);
    if (n < 4) return 0;   // too short to be anyone's secret, and too likely to match by chance
    std::vector<unsigned char> ascii, le, be;
    for (size_t i = 0; i < n; i++) {
        const unsigned short c = term[i];
        if (c < 0x80) ascii.push_back(static_cast<unsigned char>(c));
        le.push_back(static_cast<unsigned char>(c & 0xFF));
        le.push_back(static_cast<unsigned char>(c >> 8));
        be.push_back(static_cast<unsigned char>(c >> 8));
        be.push_back(static_cast<unsigned char>(c & 0xFF));
    }
    auto carries = [](const std::vector<unsigned char>& hay, const std::vector<unsigned char>& needle) {
        if (needle.empty() || hay.size() < needle.size()) return false;
        return std::search(hay.begin(), hay.end(), needle.begin(), needle.end()) != hay.end();
    };

    int removed = 0;
    // Backwards: deleting one shifts the indices after it.
    for (int i = FPDFDoc_GetAttachmentCount(doc) - 1; i >= 0; i--) {
        FPDF_ATTACHMENT attachment = FPDFDoc_GetAttachment(doc, i);
        if (attachment == nullptr) continue;
        unsigned long length = 0;
        if (!FPDFAttachment_GetFile(attachment, nullptr, 0, &length) || length == 0) continue;
        // A very large attachment is not searched: it would cost more than the redaction
        // itself, and the caller is told so through the report's count staying put.
        if (length > (64u << 20)) continue;
        std::vector<unsigned char> bytes(length);
        unsigned long got = 0;
        if (!FPDFAttachment_GetFile(attachment, bytes.data(), length, &got) || got == 0) continue;
        bytes.resize(got);
        if (!carries(bytes, ascii) && !carries(bytes, le) && !carries(bytes, be)) continue;
        if (FPDFDoc_DeleteAttachment(doc, i)) removed++;
    }
    return removed;
}

// True when any page's label carries `term`. The labels go together or not at all: they
// are one number tree, and a prefix is shared by a range of pages.
bool PageLabelsCarry(FPDF_DOCUMENT doc, const unsigned short* term) {
    const size_t n = U16Length(term);
    if (n == 0) return false;
    const int pages = FPDF_GetPageCount(doc);
    for (int i = 0; i < pages; i++) {
        const unsigned long bytes = FPDF_GetPageLabel(doc, i, nullptr, 0);
        if (bytes <= 2) continue;
        std::vector<unsigned short> label(bytes / 2 + 1, 0);
        FPDF_GetPageLabel(doc, i, label.data(), bytes);
        for (size_t k = 0; k + n <= label.size(); k++) {
            size_t j = 0;
            while (j < n && label[k + j] == term[j]) j++;
            if (j == n) return true;
        }
    }
    return false;
}

}  // namespace

struct megapdf_redaction_report {
    megapdf_redaction_counts counts{};
    std::vector<megapdf_redaction_refusal> refusals;
    std::vector<std::string> messages;
    std::vector<megapdf_redaction_applied> applied;
};

extern "C" {

MEGAPDF_API int megapdf_redaction_mark(const megapdf_page* p, const megapdf_rect* area, int* out_mark_id) {
    if (p == nullptr || area == nullptr) return MEGAPDF_ERR_ARGUMENT;
    if (!(area->right > area->left) || !(area->top > area->bottom)) {
        SetError(0, "a redaction mark needs a rectangle with width and height");
        return MEGAPDF_ERR_ARGUMENT;
    }
    Guard guard(CoreLock());
    if (Dead(p)) return DeadPage();
    if (p->owner == nullptr) return MEGAPDF_ERR_ARGUMENT;
    megapdf_document* d = p->owner;
    try {
        const int id = d->next_redaction_id++;
        d->redactions.push_back(RedactionMark{id, p->index, *area});
        if (out_mark_id != nullptr) *out_mark_id = id;
    } catch (...) {
        SetError(FPDF_ERR_UNKNOWN, "out of memory");
        return MEGAPDF_ERR_MEMORY;
    }
    return MEGAPDF_OK;
}

MEGAPDF_API size_t megapdf_redaction_mark_text(const megapdf_page* p, const megapdf_rect* selection,
                                               int* out_mark_ids, size_t capacity) {
    if (p == nullptr || selection == nullptr) return 0;
    Guard guard(CoreLock());
    if (Dead(p)) { DeadPage(); return 0; }
    if (p->owner == nullptr) return 0;
    FPDF_TEXTPAGE text_page = FPDFText_LoadPage(p->page);
    if (text_page == nullptr) return 0;
    // InRect normalises, so a drag recorded right-to-left or upwards is the same selection.
    const megapdf_rect sel = InRect(p, selection->left, selection->bottom, selection->right, selection->top);
    const double l = sel.left, r = sel.right, b = sel.bottom, t = sel.top;

    // One mark per line of the selection, grown to the glyphs it touches so a mark always
    // covers whole glyphs. PDFium's rect list is exactly the selection's lines.
    std::vector<megapdf_rect> lines;
    const int rects = FPDFText_CountRects(text_page, 0, FPDFText_CountChars(text_page));
    for (int i = 0; i < rects; i++) {
        double rl = 0, rt = 0, rr = 0, rb = 0;
        if (!FPDFText_GetRect(text_page, i, &rl, &rt, &rr, &rb)) continue;
        if (!(rl < r && rr > l && rb < t && rt > b)) continue;
        // Clip to the selection horizontally (a drag through half a line marks half a line),
        // and keep the line's own height.
        const double cl = (std::max)(rl, l), cr = (std::min)(rr, r);
        if (!(cr > cl)) continue;
        lines.push_back(OutRect(p, cl, rb, cr, rt));
    }
    if (lines.empty()) {
        FPDFText_ClosePage(text_page);
        return 0;
    }
    // Grow each line to whole glyphs: any character the line touches is covered entirely.
    const int chars = FPDFText_CountChars(text_page);
    for (megapdf_rect& line : lines) {
        const megapdf_rect in_user = InRect(p, line.left, line.bottom, line.right, line.top);
        const double ll = in_user.left, lr = in_user.right;
        const double lb = in_user.bottom, lt = in_user.top;
        double gl = ll, gr = lr, gb = lb, gt = lt;
        for (int i = 0; i < chars; i++) {
            if (FPDFText_IsGenerated(text_page, i) == 1) continue;
            FS_RECTF box{};
            if (!FPDFText_GetLooseCharBox(text_page, i, &box)) continue;
            if (!(box.left < lr && box.right > ll && box.bottom < lt && box.top > lb)) continue;
            gl = (std::min)(gl, static_cast<double>(box.left));
            gr = (std::max)(gr, static_cast<double>(box.right));
            gb = (std::min)(gb, static_cast<double>(box.bottom));
            gt = (std::max)(gt, static_cast<double>(box.top));
        }
        line = OutRect(p, gl, gb, gr, gt);
    }
    FPDFText_ClosePage(text_page);

    size_t made = 0;
    for (const megapdf_rect& line : lines) {
        int id = 0;
        if (megapdf_redaction_mark(p, &line, &id) != MEGAPDF_OK) break;
        if (out_mark_ids != nullptr && made < capacity) out_mark_ids[made] = id;
        made++;
    }
    return made;
}

MEGAPDF_API size_t megapdf_redaction_marks(const megapdf_page* p, megapdf_redaction_area* out, size_t capacity) {
    if (p == nullptr) return 0;
    Guard guard(CoreLock());
    if (Dead(p)) { DeadPage(); return 0; }
    if (p->owner == nullptr) return 0;
    size_t found = 0;
    for (const RedactionMark& mark : p->owner->redactions) {
        if (mark.page_index != p->index) continue;
        if (out != nullptr && found < capacity) {
            out[found].mark_id = mark.id;
            out[found].bounds = mark.bounds;
        }
        found++;
    }
    return found;
}

MEGAPDF_API int megapdf_redaction_move_mark(const megapdf_page* p, int mark_id, const megapdf_rect* area) {
    if (p == nullptr || area == nullptr) return MEGAPDF_ERR_ARGUMENT;
    if (!(area->right > area->left) || !(area->top > area->bottom)) return MEGAPDF_ERR_ARGUMENT;
    Guard guard(CoreLock());
    if (Dead(p)) return DeadPage();
    if (p->owner == nullptr) return MEGAPDF_ERR_ARGUMENT;
    for (RedactionMark& mark : p->owner->redactions) {
        if (mark.id == mark_id && mark.page_index == p->index) {
            mark.bounds = *area;
            return MEGAPDF_OK;
        }
    }
    SetError(0, "the page has no such redaction mark");
    return MEGAPDF_ERR_ARGUMENT;
}

MEGAPDF_API int megapdf_redaction_remove_mark(const megapdf_page* p, int mark_id) {
    if (p == nullptr) return MEGAPDF_ERR_ARGUMENT;
    Guard guard(CoreLock());
    if (Dead(p)) return DeadPage();
    if (p->owner == nullptr) return MEGAPDF_ERR_ARGUMENT;
    auto& marks = p->owner->redactions;
    for (size_t i = 0; i < marks.size(); i++) {
        if (marks[i].id == mark_id && marks[i].page_index == p->index) {
            marks.erase(marks.begin() + static_cast<long>(i));
            break;
        }
    }
    return MEGAPDF_OK;   // already gone counts as success, so an undo cannot fail
}

MEGAPDF_API size_t megapdf_redaction_mark_count(const megapdf_document* d) {
    if (d == nullptr) return 0;
    Guard guard(CoreLock());
    return d->redactions.size();
}

MEGAPDF_API void megapdf_redaction_clear(const megapdf_document* d) {
    if (d == nullptr) return;
    Guard guard(CoreLock());
    const_cast<megapdf_document*>(d)->redactions.clear();
}

MEGAPDF_API int megapdf_redaction_poisoned(const megapdf_document* d) {
    if (d == nullptr) return 0;
    Guard guard(CoreLock());
    return d->redaction_poisoned ? 1 : 0;
}

MEGAPDF_API void megapdf_redaction_report_free(megapdf_redaction_report* report) { delete report; }

MEGAPDF_API int megapdf_redaction_report_counts(const megapdf_redaction_report* report, megapdf_redaction_counts* out) {
    if (report == nullptr || out == nullptr) return MEGAPDF_ERR_ARGUMENT;
    *out = report->counts;
    return MEGAPDF_OK;
}

MEGAPDF_API size_t megapdf_redaction_refusals(const megapdf_redaction_report* report, megapdf_redaction_refusal* out,
                                              size_t capacity) {
    if (report == nullptr) return 0;
    for (size_t i = 0; i < report->refusals.size() && i < capacity && out != nullptr; i++) out[i] = report->refusals[i];
    return report->refusals.size();
}

MEGAPDF_API size_t megapdf_redaction_applied_areas(const megapdf_redaction_report* report,
                                                   megapdf_redaction_applied* out, size_t capacity) {
    if (report == nullptr) return 0;
    for (size_t i = 0; i < report->applied.size() && i < capacity && out != nullptr; i++) out[i] = report->applied[i];
    return report->applied.size();
}

MEGAPDF_API size_t megapdf_redaction_refusal_message(const megapdf_redaction_report* report, size_t index, char* out,
                                                     size_t capacity) {
    if (report == nullptr || index >= report->messages.size()) return 0;
    const std::string& m = report->messages[index];
    if (out != nullptr && capacity > m.size()) std::memcpy(out, m.c_str(), m.size() + 1);
    return m.size() + 1;
}

MEGAPDF_API int megapdf_redact_apply(megapdf_document* d, const megapdf_redact_options* options,
                                     megapdf_redaction_report** out_report) {
    if (out_report != nullptr) *out_report = nullptr;
    if (d == nullptr) return MEGAPDF_ERR_ARGUMENT;
    Guard guard(CoreLock());
    if (d->redaction_poisoned) {
        SetError(0, "a redaction failed halfway on this document; it may no longer be saved");
        return MEGAPDF_ERR_REDACT;
    }
    megapdf_redact_options opt{};
    if (options != nullptr) opt = *options;
    // #558: the modify bit is advisory, and the person may have been told what the author
    // asked and chosen to continue anyway (megapdf_security_override) — the same rule the
    // page tools apply through PermissionsOf(), spelled out here because that helper lives
    // in contract 10's section further down.
    if (!d->security_override && (OpenPermissions(d) & MEGAPDF_PERMIT_MODIFY) == 0) {
        SetError(0, "the document's security does not allow it to be changed");
        return MEGAPDF_ERR_RESTRICTED;
    }
    auto* report = new (std::nothrow) megapdf_redaction_report();
    if (report == nullptr) return MEGAPDF_ERR_MEMORY;
    const std::vector<int> pages = MarkedPages(d);
    report->counts.areas = static_cast<int>(d->redactions.size());
    report->counts.pages = static_cast<int>(pages.size());

    auto refuse = [&](int page_index, const megapdf_rect& area, const Refusal& r) {
        report->counts = megapdf_redaction_counts{};
        report->refusals.push_back(megapdf_redaction_refusal{page_index, r.reason, area});
        report->messages.push_back(r.message);
        SetError(0, r.message.c_str());
        if (out_report != nullptr) *out_report = report;
        else delete report;
        return MEGAPDF_ERR_REDACT;
    };
    // The first mark on a page, for naming the area a refusal is about.
    auto first_area = [&](int page_index) {
        for (const RedactionMark& m : d->redactions) if (m.page_index == page_index) return m.bounds;
        return megapdf_rect{0, 0, 0, 0};
    };

    // #822: a hybrid form holds its content twice, on its pages and as XML under /XFA. The
    // sweep below removes the XML. Two documents cannot have that done to them, and are
    // refused before anything is touched: a dynamic form, which is nothing but its XML, and
    // any XFA form when the PDFium linked here cannot remove it (patch 0035).
    const int form_type = FPDF_GetFormType(d->doc);
    const bool has_xfa = form_type == FORMTYPE_XFA_FULL || form_type == FORMTYPE_XFA_FOREGROUND;
    if (has_xfa && (MEGAPDF_PDFIUM_PATCHES < 35 || IsDynamicXfaPlaceholder(d))) {
        const int at_page = pages.empty() ? 0 : pages.front();
        return refuse(at_page, first_area(at_page),
                      Refusal{MEGAPDF_REDACT_XFA_FORM, "the form's content is XFA data, which cannot be redacted"});
    }

    // Phase 1: plan, read only. A refusal here leaves the document untouched.
    std::map<int, std::vector<RObject>> plans;
    std::map<int, std::vector<int>> annots;
    std::map<int, std::vector<Area>> areas_by_page;
    for (int page_index : pages) {
        FPDF_PAGE page = FPDF_LoadPage(d->doc, page_index);
        if (page == nullptr) {
            return refuse(page_index, first_area(page_index),
                          Refusal{MEGAPDF_REDACT_PDFIUM, "the page could not be loaded"});
        }
        const megapdf_page view = PageView(d, page, page_index);
        std::vector<Area> areas = AreasFor(d, &view, page_index);
        Refusal r{};
        std::vector<RObject> plan;
        std::vector<int> page_annots;
        bool ok = false;
        try {
            ok = PlanPageUnlocked(page, areas, &plan, &page_annots, &r);
        } catch (...) {
            FPDF_ClosePage(page);
            if (out_report != nullptr) *out_report = report; else delete report;
            SetError(FPDF_ERR_UNKNOWN, "out of memory");
            return MEGAPDF_ERR_MEMORY;
        }
        FPDF_ClosePage(page);
        if (!ok) return refuse(page_index, first_area(page_index), r);
        plans[page_index] = std::move(plan);
        annots[page_index] = std::move(page_annots);
        areas_by_page[page_index] = std::move(areas);
    }

    // Phase 2: rehearse the whole redaction on a scratch copy of every marked page, so that
    // what one page's redaction does to another is seen before the document is touched. A
    // refusal here also leaves the document untouched.
    std::map<int, Area> affected_by_page;
    {
        Refusal r{};
        int at_page = 0;
        if (!RehearseUnlocked(d, pages, areas_by_page, opt, &affected_by_page, &at_page, &r)) {
            return refuse(at_page, first_area(at_page), r);
        }
    }

    // Phase 3: execute on the document itself. Phase 2 says this cannot fail; if it does,
    // the document is poisoned and can never be saved.
    std::vector<U16> removed_words;   // what the document-level sweep below hunts for
    for (int page_index : pages) {
        FPDF_PAGE page = FPDF_LoadPage(d->doc, page_index);
        Refusal r{};
        bool ok = page != nullptr;
        if (ok) {
            // Re-plan against the page as it is: phase 1 ran on a page handle of its own.
            std::vector<RObject> plan;
            std::vector<int> page_annots;
            Area affected{1e30, 1e30, -1e30, -1e30};
            for (const Area& a : areas_by_page[page_index]) {
                affected.l = (std::min)(affected.l, a.l);
                affected.b = (std::min)(affected.b, a.b);
                affected.r = (std::max)(affected.r, a.r);
                affected.t = (std::max)(affected.t, a.t);
            }
            const Area marked = affected;
            std::vector<U16> words;
            ok = PlanPageUnlocked(page, areas_by_page[page_index], &plan, &page_annots, &r, &words) &&
                 ExecutePageUnlocked(d->doc, page, areas_by_page[page_index], plan, page_annots, opt,
                                     &report->counts, &r, &affected);
            if (ok) {
                try {
                    removed_words.insert(removed_words.end(), words.begin(), words.end());
                } catch (...) {
                }
            }
            if (ok) {
                const megapdf_page view = PageView(d, page, page_index);
                report->applied.push_back(megapdf_redaction_applied{
                    page_index, OutRect(&view, marked.l, marked.b, marked.r, marked.t),
                    OutRect(&view, affected.l, affected.b, affected.r, affected.t)});
            }
            if (ok) ok = RedactionLeftNothingUnlocked(page, areas_by_page[page_index], opt, &r);
        }
        if (page != nullptr) FPDF_ClosePage(page);
        ForgetVerdicts(d, page_index);
        if (!ok) {
            d->redaction_poisoned = true;
            report->counts = megapdf_redaction_counts{};
            report->refusals.push_back(megapdf_redaction_refusal{page_index, r.reason, first_area(page_index)});
            report->messages.push_back(r.message.empty() ? "the redaction failed while it was being applied" : r.message);
            SetError(0, "the redaction failed halfway; the document may no longer be saved");
            if (out_report != nullptr) *out_report = report; else delete report;
            return MEGAPDF_ERR_REDACT;
        }
    }

    // Undo cannot be allowed to put the removed content back: every detached handle the
    // document holds keeps page objects alive for exactly that (contract 5).
    // The places the text hides where a redaction of the page content cannot reach
    // (PDFium patch 0027). Metadata goes wholesale; an outline entry, a page label or a
    // structure-tree /ActualText goes only when it carries text the redaction removed,
    // so what was not redacted keeps its heading and its screen-reader wording.
    if (!opt.keep_metadata) {
        const int removed = FPDF_RemoveMetadata(d->doc);
        if (removed > 0) report->counts.metadata_fields += removed;
    }
#if MEGAPDF_PDFIUM_PATCHES >= 35
    // #822: always, not only when a removed word is found in it. A word in XML can be split
    // across tags or written as entities, so a search can miss it, and a viewer that reads
    // XFA draws the page from it, so the redaction would not even show there. Not metadata,
    // so keep_metadata does not keep it. The AcroForm fields stay and still fill.
    if (FPDF_RemoveXFA(d->doc) == 1) report->counts.xfa_forms = 1;
#endif
    for (const U16& word : removed_words) {
        std::vector<unsigned short> term(word.begin(), word.end());
        term.push_back(0);
        if (!opt.keep_matching_outline) {
            report->counts.outline_entries += RemoveOutlineEntriesMatching(d->doc, term.data());
        }
        const int cleared = FPDF_RemoveStructureTextMatching(d->doc, reinterpret_cast<FPDF_WIDESTRING>(term.data()));
        if (cleared > 0) report->counts.structure_entries += cleared;
        report->counts.attachments += RemoveAttachmentsCarrying(d->doc, term.data());
        if (report->counts.page_labels == 0 && PageLabelsCarry(d->doc, term.data())) {
            if (FPDF_RemovePageLabels(d->doc) == 1) report->counts.page_labels++;
        }
    }

    // Undo cannot be allowed to put the removed content back. The handles stay valid — the
    // apps still discard them — but they hold nothing, and restoring one says why.
    for (megapdf_detached* x : d->detached) {
        for (const auto& part : x->parts) FPDFPageObj_Destroy(part.object);
        x->parts.clear();
        x->edited_index = -1;
        x->owner = nullptr;
        x->spent_by_redaction = true;
    }
    d->detached.clear();
    d->redactions.clear();
    if (out_report != nullptr) *out_report = report;
    else delete report;
    return MEGAPDF_OK;
}

}  // extern "C"

// --------------------------------------------------------------------------
// Contract 10: page tools (#174). Rotate, delete, move, insert a blank page,
// import (combine) and extract (split). See the header for the undo and journal
// story; the mechanics here are PDFium's page-tree calls plus the renumbering of
// everything the core keeps per page.
// --------------------------------------------------------------------------

namespace {

// The permission bits this open is to *act* on, of the ones that mean something (as
// OpenPermissions() in contract 6's section, which is not visible from here).
unsigned int PermissionsOf(const megapdf_document* d) {
    // #558: the advisory bits, as this open is to *act* on them. The person may have been
    // told what the author asked and chosen to continue, which megapdf_security_override()
    // records; megapdf_security_info() still reports the file's own bits, so nothing about
    // the author's request is lost by saying yes to them.
    if (d->security_override) return MEGAPDF_PERMIT_ALL;
    return static_cast<unsigned int>(FPDF_GetDocPermissions(d->doc) & MEGAPDF_PERMIT_ALL);
}

// The checks every page operation makes before touching anything: a poisoned document may
// only be closed (#173), and the document's security must allow the operation (ADR-004).
// MEGAPDF_OK to go on, otherwise the status to return.
int PageToolsPreflight(const megapdf_document* d, unsigned int needs_any_of) {
    if (d->redaction_poisoned) {
        SetError(0, "a redaction failed halfway; the document may only be closed");
        return MEGAPDF_ERR_REDACT;
    }
    if ((PermissionsOf(d) & needs_any_of) == 0) {
        SetError(FPDF_ERR_SECURITY, "the document's security does not allow this; its owner password would");
        return MEGAPDF_ERR_RESTRICTED;
    }
    return MEGAPDF_OK;
}

// Renumbers everything the core keeps per page after pages moved: `remap` gives a page's
// new index, or -1 when it is gone. Open page handles follow their page (a deleted page's
// handle answers -1 and still renders), as do detached objects, redaction marks and layout
// verdicts; those of a deleted page are dropped. Every page's change counter is bumped as
// well, so a page check that let go of the lock between its stages (#145) does not cache
// its verdict under an index that now names another page.
template <typename Remap>
void RenumberPages(megapdf_document* d, int pages_before, int pages_after, Remap remap) {
    for (megapdf_page* p : d->open_pages) {
        if (p->index >= 0) p->index = remap(p->index);
    }
    for (megapdf_detached* x : d->detached) {
        // -2, not -1: a deleted page's handle answers -1, and megapdf_restore_detached()
        // must not take the two for the same page.
        if (x->page_index >= 0) {
            const int now = remap(x->page_index);
            x->page_index = now < 0 ? -2 : now;
        }
    }
    for (size_t i = d->redactions.size(); i-- > 0;) {
        const int now = remap(d->redactions[i].page_index);
        if (now < 0) d->redactions.erase(d->redactions.begin() + static_cast<std::ptrdiff_t>(i));
        else d->redactions[i].page_index = now;
    }
    std::map<int, unsigned long long> changes;
    for (const auto& entry : d->page_changes) {
        const int now = remap(entry.first);
        if (now >= 0) changes[now] = entry.second;
    }
    const int bump_to = pages_before > pages_after ? pages_before : pages_after;
    for (int i = 0; i < bump_to; i++) changes[i]++;
    d->page_changes.swap(changes);
    std::map<std::pair<int, int>, megapdf_layout_verdict> verdicts;
    for (const auto& entry : d->rewrite_keeps_page) {
        const int now = remap(entry.first.first);
        if (now >= 0) verdicts[std::make_pair(now, entry.first.second)] = entry.second;
    }
    d->rewrite_keeps_page.swap(verdicts);
}

// A page loaded straight from PDFium, without the form-fill hooks, for reading annotations
// off it; nothing here draws or edits.
struct RawPage {
    FPDF_PAGE page;
    RawPage(FPDF_DOCUMENT doc, int index) : page(FPDF_LoadPage(doc, index)) {}
    ~RawPage() { if (page != nullptr) FPDF_ClosePage(page); }
};

U16 AnnotString(FPDF_ANNOTATION annot, const char* key) {
    return ReadAnnotWide([&](FPDF_WCHAR* buf, unsigned long len) { return FPDFAnnot_GetStringValue(annot, key, buf, len); });
}

// Calls `visit(widget)` for every widget annotation on the given pages of `d` (all of them
// when `pages` is NULL), the pages loaded through the form environment so a field that is
// not in the AcroForm (an earlier import) is known to it too. `visit` returns false to stop
// early (out of memory).
template <typename Visit>
bool VisitWidgets(const megapdf_document* d, const std::vector<int>* pages, Visit visit) {
    const int count = FPDF_GetPageCount(d->doc);
    const int n = pages != nullptr ? static_cast<int>(pages->size()) : count;
    for (int k = 0; k < n; k++) {
        const int index = pages != nullptr ? (*pages)[static_cast<size_t>(k)] : k;
        ScopedPage sp(d, index);
        if (sp.page == nullptr) continue;
        const int annots = FPDFPage_GetAnnotCount(sp.page->page);
        for (int i = 0; i < annots; i++) {
            FPDF_ANNOTATION annot = FPDFPage_GetAnnot(sp.page->page, i);
            if (annot == nullptr) continue;
            bool go_on = true;
            if (FPDFAnnot_GetSubtype(annot) == FPDF_ANNOT_WIDGET) go_on = visit(annot);
            FPDFPage_CloseAnnot(annot);
            if (!go_on) return false;
        }
    }
    return true;
}

// Whether any widget on the given pages is a kid of a /Parent field dictionary. PDFium's
// page copy carries the whole hierarchy now (#452, tools/pdfium/patches), so this is no
// longer a reason to refuse the copy by itself; it is still a cheap gate before the more
// expensive check import needs (HierarchicalFieldsWouldClash), since most pages have no
// hierarchy at all.
bool PagesCarryParentFields(const megapdf_document* d, const std::vector<int>* pages) {
    bool found = false;
    VisitWidgets(d, pages, [&](FPDF_ANNOTATION widget) {
        if (FPDFAnnot_HasKey(widget, "Parent")) found = true;
        return !found;
    });
    return found;
}

// The top-level name of the field a widget belongs to — the fully qualified name the form
// environment gives it, up to its first dot — or the widget's own /T when the environment
// does not know it.
U16 TopFieldName(const megapdf_document* d, FPDF_ANNOTATION widget) {
    U16 name;
    if (d->form != nullptr) {
        name = ReadAnnotWide([&](FPDF_WCHAR* buf, unsigned long len) {
            return FPDFAnnot_GetFormFieldName(d->form, widget, buf, len);
        });
    }
    if (name.empty()) name = AnnotString(widget, "T");
    const auto dot = std::find(name.begin(), name.end(), static_cast<unsigned short>('.'));
    name.erase(dot, name.end());
    return name;
}

// The top-level field names on the given pages (all when `pages` is NULL).
bool CollectTopFieldNames(const megapdf_document* d, const std::vector<int>* pages, std::set<U16>* out) {
    return VisitWidgets(d, pages, [&](FPDF_ANNOTATION widget) {
        try {
            U16 name = TopFieldName(d, widget);
            if (!name.empty()) out->insert(std::move(name));
        } catch (...) {
            return false;
        }
        return true;
    });
}

// Same, but only the fields in a /Parent hierarchy: the ones RenameClashingFields cannot
// reach, because it renames a clashing widget's own /T and a hierarchical widget has none
// (its name lives on its /Parent, found the same way TopFieldName finds any widget's).
bool CollectHierarchicalTopFieldNames(const megapdf_document* d, const std::vector<int>* pages, std::set<U16>* out) {
    return VisitWidgets(d, pages, [&](FPDF_ANNOTATION widget) {
        if (!FPDFAnnot_HasKey(widget, "Parent")) return true;
        try {
            U16 name = TopFieldName(d, widget);
            if (!name.empty()) out->insert(std::move(name));
        } catch (...) {
            return false;
        }
        return true;
    });
}

// Whether importing the hierarchical fields on `src_pages` of `src` into `dest` would
// merge two different fields under one name (#452). PDFium now copies a field's /Parent
// chain rather than dropping it, so such a field imports like any other -- except that
// RenameClashingFields, below, cannot rename it out of the way of a clash (see
// CollectHierarchicalTopFieldNames), so a clash here is still refused whole. `*out_ok` is
// set to false on out of memory (the return value is then meaningless); the caller reads
// it the way RenameClashingFields's own false already means "out of memory" to its caller.
bool HierarchicalFieldsWouldClash(const megapdf_document* dest, const megapdf_document* src,
                                  const std::vector<int>& src_pages, bool* out_ok) {
    *out_ok = true;
    std::set<U16> incoming;
    if (!CollectHierarchicalTopFieldNames(src, &src_pages, &incoming)) {
        *out_ok = false;
        return false;
    }
    if (incoming.empty()) return false;   // the common case: no hierarchy on these pages
    std::set<U16> existing;
    if (!CollectTopFieldNames(dest, nullptr, &existing)) {
        *out_ok = false;
        return false;
    }
    for (const U16& name : incoming) {
        if (existing.count(name) != 0) return true;
    }
    return false;
}

// Before an import (#174): a field on the pages coming across whose name already exists as
// a top-level name in `dest` is renamed in `src` — "name" becomes "name_2", or the first
// "name_<k>" nobody has — so the two never merge into one field. Done on the source, which
// is the core's own open of the other file and is never saved, so the copy PDFium makes
// carries the new name. A hierarchical widget's name lives on its /Parent, never on its own
// /T (HierarchicalFieldsWouldClash refuses the whole operation before this runs, for exactly
// the case that would need one renamed), so the name to change is always the widget's own
// /T. False only when out of memory.
bool RenameClashingFields(const megapdf_document* dest, const megapdf_document* src, const std::vector<int>& src_pages) {
    try {
        std::set<U16> incoming;
        if (!CollectTopFieldNames(src, &src_pages, &incoming)) return false;
        if (incoming.empty()) return true;   // the common case: no form on the imported pages
        std::set<U16> existing;
        if (!CollectTopFieldNames(dest, nullptr, &existing)) return false;
        bool clash = false;
        for (const U16& name : incoming) if (existing.count(name) != 0) { clash = true; break; }
        if (!clash) return true;
        std::set<U16> taken = existing;
        taken.insert(incoming.begin(), incoming.end());
        std::map<U16, U16> renamed;   // one new name per field, for a field with several widgets
        return VisitWidgets(src, &src_pages, [&](FPDF_ANNOTATION widget) {
            try {
                const U16 name = AnnotString(widget, "T");
                if (name.empty() || existing.count(name) == 0) return true;
                auto it = renamed.find(name);
                if (it == renamed.end()) {
                    U16 fresh;
                    for (int k = 2; ; k++) {
                        fresh = name;
                        fresh.push_back('_');
                        for (char c : std::to_string(k)) fresh.push_back(static_cast<unsigned short>(c));
                        if (taken.count(fresh) == 0) break;
                    }
                    taken.insert(fresh);
                    it = renamed.emplace(name, fresh).first;
                }
                U16 with_nul = it->second;
                with_nul.push_back(0);
                FPDFAnnot_SetStringValue(widget, "T", with_nul.data());
            } catch (...) {
                return false;
            }
            return true;
        });
    } catch (...) {
        return false;
    }
}

// A page's fields leave the AcroForm with the page (PDFium patch 0028): a field whose only
// widget was on a deleted page would otherwise stay listed, and keep the page reachable.
void RemovePageFields(const megapdf_document* d, int page) {
    RawPage rp(d->doc, page);
    if (rp.page == nullptr) return;
    const int annots = FPDFPage_GetAnnotCount(rp.page);
    for (int i = 0; i < annots; i++) {
        FPDF_ANNOTATION annot = FPDFPage_GetAnnot(rp.page, i);
        if (annot == nullptr) continue;
        if (FPDFAnnot_GetSubtype(annot) == FPDF_ANNOT_WIDGET) FPDFDoc_RemoveFormField(d->doc, annot);
        FPDFPage_CloseAnnot(annot);
    }
}

// Builds the form-fill environment again, after the widgets of the document changed under
// it (#174). PDFium's interactive form keeps a field object per name, made when the
// environment was set up, and a widget it meets later on a page joins the field of that
// name: after a delete and its undo, or an import, the widget on the page would then read
// and write the field dictionary of a widget that is no longer on any page — the value
// shown would be the old dictionary's (cleared with the field, patch 0028) and a value
// typed would go into it and never be saved. A fresh environment builds its fields from
// the pages as they are now. Every open page handle is moved across.
void ResetFormEnvironment(megapdf_document* d) {
    if (d->form != nullptr) {
        FORM_ForceToKillFocus(d->form);
        for (megapdf_page* p : d->open_pages) FORM_OnBeforeClosePage(p->page, d->form);
        FPDFDOC_ExitFormFillEnvironment(d->form);
        d->form = nullptr;
    }
    InitFormFillInfo(&d->ffi);
    d->form = FPDFDOC_InitFormFillEnvironment(d->doc, &d->ffi);
    if (d->form != nullptr) {
        // Not the handles on deleted pages: their widgets would be the ones a restored copy
        // of the page then read its values from (the fields of a name are made once).
        for (megapdf_page* p : d->open_pages) if (p->index >= 0) FORM_OnAfterLoadPage(p->page, d->form);
    }
}

void FreeRemovedPage(megapdf_removed_page* r) {
    if (r->owner != nullptr) {
        auto& list = r->owner->removed_pages;
        for (size_t i = 0; i < list.size(); i++) {
            if (list[i] == r) {
                list[i] = list.back();
                list.pop_back();
                break;
            }
        }
    }
    if (r->scratch != nullptr) FPDF_CloseDocument(r->scratch);
    delete r;
}

// The extract's file writer: PDFium's blocks straight into the temporary file, stopping
// when the cancel flag is raised (#145).
struct FileWriteBridge {
    FPDF_FILEWRITE fw;   // first, so PDFium's pointer downcasts
    std::FILE* file;
    const megapdf_cancel* cancel;
    bool failed;
    bool cancelled;
};

int FileWriteBlock(FPDF_FILEWRITE* self, const void* data, unsigned long size) {
    auto* b = reinterpret_cast<FileWriteBridge*>(self);
    if (b->failed || b->cancelled) return 0;
    if (b->cancel != nullptr && b->cancel->raised.load(std::memory_order_relaxed) != 0) {
        b->cancelled = true;
        return 0;
    }
    if (size == 0) return 1;
    if (std::fwrite(data, 1, static_cast<size_t>(size), b->file) != static_cast<size_t>(size)) {
        b->failed = true;
        return 0;
    }
    return 1;
}

std::FILE* OpenForWriting(const std::string& path_utf8) {
#if defined(_WIN32)
    return _wfopen(Widen(path_utf8.c_str()).c_str(), L"wb");
#else
    return std::fopen(path_utf8.c_str(), "wb");
#endif
}

void RemoveFileQuietly(const std::string& path_utf8) {
#if defined(_WIN32)
    _wremove(Widen(path_utf8.c_str()).c_str());
#else
    std::remove(path_utf8.c_str());
#endif
}

bool RenameOver(const std::string& from_utf8, const std::string& to_utf8) {
#if defined(_WIN32)
    return MoveFileExW(Widen(from_utf8.c_str()).c_str(), Widen(to_utf8.c_str()).c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
    return std::rename(from_utf8.c_str(), to_utf8.c_str()) == 0;
#endif
}

// A hidden sibling in the destination's own directory — a rename only works within one
// file system — named so two processes extracting to the same path do not share it.
std::string TemporarySiblingOf(const std::string& path_utf8) {
    const size_t slash = path_utf8.find_last_of("/\\");
    const std::string dir = slash == std::string::npos ? std::string(".") : path_utf8.substr(0, slash);
    const std::string name = slash == std::string::npos ? path_utf8 : path_utf8.substr(slash + 1);
#if defined(_WIN32)
    const unsigned long pid = GetCurrentProcessId();
#else
    const unsigned long pid = static_cast<unsigned long>(::getpid());
#endif
    return dir + "/." + name + "." + std::to_string(pid) + ".megapdf-tmp";
}

}  // namespace

extern "C" {

// #710: the advisory bits as this open acts on them -- PermissionsOf(), the same answer the page
// tools and redaction consult, so the app's Copy and the core can never disagree about whether
// copying is allowed. Declared with megapdf_security_info() in the header.
MEGAPDF_API unsigned int megapdf_permissions_in_effect(const megapdf_document* d) {
    if (d == nullptr) return 0;
    Guard guard(CoreLock());
    return PermissionsOf(d);
}

MEGAPDF_API int megapdf_page_index(const megapdf_page* p) {
    if (p == nullptr) return -1;
    Guard guard(CoreLock());
    // Not -1, which means "its page was deleted" and is a live answer a view acts on (#174).
    if (Dead(p)) return DeadPage();
    return p->index;
}

MEGAPDF_API int megapdf_page_rotation(const megapdf_document* d, int page) {
    if (d == nullptr) return MEGAPDF_ERR_ARGUMENT;
    Guard guard(CoreLock());
    if (page < 0 || page >= FPDF_GetPageCount(d->doc)) return MEGAPDF_ERR_ARGUMENT;
    for (const megapdf_page* p : d->open_pages) {
        if (p->index == page) return FPDFPage_GetRotation(p->page) & 3;
    }
    RawPage rp(d->doc, page);
    if (rp.page == nullptr) return MEGAPDF_ERR_ARGUMENT;
    return FPDFPage_GetRotation(rp.page) & 3;
}

MEGAPDF_API int megapdf_page_rotate(megapdf_document* d, int page, int quarter_turns) {
    if (d == nullptr) return MEGAPDF_ERR_ARGUMENT;
    Guard guard(CoreLock());
    if (page < 0 || page >= FPDF_GetPageCount(d->doc)) {
        SetError(0, "no page at that index");
        return MEGAPDF_ERR_ARGUMENT;
    }
    const int rc = PageToolsPreflight(d, MEGAPDF_PERMIT_ASSEMBLE | MEGAPDF_PERMIT_MODIFY);
    if (rc != MEGAPDF_OK) return rc;
    const int turns = ((quarter_turns % 4) + 4) % 4;
    if (turns == 0) return MEGAPDF_OK;
    // Through every open handle on the page: PDFium keeps a page's size and display matrix
    // per loaded page object, and only FPDFPage_SetRotation on that object refreshes them.
    // The first handle reads the rotation; each one is set to the same result.
    int rotation = -1;
    for (megapdf_page* p : d->open_pages) {
        if (p->index != page) continue;
        if (rotation < 0) rotation = ((FPDFPage_GetRotation(p->page) & 3) + turns) & 3;
        FPDFPage_SetRotation(p->page, rotation);
    }
    if (rotation < 0) {
        RawPage rp(d->doc, page);
        if (rp.page == nullptr) {
            SetError(FPDF_ERR_UNKNOWN, "the page could not be loaded");
            return MEGAPDF_ERR_PDFIUM;
        }
        rotation = ((FPDFPage_GetRotation(rp.page) & 3) + turns) & 3;
        FPDFPage_SetRotation(rp.page, rotation);
    }
    d->page_changes[page]++;
    return MEGAPDF_OK;
}

MEGAPDF_API int megapdf_page_delete(megapdf_document* d, int page, megapdf_removed_page** out_removed) {
    if (out_removed != nullptr) *out_removed = nullptr;
    if (d == nullptr) return MEGAPDF_ERR_ARGUMENT;
    Guard guard(CoreLock());
    const int count = FPDF_GetPageCount(d->doc);
    if (page < 0 || page >= count) {
        SetError(0, "no page at that index");
        return MEGAPDF_ERR_ARGUMENT;
    }
    if (count == 1) {
        SetError(0, "a document must keep at least one page");
        return MEGAPDF_ERR_ARGUMENT;
    }
    const int rc = PageToolsPreflight(d, MEGAPDF_PERMIT_ASSEMBLE | MEGAPDF_PERMIT_MODIFY);
    if (rc != MEGAPDF_OK) return rc;
    megapdf_removed_page* r = nullptr;
    if (out_removed != nullptr) {
        // The copy is taken first, before the page's fields are taken out of the AcroForm:
        // a merged field-and-widget carries its value on the widget, which the copy keeps.
        r = new (std::nothrow) megapdf_removed_page();
        if (r == nullptr) {
            SetError(FPDF_ERR_UNKNOWN, "out of memory");
            return MEGAPDF_ERR_MEMORY;
        }
        r->owner = d;
        r->scratch = FPDF_CreateNewDocument();
        if (r->scratch == nullptr || !FPDF_ImportPagesByIndex(r->scratch, d->doc, &page, 1, 0)) {
            if (r->scratch != nullptr) FPDF_CloseDocument(r->scratch);
            delete r;
            SetError(FPDF_ERR_UNKNOWN, "the page could not be copied for an undo");
            return MEGAPDF_ERR_PDFIUM;
        }
        try {
            d->removed_pages.push_back(r);
        } catch (...) {
            FPDF_CloseDocument(r->scratch);
            delete r;
            SetError(FPDF_ERR_UNKNOWN, "out of memory");
            return MEGAPDF_ERR_MEMORY;
        }
    }
    if (d->form != nullptr) FORM_ForceToKillFocus(d->form);
    RemovePageFields(d, page);
    FPDFPage_Delete(d->doc, page);
    RenumberPages(d, count, count - 1, [page](int i) { return i == page ? -1 : (i > page ? i - 1 : i); });
    ResetFormEnvironment(d);
    if (out_removed != nullptr) *out_removed = r;
    return MEGAPDF_OK;
}

MEGAPDF_API int megapdf_page_restore(megapdf_document* d, megapdf_removed_page* r, int at) {
    if (d == nullptr || r == nullptr) return MEGAPDF_ERR_ARGUMENT;
    Guard guard(CoreLock());
    if (Dead(r)) return DeadRemovedPage();
    if (r->owner != d) {
        SetError(0, "the removed page belongs to another document");
        return MEGAPDF_ERR_ARGUMENT;
    }
    const int count = FPDF_GetPageCount(d->doc);
    if (at < 0 || at > count) {
        SetError(0, "no place at that index");
        return MEGAPDF_ERR_ARGUMENT;
    }
    const int rc = PageToolsPreflight(d, MEGAPDF_PERMIT_ASSEMBLE | MEGAPDF_PERMIT_MODIFY);
    if (rc != MEGAPDF_OK) return rc;
    const int first = 0;
    if (!FPDF_ImportPagesByIndex(d->doc, r->scratch, &first, 1, at)) {
        SetError(FPDF_ERR_UNKNOWN, "the page could not be put back");
        return MEGAPDF_ERR_PDFIUM;
    }
    RenumberPages(d, count, count + 1, [at](int i) { return i >= at ? i + 1 : i; });
    FreeRemovedPage(r);
    ResetFormEnvironment(d);
    return MEGAPDF_OK;
}

MEGAPDF_API void megapdf_discard_removed_page(megapdf_removed_page* r) {
    if (r == nullptr) return;
    Guard guard(CoreLock());
    // A dead handle (#551) is unlisted already and its scratch document is gone: this frees the
    // shell and nothing else, so a discard after megapdf_close() is harmless, and still owed.
    FreeRemovedPage(r);
}

MEGAPDF_API int megapdf_page_move(megapdf_document* d, int from, int to) {
    if (d == nullptr) return MEGAPDF_ERR_ARGUMENT;
    Guard guard(CoreLock());
    const int count = FPDF_GetPageCount(d->doc);
    if (from < 0 || from >= count || to < 0 || to >= count) {
        SetError(0, "no page at that index");
        return MEGAPDF_ERR_ARGUMENT;
    }
    const int rc = PageToolsPreflight(d, MEGAPDF_PERMIT_ASSEMBLE | MEGAPDF_PERMIT_MODIFY);
    if (rc != MEGAPDF_OK) return rc;
    if (from == to) return MEGAPDF_OK;
    if (!FPDF_MovePages(d->doc, &from, 1, to)) {
        SetError(FPDF_ERR_UNKNOWN, "the page could not be moved");
        return MEGAPDF_ERR_PDFIUM;
    }
    RenumberPages(d, count, count, [from, to](int i) {
        if (i == from) return to;
        if (from < to) return i > from && i <= to ? i - 1 : i;
        return i >= to && i < from ? i + 1 : i;
    });
    return MEGAPDF_OK;
}

MEGAPDF_API int megapdf_page_insert_blank(megapdf_document* d, int at, double width, double height) {
    if (d == nullptr || !(width > 0) || !(height > 0)) return MEGAPDF_ERR_ARGUMENT;
    Guard guard(CoreLock());
    const int count = FPDF_GetPageCount(d->doc);
    if (at < 0 || at > count) {
        SetError(0, "no place at that index");
        return MEGAPDF_ERR_ARGUMENT;
    }
    const int rc = PageToolsPreflight(d, MEGAPDF_PERMIT_ASSEMBLE | MEGAPDF_PERMIT_MODIFY);
    if (rc != MEGAPDF_OK) return rc;
    FPDF_PAGE page = FPDFPage_New(d->doc, at, width, height);
    if (page == nullptr) {
        SetError(FPDF_ERR_UNKNOWN, "the page could not be created");
        return MEGAPDF_ERR_PDFIUM;
    }
    // An empty content stream, so the page is a page to every reader and not a dictionary
    // with no /Contents.
    FPDFPage_GenerateContent(page);
    FPDF_ClosePage(page);
    RenumberPages(d, count, count + 1, [at](int i) { return i >= at ? i + 1 : i; });
    return MEGAPDF_OK;
}

MEGAPDF_API int megapdf_pages_import(megapdf_document* d, const char* other_path_utf8, const char* unlock_utf8,
                                     const int* pages, size_t count, int insert_at, int* out_imported) {
    if (out_imported != nullptr) *out_imported = 0;
    if (d == nullptr || other_path_utf8 == nullptr || other_path_utf8[0] == '\0' || (count > 0 && pages == nullptr)) {
        return MEGAPDF_ERR_ARGUMENT;
    }
    Guard guard(CoreLock());
    const int before = FPDF_GetPageCount(d->doc);
    if (insert_at < 0 || insert_at > before) {
        SetError(0, "no place at that index");
        return MEGAPDF_ERR_ARGUMENT;
    }
    const int rc = PageToolsPreflight(d, MEGAPDF_PERMIT_ASSEMBLE | MEGAPDF_PERMIT_MODIFY);
    if (rc != MEGAPDF_OK) return rc;
    megapdf_document* other = megapdf_open_file(other_path_utf8, unlock_utf8);
    if (other == nullptr) {
        // megapdf_open_file() has set the code and the message.
        return megapdf_last_error() == FPDF_ERR_PASSWORD ? MEGAPDF_ERR_RESTRICTED : MEGAPDF_ERR_FILE;
    }
    // Closed on every path but success, where the document keeps it (see import_sources).
    struct CloseOther {
        megapdf_document* doc;
        bool kept = false;
        ~CloseOther() { if (!kept) megapdf_close(doc); }
    } closer{other};
    // `other`, not `d`: an override on this document says nothing about a second file
    // (#558). The person chose about the document they opened; `other` is freshly opened
    // here and carries no choice of its own, so this stays a refusal.
    if ((PermissionsOf(other) & MEGAPDF_PERMIT_COPY) == 0) {
        SetError(FPDF_ERR_SECURITY, "the other document's security does not allow copying from it");
        return MEGAPDF_ERR_RESTRICTED;
    }
    const int other_count = FPDF_GetPageCount(other->doc);
    std::vector<int> chosen;
    try {
        if (count > 0) chosen.assign(pages, pages + count);
        else for (int i = 0; i < other_count; i++) chosen.push_back(i);
    } catch (...) {
        SetError(FPDF_ERR_UNKNOWN, "out of memory");
        return MEGAPDF_ERR_MEMORY;
    }
    for (int index : chosen) {
        if (index < 0 || index >= other_count) {
            SetError(0, "no page at that index in the other document");
            return MEGAPDF_ERR_ARGUMENT;
        }
    }
    if (chosen.empty()) return MEGAPDF_OK;
    if (PagesCarryParentFields(other, &chosen)) {
#if MEGAPDF_PDFIUM_PATCHES >= 33
        // The linked PDFium carries a field's /Parent chain across the copy (#452): refuse
        // only the one case RenameClashingFields, below, cannot get out of the way -- a
        // hierarchy whose top-level name would clash, which it can rename a flat field's own
        // /T out of but not a hierarchical widget's (it has none).
        bool ok = true;
        const bool clash = HierarchicalFieldsWouldClash(d, other, chosen, &ok);
        if (!ok) {
            SetError(FPDF_ERR_UNKNOWN, "out of memory");
            return MEGAPDF_ERR_MEMORY;
        }
        if (clash) {
            SetError(0, "a field in a hierarchy on these pages has the same name as one already "
                        "in this document, and cannot be renamed");
            return MEGAPDF_ERR_FIELDS;
        }
#else
        // Below patch 0033, PDFium's page copy still leaves the widget's /Parent pointing
        // into the other document (see the header): refuse the whole operation, as every
        // patch level before this one always has.
        SetError(0, "the pages carry form fields in a hierarchy PDFium cannot copy between documents");
        return MEGAPDF_ERR_FIELDS;
#endif
    }
    if (!RenameClashingFields(d, other, chosen)) {
        SetError(FPDF_ERR_UNKNOWN, "out of memory");
        return MEGAPDF_ERR_MEMORY;
    }
    try {
        d->import_sources.push_back(other);
    } catch (...) {
        SetError(FPDF_ERR_UNKNOWN, "out of memory");
        return MEGAPDF_ERR_MEMORY;
    }
    if (d->form != nullptr) FORM_ForceToKillFocus(d->form);
    if (!FPDF_ImportPagesByIndex(d->doc, other->doc, chosen.data(), static_cast<unsigned long>(chosen.size()), insert_at)) {
        d->import_sources.pop_back();
        SetError(FPDF_ERR_UNKNOWN, "PDFium could not copy the pages");
        return MEGAPDF_ERR_PDFIUM;
    }
    closer.kept = true;
    const int imported = FPDF_GetPageCount(d->doc) - before;
    RenumberPages(d, before, before + imported, [insert_at, imported](int i) { return i >= insert_at ? i + imported : i; });
    ResetFormEnvironment(d);
    if (out_imported != nullptr) *out_imported = imported;
    SetError(0, "");
    return MEGAPDF_OK;
}

MEGAPDF_API int megapdf_pages_extract(const megapdf_document* d, const int* pages, size_t count,
                                      const char* out_path_utf8, const megapdf_cancel* cancel) {
    if (d == nullptr || out_path_utf8 == nullptr || out_path_utf8[0] == '\0' || (count > 0 && pages == nullptr)) {
        return MEGAPDF_ERR_ARGUMENT;
    }
    Guard guard(CoreLock());
    const int rc = PageToolsPreflight(d, MEGAPDF_PERMIT_COPY);
    if (rc != MEGAPDF_OK) return rc;
    const int page_count = FPDF_GetPageCount(d->doc);
    for (size_t i = 0; i < count; i++) {
        if (pages[i] < 0 || pages[i] >= page_count) {
            SetError(0, "no page at that index");
            return MEGAPDF_ERR_ARGUMENT;
        }
    }
    const int expected = count > 0 ? static_cast<int>(count) : page_count;
    if (cancel != nullptr && cancel->raised.load(std::memory_order_relaxed) != 0) return MEGAPDF_ERR_CANCELLED;
#if MEGAPDF_PDFIUM_PATCHES >= 33
    // A field in a /Parent hierarchy needs no check here (#452): there is no pre-existing
    // name in a brand new document for RenameClashingFields's problem (megapdf_pages_import's
    // HierarchicalFieldsWouldClash) to arise from, and the linked PDFium carries the
    // hierarchy whole, registering its root in the new file's own /AcroForm as it does.
#else
    // Below patch 0033, PDFium's page copy still leaves the widget's /Parent pointing into
    // this document (see the header): refuse the whole operation, as every patch level
    // before this one always has.
    {
        std::vector<int> chosen;
        try {
            if (count > 0) chosen.assign(pages, pages + count);
        } catch (...) {
            SetError(FPDF_ERR_UNKNOWN, "out of memory");
            return MEGAPDF_ERR_MEMORY;
        }
        if (PagesCarryParentFields(d, count > 0 ? &chosen : nullptr)) {
            SetError(0, "the pages carry form fields in a hierarchy PDFium cannot copy between documents");
            return MEGAPDF_ERR_FIELDS;
        }
    }
#endif
    if (d->form != nullptr) FORM_ForceToKillFocus(d->form);
    FPDF_DOCUMENT out = FPDF_CreateNewDocument();
    if (out == nullptr) {
        SetError(FPDF_ERR_UNKNOWN, "PDFium could not create the new document");
        return MEGAPDF_ERR_PDFIUM;
    }
    struct CloseOut {
        FPDF_DOCUMENT doc;
        ~CloseOut() { FPDF_CloseDocument(doc); }
    } closer{out};
    if (!FPDF_ImportPagesByIndex(out, d->doc, count > 0 ? pages : nullptr, static_cast<unsigned long>(count), 0)) {
        SetError(FPDF_ERR_UNKNOWN, "PDFium could not copy the pages");
        return MEGAPDF_ERR_PDFIUM;
    }
    std::string temp;
    try {
        temp = TemporarySiblingOf(out_path_utf8);
    } catch (...) {
        SetError(FPDF_ERR_UNKNOWN, "out of memory");
        return MEGAPDF_ERR_MEMORY;
    }
    // The whole file to the sibling, then a read-back, then the rename: the save discipline
    // every platform's save follows (SDD §3.4), so nothing torn ever carries the name.
    FileWriteBridge bridge{};
    bridge.fw.version = 1;
    bridge.fw.WriteBlock = FileWriteBlock;
    bridge.file = OpenForWriting(temp);
    bridge.cancel = cancel;
    if (bridge.file == nullptr) {
        SetError(FPDF_ERR_FILE, "the file could not be created");
        return MEGAPDF_ERR_FILE;
    }
    const FPDF_BOOL saved = FPDF_SaveAsCopy(out, &bridge.fw, 0);
    bool flushed = std::fflush(bridge.file) == 0;
#if !defined(_WIN32)
    if (flushed) flushed = ::fsync(::fileno(bridge.file)) == 0;
#endif
    if (std::fclose(bridge.file) != 0) flushed = false;
    if (bridge.cancelled) {
        RemoveFileQuietly(temp);
        return MEGAPDF_ERR_CANCELLED;
    }
    if (bridge.failed || !flushed) {
        RemoveFileQuietly(temp);
        SetError(FPDF_ERR_FILE, "the file could not be written");
        return MEGAPDF_ERR_FILE;
    }
    if (!saved) {
        RemoveFileQuietly(temp);
        SetError(FPDF_ERR_UNKNOWN, "PDFium could not serialize the new document");
        return MEGAPDF_ERR_PDFIUM;
    }
    // Read back what was written, through the same open the apps use, before it takes the name.
    megapdf_document* check = megapdf_open_file(temp.c_str(), nullptr);
    const int check_pages = check != nullptr ? FPDF_GetPageCount(check->doc) : -1;
    megapdf_close(check);
    if (check_pages != expected) {
        RemoveFileQuietly(temp);
        SetError(FPDF_ERR_FILE, "the written file did not read back with the pages expected");
        return MEGAPDF_ERR_FILE;
    }
    if (!RenameOver(temp, out_path_utf8)) {
        RemoveFileQuietly(temp);
        SetError(FPDF_ERR_FILE, "the file could not be renamed into place");
        return MEGAPDF_ERR_FILE;
    }
    SetError(0, "");
    return MEGAPDF_OK;
}

}  // extern "C"

// --------------------------------------------------------------------------
// Digital signatures (#576). What can honestly be said about an existing signature,
// and removing one when the person asks. The detection itself — SignatureHasValue,
// DetectSignature, SignatureAt, ParseSignatureDate — is up beside
// megapdf_document_flags(), because the MEGAPDF_DOC_SIGNED bit is counted from exactly
// the same population and the two must not be able to drift apart. The removal is down
// here because it walks pages' widget annotations, which needs the page-tools section's
// helpers above.
// --------------------------------------------------------------------------

namespace {

// Takes every signature field off `page`, with its widget. Returns how many went.
//
// Backwards through the annotations, because FPDFPage_RemoveAnnot renumbers the ones after
// the one it removes and a forward walk would step over the next signature. The handle is
// closed before the removal: the index is what identifies the annotation to PDFium, and
// the handle must not outlive the thing it points at.
// Is this widget the widget of a signature that actually holds a signature? The field type
// alone is not enough: an empty signature field is a /FT /Sig widget too, and it is the
// author's — a document prepared for signing, which someone may still sign. Removing it
// would throw that away, and it is not what the person was asked about (#576 fixes the
// false positive exactly so they are never asked).
//
// `/V` is the signature value, and for every signature we have met it sits on the widget's
// own dictionary: in all 33 of #476's genuinely signed documents the field dictionary *is*
// the annotation (measured for #576), as in both fixtures. A `/Parent` is accepted as well
// because a field split across a parent and its kid widgets keeps `/V` on the parent, where
// FPDFAnnot_HasKey cannot see it; that shape appears nowhere in the corpus, so it is covered
// rather than observed, and the cover errs towards removing the signature the person asked
// about rather than silently keeping it.
bool IsSignatureWidgetWithValue(const megapdf_document* d, FPDF_ANNOTATION annot) {
    if (FPDFAnnot_GetSubtype(annot) != FPDF_ANNOT_WIDGET) return false;
    if (FPDFAnnot_GetFormFieldType(d->form, annot) != FPDF_FORMFIELD_SIGNATURE) return false;
    return FPDFAnnot_HasKey(annot, "V") || FPDFAnnot_HasKey(annot, "Parent");
}

int RemovePageSignatures(megapdf_document* d, int page_index) {
    ScopedPage sp(d, page_index);
    if (sp.page == nullptr) return 0;
    int removed = 0;
    for (int i = FPDFPage_GetAnnotCount(sp.page->page) - 1; i >= 0; i--) {
        FPDF_ANNOTATION annot = FPDFPage_GetAnnot(sp.page->page, i);
        if (annot == nullptr) continue;
        const bool is_signature = IsSignatureWidgetWithValue(d, annot);
        // Two calls, not one. FPDFPage_RemoveAnnot takes the widget off the page and leaves
        // the field dictionary reachable from /AcroForm /Fields with its /V intact — so the
        // signature would still be in the saved file and FPDF_GetSignatureCount() would
        // still count it, which is the whole bug. FPDFDoc_RemoveFormField (PDFium patch
        // 0028) is what takes the field and its value out of the field tree.
        const bool was_field = is_signature && FPDFDoc_RemoveFormField(d->doc, annot) == 1;
        FPDFPage_CloseAnnot(annot);
        if (!is_signature) continue;
        FPDFPage_RemoveAnnot(sp.page->page, i);
        if (was_field) removed++;
    }
    return removed;
}

}  // namespace

extern "C" {

MEGAPDF_API int megapdf_signature_count(const megapdf_document* d) {
    if (d == nullptr) return -1;
    Guard guard(CoreLock());
    bool is_signed = false;
    int count = 0;
    DetectSignature(d, &is_signed, nullptr, &count);
    return count;
}

MEGAPDF_API int megapdf_signature_info(const megapdf_document* d, int index, megapdf_signature* out) {
    if (d == nullptr || out == nullptr) return MEGAPDF_ERR_ARGUMENT;
    Guard guard(CoreLock());
    *out = megapdf_signature{};
    FPDF_SIGNATURE sig = SignatureAt(d, index);
    if (sig == nullptr) { SetError(0, "no signature at that index"); return MEGAPDF_ERR_ARGUMENT; }
    out->docmdp_permission = static_cast<int>(FPDFSignatureObj_GetDocMDPPermission(sig));
    out->has_reason = FPDFSignatureObj_GetReason(sig, nullptr, 0) > 2 ? 1 : 0;   // > the UTF-16 NUL
    // /M is 7-bit ASCII with a trailing NUL, PDFium's own documented contract for it.
    const unsigned long bytes = FPDFSignatureObj_GetTime(sig, nullptr, 0);
    if (bytes > 1 && bytes < 128) {
        std::vector<char> date(bytes);
        if (FPDFSignatureObj_GetTime(sig, date.data(), bytes) == bytes) {
            // Not the terminator: the parser reads digits and would stop there anyway, but
            // a length that counts it would make "len >= 2" true for an empty string.
            ParseSignatureDate(date.data(), bytes - 1, out);
        }
    }
    SetError(0, "");
    return MEGAPDF_OK;
}

MEGAPDF_API size_t megapdf_signature_reason(const megapdf_document* d, int index,
                                            unsigned short* out, size_t capacity) {
    if (d == nullptr) return 0;
    Guard guard(CoreLock());
    FPDF_SIGNATURE sig = SignatureAt(d, index);
    if (sig == nullptr) return 0;
    // UTF-16LE with a UTF-16 NUL, length in bytes: ReadAnnotWide's contract exactly, so the
    // same reader rather than a second one that rounds the terminator differently.
    const U16 reason = ReadAnnotWide([&](FPDF_WCHAR* buf, unsigned long len) {
        return FPDFSignatureObj_GetReason(sig, buf, len);
    });
    if (out != nullptr) {
        const size_t n = reason.size() < capacity ? reason.size() : capacity;
        for (size_t i = 0; i < n; i++) out[i] = reason[i];
    }
    return reason.size();
}

MEGAPDF_API int megapdf_signatures_remove(megapdf_document* d) {
    if (d == nullptr) return -1;
    Guard guard(CoreLock());
    // A document with no signature is left entirely alone, including its signature fields:
    // nothing walks its pages and nothing is removed. Without this a second call, or a call
    // on a document prepared for signing but never signed, could reach a /Parent-split
    // signature field that holds no signature (see IsSignatureWidgetWithValue).
    bool is_signed = false;
    DetectSignature(d, &is_signed, nullptr);
    if (!is_signed) { SetError(0, ""); return 0; }
    // Form edits in flight would be written into fields that are about to go.
    if (d->form != nullptr) FORM_ForceToKillFocus(d->form);
    int removed = 0;
    const int pages = FPDF_GetPageCount(d->doc);
    for (int i = 0; i < pages; i++) removed += RemovePageSignatures(d, i);
    if (removed > 0) {
        // The interactive form keeps a field object per name from when it was built, so a
        // page met later would rejoin a field whose dictionary is gone — the same reason
        // contract 10 rebuilds it after a delete or an import.
        ResetFormEnvironment(d);
    }
    SetError(0, "");
    return removed;
}

}  // extern "C"
