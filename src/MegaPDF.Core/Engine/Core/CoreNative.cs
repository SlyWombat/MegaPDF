using System.Runtime.InteropServices;

namespace MegaPDF.Core.Engine.Core;

/// <summary>
/// P/Invoke surface over the shared engine core (`core/megapdf_core.h`, ADR-003):
/// the one implementation of the policy that used to be written per platform.
/// The library is `megapdf_core.dll` on Windows and `libmegapdf_core.dylib` on
/// macOS, built by tools/build-core.* and copied next to pdfium by the Core
/// project.
///
/// The core owns documents: <see cref="megapdf_open"/> copies the bytes and
/// initialises the form-fill environment, pages come from
/// <see cref="megapdf_load_page"/>, and the core serialises every call on its own
/// mutex. Since #112 every contract lives there; the desktop engine makes no
/// PDFium call of its own.
///
/// Buffers are caller-owned, count-then-fill, so the marshalling here is
/// deliberately boring.
/// </summary>
internal static class CoreNative
{
    private const string Dll = "megapdf_core";

    /// <summary>A rectangle in PDF points, bottom-left origin, crop-relative (the core's convention).</summary>
    [StructLayout(LayoutKind.Sequential)]
    public struct Rect
    {
        public double Left;
        public double Bottom;
        public double Right;
        public double Top;
    }

    // Errors ---------------------------------------------------------------

    /// <summary>PDFium's FPDF_GetLastError() for the last failed open on this thread.</summary>
    [DllImport(Dll)]
    public static extern uint megapdf_last_error();

    [DllImport(Dll)]
    private static extern IntPtr megapdf_last_error_message();

    public static string LastErrorMessage() => Marshal.PtrToStringUTF8(megapdf_last_error_message()) ?? "";

    // Documents ------------------------------------------------------------

    /// <summary>
    /// <see cref="megapdf_last_error"/> when a file is past what the platform can address
    /// through PDFium's custom file access — 4 GiB on Windows, no limit elsewhere (#147).
    /// </summary>
    public const uint OpenErrTooLarge = 100;

    /// <summary>
    /// <see cref="megapdf_last_error"/> when a failed open's bytes are the BEGINNING of a PDF
    /// rather than something that is not a PDF: a %PDF- header, and either a linearization
    /// dictionary declaring more bytes than the file holds or no %%EOF near its end. PDFium
    /// reports FPDF_ERR_FORMAT for this and for genuine rubbish alike, and the two have
    /// different fixes — this one's is to fetch the file again (#665). A caller that does not
    /// care may treat it as FPDF_ERR_FORMAT; it is only ever returned where that would have
    /// been.
    /// </summary>
    public const uint OpenErrIncomplete = 102;

    /// <summary>Opens a document from memory; the core copies the bytes. Zero on failure.</summary>
    [DllImport(Dll)]
    public static extern unsafe IntPtr megapdf_open(byte* bytes, nuint length,
        [MarshalAs(UnmanagedType.LPUTF8Str)] string? password);

    /// <summary>
    /// Opens a document from its file, read on demand (#147, #148): the core keeps the file
    /// open and PDFium reads the parts it needs through it, so nothing holds a copy of the
    /// document and its size stops being a limit. Zero on failure.
    /// </summary>
    [DllImport(Dll)]
    public static extern IntPtr megapdf_open_file([MarshalAs(UnmanagedType.LPUTF8Str)] string path,
        [MarshalAs(UnmanagedType.LPUTF8Str)] string? password);

    /// <summary>Opens bytes with the credentials <paramref name="like"/> was opened with (#132). Zero on failure.</summary>
    [DllImport(Dll)]
    public static extern unsafe IntPtr megapdf_open_like(IntPtr like, byte* bytes, nuint length);

    /// <summary><see cref="megapdf_open_file"/> with the credentials <paramref name="like"/> was opened with (#132).</summary>
    [DllImport(Dll)]
    public static extern IntPtr megapdf_open_file_like(IntPtr like,
        [MarshalAs(UnmanagedType.LPUTF8Str)] string path);

    [DllImport(Dll)]
    public static extern void megapdf_close(IntPtr document);

    /// <summary>1 when the document reads the file at <paramref name="path"/> — the same file, not the same name (#147).</summary>
    [DllImport(Dll)]
    public static extern int megapdf_reads_file(IntPtr document, [MarshalAs(UnmanagedType.LPUTF8Str)] string path);

    /// <summary>
    /// Moves the document onto a private copy of the file it reads, created at
    /// <paramref name="copyPath"/> and unnamed at once, so that file can be written in place
    /// (#147). MEGAPDF_OK (0), or MEGAPDF_ERR_FILE (-9) with the document still on its file.
    /// </summary>
    [DllImport(Dll)]
    public static extern int megapdf_read_from_copy(IntPtr document, [MarshalAs(UnmanagedType.LPUTF8Str)] string copyPath);

    [DllImport(Dll)]
    public static extern int megapdf_page_count(IntPtr document);

    /// <summary>
    /// MEGAPDF_DOC_* bits (megapdf_core.h) describing the document as a whole — available
    /// right after <see cref="megapdf_open_file"/>/<see cref="megapdf_open"/>, cheap enough
    /// to call every open (#457).
    /// </summary>
    [DllImport(Dll)]
    public static extern uint megapdf_document_flags(IntPtr document);

    /// <summary>
    /// The document is dynamic XFA (#456, #457): its AcroForm's `/XFA` entry needs
    /// rendering and the only page content PDFium can draw is Adobe's own "please wait,
    /// install Adobe Reader" placeholder — there is no real form here for MegaPDF to fill.
    /// A hybrid-XFA document (CRA, Service Canada, most of IRCC), an ordinary AcroForm, or
    /// a document with no form at all never sets this bit. See megapdf_core.h for the
    /// detection rule.
    /// </summary>
    public const uint DocFlagDynamicXfa = 1u << 0;

    /// <summary>
    /// The document carries an existing digital signature (#476, #481): PDFium's
    /// FPDF_GetSignatureCount() is greater than zero. Not a verdict on cryptographic
    /// validity — only that a `/Sig` is present. It exists because `megapdf_save()`
    /// cannot preserve one: the whole-file rewrite behind it invalidates every signature's
    /// `/ByteRange`, measured 33/33 against a real signed corpus (#476). See
    /// <see cref="DocFlagSignedCertification"/> for the stronger, separate fact.
    /// </summary>
    public const uint DocFlagSigned = 1u << 1;

    /// <summary>
    /// At least one of the document's signatures is a certification signature carrying a
    /// `/DocMDP` transform, rather than an ordinary approval signature. Always accompanied
    /// by <see cref="DocFlagSigned"/>. A `/DocMDP` permission of 1 ("no changes") means the
    /// document's own author declared it closed to modification outright — not merely that
    /// a save would invalidate the signature. Measured 33/33 permission-1 certification
    /// across #476's real corpus, so on real-world documents this, not the plain
    /// <see cref="DocFlagSigned"/> case, is what fires.
    /// </summary>
    public const uint DocFlagSignedCertification = 1u << 2;

    // Digital signatures (#576) --------------------------------------------

    /// <summary>
    /// megapdf_signature: all ints, so one layout on every platform. The signing time is
    /// components rather than a formatted string because a date shown to a person is
    /// formatted in their language, which is the app's job; the fields are the signer's own
    /// stated local time, with <c>utc_offset_minutes</c> their stated offset, unconverted.
    /// Every field is 0 when the signature records no date.
    /// </summary>
    [StructLayout(LayoutKind.Sequential)]
    public struct megapdf_signature
    {
        public int docmdp_permission;
        public int year;
        public int month;
        public int day;
        public int hour;
        public int minute;
        public int second;
        public int utc_offset_minutes;
        public int has_reason;
    }

    /// <summary>
    /// How many digital signatures the document carries — 0 exactly when
    /// <see cref="DocFlagSigned"/> is clear, because both are counted from the same
    /// population: a signature *field* with no signature in it does not count (#576 fixes
    /// that false positive, measured in #476 §5b).
    /// </summary>
    [DllImport(Dll)]
    public static extern int megapdf_signature_count(IntPtr document);

    [DllImport(Dll)]
    public static extern int megapdf_signature_info(IntPtr document, int index, out megapdf_signature signature);

    /// <summary>UTF-16 code units, no terminator, count-then-fill.</summary>
    [DllImport(Dll)]
    public static extern nuint megapdf_signature_reason(IntPtr document, int index,
        [Out] ushort[]? outUnits, nuint capacity);

    /// <summary>
    /// The signature's <c>/Reason</c>, or "" when it records none — count-then-fill, as
    /// <see cref="StampId"/> does it.
    /// </summary>
    public static string SignatureReason(IntPtr document, int index)
    {
        var n = (int)megapdf_signature_reason(document, index, null, 0);
        if (n <= 0)
            return "";
        var units = new ushort[n];
        megapdf_signature_reason(document, index, units, (nuint)n);
        return new string(System.Runtime.InteropServices.MemoryMarshal.Cast<ushort, char>(units));
    }

    /// <summary>
    /// Removes every digital signature from the open document, in memory, and answers how
    /// many went. Only when the person asked: a save does not call it, and keeping the
    /// signature behaves exactly as before (#576).
    /// </summary>
    [DllImport(Dll)]
    public static extern int megapdf_signatures_remove(IntPtr document);

    // Pages ----------------------------------------------------------------

    [DllImport(Dll)]
    public static extern IntPtr megapdf_load_page(IntPtr document, int index);

    [DllImport(Dll)]
    public static extern void megapdf_close_page(IntPtr page);

    /// <summary>
    /// The page's index in its document *as it is numbered now* (contract 10): an open handle's
    /// index follows its page through a delete, a move or an import, and a handle whose page was
    /// deleted answers -1 from then on and still renders. -1 also for a NULL handle.
    /// </summary>
    [DllImport(Dll)]
    public static extern int megapdf_page_index(IntPtr page);

    [DllImport(Dll)]
    public static extern double megapdf_page_width(IntPtr page);

    [DllImport(Dll)]
    public static extern double megapdf_page_height(IntPtr page);

    /// <summary>The CropBox origin the core subtracts, in PDF user space.</summary>
    [DllImport(Dll)]
    public static extern void megapdf_page_crop_origin(IntPtr page, out double x, out double y);

    // Contracts ------------------------------------------------------------

    /// <summary>
    /// Drawn-checkbox candidates on a page (SDD §6.2 contract 2). Returns how many
    /// there are; fills up to <paramref name="capacity"/> of them into
    /// <paramref name="outRects"/>, which may be null when <paramref name="capacity"/> is 0.
    /// </summary>
    [DllImport(Dll)]
    public static extern nuint megapdf_detect_checkbox_squares(IntPtr page, [Out] Rect[]? outRects, nuint capacity);

    /// <summary>
    /// Text search (contract 1, #26). Returns the total number of doubles in the packed
    /// stream — per match: rect count, then (left, bottom, right, top) per rect — and
    /// fills up to <paramref name="capacity"/> of them.
    /// </summary>
    [DllImport(Dll)]
    public static extern nuint megapdf_search_page(IntPtr page,
        [MarshalAs(UnmanagedType.LPWStr)] string term, [Out] double[]? outDoubles, nuint capacity);

    // Contract 11: text selection (#710) --------------------------------------
    //
    // The snapshot is a SafeHandle so that a query in flight on one thread keeps it alive while
    // another disposes it: the marshaller holds a reference for the length of each call, and the
    // native free runs once the last one returns. The queries take no core lock (the snapshot
    // holds no PDFium state), so that is the only race there is.

    /// <summary>megapdf_selectable_caret_at's tolerance for "no limit": a page with text always answers.</summary>
    public const double SelectAnywhere = -1.0;

    /// <summary>megapdf_last_error() when a call refused a page whose document has closed (#551).</summary>
    public const uint LastErrClosed = 101;

    [DllImport(Dll)]
    public static extern SelectableHandle megapdf_selectable_load(IntPtr page);

    [DllImport(Dll)]
    public static extern void megapdf_selectable_free(IntPtr selectable);

    [DllImport(Dll)]
    public static extern int megapdf_selectable_length(SelectableHandle selectable);

    [DllImport(Dll)]
    public static extern int megapdf_selectable_caret_at(SelectableHandle selectable, double x, double y, double tolerance);

    [DllImport(Dll)]
    public static extern int megapdf_selectable_char_at(SelectableHandle selectable, double x, double y, double tolerance);

    [DllImport(Dll)]
    public static extern int megapdf_selectable_word_at(SelectableHandle selectable, double x, double y, double tolerance,
        out int start, out int end);

    [DllImport(Dll)]
    public static extern int megapdf_selectable_line_at(SelectableHandle selectable, double x, double y, double tolerance,
        out int start, out int end);

    /// <summary>UTF-16 code units, no terminator, count-then-fill.</summary>
    [DllImport(Dll)]
    public static extern nuint megapdf_selectable_text(SelectableHandle selectable, int start, int end,
        [Out] ushort[]? outUnits, nuint capacity);

    /// <summary>Crop-space rects, one per line touched; count-then-fill.</summary>
    [DllImport(Dll)]
    public static extern nuint megapdf_selectable_rects(SelectableHandle selectable, int start, int end,
        [Out] Rect[]? outRects, nuint capacity);

    /// <summary>A megapdf_selectable*, freed with megapdf_selectable_free.</summary>
    internal sealed class SelectableHandle : Microsoft.Win32.SafeHandles.SafeHandleZeroOrMinusOneIsInvalid
    {
        public SelectableHandle() : base(ownsHandle: true) { }

        protected override bool ReleaseHandle()
        {
            megapdf_selectable_free(handle);
            return true;
        }
    }

    // Contract 2: text runs and visual lines (#106) --------------------------

    /// <summary>One text object with visible text; bounds in crop space.</summary>
    [StructLayout(LayoutKind.Sequential)]
    public struct TextRun
    {
        public int ObjectIndex;
        public Rect Bounds;
        public double FontSize;
        public int IsTextBox;
    }

    public const uint TextAll = 0;
    public const uint TextBoxesOnly = 1;

    public const int TextRunText = 0;
    public const int TextRunFont = 1;
    public const int TextRunBoxId = 2;
    public const int TextRunBoxFont = 3;

    /// <summary>Reads a page's runs (lines on first use); the result outlives the page. Zero on failure.</summary>
    [DllImport(Dll)]
    public static extern IntPtr megapdf_text_load(IntPtr page, uint flags);

    [DllImport(Dll)]
    public static extern void megapdf_text_free(IntPtr text);

    [DllImport(Dll)]
    public static extern nuint megapdf_text_run_count(IntPtr text);

    [DllImport(Dll)]
    public static extern int megapdf_text_run_get(IntPtr text, nuint index, out TextRun run);

    /// <summary>UTF-16 code units, no terminator, count-then-fill.</summary>
    [DllImport(Dll)]
    public static extern nuint megapdf_text_run_string(IntPtr text, nuint index, int field, [Out] ushort[]? outUnits, nuint capacity);

    [DllImport(Dll)]
    public static extern nuint megapdf_text_line_count(IntPtr text);

    [DllImport(Dll)]
    public static extern int megapdf_text_line_get(IntPtr text, nuint index, out Rect bounds);

    [DllImport(Dll)]
    public static extern nuint megapdf_text_line_runs(IntPtr text, nuint index, [Out] nuint[]? outRunIndices, nuint capacity);

    /// <summary>A run's string field, decoded.</summary>
    public static string TextRunString(IntPtr text, nuint index, int field)
    {
        var n = (int)megapdf_text_run_string(text, index, field, null, 0);
        if (n == 0)
            return "";
        var units = new ushort[n];
        megapdf_text_run_string(text, index, field, units, (nuint)n);
        return new string(System.Runtime.InteropServices.MemoryMarshal.Cast<ushort, char>(units));
    }

    // Contract 3: AcroForm fields (#107) ------------------------------------

    public const int FieldOther = 0;
    public const int FieldText = 1;
    public const int FieldCheckbox = 2;
    public const int FieldRadio = 3;
    public const int FieldName = 0;
    public const int FieldValue = 1;

    [StructLayout(LayoutKind.Sequential)]
    public struct FormField
    {
        public int Kind;
        public int IsChecked;
        public Rect Bounds;
    }

    [DllImport(Dll)]
    public static extern IntPtr megapdf_form_fields_load(IntPtr page);

    [DllImport(Dll)]
    public static extern void megapdf_form_fields_free(IntPtr fields);

    [DllImport(Dll)]
    public static extern nuint megapdf_form_field_count(IntPtr fields);

    [DllImport(Dll)]
    public static extern int megapdf_form_field_get(IntPtr fields, nuint index, out FormField field);

    [DllImport(Dll)]
    public static extern nuint megapdf_form_field_string(IntPtr fields, nuint index, int which, [Out] ushort[]? outUnits, nuint capacity);

    /// <summary>A simulated click at (x, y) in crop space, focus released afterwards.</summary>
    [DllImport(Dll)]
    public static extern int megapdf_form_click(IntPtr page, double x, double y);

    /// <summary>Click, select all, replace the selection, release focus.</summary>
    [DllImport(Dll)]
    public static extern int megapdf_form_set_text(IntPtr page, double x, double y, [MarshalAs(UnmanagedType.LPWStr)] string value);

    /// <summary>Commits any in-progress field edit; call before serialising.</summary>
    [DllImport(Dll)]
    public static extern void megapdf_form_commit(IntPtr document);

    // Flags kept out of FormField, whose layout is mirrored by hand (#712).
    public const uint FieldFlagReadOnly = 0x1;
    public const uint FieldFlagMultiline = 0x2;
    public const uint FieldFlagComb = 0x4;
    public const uint FieldFlagMasked = 0x8;

    [DllImport(Dll)]
    public static extern uint megapdf_form_field_flags(IntPtr fields, nuint index);

    [DllImport(Dll)]
    public static extern int megapdf_form_field_max_length(IntPtr fields, nuint index);

    public static string FormFieldString(IntPtr fields, nuint index, int which)
    {
        var n = (int)megapdf_form_field_string(fields, index, which, null, 0);
        if (n == 0)
            return "";
        var units = new ushort[n];
        megapdf_form_field_string(fields, index, which, units, (nuint)n);
        return new string(System.Runtime.InteropServices.MemoryMarshal.Cast<ushort, char>(units));
    }

    // Contract 4: stamps and MegaPDF_Id marks (#108) -------------------------

    public const int MarkCross = 0;
    public const int MarkCheck = 1;
    public const int MarkFilledSquare = 2;

    [StructLayout(LayoutKind.Sequential)]
    public struct Stamp
    {
        public int AnnotIndex;
        public Rect Bounds;
    }

    [DllImport(Dll)]
    public static extern int megapdf_add_check_mark(IntPtr page, ref Rect square, int style, [MarshalAs(UnmanagedType.LPWStr)] string id);

    [DllImport(Dll)]
    public static extern unsafe int megapdf_add_image_stamp(IntPtr page, byte* bgra, int width, int height, ref Rect bounds,
        [MarshalAs(UnmanagedType.LPWStr)] string id);

    [DllImport(Dll)]
    public static extern IntPtr megapdf_stamps_load(IntPtr page);

    [DllImport(Dll)]
    public static extern void megapdf_stamps_free(IntPtr stamps);

    [DllImport(Dll)]
    public static extern nuint megapdf_stamp_count(IntPtr stamps);

    [DllImport(Dll)]
    public static extern int megapdf_stamp_get(IntPtr stamps, nuint index, out Stamp stamp);

    [DllImport(Dll)]
    public static extern nuint megapdf_stamp_id(IntPtr stamps, nuint index, [Out] ushort[]? outUnits, nuint capacity);

    [DllImport(Dll)]
    public static extern IntPtr megapdf_stamp_image_load(IntPtr page, int annotIndex);

    [DllImport(Dll)]
    public static extern void megapdf_image_free(IntPtr image);

    [DllImport(Dll)]
    public static extern int megapdf_image_width(IntPtr image);

    [DllImport(Dll)]
    public static extern int megapdf_image_height(IntPtr image);

    [DllImport(Dll)]
    public static extern nuint megapdf_image_pixels(IntPtr image, [Out] byte[]? outBgra, nuint capacity);

    [DllImport(Dll)]
    public static extern int megapdf_remove_annotation(IntPtr page, int annotIndex);

    [DllImport(Dll)]
    public static extern int megapdf_remove_stamp(IntPtr page, [MarshalAs(UnmanagedType.LPWStr)] string id);

    [DllImport(Dll)]
    public static extern int megapdf_move_image_stamp(IntPtr page, [MarshalAs(UnmanagedType.LPWStr)] string id, ref Rect bounds);

    public static string StampId(IntPtr stamps, nuint index)
    {
        var n = (int)megapdf_stamp_id(stamps, index, null, 0);
        if (n == 0)
            return "";
        var units = new ushort[n];
        megapdf_stamp_id(stamps, index, units, (nuint)n);
        return new string(System.Runtime.InteropServices.MemoryMarshal.Cast<ushort, char>(units));
    }

    // Contract 5: whiteouts, text boxes and detached objects (#109) -----------

    [StructLayout(LayoutKind.Sequential)]
    public struct ObjectRect
    {
        public int ObjectIndex;
        public Rect Bounds;
    }

    // Contract 8: redaction (#173) ------------------------------------------
    //
    // Marks are the core's own and are never written to the file, so a document saved
    // with marks on it cannot carry them. The apps draw them in their overlay layer.

    [StructLayout(LayoutKind.Sequential)]
    public struct RedactionArea
    {
        public int MarkId;
        public Rect Bounds;
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct RedactOptions
    {
        public uint Colour;           // 0xRRGGBB; 0 is black, the default
        public int LeaveAreaBare;     // 1: draw no box at all
        public int KeepMetadata;      // 1: leave /Info and XMP alone
        public int KeepMatchingOutline;
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct RedactionRefusal
    {
        public int PageIndex;
        public int Reason;            // RedactReason*
        public Rect Area;
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct RedactionApplied
    {
        public int PageIndex;
        public Rect Marked;
        public Rect Affected;
    }

    /// <summary>megapdf_redaction_counts: what a completed apply removed.</summary>
    [StructLayout(LayoutKind.Sequential)]
    public struct RedactionCounts
    {
        public int Areas, Pages;
        public int Characters, TextRuns, PartialRuns, HiddenCopies;
        public int Images, InlineImages, SoftMasks;
        public int Paths, Shadings, FormXObjects;
        public int Annotations, FormFields, Links;
        public int OutlineEntries, StructureEntries, PageLabels;
        public int MetadataFields;
        public int Attachments;
        public int XfaForms;
    }

    public const int RedactReasonType3Font = 1;
    public const int RedactReasonFontCannotRedraw = 2;
    public const int RedactReasonLayout = 3;
    public const int RedactReasonSharedForm = 4;
    public const int RedactReasonImage = 5;
    public const int RedactReasonAnnotation = 6;
    public const int RedactReasonPdfium = 7;
    public const int RedactReasonXfaForm = 8;

    [DllImport(Dll)]
    public static extern int megapdf_redaction_mark(IntPtr page, ref Rect area, out int markId);

    [DllImport(Dll)]
    public static extern nuint megapdf_redaction_mark_text(IntPtr page, ref Rect selection,
        [Out] int[]? outMarkIds, nuint capacity);

    [DllImport(Dll)]
    public static extern nuint megapdf_redaction_marks(IntPtr page, [Out] RedactionArea[]? outAreas, nuint capacity);

    [DllImport(Dll)]
    public static extern int megapdf_redaction_move_mark(IntPtr page, int markId, ref Rect area);

    [DllImport(Dll)]
    public static extern int megapdf_redaction_remove_mark(IntPtr page, int markId);

    [DllImport(Dll)]
    public static extern nuint megapdf_redaction_mark_count(IntPtr document);

    [DllImport(Dll)]
    public static extern void megapdf_redaction_clear(IntPtr document);

    [DllImport(Dll)]
    public static extern int megapdf_redact_apply(IntPtr document, ref RedactOptions options, out IntPtr report);

    [DllImport(Dll)]
    public static extern void megapdf_redaction_report_free(IntPtr report);

    [DllImport(Dll)]
    public static extern int megapdf_redaction_report_counts(IntPtr report, out RedactionCounts counts);

    [DllImport(Dll)]
    public static extern nuint megapdf_redaction_refusals(IntPtr report, [Out] RedactionRefusal[]? outRefusals,
        nuint capacity);

    [DllImport(Dll)]
    public static extern nuint megapdf_redaction_applied_areas(IntPtr report, [Out] RedactionApplied[]? outAreas,
        nuint capacity);

    [DllImport(Dll)]
    private static extern nuint megapdf_redaction_refusal_message(IntPtr report, nuint index, byte[]? outBytes,
        nuint capacity);

    /// <summary>The refusal's English sentence — for logs and tests; the UI shows its own wording.</summary>
    public static string RefusalMessage(IntPtr report, nuint index)
    {
        var n = (int)megapdf_redaction_refusal_message(report, index, null, 0);
        if (n <= 1)
            return "";
        var bytes = new byte[n];
        megapdf_redaction_refusal_message(report, index, bytes, (nuint)n);
        return System.Text.Encoding.UTF8.GetString(bytes, 0, n - 1);
    }

    [DllImport(Dll)]
    public static extern int megapdf_redaction_poisoned(IntPtr document);

    [DllImport(Dll)]
    public static extern int megapdf_page_object_count(IntPtr page);

    [DllImport(Dll)]
    public static extern int megapdf_add_whiteout(IntPtr page, ref Rect bounds, out int objectIndex);

    [DllImport(Dll)]
    public static extern nuint megapdf_whiteouts(IntPtr page, [Out] ObjectRect[]? outRects, nuint capacity);

    [DllImport(Dll)]
    public static extern int megapdf_add_text_box(IntPtr page, int objectIndex, [MarshalAs(UnmanagedType.LPWStr)] string text,
        [MarshalAs(UnmanagedType.LPUTF8Str)] string fontName, double fontSize, double baselineX, double baselineY,
        [MarshalAs(UnmanagedType.LPWStr)] string id, out int outObjectIndex);

    [DllImport(Dll)]
    public static extern int megapdf_restyle_text_box(IntPtr page, int objectIndex, [MarshalAs(UnmanagedType.LPWStr)] string text,
        [MarshalAs(UnmanagedType.LPUTF8Str)] string fontName, double fontSize, double left, double bottom,
        [MarshalAs(UnmanagedType.LPWStr)] string id);

    [DllImport(Dll)]
    public static extern int megapdf_find_text_box(IntPtr page, [MarshalAs(UnmanagedType.LPWStr)] string id);

    [DllImport(Dll)]
    public static extern int megapdf_object_type(IntPtr page, int objectIndex);

    [DllImport(Dll)]
    public static extern int megapdf_object_bounds(IntPtr page, int objectIndex, out Rect bounds);

    [DllImport(Dll)]
    public static extern int megapdf_move_text_box(IntPtr page, int objectIndex, double left, double bottom);

    [DllImport(Dll)]
    public static extern int megapdf_remove_text_box(IntPtr page, [MarshalAs(UnmanagedType.LPWStr)] string id);

    /// <summary>Removes exactly one page object and keeps it alive for undo; the core owns it until restored, discarded or the document closes.</summary>
    [DllImport(Dll)]
    public static extern IntPtr megapdf_detach_object(IntPtr page, int objectIndex);

    /// <summary>Puts a one-object handle back at the index; consumes the handle on success. Refuses a handle holding more (#136).</summary>
    [DllImport(Dll)]
    public static extern int megapdf_restore_object(IntPtr page, IntPtr detached, int objectIndex);

    [DllImport(Dll)]
    public static extern void megapdf_discard_detached(IntPtr detached);

    /// <summary>
    /// Removes body text (a line or one run) with the hidden copies drawn under it (#136), all
    /// in one handle; <see cref="megapdf_restore_detached"/> puts everything back.
    /// </summary>
    [DllImport(Dll)]
    public static extern IntPtr megapdf_detach_text_runs(IntPtr page, int[] objectIndices, nuint count);

    /// <summary>Undoes whatever produced the handle, every object back at its own index; consumes it on success.</summary>
    [DllImport(Dll)]
    public static extern int megapdf_restore_detached(IntPtr page, IntPtr detached);

    [StructLayout(LayoutKind.Sequential)]
    public struct DetachedPart
    {
        public int ObjectIndex;
        public int CopyOf;
    }

    [DllImport(Dll)]
    public static extern nuint megapdf_detached_count(IntPtr detached);

    [DllImport(Dll)]
    public static extern int megapdf_detached_get(IntPtr detached, nuint index, out DetachedPart part);

    // Contract 6: save, flatten and images (#110) -----------------------------

    /// <summary>Receives one block of the serialised PDF; return 1 to continue, 0 to abort.</summary>
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    public delegate int WriteDelegate(IntPtr context, IntPtr data, nuint size);

    /// <summary>Commits form edits and writes the whole document (full rewrite, #97) through the callback.</summary>
    [DllImport(Dll)]
    public static extern int megapdf_save(IntPtr document, WriteDelegate write, IntPtr context);

    // Document security (#131) ------------------------------------------------

    /// <summary>megapdf_security: 32-bit permissions on every platform, so one layout.</summary>
    [StructLayout(LayoutKind.Sequential)]
    public struct megapdf_security
    {
        public int encrypted;
        public int revision;
        public uint permissions;
        public int full_access;
    }

    [DllImport(Dll)]
    public static extern int megapdf_security_info(IntPtr document, out megapdf_security security);

    /// <summary>
    /// The MEGAPDF_PERMIT_* bits this open acts on (#710): the file's own, every advisory bit after
    /// megapdf_security_override, or all of them for full access. 0 for a null document.
    /// </summary>
    [DllImport(Dll)]
    public static extern uint megapdf_permissions_in_effect(IntPtr document);

    /// <summary>A copy under new AES-256 security. MEGAPDF_ERR_RESTRICTED (-6) without full access.</summary>
    [DllImport(Dll)]
    public static extern int megapdf_save_with_security(IntPtr document,
        [MarshalAs(UnmanagedType.LPUTF8Str)] string? userPassword,
        [MarshalAs(UnmanagedType.LPUTF8Str)] string? ownerPassword,
        uint permissions, WriteDelegate write, IntPtr context);

    /// <summary>A copy with no security. MEGAPDF_ERR_RESTRICTED (-6) without full access.</summary>
    [DllImport(Dll)]
    public static extern int megapdf_save_without_security(IntPtr document, WriteDelegate write, IntPtr context);

    [DllImport(Dll)]
    public static extern int megapdf_flatten_all(IntPtr document);

    [StructLayout(LayoutKind.Sequential)]
    public struct ImageInfo
    {
        public int PageIndex;
        public int ObjectIndex;
        public int PixelWidth;
        public int PixelHeight;
        public double DisplayWidth;
        public double DisplayHeight;
        public long StoredBytes;
    }

    [DllImport(Dll)]
    public static extern IntPtr megapdf_images_load(IntPtr document);

    [DllImport(Dll)]
    public static extern void megapdf_images_free(IntPtr images);

    [DllImport(Dll)]
    public static extern nuint megapdf_image_count(IntPtr images);

    [DllImport(Dll)]
    public static extern int megapdf_image_get(IntPtr images, nuint index, out ImageInfo info);

    [DllImport(Dll)]
    public static extern IntPtr megapdf_render_image(IntPtr document, int pageIndex, int objectIndex, int width, int height);

    [DllImport(Dll)]
    public static extern unsafe int megapdf_replace_image_jpeg(IntPtr document, int pageIndex, int objectIndex, byte* jpeg, nuint length);

    // Contract 7: render policy (#111) -----------------------------------------

    public const uint RenderBgra = 0;
    public const uint RenderRgba = 1;

    /// <summary>
    /// Page colours (#509, contract 7): a tint bit ORed onto the byte order above, never a
    /// new parameter. Sepia multiplies the rendered page toward a warm paper white; Night
    /// inverts luminance and keeps hue — pictures included, which is the decision recorded
    /// on #168 and stated in the settings copy, not a defect. The two are alternatives: the
    /// core refuses both bits at once.
    /// </summary>
    public const uint RenderSepia = 2;
    public const uint RenderNight = 4;

    /// <summary>The aspect-preserving clamp of an ideal raster size (16,384 px a side, 32 MP).</summary>
    [DllImport(Dll)]
    public static extern void megapdf_render_size(double idealWidth, double idealHeight, out int width, out int height);

    [DllImport(Dll)]
    public static extern int megapdf_render_is_capped(double idealWidth, double idealHeight);

    /// <summary>White ground, page content with annotations and LCD text, then live form values, into the caller's buffer.</summary>
    [DllImport(Dll)]
    public static extern unsafe int megapdf_render(IntPtr page, byte* buffer, int width, int height, int stride, uint flags);

    // Phase 3: body-text editing (#112) ---------------------------------------

    public const int ErrNoFont = -4;
    public const int ErrLayout = -5;
    public const int EditInPlace = 0;
    public const int EditSubstituted = 1;

    public const uint SetTextForceSubstitute = 1;

    /// <summary>
    /// Sets a run's text as a new object at the same index; the untouched original, with any
    /// hidden copy of the run (#136), is handed back through <paramref name="replaced"/> for a
    /// byte-identical undo with <see cref="megapdf_restore_detached"/> (#117).
    /// </summary>
    [DllImport(Dll)]
    public static extern int megapdf_set_text(IntPtr page, int objectIndex, [MarshalAs(UnmanagedType.LPWStr)] string text,
        uint flags, out int outcome, out IntPtr replaced);

    /// <summary>
    /// megapdf_set_text on the first index, the line's other runs removed and every run's hidden
    /// copies with them (#136), in one call and one handle.
    /// </summary>
    [DllImport(Dll)]
    public static extern int megapdf_set_line_text(IntPtr page, int[] objectIndices, nuint count,
        [MarshalAs(UnmanagedType.LPWStr)] string text, uint flags, out int outcome, out IntPtr replaced);

    [DllImport(Dll)]
    public static extern int megapdf_insert_text_run(IntPtr page, int objectIndex, [MarshalAs(UnmanagedType.LPWStr)] string text,
        [MarshalAs(UnmanagedType.LPUTF8Str)] string fontName, double fontSize, double left, double baseline);

    /// <summary>1 when rewriting the object's content stream keeps the page as it is, 0 when not (#118).</summary>
    [DllImport(Dll)]
    public static extern int megapdf_text_editable(IntPtr page, int objectIndex);

    /// <summary>megapdf_layout_verdict (#128): why the layout guard answered as it did.</summary>
    [StructLayout(LayoutKind.Sequential)]
    public struct megapdf_layout_verdict
    {
        public int editable;
        public int cause;
        public int where;
        public int changed_pixels;
        public int total_pixels;
        public double max_shift_pt;
    }

    /// <summary>megapdf_text_editable with its reason: 1, 0, or MEGAPDF_ERR_ARGUMENT (-1).</summary>
    [DllImport(Dll)]
    public static extern int megapdf_text_editable_reason(IntPtr page, int objectIndex, out megapdf_layout_verdict verdict);

    /// <summary>The verdict behind this thread's latest layout refusal; read straight after the refused call.</summary>
    [DllImport(Dll)]
    public static extern int megapdf_last_layout_verdict(out megapdf_layout_verdict verdict);

    /// <summary>Whether regenerating the page changes how it looks (#139): 1 no, 0 yes, or MEGAPDF_ERR_ARGUMENT (-1).</summary>
    [DllImport(Dll)]
    public static extern int megapdf_page_regeneration_verdict(IntPtr page, out megapdf_layout_verdict verdict);

    /// <summary>MEGAPDF_ERR_CANCELLED: a page check stopped early (#145).</summary>
    public const int ErrCancelled = -7;

    /// <summary>MEGAPDF_ERR_NOT_JUDGED: no cached page verdict yet (#145).</summary>
    public const int ErrNotJudged = -8;

    /// <summary>The page check with a cancel flag; lets other calls run between its stages (#145).</summary>
    [DllImport(Dll)]
    public static extern int megapdf_page_regeneration_verdict_cancellable(IntPtr page, IntPtr cancel, out megapdf_layout_verdict verdict);

    /// <summary>The cached page verdict: 1, 0, or MEGAPDF_ERR_NOT_JUDGED (#145).</summary>
    [DllImport(Dll)]
    public static extern int megapdf_page_regeneration_verdict_cached(IntPtr page, out megapdf_layout_verdict verdict);

    [DllImport(Dll)]
    public static extern IntPtr megapdf_cancel_new();

    /// <summary>Safe from any thread, at any time before the flag is freed.</summary>
    [DllImport(Dll)]
    public static extern void megapdf_cancel_raise(IntPtr cancel);

    [DllImport(Dll)]
    public static extern void megapdf_cancel_free(IntPtr cancel);

    [DllImport(Dll)]
    public static extern int megapdf_is_subset_font_name([MarshalAs(UnmanagedType.LPUTF8Str)] string baseName);

    [DllImport(Dll)]
    public static extern nuint megapdf_map_to_standard_font([MarshalAs(UnmanagedType.LPUTF8Str)] string originalName,
        [Out] byte[]? outName, nuint capacity);

    // Contract 9: document structure (#142, #353, #168) -----------------------
    //
    // Blocks in reading order over a page range; see megapdf_core.h's own header comment
    // for the source (heuristic vs. tagged, #358) and the coordinate/canonical-text rules.

    public const uint StructureDefault = 0;
    public const uint StructureHeuristicOnly = 1;
    public const uint StructureKeepFurniture = 2;
    public const uint StructureAllFields = 4;

    public const int BlockHeading = 1;
    public const int BlockParagraph = 2;
    public const int BlockListItem = 3;
    public const int BlockTableRow = 4;
    public const int BlockFigure = 5;
    public const int BlockPageImage = 6;
    public const int BlockFurniture = 7;
    public const int BlockField = 8;

    public const int StructureSourceHeuristic = 0;
    public const int StructureSourceTagged = 1;

    public const int SpanBold = 1;
    public const int SpanItalic = 2;
    public const int SpanMonospace = 4;
    public const int SpanCellStart = 8;
    public const int SpanLink = 16;

    public const int BlockText = 0;
    public const int BlockMarker = 1;
    public const int BlockAlt = 2;

    [StructLayout(LayoutKind.Sequential)]
    public struct Block
    {
        public int Kind;
        public int Level;
        public int Page;
        public Rect Bounds;
        public int ObjectIndex;
        public int Continues;
        public int Source;
        public int Confidence;
    }

    /// <summary>
    /// Mirror of <c>megapdf_block_image_info</c> (#677, #679): what a FIGURE or PAGE_IMAGE block's
    /// picture is. Seven ints, 28 bytes, in header order. It is its own struct, fetched by
    /// <see cref="megapdf_block_image"/>, so that <see cref="Block"/> never has to grow.
    /// <b>Any field added to the C struct must be added here in the same commit</b> — this is
    /// mirrored by hand and the core writes the whole C struct through the pointer, so a managed
    /// struct left shorter is overflowed, not truncated.
    /// </summary>
    [StructLayout(LayoutKind.Sequential)]
    public struct BlockImageInfo
    {
        public int Count;
        public int PixelWidth;
        public int PixelHeight;
        public int DpiHorizontal;
        public int DpiVertical;
        public int BitsPerPixel;
        public int Colorspace;
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct Span
    {
        public int Flags;
        public double FontSize;
        public double SizeRatio;
        public Rect Bounds;
        public int ObjectIndex;
    }

    /// <summary>Infers document structure over [firstPage, firstPage + pageCount). Zero on failure (also on cancellation).</summary>
    [DllImport(Dll)]
    public static extern IntPtr megapdf_structure_load(IntPtr document, int firstPage, int pageCount, uint flags, IntPtr cancel);

    [DllImport(Dll)]
    public static extern void megapdf_structure_free(IntPtr structure);

    /// <summary>The modal, character-count-weighted body font size over the loaded range.</summary>
    [DllImport(Dll)]
    public static extern double megapdf_structure_body_size(IntPtr structure);

    [DllImport(Dll)]
    public static extern int megapdf_structure_page_confidence(IntPtr structure, int page);

    [DllImport(Dll)]
    public static extern int megapdf_structure_page_source(IntPtr structure, int page);

    [DllImport(Dll)]
    public static extern nuint megapdf_block_count(IntPtr structure);

    [DllImport(Dll)]
    public static extern int megapdf_block_get(IntPtr structure, nuint index, out Block block);

    /// <summary>Fills <paramref name="info"/> for a FIGURE or PAGE_IMAGE block, zeroes it for any other kind; non-zero for a bad handle, index or NULL out.</summary>
    [DllImport(Dll)]
    public static extern int megapdf_block_image(IntPtr structure, nuint index, out BlockImageInfo info);

    /// <summary>UTF-16 code units, no terminator, count-then-fill.</summary>
    [DllImport(Dll)]
    public static extern nuint megapdf_block_string(IntPtr structure, nuint index, int which, [Out] ushort[]? outUnits, nuint capacity);

    [DllImport(Dll)]
    public static extern nuint megapdf_block_span_count(IntPtr structure, nuint index);

    [DllImport(Dll)]
    public static extern int megapdf_block_span_get(IntPtr structure, nuint index, nuint span, out Span outSpan);

    [DllImport(Dll)]
    public static extern nuint megapdf_block_span_string(IntPtr structure, nuint index, nuint span, [Out] ushort[]? outUnits, nuint capacity);

    public static string BlockString(IntPtr structure, nuint index, int which)
    {
        var n = (int)megapdf_block_string(structure, index, which, null, 0);
        if (n == 0)
            return "";
        var units = new ushort[n];
        megapdf_block_string(structure, index, which, units, (nuint)n);
        return new string(System.Runtime.InteropServices.MemoryMarshal.Cast<ushort, char>(units));
    }

    public static string BlockSpanString(IntPtr structure, nuint index, nuint span)
    {
        var n = (int)megapdf_block_span_string(structure, index, span, null, 0);
        if (n == 0)
            return "";
        var units = new ushort[n];
        megapdf_block_span_string(structure, index, span, units, (nuint)n);
        return new string(System.Runtime.InteropServices.MemoryMarshal.Cast<ushort, char>(units));
    }

    // Text and Markdown writers (#142, #355, #357), over contract 9's blocks -----

    public const int WriteFormatText = 0;
    public const int WriteFormatMarkdown = 1;

    public const int PageBreakFormFeed = 0;
    public const int PageBreakMarker = 1;
    public const int PageBreakNone = 2;

    public const int WriteFieldsFilled = 0;
    public const int WriteFieldsAll = 1;
    public const int WriteFieldsNone = 2;

    /// <summary>megapdf_write_options: zero-initialise for the native (CLI-scripting) defaults.</summary>
    [StructLayout(LayoutKind.Sequential)]
    public struct WriteOptions
    {
        public int KeepLines;
        public int PageBreak;
        public int KeepFurniture;
        public int Fields;
        public int HeuristicOnly;
    }

    /// <summary>
    /// Writes the document's text/Markdown over [firstPage, firstPage + pageCount) through
    /// <paramref name="write"/> (the same callback shape as megapdf_save). Returns the count of
    /// pages in the range that had a text layer, or a negative MEGAPDF_ERR_*.
    /// </summary>
    [DllImport(Dll)]
    public static extern int megapdf_write_text(IntPtr document, int firstPage, int pageCount, int format,
        ref WriteOptions options, WriteDelegate write, IntPtr context, IntPtr cancel);

    // Recognised text for scanned pages (#683) ---------------------------------------------
    //
    // An opaque handle, so megapdf_write_options (mirrored by hand above) does not grow.

    /// <summary>A new, empty set of recognised lines; <see cref="IntPtr.Zero"/> only when out of memory.</summary>
    [DllImport(Dll)]
    public static extern IntPtr megapdf_recognised_new();

    /// <summary>
    /// One recognised line of page <paramref name="page"/> (0-based): UTF-16, <paramref name="length"/>
    /// code units, and its box in PDF points with a BOTTOM-LEFT origin (megapdf_rect's convention).
    /// </summary>
    [DllImport(Dll)]
    public static extern int megapdf_recognised_add_line(IntPtr recognised, int page,
        [MarshalAs(UnmanagedType.LPWStr)] string text, nuint length, double left, double bottom, double right, double top);

    [DllImport(Dll)]
    public static extern void megapdf_recognised_free(IntPtr recognised);

    /// <summary>
    /// <see cref="megapdf_write_text"/> with recognised text for scanned pages. The pages still
    /// written as a "has no text layer: N image(s)" note go into <paramref name="pagesToRead"/> (the
    /// first <paramref name="capacity"/>) and their number into <paramref name="count"/>.
    /// </summary>
    [DllImport(Dll)]
    public static extern int megapdf_write_text_recognised(IntPtr document, int firstPage, int pageCount, int format,
        ref WriteOptions options, IntPtr recognised, [Out] int[]? pagesToRead, nuint capacity, out nuint count,
        WriteDelegate write, IntPtr context, IntPtr cancel);

    // Contract 10: page tools (#174) ------------------------------------------
    //
    // Rotate, delete, restore, move, insert a blank page, import pages from another file
    // (combine) and extract pages to a new file (split). Every index is 0-based, as
    // megapdf_load_page's is; every call that changes the document needs
    // MEGAPDF_PERMIT_ASSEMBLE or MEGAPDF_PERMIT_MODIFY, and the extract needs
    // MEGAPDF_PERMIT_COPY (MEGAPDF_ERR_RESTRICTED otherwise, ADR-004).
    //
    // Rotation is /Rotate and nothing else: no content is rewritten, so the #118 layout
    // guard is not in this path at all and none of these calls can answer
    // MEGAPDF_ERR_LAYOUT. What they can answer that no other contract does is
    // MEGAPDF_ERR_FIELDS (below).

    /// <summary>
    /// MEGAPDF_ERR_FIELDS: the pages carry form fields in a /Parent hierarchy this build's
    /// PDFium cannot carry across a page copy, so the whole import or extract was refused
    /// and nothing was changed.
    ///
    /// Chosen over the alternative, which is a saved file whose widgets name an object that
    /// is not their parent — a form that still looks right and has quietly lost its field
    /// names. About 0.8% of a real corpus. Whether a build needs the whole-page refusal or
    /// only the narrower name-clash one is fixed at compile time (MEGAPDF_PDFIUM_PATCHES,
    /// PDFium patch 0033 / #452) and cannot be asked for at runtime, so a binding surfaces
    /// the refusal rather than predicting it.
    /// </summary>
    public const int ErrFields = -11;

    /// <summary>MEGAPDF_ERR_RESTRICTED: the document's security does not allow it (#131).</summary>
    public const int ErrRestricted = -6;

    /// <summary>MEGAPDF_ERR_REDACT: a redaction failed part-way, so the document may not be written (#173).</summary>
    public const int ErrRedact = -10;

    /// <summary>MEGAPDF_ERR_FILE: a file could not be created, read or written (#147).</summary>
    public const int ErrFile = -9;

    /// <summary>The page's /Rotate in quarter turns clockwise, 0–3; MEGAPDF_ERR_ARGUMENT (-1) for a bad index.</summary>
    [DllImport(Dll)]
    public static extern int megapdf_page_rotation(IntPtr document, int page);

    /// <summary>
    /// Rotates the page by <paramref name="quarterTurns"/> quarter turns clockwise (negative
    /// anticlockwise, any magnitude, taken modulo 4). Its /Rotate changes and nothing else
    /// does: every open handle on the page sees the new size and renders rotated, and every
    /// rectangle the core reports for it is in that rotated crop space (#439).
    /// </summary>
    [DllImport(Dll)]
    public static extern int megapdf_page_rotate(IntPtr document, int page, int quarterTurns);

    /// <summary>
    /// Deletes the page. With <paramref name="outRemoved"/> non-null the page is kept alive for
    /// megapdf_page_restore; the page's form fields leave the AcroForm with it (PDFium patch
    /// 0028), so a save does not carry a field whose only widget was on a deleted page.
    /// MEGAPDF_ERR_ARGUMENT for a bad index or a document with one page.
    /// </summary>
    [DllImport(Dll)]
    public static extern int megapdf_page_delete(IntPtr document, int page, out IntPtr outRemoved);

    /// <summary>Puts a deleted page back at <paramref name="at"/> (0 … page count) and consumes the handle.</summary>
    [DllImport(Dll)]
    public static extern int megapdf_page_restore(IntPtr document, IntPtr removed, int at);

    /// <summary>Frees a removed page without restoring it. IntPtr.Zero is fine.</summary>
    [DllImport(Dll)]
    public static extern void megapdf_discard_removed_page(IntPtr removed);

    /// <summary>Moves the page at <paramref name="from"/> so it stands at <paramref name="to"/> afterwards.</summary>
    [DllImport(Dll)]
    public static extern int megapdf_page_move(IntPtr document, int from, int to);

    /// <summary>Inserts an empty page of <paramref name="width"/> × <paramref name="height"/> points at <paramref name="at"/>.</summary>
    [DllImport(Dll)]
    public static extern int megapdf_page_insert_blank(IntPtr document, int at, double width, double height);

    /// <summary>
    /// Combine: inserts the listed pages of the file at <paramref name="otherPath"/> before
    /// <paramref name="insertAt"/>, in the order given (null with count 0 means all of them).
    /// The other file is read on demand and only the pages imported are copied, resources
    /// included. A clashing top-level field name is renamed ("name" → "name_2") so two fields
    /// never merge; a clash a rename cannot reach — a widget whose name lives on its /Parent —
    /// refuses the whole import with <see cref="ErrFields"/> and changes nothing.
    /// </summary>
    [DllImport(Dll)]
    public static extern int megapdf_pages_import(IntPtr document,
        [MarshalAs(UnmanagedType.LPUTF8Str)] string otherPath,
        [MarshalAs(UnmanagedType.LPUTF8Str)] string? password,
        int[]? pages, nuint count, int insertAt, out int outImported);

    /// <summary>
    /// Split: writes the listed pages (null with count 0 means every page) as a new PDF at
    /// <paramref name="outPath"/>, with the same staged-then-verified save discipline every
    /// platform's save uses (SDD §3.4) — so a crash or a full disk leaves either the old file
    /// or the new one, never a torn one. The document itself is unchanged and nothing is
    /// journalled. <paramref name="cancel"/> may be IntPtr.Zero.
    /// </summary>
    [DllImport(Dll)]
    public static extern int megapdf_pages_extract(IntPtr document, int[]? pages, nuint count,
        [MarshalAs(UnmanagedType.LPUTF8Str)] string outPath, IntPtr cancel);
}
