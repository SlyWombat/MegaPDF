package com.megapdf.engine

import android.graphics.Bitmap
import java.io.OutputStream

/**
 * Raw JNI surface (see src/main/cpp/engine.cpp). Handles are native pointers.
 * Never call directly from app code — [PdfEngine] owns the single engine thread
 * these must run on (PDFium is not thread-safe).
 */
internal object PdfiumNative {
    init {
        System.loadLibrary("megapdf_engine")
    }

    external fun nativeInit()
    /** [passwordUtf8] is NUL-terminated UTF-8, as for the security saves below (#131). */
    external fun nativeOpen(bytes: ByteArray, passwordUtf8: ByteArray?): Long
    external fun nativeOpenLike(like: Long, bytes: ByteArray): Long
    /** Takes ownership of [fd] (#147): the core closes it with the document, or at once if the open fails. */
    external fun nativeOpenFd(fd: Int, passwordUtf8: ByteArray?): Long
    /** [pathUtf8] is NUL-terminated UTF-8, like the password (#147). */
    external fun nativeOpenFile(pathUtf8: ByteArray, passwordUtf8: ByteArray?): Long
    external fun nativeOpenFileLike(like: Long, pathUtf8: ByteArray): Long
    external fun nativeReadsFd(handle: Long, fd: Int): Boolean
    external fun nativeReadFromCopy(handle: Long, pathUtf8: ByteArray): Int
    external fun nativeLastError(): Int
    external fun nativeCloseDocument(handle: Long)
    external fun nativePageCount(handle: Long): Int
    /**
     * megapdf_document_flags() (#457): MEGAPDF_DOC_* bits — facts about the document as a
     * whole, read once at open the same way [nativePageCount] and [nativeSecurityInfo] are.
     */
    external fun nativeDocumentFlags(handle: Long): Int
    /**
     * megapdf_signatures_remove() (#576): removes every digital signature from the
     * in-memory document, on the person's explicit say-so before a save that would leave it
     * invalid anyway — the same engine call Windows and the Avalonia desktops already make.
     * Returns the number of signatures removed; callers re-read [nativeDocumentFlags]
     * afterwards rather than trusting this count alone.
     */
    external fun nativeRemoveDigitalSignatures(handle: Long): Int
    external fun nativeOpenPage(handle: Long, index: Int): Long
    external fun nativeClosePage(handle: Long)
    external fun nativePageWidth(handle: Long): Double
    external fun nativePageHeight(handle: Long): Double
    /** [tintFlags] is [PageTint.renderFlag] — 0, MEGAPDF_RENDER_SEPIA or MEGAPDF_RENDER_NIGHT (#513). */
    external fun nativeRenderPage(handle: Long, bitmap: Bitmap, tintFlags: Int): Boolean
    external fun nativeRenderSize(idealWidth: Double, idealHeight: Double): IntArray
    external fun nativeSave(handle: Long, out: OutputStream): Boolean

    // Document security (#131). Passwords go over as NUL-terminated UTF-8 bytes; the
    // saves return the core's status (-6 when the document's security forbids it).
    external fun nativeSecurityInfo(handle: Long): IntArray
    external fun nativeSaveWithSecurity(
        handle: Long, out: OutputStream, userUtf8: ByteArray, ownerUtf8: ByteArray?, permissions: Int,
    ): Int
    external fun nativeSaveWithoutSecurity(handle: Long, out: OutputStream): Int

    /** megapdf_flatten_all_for_print (#682): the core's status. Changes the document it is given. */
    external fun nativeFlattenForPrint(handle: Long): Int

    /** #558: the person chose to go on past an advisory permission. For this open only. */
    external fun nativeSecurityOverride(handle: Long, allow: Boolean)

    // Checkbox surface (#15). Packed arrays keep the JNI boundary simple:
    // form fields are [type, checked, l, b, r, t] per field; squares and annot
    // rects are [l, b, r, t] each, all in PDF points, bottom-left origin.
    /** [type, checked, l, b, r, t, flags, maxLength] per field since #712 (flags are `MEGAPDF_FIELD_FLAG_*`). */
    external fun nativeFormFieldsPacked(handle: Long): DoubleArray
    external fun nativeClickAt(handle: Long, x: Double, y: Double)
    /** Current values of the text fields (type 1 in the packed array), in the same order (#701). */
    external fun nativeFormTextValues(handle: Long): Array<String>
    external fun nativeFormSetText(handle: Long, x: Double, y: Double, value: String): Boolean
    // Text selection (#710, contract 11): an opaque snapshot handle; see SelectableText.
    external fun nativeSelectableLoad(handle: Long): Long
    external fun nativeSelectableFree(selectable: Long)
    external fun nativeSelectableLength(selectable: Long): Int
    external fun nativeSelectableCaretAt(selectable: Long, x: Double, y: Double, tolerance: Double): Int
    /** [start, end] of the word (kind 0) or line (kind 1) at the point, or empty. */
    external fun nativeSelectableRangeAt(selectable: Long, x: Double, y: Double, tolerance: Double, kind: Int): IntArray
    external fun nativeSelectableText(selectable: Long, start: Int, end: Int): String
    external fun nativeSelectableRects(selectable: Long, start: Int, end: Int): DoubleArray
    external fun nativeDetectSquaresPacked(handle: Long): DoubleArray
    external fun nativeAddCheckMark(
        handle: Long, l: Double, b: Double, r: Double, t: Double, id: String,
    ): Boolean
    external fun nativeAnnotIds(handle: Long): Array<String>
    external fun nativeAnnotRectsPacked(handle: Long): DoubleArray
    external fun nativeRemoveAnnot(handle: Long, index: Int): Boolean

    // Signature stamps (#17). Pixels are ARGB ints; readback returns
    // [width, height, argb...] at native image resolution, or null.
    external fun nativeAddImageStamp(
        handle: Long, pixels: IntArray, pixelWidth: Int, pixelHeight: Int,
        l: Double, b: Double, r: Double, t: Double, id: String,
    ): Boolean
    external fun nativeGetStampImagePacked(handle: Long, annotIndex: Int): IntArray?

    // Added text (#34). A text box is a page text object carrying the
    // "MegaPDFTextBox" mark plus "id" and "font" params — the desktop's
    // representation, addressed by id because page-object indices shift. Ids,
    // texts, faces and [l, b, r, t, fontSize] arrive as four aligned arrays.
    external fun nativeAddTextBox(
        handle: Long, text: String, fontName: String, fontSize: Double,
        x: Double, y: Double, id: String,
    ): Boolean
    external fun nativeTextBoxIds(handle: Long): Array<String>
    external fun nativeTextBoxTexts(handle: Long): Array<String>
    external fun nativeTextBoxFonts(handle: Long): Array<String>
    external fun nativeTextBoxRectsPacked(handle: Long): DoubleArray
    external fun nativeMoveTextBox(handle: Long, id: String, x: Double, y: Double): Boolean
    external fun nativeRemoveTextBox(handle: Long, id: String): Boolean

    // Whiteouts (#3, contract 5): a filled white path covering what was there — page
    // content, not an annotation, and with no id of its own, so it is addressed by object
    // index like a body-text run. There is no native move or remove: removing one is the
    // generic nativeDetachObject/nativeRestoreObject pair above, and a move is a detach
    // plus a fresh nativeAddWhiteout, the same way a signature's move already works.
    external fun nativeAddWhiteout(handle: Long, left: Double, bottom: Double, right: Double, top: Double): Int
    external fun nativeWhiteoutsPacked(handle: Long): DoubleArray

    // Text search (#26). Case-insensitive literal substring; packed
    // [rectCount, l, b, r, t...] per match, PDF points, bottom-left origin.
    external fun nativeSearchPagePacked(handle: Long, query: String): DoubleArray

    // ---- The document's own text (#114) ----------------------------------
    external fun nativeTextRunsPacked(handle: Long): DoubleArray
    external fun nativeTextRunStrings(handle: Long): Array<String>
    external fun nativeSetText(handle: Long, objectIndex: Int, text: String): LongArray
    external fun nativeDetachObject(handle: Long, objectIndex: Int): Long
    external fun nativeRestoreObject(handle: Long, detached: Long, objectIndex: Int): Boolean
    external fun nativeRestoreOriginal(handle: Long, original: Long, objectIndex: Int): Boolean
    // A line at once, with the hidden copies drawn under its runs (#136).
    external fun nativeSetLineText(handle: Long, objectIndices: IntArray, text: String): LongArray
    external fun nativeDetachTextRuns(handle: Long, objectIndices: IntArray): Long
    external fun nativeRestoreDetached(handle: Long, detached: Long): Boolean
    external fun nativeDiscardDetached(detached: Long)
    external fun nativeTextEditable(handle: Long, objectIndex: Int): Int
    // The layout guard's reason (#128): [status, editable, cause, where, changedPixels, totalPixels, maxShiftPt].
    external fun nativeTextEditableReason(handle: Long, objectIndex: Int): DoubleArray
    external fun nativeLastLayoutVerdict(): DoubleArray
    external fun nativePageRegenerationVerdict(handle: Long): DoubleArray

    // The page check started early and run off the engine thread (#145). These are the only
    // calls made from another thread: the core serialises them, and PdfDocument keeps the
    // document open until the check has returned. Status [0] may be ERR_CANCELLED or ERR_NOT_JUDGED.
    external fun nativeCancelNew(): Long
    external fun nativeCancelRaise(cancel: Long)
    external fun nativeCancelFree(cancel: Long)
    external fun nativePageRegenerationVerdictCancellable(handle: Long, cancel: Long): DoubleArray
    external fun nativePageRegenerationVerdictCached(handle: Long): DoubleArray

    // Contract 8: redaction (#173). Marks are the core's own and never reach the file, so
    // nothing here changes the page. Rectangles are PDF points, bottom-left origin.
    external fun nativeMarkForRedaction(
        handle: Long, left: Double, bottom: Double, right: Double, top: Double,
    ): Int
    /**
     * NOT count-then-fill: this MAKES the marks, one per line, and returns their ids —
     * empty when the selection covered no text (#329: undo has to be able to name them).
     */
    external fun nativeMarkTextForRedaction(
        handle: Long, left: Double, bottom: Double, right: Double, top: Double,
    ): IntArray
    /** [id, l, b, r, t] per mark. */
    external fun nativeRedactionMarksPacked(handle: Long): DoubleArray
    external fun nativeMoveRedactionMark(
        handle: Long, markId: Int, left: Double, bottom: Double, right: Double, top: Double,
    ): Boolean
    external fun nativeRemoveRedactionMark(handle: Long, markId: Int)
    external fun nativeRedactionMarkCount(handle: Long): Int
    external fun nativeClearRedactionMarks(handle: Long)
    /** [status, 19 counts, refusalCount, (pageIndex, reason) per refusal]. */
    external fun nativeApplyRedactions(handle: Long): IntArray
    external fun nativeRedactionPoisoned(handle: Long): Boolean

    // Contract 9 (#142, #353, #386): document structure and the text/Markdown writers over
    // it. nativeWriteText loads and frees its own structure internally (megapdf_write_text.cpp),
    // so nativeStructureLoad/nativeStructureFree exist only for a future feature that reads
    // contract 9's blocks directly — bound now because megapdf_core.h exposes the pair.
    external fun nativeStructureLoad(handle: Long, firstPage: Int, pageCount: Int, flags: Int): Long
    external fun nativeStructureFree(handle: Long)

    /**
     * megapdf_write_text(): [format] is [WRITE_FORMAT_TEXT] or [WRITE_FORMAT_MARKDOWN].
     * [options] is packed [keepLines, pageBreak, keepFurniture, fields, heuristicOnly]
     * (megapdf_write_options's own fields, each 0/1 except pageBreak/fields, contract 9's own
     * small enums); null asks for the writer's own defaults. Returns the count of pages in the
     * range that had a text layer, or a negative MEGAPDF_ERR_* status.
     */
    external fun nativeWriteText(
        handle: Long, firstPage: Int, pageCount: Int, format: Int, options: IntArray?, out: OutputStream,
    ): Int

    /**
     * megapdf_write_text_recognised() (#683): [nativeWriteText] with what the device read from the
     * scanned pages. [linePages], [lineTexts] and [lineBoxes] (left, bottom, right, top; four a
     * line) are parallel, all null when nothing was read. [status, page...]: the pages that are
     * still only a picture.
     */
    external fun nativeWriteTextRecognised(
        handle: Long, firstPage: Int, pageCount: Int, format: Int, options: IntArray?,
        linePages: IntArray?, lineTexts: Array<String>?, lineBoxes: DoubleArray?, out: OutputStream,
    ): IntArray?

    // Contract 10: page tools (#174). Rotate, delete, restore, move, insert a blank page,
    // combine pages in from another file, extract pages to a new one. Page indices are 0-based
    // like [nativeOpenPage]'s, and every call answers the core's own status — [STATUS_FIELDS],
    // [STATUS_RESTRICTED] and the rest — because what the app owes the user is *which* refusal
    // this was, not that something failed.
    external fun nativePageIndex(handle: Long): Int
    external fun nativePageRotation(handle: Long, page: Int): Int
    external fun nativePageRotate(handle: Long, page: Int, quarterTurns: Int): Int
    /** [status, removedPage]; the second is 0 without [keep], and 0 whenever the delete failed. */
    external fun nativePageDelete(handle: Long, page: Int, keep: Boolean): LongArray?
    external fun nativePageRestore(handle: Long, removed: Long, at: Int): Int
    external fun nativeDiscardRemovedPage(removed: Long)
    external fun nativePageMove(handle: Long, from: Int, to: Int): Int
    external fun nativePageInsertBlank(handle: Long, at: Int, width: Double, height: Double): Int
    /** [status, imported]; [pages] null means every page of the other file. */
    external fun nativePagesImport(
        handle: Long, pathUtf8: ByteArray, unlockUtf8: ByteArray?, pages: IntArray?, insertAt: Int,
    ): IntArray?
    /** [pages] null means every page; [cancel] is a flag handle from [nativeCancelNew], or 0. */
    external fun nativePagesExtract(
        handle: Long, pages: IntArray?, outPathUtf8: ByteArray, cancel: Long,
    ): Int

    /** [status, considered, replaced]. `cancel` is a megapdf_cancel handle or 0 (#593). */
    external fun nativeShrinkImages(handle: Long, cancel: Long, callbacks: ShrinkCallbacks): IntArray

    // megapdf_write_options.format (megapdf_core.h, #386).
    const val WRITE_FORMAT_TEXT = 0
    const val WRITE_FORMAT_MARKDOWN = 1

    // megapdf_page_break (megapdf_core.h): how pages are separated in a text/Markdown export.
    const val PAGE_BREAK_FORM_FEED = 0
    const val PAGE_BREAK_MARKER = 1
    const val PAGE_BREAK_NONE = 2

    // megapdf_write_fields (megapdf_core.h): which FIELD blocks a text/Markdown export includes.
    const val WRITE_FIELDS_FILLED = 0
    const val WRITE_FIELDS_ALL = 1
    const val WRITE_FIELDS_NONE = 2

    // Flags for nativeStructureLoad (megapdf_core.h's MEGAPDF_STRUCTURE_* enum).
    const val STRUCTURE_DEFAULT = 0
    const val STRUCTURE_HEURISTIC_ONLY = 1
    const val STRUCTURE_KEEP_FURNITURE = 2
    const val STRUCTURE_ALL_FIELDS = 4

    /** MEGAPDF_ERR_REDACT: the redaction removed nothing, or could not finish (#173). */
    const val STATUS_REDACT = -10

    // megapdf_status codes (megapdf_core.h) the page check returns (#145).
    const val STATUS_CANCELLED = -7
    const val STATUS_NOT_JUDGED = -8

    // The rest of megapdf_status, for the page tools (#174), which are the first calls on this
    // boundary whose refusals the app has to tell apart from one another.
    const val STATUS_OK = 0
    /** MEGAPDF_ERR_ARGUMENT: a bad index — or the last page of a document, which may not go. */
    const val STATUS_ARGUMENT = -1
    const val STATUS_PDFIUM = -2
    const val STATUS_MEMORY = -3
    /** MEGAPDF_ERR_RESTRICTED: this document's security does not allow it; its owner password would. */
    const val STATUS_RESTRICTED = -6
    /** MEGAPDF_ERR_FILE: a file could not be created, read or written. */
    const val STATUS_FILE = -9

    /**
     * MEGAPDF_ERR_FIELDS (#174, #452): the pages carry form fields in a /Parent hierarchy the
     * copy cannot carry across — a widget whose name, type or value lives on a parent field
     * dictionary, as LiveCycle and most authoring tools write them. About 0.8% of a real
     * corpus. The refusal is deliberate and whole: nothing is changed, because the alternative
     * is a document whose fields silently lost their names.
     */
    const val STATUS_FIELDS = -11

    // FPDF_GetLastError codes (fpdfview.h).
    const val ERR_PASSWORD = 4
    /** FPDF_ERR_SECURITY: a security handler PDFium does not support (#131). */
    const val ERR_SECURITY = 6
    /** FPDF_ERR_FILE: the file could not be opened or read. */
    const val ERR_FILE = 2
    /** MEGAPDF_OPEN_ERR_TOO_LARGE: past what the platform can address (#147); not reachable on 64-bit Android. */
    const val ERR_TOO_LARGE = 100

    /**
     * MEGAPDF_DOC_DYNAMIC_XFA (megapdf_core.h, #456/#457): the document is dynamic XFA — its
     * AcroForm needs Acrobat's XFA engine to render, which PDFium does not implement, so the
     * only page content there is is Adobe's own "please wait, install Adobe Reader" placeholder.
     * Never set for a hybrid-XFA document (CRA's, Service Canada's and most of IRCC's own
     * fillable forms), whose static content is the real, complete form.
     */
    const val DOC_DYNAMIC_XFA = 1

    /**
     * MEGAPDF_DOC_SIGNED (megapdf_core.h, #476/#481): the document carries an existing digital
     * signature (FPDF_GetSignatureCount() > 0) — a fact about the document as opened, not a
     * verdict on the signature's cryptographic validity. It exists because MegaPDF's save
     * re-serialises the whole file, which always invalidates a signature's `/ByteRange`
     * (measured 33/33 on real GPO documents in #476), so the app warns before overwriting the
     * signed original rather than on open.
     */
    const val DOC_SIGNED = 1 shl 1

    /**
     * MEGAPDF_DOC_SIGNED_CERTIFICATION (megapdf_core.h, #476/#481): at least one of the
     * document's signatures is a certification (`/DocMDP`) signature, which can forbid
     * modification outright rather than merely being invalidated by one — always accompanied
     * by [DOC_SIGNED]. Every one of #476's 33 real corpus documents set this bit (DocMDP
     * permission 1, "no changes allowed"), so it is the wording the app should expect to show
     * most often, not the edge case.
     */
    const val DOC_SIGNED_CERTIFICATION = 1 shl 2
}
