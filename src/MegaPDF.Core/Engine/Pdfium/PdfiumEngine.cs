using System.Runtime.InteropServices;
using MegaPDF.Core.Engine.Core;
using MegaPDF.Core.Viewing;

namespace MegaPDF.Core.Engine.Pdfium;

/// <summary>Thrown when a document cannot be opened.</summary>
public sealed class PdfLoadException(string path, uint errorCode) : Exception(MessageFor(path, errorCode))
{
    public uint ErrorCode { get; } = errorCode;

    /// <summary>True when a password is required or the supplied one was wrong.</summary>
    public bool IsPasswordError => ErrorCode == PdfiumNative.FPDF_ERR_PASSWORD;

    /// <summary>True when the file itself could not be read (missing, locked, unreadable).</summary>
    public bool IsFileError => ErrorCode == PdfiumNative.FPDF_ERR_FILE;

    /// <summary>True when the bytes are not a PDF at all.</summary>
    public bool IsFormatError => ErrorCode == PdfiumNative.FPDF_ERR_FORMAT;

    /// <summary>
    /// True when the document uses a security handler PDFium cannot open: not corrupt,
    /// and not a wrong password either (ADR-004 §8).
    /// </summary>
    public bool IsSecurityError => ErrorCode == PdfiumNative.FPDF_ERR_SECURITY;

    /// <summary>
    /// True when the file is larger than this platform can read through PDFium — 4 GiB
    /// on Windows, where PDFium's file access states offsets in a 32-bit
    /// <c>unsigned long</c>; no limit on macOS (#147).
    /// </summary>
    public bool IsTooLargeError => ErrorCode == CoreNative.OpenErrTooLarge;

    /// <summary>
    /// True when the file begins as a PDF but stops before its end — most often a download
    /// that was cut off (#665). A narrower answer than <see cref="IsFormatError"/>, which the
    /// core used to give for this: the fix is to fetch the file again, not to repair it.
    /// </summary>
    public bool IsIncompleteError => ErrorCode == CoreNative.OpenErrIncomplete;

    private static string MessageFor(string path, uint code) => code switch
    {
        PdfiumNative.FPDF_ERR_FILE => $"The file could not be read: {path}",
        PdfiumNative.FPDF_ERR_FORMAT => $"The file is not a valid PDF: {path}",
        PdfiumNative.FPDF_ERR_PASSWORD => $"The PDF is password-protected: {path}",
        PdfiumNative.FPDF_ERR_SECURITY => $"The PDF uses an unsupported security handler: {path}",
        CoreNative.OpenErrTooLarge => $"The file is too large to open: {path}",
        CoreNative.OpenErrIncomplete => $"The file is incomplete, most likely a download that stopped early: {path}",
        _ => $"The PDF could not be opened (error {code}): {path}",
    };
}

/// <summary>
/// PDFium-backed engine (SDD §4.3). A document is read from its file on demand by the
/// shared core (ADR-003, #105): nothing holds a copy of it, so opening costs what
/// PDFium's parser caches rather than twice the file's size, and a file bigger than a
/// .NET byte[] opens like any other (#147, #148). The core opens the file shared, so
/// Save can still atomically replace it (SDD §3.4) and a cloud-synced file is never
/// locked; a document already open goes on reading the bytes it was opened on, which
/// is what the in-memory copy did. This class adapts the core's handles to
/// <see cref="IPdfEngine"/>.
/// </summary>
public sealed class PdfiumEngine : IPdfEngine
{
    public IPdfDocument Open(string filePath, string? password = null)
    {
        // The core initialises PDFium on its first open, and reports a file it cannot
        // open or read as FPDF_ERR_FILE rather than throwing an IOException of its own.
        lock (PdfiumLibrary.Lock)
        {
            var core = CoreNative.megapdf_open_file(filePath, password);
            if (core == IntPtr.Zero)
                throw new PdfLoadException(filePath, CoreNative.megapdf_last_error());
            return new PdfiumDocument(core);
        }
    }

    public IPdfDocument OpenLike(IPdfDocument like, string filePath)
    {
        if (like is not PdfiumDocument source)
            throw new ArgumentException("The document was not opened by this engine.", nameof(like));
        // The verified-save check reopens the staged copy the same way, so verifying a
        // save costs no copy of it either (#148).
        lock (PdfiumLibrary.Lock)
        {
            var core = CoreNative.megapdf_open_file_like(source.Core, filePath);
            if (core == IntPtr.Zero)
                throw new PdfLoadException(filePath, CoreNative.megapdf_last_error());
            return new PdfiumDocument(core);
        }
    }

    public void Dispose()
    {
        // PDFium itself stays initialized for the process lifetime (PdfiumLibrary).
    }
}

internal sealed class PdfiumDocument : IPdfDocument
{
    /// <summary>The core's document handle (owns the bytes, the FPDF_DOCUMENT and the form environment).</summary>
    private readonly IntPtr _core;
    private bool _disposed;

    /// <summary>Set once megapdf_close has run, under <see cref="PdfiumLibrary.Lock"/>: its pages are gone with it.</summary>
    internal bool IsClosed { get; private set; }

    /// <summary>Cancelled when the document is disposed, so a page check in the background stops (#145).</summary>
    private readonly CancellationTokenSource _closing = new();

    /// <summary>
    /// Everything currently holding a live handle into this document: a page handed out by
    /// <see cref="GetPage"/> and not yet disposed, and a page check that has begun a native
    /// call (#145). Dispose waits for every one of them before megapdf_close.
    /// Guarded by <see cref="PdfiumLibrary.Lock"/>.
    /// </summary>
    private int _usesInFlight;

    internal PdfiumDocument(IntPtr core) => _core = core;

    internal CancellationToken Closing => _closing.Token;

    /// <summary>
    /// Registers a background page check about to call the core. False when the document is
    /// already disposed. Dispose raises every check's flag and waits for <see cref="EndUse"/>
    /// before megapdf_close, so a check never reaches the core with a freed page (#145).
    /// </summary>
    internal bool TryBeginUse()
    {
        lock (PdfiumLibrary.Lock)
        {
            if (_disposed)
                return false;
            _usesInFlight++;
            return true;
        }
    }

    internal void EndUse()
    {
        lock (PdfiumLibrary.Lock)
            ReleaseUse();
    }

    /// <summary>The same, for a caller that already holds <see cref="PdfiumLibrary.Lock"/>.</summary>
    internal void ReleaseUse()
    {
        _usesInFlight--;
        Monitor.PulseAll(PdfiumLibrary.Lock);
    }

    /// <summary>The core handle, for opening a saved copy like this document (#132).</summary>
    internal IntPtr Core
    {
        get
        {
            ThrowIfDisposed();
            return _core;
        }
    }

    public int PageCount
    {
        get
        {
            ThrowIfDisposed();
            return CoreNative.megapdf_page_count(_core);
        }
    }

    public IPdfPage GetPage(int pageIndex)
    {
        lock (PdfiumLibrary.Lock)
        {
            // Inside the lock: Dispose closes the document under it, so a page is never
            // loaded from a document a background thread saw open a moment ago.
            ThrowIfDisposed();
            var page = CoreNative.megapdf_load_page(_core, pageIndex);
            if (page == IntPtr.Zero)
                throw new ArgumentOutOfRangeException(nameof(pageIndex), $"Page {pageIndex} could not be loaded.");
            var handle = new PdfiumPage(this, page, pageIndex);
            // The handle itself is a use of this document, counted from here until the
            // page is disposed (#536). A raster is produced on a thread pool thread from
            // a page opened there, and before this the document could close in the middle
            // of it: megapdf_close frees every page still open, and the render then drew
            // through a freed one. A segfault, not an exception — the window went and took
            // every other tab's unsaved work with it. Counted after the handle exists, so
            // a constructor that threw could not leave a use nobody can ever end.
            _usesInFlight++;
            return handle;
        }
    }

    public void Save(Stream target)
    {
        ThrowIfDisposed();
        // Always a full rewrite, on purpose (#97): PDFium's FPDF_INCREMENTAL does not
        // track which objects changed — it copies the original file and then appends
        // every indirect object the document has loaded, which after the open-time
        // size pass is the whole document again (1.97x the original at the median
        // over 4,263 corpus files, against 1.00x for the rewrite). The core commits
        // any in-progress form edit first and streams blocks to this callback (#110).
        ThroughCore(target, write => CoreNative.megapdf_save(_core, write, IntPtr.Zero));
    }

    public bool ReadsFile(string filePath)
    {
        lock (PdfiumLibrary.Lock)
        {
            ThrowIfDisposed();
            return CoreNative.megapdf_reads_file(_core, filePath) == 1;
        }
    }

    public void ReadFromCopy()
    {
        // Not under PdfiumLibrary.Lock: the core copies without its own lock, so pages render
        // while a big file copies, and megapdf_close waits for the copy to finish.
        ThrowIfDisposed();
        var copyPath = Path.Combine(Path.GetTempPath(), $"megapdf-reading-{Guid.NewGuid():N}.pdf");
        if (CoreNative.megapdf_read_from_copy(_core, copyPath) != 0)
            throw new IOException($"The document's file could not be copied before it is written: {CoreNative.LastErrorMessage()}");
    }

    public PdfSecurity Security
    {
        get
        {
            ThrowIfDisposed();
            CoreNative.megapdf_security_info(_core, out var s);
            return new PdfSecurity(s.encrypted != 0, s.revision, (PdfPermissions)s.permissions, s.full_access != 0);
        }
    }

    public bool IsDynamicXfa
    {
        get
        {
            ThrowIfDisposed();
            return (CoreNative.megapdf_document_flags(_core) & CoreNative.DocFlagDynamicXfa) != 0;
        }
    }

    public bool IsSigned
    {
        get
        {
            ThrowIfDisposed();
            return (CoreNative.megapdf_document_flags(_core) & CoreNative.DocFlagSigned) != 0;
        }
    }

    public bool IsSignedCertification
    {
        get
        {
            ThrowIfDisposed();
            return (CoreNative.megapdf_document_flags(_core) & CoreNative.DocFlagSignedCertification) != 0;
        }
    }

    public IReadOnlyList<PdfDigitalSignature> DigitalSignatures
    {
        get
        {
            ThrowIfDisposed();
            var count = CoreNative.megapdf_signature_count(_core);
            if (count <= 0)
                return Array.Empty<PdfDigitalSignature>();
            var list = new List<PdfDigitalSignature>(count);
            for (var i = 0; i < count; i++)
            {
                if (CoreNative.megapdf_signature_info(_core, i, out var info) != 0)
                    continue;
                list.Add(new PdfDigitalSignature(SignedOn(info), Reason(i, info), info.docmdp_permission != 0));
            }
            return list;
        }
    }

    /// <summary>
    /// The core's date components as the moment the signer stated, offset and all. A date
    /// the core could not read comes back with a zero year, and a date whose parts are
    /// individually in range can still not be a date (31 February), so this is built inside
    /// a try: a signature with a nonsense date must still be removable, which means the
    /// question about it must still be askable.
    /// </summary>
    private static DateTimeOffset? SignedOn(CoreNative.megapdf_signature info)
    {
        if (info.year == 0 || info.month == 0 || info.day == 0)
            return null;
        try
        {
            return new DateTimeOffset(info.year, info.month, info.day, info.hour, info.minute, info.second,
                                      TimeSpan.FromMinutes(info.utc_offset_minutes));
        }
        catch (ArgumentOutOfRangeException)
        {
            return null;
        }
    }

    private string? Reason(int index, CoreNative.megapdf_signature info)
    {
        if (info.has_reason == 0)
            return null;
        var text = CoreNative.SignatureReason(_core, index).Trim();
        return text.Length == 0 ? null : text;
    }

    public int RemoveDigitalSignatures()
    {
        ThrowIfDisposed();
        var removed = CoreNative.megapdf_signatures_remove(_core);
        return removed < 0 ? 0 : removed;
    }

    public void SaveWithSecurity(Stream target, string userPassword, string? ownerPassword, PdfPermissions permissions)
    {
        ThrowIfDisposed();
        ThroughCore(target, write => CoreNative.megapdf_save_with_security(
            _core, userPassword, ownerPassword, (uint)permissions, write, IntPtr.Zero));
    }

    public void SaveWithoutSecurity(Stream target)
    {
        ThrowIfDisposed();
        ThroughCore(target, write => CoreNative.megapdf_save_without_security(_core, write, IntPtr.Zero));
    }

    /// <summary>Runs one of the core's saves, streaming its blocks to <paramref name="target"/>.</summary>
    private static void ThroughCore(Stream target, Func<CoreNative.WriteDelegate, int> save)
    {
        Exception? writeError = null;
        int Write(IntPtr _, IntPtr data, nuint size)
        {
            try
            {
                var buffer = new byte[(int)size];
                Marshal.Copy(data, buffer, 0, buffer.Length);
                target.Write(buffer, 0, buffer.Length);
                return 1;
            }
            catch (Exception ex)
            {
                writeError = ex;
                return 0;
            }
        }

        var callback = new CoreNative.WriteDelegate(Write);
        var status = save(callback);
        GC.KeepAlive(callback);

        if (writeError is not null)
            throw new IOException("Writing the PDF failed.", writeError);
        if (status == MegapdfErrRestricted)
            throw new DocumentRestrictedException();
        if (status != 0)
            throw new IOException("PDFium could not serialize the document.");
    }

    /// <summary>MEGAPDF_ERR_RESTRICTED (#131).</summary>
    private const int MegapdfErrRestricted = -6;

    /// <summary>MEGAPDF_ERR_REDACT (#173): the redaction removed nothing, or could not finish.</summary>
    private const int MegapdfErrRedact = -10;

    public void FlattenAllPages()
    {
        ThrowIfDisposed();
        // Commits any in-progress form editing, then bakes every page — in the core.
        if (CoreNative.megapdf_flatten_all(_core) != 0)
            throw new InvalidOperationException("Flattening the document failed.");
    }

    // Text and Markdown export (#142, #355, #357, #386) -----------------------

    public int WriteText(Stream target, int firstPage = 0, int? pageCount = null, DocumentWriteOptions? options = null)
    {
        ThrowIfDisposed();
        return WriteThroughCore(target, firstPage, pageCount, CoreNative.WriteFormatText, options);
    }

    public int WriteMarkdown(Stream target, int firstPage = 0, int? pageCount = null, DocumentWriteOptions? options = null)
    {
        ThrowIfDisposed();
        return WriteThroughCore(target, firstPage, pageCount, CoreNative.WriteFormatMarkdown, options);
    }

    /// <summary>
    /// Runs megapdf_write_text(), streaming its blocks to <paramref name="target"/> exactly as
    /// <see cref="ThroughCore"/> does for the saves. Unlike a save, this call's return value
    /// carries information (how many requested pages had a text layer), so it is not folded
    /// into <see cref="ThroughCore"/>.
    /// </summary>
    private int WriteThroughCore(Stream target, int firstPage, int? pageCount, int format, DocumentWriteOptions? options)
        => WriteThroughCore(target, firstPage, pageCount, format, options, null, null);

    /// <summary>
    /// <see cref="WriteThroughCore(Stream,int,int?,int,DocumentWriteOptions?)"/> through
    /// megapdf_write_text_recognised() (#683): <paramref name="recognised"/> is what the recogniser
    /// read, keyed by page, and <paramref name="unread"/> receives the scanned pages still written
    /// as a note. With neither, the bytes are exactly what megapdf_write_text() writes.
    /// </summary>
    private int WriteThroughCore(Stream target, int firstPage, int? pageCount, int format, DocumentWriteOptions? options,
        IReadOnlyDictionary<int, OcrPage>? recognised, List<int>? unread)
    {
        var resolvedCount = pageCount ?? Math.Max(0, PageCount - firstPage);
        var opt = options ?? DocumentWriteOptions.Default;
        var nativeOptions = new CoreNative.WriteOptions
        {
            KeepLines = opt.KeepLines ? 1 : 0,
            PageBreak = (int)opt.PageBreak,
            KeepFurniture = opt.KeepFurniture ? 1 : 0,
            Fields = (int)opt.Fields,
            HeuristicOnly = opt.HeuristicOnly ? 1 : 0,
        };

        Exception? writeError = null;
        int Write(IntPtr _, IntPtr data, nuint size)
        {
            try
            {
                var buffer = new byte[(int)size];
                Marshal.Copy(data, buffer, 0, buffer.Length);
                target.Write(buffer, 0, buffer.Length);
                return 1;
            }
            catch (Exception ex)
            {
                writeError = ex;
                return 0;
            }
        }

        var callback = new CoreNative.WriteDelegate(Write);
        int status;
        var handle = recognised is null ? IntPtr.Zero : BuildRecognised(recognised);
        try
        {
            var pagesToRead = new int[Math.Max(PageCount, 1)];
            status = CoreNative.megapdf_write_text_recognised(_core, firstPage, resolvedCount, format, ref nativeOptions,
                handle, pagesToRead, (nuint)pagesToRead.Length, out var unreadCount, callback, IntPtr.Zero, IntPtr.Zero);
            if (status >= 0 && unread is not null)
                unread.AddRange(pagesToRead.Take((int)Math.Min(unreadCount, (nuint)pagesToRead.Length)));
        }
        finally
        {
            if (handle != IntPtr.Zero)
                CoreNative.megapdf_recognised_free(handle);
        }
        GC.KeepAlive(callback);

        if (writeError is not null)
            throw new IOException("Writing the document's text failed.", writeError);
        if (status == MegapdfErrArgument)
            throw new ArgumentOutOfRangeException(nameof(firstPage), "The page range is out of range for this document.");
        if (status < 0)
            throw new IOException("The core could not write the document's text.");
        return status;
    }

    /// <summary>
    /// The recogniser's lines as a core handle (#683). A recognised word's rectangle is top-left
    /// origin (what <see cref="ScanReader.Read"/> handed the recogniser); the core wants bottom-left,
    /// so each line's box is the union of its words flipped about the page's height. A missed flip
    /// makes every line "move up", and every line its own paragraph.
    /// </summary>
    private IntPtr BuildRecognised(IReadOnlyDictionary<int, OcrPage> recognised)
    {
        var handle = CoreNative.megapdf_recognised_new();
        if (handle == IntPtr.Zero)
            throw new OutOfMemoryException("The core could not allocate the recognised text.");
        try
        {
            foreach (var entry in recognised.OrderBy(e => e.Key))
            {
                var pageIndex = entry.Key;
                if (pageIndex < 0 || pageIndex >= PageCount)
                    continue;
                double pageHeight;
                using (var page = GetPage(pageIndex))
                    pageHeight = page.Height;
                foreach (var line in entry.Value.Lines)
                {
                    double left = 0, right = 0, top = 0, bottom = 0;
                    if (line.Words.Count > 0)
                    {
                        var box = line.Words.Skip(1).Aggregate(line.Words[0].Rect, (a, w) => OcrPage.Union(a, w.Rect));
                        left = box.X;
                        right = box.X + box.Width;
                        top = pageHeight - box.Y;
                        bottom = pageHeight - (box.Y + box.Height);
                    }
                    var status = CoreNative.megapdf_recognised_add_line(handle, pageIndex, line.Text, (nuint)line.Text.Length,
                        left, bottom, right, top);
                    if (status < 0)
                        throw new IOException("The core could not take the recognised text.");
                }
            }
            return handle;
        }
        catch
        {
            CoreNative.megapdf_recognised_free(handle);
            throw;
        }
    }

    public MarkdownWithScans WriteMarkdownWithScans(IReadOnlyDictionary<int, OcrPage>? recognised, DocumentWriteOptions? options = null)
    {
        ThrowIfDisposed();
        using var buffer = new MemoryStream();
        var unread = new List<int>();
        WriteThroughCore(buffer, 0, null, CoreNative.WriteFormatMarkdown, options, recognised, unread);
        return new MarkdownWithScans(buffer.ToArray(), unread);
    }

    /// <summary>MEGAPDF_ERR_ARGUMENT (#386): a NULL handle, a bad page range, or an unknown options value.</summary>
    private const int MegapdfErrArgument = -1;

    // Contract 8: redaction (#173) ------------------------------------------

    public int RedactionMarkCount
    {
        get
        {
            ThrowIfDisposed();
            lock (PdfiumLibrary.Lock)
                return (int)CoreNative.megapdf_redaction_mark_count(_core);
        }
    }

    public bool IsRedactionPoisoned
    {
        get
        {
            ThrowIfDisposed();
            lock (PdfiumLibrary.Lock)
                return CoreNative.megapdf_redaction_poisoned(_core) == 1;
        }
    }

    public void ClearRedactionMarks()
    {
        ThrowIfDisposed();
        lock (PdfiumLibrary.Lock)
            CoreNative.megapdf_redaction_clear(_core);
    }

    public RedactionReport ApplyRedactions()
    {
        ThrowIfDisposed();
        lock (PdfiumLibrary.Lock)
        {
            var options = new CoreNative.RedactOptions();   // the defaults: black boxes, metadata removed
            var status = CoreNative.megapdf_redact_apply(_core, ref options, out var report);
            if (report == IntPtr.Zero)
            {
                if (status == MegapdfErrRestricted)
                    throw new DocumentRestrictedException();
                throw new RedactionFailedException(CoreNative.LastErrorMessage());
            }
            try
            {
                CoreNative.megapdf_redaction_report_counts(report, out var raw);
                var counts = new RedactionCounts(
                    raw.Areas, raw.Pages,
                    raw.Characters, raw.TextRuns, raw.PartialRuns, raw.HiddenCopies,
                    raw.Images, raw.InlineImages, raw.SoftMasks,
                    raw.Paths, raw.Shadings, raw.FormXObjects,
                    raw.Annotations, raw.FormFields, raw.Links,
                    raw.OutlineEntries, raw.StructureEntries, raw.PageLabels,
                    raw.MetadataFields,
                    raw.Attachments, raw.XfaForms);

                var refusals = new List<RedactionRefusal>();
                var refusalCount = (int)CoreNative.megapdf_redaction_refusals(report, null, 0);
                if (refusalCount > 0)
                {
                    var buffer = new CoreNative.RedactionRefusal[refusalCount];
                    CoreNative.megapdf_redaction_refusals(report, buffer, (nuint)refusalCount);
                    for (var i = 0; i < refusalCount; i++)
                    {
                        refusals.Add(new RedactionRefusal(buffer[i].PageIndex,
                            (RedactionRefusalReason)buffer[i].Reason,
                            new PdfRect(buffer[i].Area.Left, buffer[i].Area.Bottom,
                                        buffer[i].Area.Right - buffer[i].Area.Left,
                                        buffer[i].Area.Top - buffer[i].Area.Bottom),
                            CoreNative.RefusalMessage(report, (nuint)i)));
                    }
                }

                var affected = new List<RedactionAffectedArea>();
                var appliedCount = (int)CoreNative.megapdf_redaction_applied_areas(report, null, 0);
                if (appliedCount > 0)
                {
                    var buffer = new CoreNative.RedactionApplied[appliedCount];
                    CoreNative.megapdf_redaction_applied_areas(report, buffer, (nuint)appliedCount);
                    for (var i = 0; i < appliedCount; i++)
                    {
                        affected.Add(new RedactionAffectedArea(buffer[i].PageIndex,
                            RectOf(buffer[i].Marked), RectOf(buffer[i].Affected)));
                    }
                }

                // A refusal leaves the document untouched and says why; only a failure
                // part-way through — which the rehearsal says cannot happen — poisons it.
                if (status != 0 && CoreNative.megapdf_redaction_poisoned(_core) == 1)
                    throw new RedactionFailedException(CoreNative.LastErrorMessage());
                if (status == MegapdfErrRestricted)
                    throw new DocumentRestrictedException();

                return new RedactionReport
                {
                    Applied = status == 0,
                    Counts = counts,
                    Refusals = refusals,
                    AffectedAreas = affected,
                };
            }
            finally
            {
                CoreNative.megapdf_redaction_report_free(report);
            }
        }
    }

    /// <summary>A core rectangle as a PdfRect, without a page to flip it against: the
    /// redaction report's areas are already crop space and are shown per page.</summary>
    private static PdfRect RectOf(CoreNative.Rect r) =>
        new(r.Left, r.Bottom, r.Right - r.Left, r.Top - r.Bottom);

    public IReadOnlyList<PdfImageInfo> GetImages()
    {
        ThrowIfDisposed();
        var images = CoreNative.megapdf_images_load(_core);
        if (images == IntPtr.Zero)
            return [];
        try
        {
            var count = (int)CoreNative.megapdf_image_count(images);
            var result = new List<PdfImageInfo>(count);
            for (var i = 0; i < count; i++)
            {
                CoreNative.megapdf_image_get(images, (nuint)i, out var info);
                result.Add(new PdfImageInfo(info.PageIndex, info.ObjectIndex, info.PixelWidth, info.PixelHeight,
                    info.DisplayWidth, info.DisplayHeight, info.StoredBytes));
            }
            return result;
        }
        finally
        {
            CoreNative.megapdf_images_free(images);
        }
    }

    public StampImage RenderImageAt(PdfImageInfo image, int targetWidth, int targetHeight)
    {
        ThrowIfDisposed();
        var rendered = CoreNative.megapdf_render_image(_core, image.PageIndex, image.ObjectIndex, targetWidth, targetHeight);
        if (rendered == IntPtr.Zero)
            throw new InvalidOperationException("The image could not be rendered.");
        try
        {
            var pixels = new byte[(int)CoreNative.megapdf_image_pixels(rendered, null, 0)];
            CoreNative.megapdf_image_pixels(rendered, pixels, (nuint)pixels.Length);
            return new StampImage(pixels, CoreNative.megapdf_image_width(rendered), CoreNative.megapdf_image_height(rendered));
        }
        finally
        {
            CoreNative.megapdf_image_free(rendered);
        }
    }

    public void ReplaceImageWithJpeg(PdfImageInfo image, byte[] jpegBytes)
    {
        ThrowIfDisposed();
        int status;
        unsafe
        {
            fixed (byte* p = jpegBytes)
                status = CoreNative.megapdf_replace_image_jpeg(_core, image.PageIndex, image.ObjectIndex, p, (nuint)jpegBytes.Length);
        }
        if (status != 0)
            throw new InvalidOperationException("The compressed image could not be applied.");
    }

    // --- Page tools (#174, core contract 10) ---------------------------------
    //
    // Under PdfiumLibrary.Lock, every one of them. These are the only calls that renumber
    // the document's pages, and a page handed out by GetPage (which also takes the lock) is
    // being renumbered underneath while they run; the core keeps its own per-page state
    // right, but only one of these may be in it at a time.

    public int GetPageRotation(int pageIndex)
    {
        lock (PdfiumLibrary.Lock)
        {
            ThrowIfDisposed();
            var rotation = CoreNative.megapdf_page_rotation(_core, pageIndex);
            if (rotation < 0)
                throw Refused(rotation, pageIndex);
            return rotation;
        }
    }

    public void RotatePage(int pageIndex, int quarterTurns)
    {
        lock (PdfiumLibrary.Lock)
        {
            ThrowIfDisposed();
            Check(CoreNative.megapdf_page_rotate(_core, pageIndex, quarterTurns), pageIndex);
        }
    }

    public RemovedPage DeletePage(int pageIndex)
    {
        lock (PdfiumLibrary.Lock)
        {
            ThrowIfDisposed();
            // The core answers MEGAPDF_ERR_ARGUMENT both for a bad index and for the last
            // page of a document, and the difference is the whole of what a person can act
            // on, so it is told apart here — where the page count is known — rather than
            // left to a caller reading an English message.
            if (CoreNative.megapdf_page_count(_core) <= 1)
                throw new PageToolException(PageToolFailure.LastPage,
                    "A PDF must have at least one page, so the last one cannot be deleted.");
            var status = CoreNative.megapdf_page_delete(_core, pageIndex, out var removed);
            if (status != 0)
                throw Refused(status, pageIndex);
            return new RemovedPage(removed);
        }
    }

    public void RestorePage(RemovedPage removed, int at)
    {
        ArgumentNullException.ThrowIfNull(removed);
        lock (PdfiumLibrary.Lock)
        {
            ThrowIfDisposed();
            if (!removed.IsHeld)
                throw new PageToolException(PageToolFailure.OutOfRange,
                    "That page has already been put back or let go of.");
            var status = CoreNative.megapdf_page_restore(_core, removed.Handle, at);
            if (status != 0)
                // The core keeps the handle valid when PDFium refuses, so the undo step is
                // still there to try again rather than having silently lost its page.
                throw Refused(status, at);
            removed.Released();
        }
    }

    public void DiscardRemovedPage(RemovedPage removed)
    {
        ArgumentNullException.ThrowIfNull(removed);
        lock (PdfiumLibrary.Lock)
        {
            if (!removed.IsHeld)
                return;   // already restored, or already discarded
            // Used to also return early when _disposed: under the old contract,
            // megapdf_close() deleted every removed page it still held, so calling this
            // afterwards would have been a use after free, and the ~16-byte shell was left
            // unfreed for the life of the process. Since #578's dead-handle contract,
            // megapdf_close() empties the handle instead of deleting it and
            // megapdf_discard_removed_page accepts a dead handle on purpose, freeing just
            // that shell — so the call below is correct whether or not this document has
            // closed meanwhile, which is what stops the leak (#583). This binding and the
            // core it links are always built from the same commit (MegaPDF.Core.csproj
            // rebuilds megapdf_core from core/*.cpp whenever those sources change), so
            // there is no older core this call could run against.
            CoreNative.megapdf_discard_removed_page(removed.Handle);
            removed.Released();
        }
    }

    public void MovePage(int from, int to)
    {
        lock (PdfiumLibrary.Lock)
        {
            ThrowIfDisposed();
            Check(CoreNative.megapdf_page_move(_core, from, to), from);
        }
    }

    public void InsertBlankPage(int at, double widthPoints, double heightPoints)
    {
        lock (PdfiumLibrary.Lock)
        {
            ThrowIfDisposed();
            Check(CoreNative.megapdf_page_insert_blank(_core, at, widthPoints, heightPoints), at);
        }
    }

    public int ImportPages(string otherPath, string? password, IReadOnlyList<int>? pages, int insertAt)
    {
        ArgumentException.ThrowIfNullOrEmpty(otherPath);
        var indices = pages is { Count: > 0 } ? pages.ToArray() : null;
        lock (PdfiumLibrary.Lock)
        {
            ThrowIfDisposed();
            var status = CoreNative.megapdf_pages_import(_core, otherPath, password, indices,
                (nuint)(indices?.Length ?? 0), insertAt, out var imported);
            if (status != 0)
                throw Refused(status, insertAt, otherPath);
            return imported;
        }
    }

    public void ExtractPages(IReadOnlyList<int>? pages, string outPath, CancellationToken cancellationToken = default)
    {
        ArgumentException.ThrowIfNullOrEmpty(outPath);
        var indices = pages is { Count: > 0 } ? pages.ToArray() : null;

        // The cancel flag is the core's, raised from this thread's registration; the flag is
        // freed only once the call has returned, which is the contract's own rule.
        var cancel = CoreNative.megapdf_cancel_new();
        try
        {
            using var registration = cancellationToken.Register(() =>
            {
                if (cancel != IntPtr.Zero)
                    CoreNative.megapdf_cancel_raise(cancel);
            });
            // Not under PdfiumLibrary.Lock, and for the same reason Save is not: an extract
            // writes a whole file and changes nothing in this document, so holding the lock
            // would stop every render for as long as the write takes. What it is instead is a
            // *use* of the document (#145, #536), so Dispose waits for it rather than freeing
            // the document under the write.
            if (!TryBeginUse())
                throw new ObjectDisposedException(nameof(PdfiumDocument));
            int status;
            try
            {
                status = CoreNative.megapdf_pages_extract(_core, indices, (nuint)(indices?.Length ?? 0),
                    outPath, cancel);
            }
            finally
            {
                EndUse();
            }
            if (status == CoreNative.ErrCancelled)
                throw new OperationCanceledException(cancellationToken);
            if (status != 0)
                throw Refused(status, 0, outPath);
        }
        finally
        {
            if (cancel != IntPtr.Zero)
                CoreNative.megapdf_cancel_free(cancel);
        }
    }

    private void Check(int status, int pageIndex)
    {
        if (status != 0)
            throw Refused(status, pageIndex);
    }

    /// <summary>
    /// A contract-10 status as a typed refusal. The wording here is English for logs and
    /// tests; every app maps <see cref="PageToolFailure"/> to its own localised sentence.
    /// </summary>
    private PageToolException Refused(int status, int pageIndex, string? path = null)
    {
        var detail = CoreNative.LastErrorMessage();
        return status switch
        {
            CoreNative.ErrFields => new PageToolException(PageToolFailure.FieldHierarchy,
                "Those pages carry form fields in a /Parent hierarchy this build cannot copy, "
                + "so nothing was changed."),
            CoreNative.ErrRestricted when path is not null => new PageToolException(PageToolFailure.Password,
                $"{path} needs a password, or its security does not allow copying from it."),
            CoreNative.ErrRestricted => new PageToolException(PageToolFailure.Restricted,
                "The document's security does not allow page assembly without its owner password."),
            CoreNative.ErrRedact => new PageToolException(PageToolFailure.Redacted,
                "A redaction failed part-way, so this document can no longer be changed or saved."),
            CoreNative.ErrFile => new PageToolException(PageToolFailure.File,
                $"{path ?? "The file"} could not be read or written. {detail}".TrimEnd()),
            CoreNative.ErrCancelled => new PageToolException(PageToolFailure.Cancelled, "Cancelled."),
            -1 => new PageToolException(PageToolFailure.OutOfRange,
                $"Page {pageIndex + 1} is not a page of this document."),
            _ => new PageToolException(PageToolFailure.Engine,
                string.IsNullOrEmpty(detail) ? "The engine refused the page change." : detail),
        };
    }

    public void Dispose()
    {
        lock (PdfiumLibrary.Lock)
        {
            if (_disposed)
                return;
            _disposed = true;
        }
        // A page check in the background stops at its next stage; the core would also stop it,
        // but only once the check has reached the core.
        _closing.Cancel();
        lock (PdfiumLibrary.Lock)
        {
            // The lifetime rule (#145, #536): this document outlives every handle into it.
            // Nothing new can begin — _disposed is already set, so GetPage and TryBeginUse
            // both refuse — and what had already begun is waited out here. A render is not
            // cancellable (megapdf_render takes no cancel flag, unlike the page checks), so
            // this waits for it; the wait is bounded by the render clamp (#93) and by how
            // many renders can be inside the core at once, not by how many are queued,
            // because every queued one now bails at GetPage without touching the core.
            while (_usesInFlight > 0)
                Monitor.Wait(PdfiumLibrary.Lock);
            // Tears down the form environment and any page still open, then the document.
            CoreNative.megapdf_close(_core);
            IsClosed = true;
        }
        _closing.Dispose();
    }

    private void ThrowIfDisposed() => ObjectDisposedException.ThrowIf(_disposed, this);
}

internal sealed class PdfiumPage : IPdfPage
{
    /// <summary>The core's page handle; the form-fill hooks were applied on load.</summary>
    private readonly IntPtr _core;
    private readonly PdfiumDocument _owner;
    private bool _disposed;

    /// <summary>The index this page was loaded at; what <see cref="Index"/> falls back to once disposed.</summary>
    private readonly int _loadedIndex;

    internal PdfiumPage(PdfiumDocument owner, IntPtr core, int index)
    {
        _owner = owner;
        _core = core;
        _loadedIndex = index;
        Width = CoreNative.megapdf_page_width(core);
        Height = CoreNative.megapdf_page_height(core);
        // pdfium reports page *content* in user space, whose origin is the
        // MediaBox — but it renders, and sizes, the CropBox. When the two differ
        // (imposed pages, trimmed scans) every coordinate handed to the UI is out
        // by the difference (#28). The core owns that origin and every contract
        // returns crop space; this class only flips bottom-left to top-left.
    }

    /// <summary>
    /// Where this page stands *now*, read from the core rather than remembered (#174,
    /// contract 10): a page operation renumbers pages under any handle that is open, and the
    /// core keeps every handle's index following its page. -1 once its page has been deleted —
    /// such a handle still renders what was on the page, so a view holding one does not crash.
    /// Falls back to the index it was loaded at once disposed, so a log line after the fact
    /// still names a page.
    /// </summary>
    public int Index => _disposed ? _loadedIndex : CoreNative.megapdf_page_index(_core);

    public double Width { get; }
    public double Height { get; }


    /// <summary>The core's crop space (bottom-left, crop origin) to view space (top-left).</summary>
    private PdfRect CropToView(double left, double bottom, double right, double top) =>
        new(left, Height - top, right - left, top - bottom);

    /// <summary>View space (top-left) to the core's crop space (bottom-left).</summary>
    private CoreNative.Rect ViewToCrop(PdfRect r) =>
        new() { Left = r.X, Bottom = Height - r.Bottom, Right = r.Right, Top = Height - r.Y };

    public RenderedPage Render(int pixelWidth, int pixelHeight, PageTint tint = PageTint.Normal)
    {
        ThrowIfDisposed();
        // The shared recipe — white ground, page content with annotations and LCD
        // text, then live form-field values, then the page-colour tint — and the
        // refusal policy live in the core (#111, #509); this allocates the pixels and
        // hands them over. The tint is a flag bit ORed onto the byte order, never a
        // second call: one render, tinted in place, so nothing here has to know what
        // sepia or night look like.
        var flags = CoreNative.RenderBgra | tint switch
        {
            PageTint.Sepia => CoreNative.RenderSepia,
            PageTint.Night => CoreNative.RenderNight,
            _ => 0u,
        };
        var pixels = new byte[checked(pixelWidth * pixelHeight * 4)];
        int status;
        unsafe
        {
            fixed (byte* buffer = pixels)
                status = CoreNative.megapdf_render(_core, buffer, pixelWidth, pixelHeight, pixelWidth * 4, flags);
        }
        if (status == -2)
            throw new OutOfMemoryException($"Could not allocate a {pixelWidth}x{pixelHeight} render bitmap.");
        if (status != 0)
            throw new InvalidOperationException($"A {pixelWidth}x{pixelHeight} render is outside the limits; fit it with RenderLimits first.");
        return new RenderedPage(pixelWidth, pixelHeight, pixels);
    }

    public PageHit HitTest(PdfPoint point)
    {
        // Our own stamps sit on top of everything (clicking one removes/selects it).
        foreach (var (_, id, bounds) in GetMegaPdfStamps())
        {
            if (bounds.Contains(point))
                return new PageHit(PageHitKind.StampAnnotation, AnnotationId: id, Bounds: bounds);
        }

        // Form fields win over body text — they sit on top and are the reliable path.
        foreach (var field in GetFormFields())
        {
            if (!field.Bounds.Contains(point))
                continue;
            return field.Kind switch
            {
                FormFieldKind.Text => new PageHit(PageHitKind.FormTextField, Field: field),
                FormFieldKind.Checkbox or FormFieldKind.RadioButton => new PageHit(PageHitKind.FormCheckbox, Field: field),
                _ => new PageHit(PageHitKind.None),
            };
        }

        // MegaPDF text boxes are directly selectable (move/nudge/delete), so they win
        // over the body-text/whiteout layer beneath. Highest object index first, since a
        // later text box paints over an earlier one.
        foreach (var box in GetTextBoxes().OrderByDescending(b => b.ObjectIndex))
        {
            if (box.Bounds.Contains(point))
                return new PageHit(PageHitKind.TextBox, TextRun: box, Bounds: box.Bounds,
                    ObjectIndex: box.ObjectIndex,
                    TextLine: new PdfTextLine([box], box.Text, box.Bounds, box.FontName, box.FontSize));
        }

        // Whiteouts and text share the content layer; later objects paint on top,
        // so when both are under the click, the higher object index wins (a text
        // box placed over a whiteout must stay editable).
        var whiteout = GetWhiteouts()
            .Where(w => w.Bounds.Contains(point))
            .OrderByDescending(w => w.ObjectIndex)
            .Select(w => ((int Index, PdfRect Bounds)?)w)
            .FirstOrDefault();
        var line = GetTextLines().FirstOrDefault(l => l.Bounds.Contains(point));

        if (whiteout is { } w2 && (line is null || line.Runs.Max(r => r.ObjectIndex) < w2.Index))
            return new PageHit(PageHitKind.Whiteout, Bounds: w2.Bounds, ObjectIndex: w2.Index);

        foreach (var square in DetectCheckboxSquares())
        {
            if (square.Contains(point))
                return new PageHit(PageHitKind.DrawnCheckbox, Bounds: square);
        }

        if (line is not null)
            return new PageHit(PageHitKind.TextRun, TextRun: line.Runs[0], TextLine: line);
        return new PageHit(PageHitKind.None);
    }

    public PdfSelectableText LoadSelectableText()
    {
        ThrowIfDisposed();
        // Contract 11 (#710): reading order, ligatures, hyphens and hit testing are all the
        // core's; this flips the coordinates and owns the handle.
        var handle = CoreNative.megapdf_selectable_load(_core);
        if (handle.IsInvalid)
        {
            handle.Dispose();
            if (CoreNative.megapdf_last_error() == CoreNative.LastErrClosed)
                throw new ObjectDisposedException(nameof(PdfiumPage), "The document this page belonged to has been closed.");
            throw new InvalidOperationException($"Could not read page {Index}'s text: {CoreNative.LastErrorMessage()}");
        }
        return new PdfSelectableText(handle, Index, Height);
    }

    public IReadOnlyList<PdfTextLine> GetTextLines()
    {
        ThrowIfDisposed();
        // Contract 2 (#106): which runs share a baseline, where a baseline splits into
        // columns, and how lines are ordered is decided once, in the core.
        var text = CoreNative.megapdf_text_load(_core, CoreNative.TextAll);
        if (text == IntPtr.Zero)
            return [];
        try
        {
            var runs = ReadRuns(text, boxesOnly: false);
            var byIndex = runs.ToDictionary(r => r.Index, r => r.Run);
            var count = (int)CoreNative.megapdf_text_line_count(text);
            var lines = new List<PdfTextLine>(count);
            for (var j = 0; j < count; j++)
            {
                var n = (int)CoreNative.megapdf_text_line_runs(text, (nuint)j, null, 0);
                var indices = new nuint[n];
                CoreNative.megapdf_text_line_runs(text, (nuint)j, indices, (nuint)n);
                CoreNative.megapdf_text_line_get(text, (nuint)j, out var b);
                var members = indices.Select(k => byIndex[(int)k]).ToList();
                lines.Add(new PdfTextLine(members, string.Concat(members.Select(r => r.Text)),
                    CropToView(b.Left, b.Bottom, b.Right, b.Top), members[0].FontName, members[0].FontSize));
            }
            return lines;
        }
        finally
        {
            CoreNative.megapdf_text_free(text);
        }
    }

    /// <summary>
    /// The core's runs as <see cref="PdfTextRun"/>s with their run index. With
    /// <paramref name="boxesOnly"/> only MegaPDF text boxes, carrying their id and face
    /// (SDD §6.2 contract 4); otherwise every run, with the box fields left null as
    /// GetTextRuns always has.
    /// </summary>
    private List<(int Index, PdfTextRun Run)> ReadRuns(IntPtr text, bool boxesOnly)
    {
        var count = (int)CoreNative.megapdf_text_run_count(text);
        var runs = new List<(int, PdfTextRun)>(count);
        for (var i = 0; i < count; i++)
        {
            CoreNative.megapdf_text_run_get(text, (nuint)i, out var r);
            if (boxesOnly && r.IsTextBox == 0)
                continue;
            var bounds = CropToView(r.Bounds.Left, r.Bounds.Bottom, r.Bounds.Right, r.Bounds.Top);
            var content = CoreNative.TextRunString(text, (nuint)i, CoreNative.TextRunText);
            var font = CoreNative.TextRunString(text, (nuint)i, CoreNative.TextRunFont);
            if (!boxesOnly)
            {
                runs.Add((i, new PdfTextRun(r.ObjectIndex, content, bounds, font, r.FontSize)));
                continue;
            }
            var id = CoreNative.TextRunString(text, (nuint)i, CoreNative.TextRunBoxId);
            var face = CoreNative.TextRunString(text, (nuint)i, CoreNative.TextRunBoxFont);
            runs.Add((i, new PdfTextRun(r.ObjectIndex, content, bounds, font, r.FontSize,
                id.Length == 0 ? null : id, face.Length == 0 ? StandardTextBoxFonts.Default : face)));
        }
        return runs;
    }

    public IReadOnlyList<PdfRect> DetectCheckboxSquares()
    {
        ThrowIfDisposed();
        // The heuristic (SDD §3.2: stroked-not-filled paths, 6–24 pt, square
        // within 25%) lives in the shared engine core and is no longer written
        // here — one implementation serves all platforms (ADR-003, #38). The
        // core hands back crop-space rects with PDF's bottom-left origin; page
        // space here is top-left, so each one flips through CropToView.
        var count = (int)CoreNative.megapdf_detect_checkbox_squares(_core, null, 0);
        if (count == 0)
            return [];
        var buffer = new CoreNative.Rect[count];
        var filled = (int)CoreNative.megapdf_detect_checkbox_squares(_core, buffer, (nuint)count);

        var squares = new List<PdfRect>(filled);
        for (var i = 0; i < filled; i++)
        {
            var r = buffer[i];
            squares.Add(CropToView(r.Left, r.Bottom, r.Right, r.Top));
        }
        return squares;
    }

    public string AddCheckMarkStamp(PdfRect squareBounds, string? stampId = null, CheckMarkStyle style = CheckMarkStyle.Cross)
    {
        ThrowIfDisposed();
        var id = stampId ?? "mark:" + Guid.NewGuid().ToString("N");
        // Geometry (10% inset, 0x202020 ink, stroke max(1.2, w × 0.11)) and the three
        // styles (SDD §3.2 / Appendix B #3) are drawn by the core (#108).
        var square = ViewToCrop(squareBounds);
        var coreStyle = style switch
        {
            CheckMarkStyle.Check => CoreNative.MarkCheck,
            CheckMarkStyle.FilledSquare => CoreNative.MarkFilledSquare,
            _ => CoreNative.MarkCross,
        };
        if (CoreNative.megapdf_add_check_mark(_core, ref square, coreStyle, id) != 0)
            throw new InvalidOperationException("Could not draw the mark.");
        return id;
    }

    public IReadOnlyList<StampInfo> GetStamps()
    {
        ThrowIfDisposed();
        return GetMegaPdfStamps().Select(s => new StampInfo(s.Id, s.Bounds)).ToList();
    }

    /// <summary>All MegaPDF-placed stamps on the page: (annotation index, id, bounds in top-left space).</summary>
    private List<(int AnnotIndex, string Id, PdfRect Bounds)> GetMegaPdfStamps()
    {
        var stamps = CoreNative.megapdf_stamps_load(_core);
        if (stamps == IntPtr.Zero)
            return [];
        try
        {
            var count = (int)CoreNative.megapdf_stamp_count(stamps);
            var result = new List<(int, string, PdfRect)>(count);
            for (var i = 0; i < count; i++)
            {
                CoreNative.megapdf_stamp_get(stamps, (nuint)i, out var s);
                result.Add((s.AnnotIndex, CoreNative.StampId(stamps, (nuint)i),
                    CropToView(s.Bounds.Left, s.Bounds.Bottom, s.Bounds.Right, s.Bounds.Top)));
            }
            return result;
        }
        finally
        {
            CoreNative.megapdf_stamps_free(stamps);
        }
    }

    public IReadOnlyList<PdfTextRun> GetTextRuns()
    {
        ThrowIfDisposed();
        // Contract 2 (#106): every text object with visible text, in object order,
        // read once in the core (including the FPDFTextObj_GetText length-in-bytes quirk).
        var text = CoreNative.megapdf_text_load(_core, CoreNative.TextAll);
        if (text == IntPtr.Zero)
            return [];
        try
        {
            return ReadRuns(text, boxesOnly: false).Select(r => r.Run).ToList();
        }
        finally
        {
            CoreNative.megapdf_text_free(text);
        }
    }

    public IReadOnlyList<PdfSearchMatch> FindText(string term)
    {
        ThrowIfDisposed();
        if (string.IsNullOrEmpty(term))
            return [];

        // Contract 1 (#26): case-insensitive substring, one rect per line spanned,
        // matches with no rects dropped. The core does the search and returns a
        // packed stream — per match: rect count, then (left, bottom, right, top)
        // per rect, in crop space — which decodes here into page space.
        var total = (int)CoreNative.megapdf_search_page(_core, term, null, 0);
        if (total == 0)
            return [];
        var packed = new double[total];
        var filled = (int)CoreNative.megapdf_search_page(_core, term, packed, (nuint)total);
        var matches = new List<PdfSearchMatch>();
        var pos = 0;
        while (pos < filled)
        {
            var rectCount = (int)packed[pos++];
            var rects = new List<PdfRect>(rectCount);
            for (var r = 0; r < rectCount && pos + 4 <= filled; r++, pos += 4)
                rects.Add(CropToView(packed[pos], packed[pos + 1], packed[pos + 2], packed[pos + 3]));
            if (rects.Count > 0)
                matches.Add(new PdfSearchMatch(rects));
        }
        return matches;
    }
    public IReadOnlyList<PdfFormField> GetFormFields()
    {
        ThrowIfDisposed();
        // Contract 3 (#107): every widget on the page, read through the core's form
        // environment; kinds, names, values and checked state come from one place.
        var fields = CoreNative.megapdf_form_fields_load(_core);
        if (fields == IntPtr.Zero)
            return [];
        try
        {
            var count = (int)CoreNative.megapdf_form_field_count(fields);
            var result = new List<PdfFormField>(count);
            for (var i = 0; i < count; i++)
            {
                CoreNative.megapdf_form_field_get(fields, (nuint)i, out var f);
                var kind = f.Kind switch
                {
                    CoreNative.FieldText => FormFieldKind.Text,
                    CoreNative.FieldCheckbox => FormFieldKind.Checkbox,
                    CoreNative.FieldRadio => FormFieldKind.RadioButton,
                    _ => FormFieldKind.Other,
                };
                var flags = CoreNative.megapdf_form_field_flags(fields, (nuint)i);
                result.Add(new PdfFormField(
                    CoreNative.FormFieldString(fields, (nuint)i, CoreNative.FieldName), kind,
                    CropToView(f.Bounds.Left, f.Bounds.Bottom, f.Bounds.Right, f.Bounds.Top),
                    CoreNative.FormFieldString(fields, (nuint)i, CoreNative.FieldValue), f.IsChecked != 0,
                    IsMultiline: (flags & CoreNative.FieldFlagMultiline) != 0,
                    IsReadOnly: (flags & CoreNative.FieldFlagReadOnly) != 0,
                    IsComb: (flags & CoreNative.FieldFlagComb) != 0,
                    MaxLength: CoreNative.megapdf_form_field_max_length(fields, (nuint)i)));
            }
            return result;
        }
        finally
        {
            CoreNative.megapdf_form_fields_free(fields);
        }
    }

    public TextEditOutcome SetTextRunText(PdfTextRun run, string newText)
    {
        ThrowIfDisposed();
        if (string.IsNullOrEmpty(newText))
            throw new ArgumentException("PDFium cannot set empty text on a text object.", nameof(newText));
        // The tiers (SDD §3.1) are the core's (#112): the run's own font when it can
        // carry the new text, otherwise the closest standard face at the same index.
        var outcome = ApplyTextEdit(run.ObjectIndex, newText, forceSubstitute: false, out var replaced);
        CoreNative.megapdf_discard_detached(replaced);   // nobody will undo this one
        return outcome;
    }

    public TextEditOutcome SetTextRunText(PdfTextRun run, string newText, out DetachedTextRun original)
    {
        ThrowIfDisposed();
        if (string.IsNullOrEmpty(newText))
            throw new ArgumentException("PDFium cannot set empty text on a text object.", nameof(newText));
        var outcome = ApplyTextEdit(run.ObjectIndex, newText, forceSubstitute: false, out var replaced);
        original = Wrap(replaced);
        return outcome;
    }

    public void RestoreOriginalTextRun(DetachedTextRun original, int objectIndex)
    {
        ThrowIfDisposed();
        // The edited run is a separate object at the same index (#117). The core takes it off
        // and puts the untouched original back exactly where it was, with any hidden copy of
        // the run the edit took along (#136).
        if (CoreNative.megapdf_object_type(_core, objectIndex) != PdfiumNative.FPDF_PAGEOBJ_TEXT)
            throw new InvalidOperationException($"No edited text at object {objectIndex} to take back.");
        RestoreDetached(original);
    }

    public TextEditOutcome SetLineText(IReadOnlyList<PdfTextRun> runs, string newText, out DetachedTextRun originals)
    {
        ThrowIfDisposed();
        if (runs.Count == 0)
            throw new ArgumentException("A line has at least one run.", nameof(runs));
        if (string.IsNullOrEmpty(newText))
            throw new ArgumentException("PDFium cannot set empty text on a text object.", nameof(newText));
        var indices = runs.Select(r => r.ObjectIndex).ToArray();
        var status = CoreNative.megapdf_set_line_text(_core, indices, (nuint)indices.Length, newText, 0, out var outcome, out var replaced);
        ThrowForEditStatus(status, indices[0]);
        originals = Wrap(replaced);
        return outcome == CoreNative.EditSubstituted ? TextEditOutcome.EditedWithSubstitutedFont : TextEditOutcome.EditedInPlace;
    }

    public DetachedTextRun DetachTextRuns(IReadOnlyList<PdfTextRun> runs)
    {
        ThrowIfDisposed();
        if (runs.Count == 0)
            throw new ArgumentException("A line has at least one run.", nameof(runs));
        foreach (var run in runs)
        {
            if (CoreNative.megapdf_object_type(_core, run.ObjectIndex) != PdfiumNative.FPDF_PAGEOBJ_TEXT)
                throw new InvalidOperationException($"Object {run.ObjectIndex} is no longer a text object.");
            // Deleting body text rewrites its stream just as editing does (#118).
            if (run.TextBoxId is null && CoreNative.megapdf_text_editable_reason(_core, run.ObjectIndex, out var verdict) == 0)
                throw new TextEditException(TextEditFailure.LayoutWouldChange,
                    "Removing this text would change how the rest of the page looks.", ToVerdict(verdict));
        }
        var indices = runs.Select(r => r.ObjectIndex).ToArray();
        // The runs and the hidden copies drawn under them leave together (#136).
        var handle = CoreNative.megapdf_detach_text_runs(_core, indices, (nuint)indices.Length);
        if (handle == IntPtr.Zero)
        {
            // The line judged together can still be refused (#128): the core says so on this thread.
            if (CoreNative.megapdf_last_layout_verdict(out var refused) == 0 && refused.editable == 0)
                throw new TextEditException(TextEditFailure.LayoutWouldChange,
                    "Removing this text would change how the rest of the page looks.", ToVerdict(refused));
            throw new InvalidOperationException("Could not remove the text.");
        }
        return Wrap(handle);
    }

    public void RestoreDetached(DetachedTextRun detached)
    {
        ThrowIfDisposed();
        if (CoreNative.megapdf_restore_detached(_core, detached.Handle) != 0)
            throw new InvalidOperationException("Could not restore the text.");
    }

    /// <summary>A core handle with the parts it holds, read while the handle is alive.</summary>
    private static DetachedTextRun Wrap(IntPtr handle)
    {
        var count = (int)CoreNative.megapdf_detached_count(handle);
        var parts = new List<DetachedPart>(count);
        for (var i = 0; i < count; i++)
        {
            if (CoreNative.megapdf_detached_get(handle, (nuint)i, out var part) == 0)
                parts.Add(new DetachedPart(part.ObjectIndex, part.CopyOf));
        }
        return new DetachedTextRun(handle, parts);
    }

    public bool IsTextEditable(int objectIndex)
    {
        ThrowIfDisposed();
        return CoreNative.megapdf_text_editable(_core, objectIndex) == 1;
    }

    public LayoutVerdict? GetLayoutVerdict(int objectIndex)
    {
        ThrowIfDisposed();
        return CoreNative.megapdf_text_editable_reason(_core, objectIndex, out var verdict) < 0 ? null : ToVerdict(verdict);
    }

    public LayoutVerdict GetPageRegenerationVerdict()
    {
        ThrowIfDisposed();
        if (CoreNative.megapdf_page_regeneration_verdict(_core, out var verdict) < 0)
            throw new InvalidOperationException("The page could not be judged.");
        return ToVerdict(verdict);
    }

    public LayoutVerdict GetPageRegenerationVerdict(CancellationToken cancellationToken)
    {
        ThrowIfDisposed();
        cancellationToken.ThrowIfCancellationRequested();
        if (!_owner.TryBeginUse())
            throw new OperationCanceledException("The document was closed.");
        var cancel = CoreNative.megapdf_cancel_new();
        try
        {
            if (cancel == IntPtr.Zero)
                throw new OutOfMemoryException();
            int status;
            CoreNative.megapdf_layout_verdict verdict;
            // Disposed before the flag is freed: a registration's Dispose waits for a callback
            // already running, so the flag is never raised after it is gone.
            using (cancellationToken.Register(static state => CoreNative.megapdf_cancel_raise((IntPtr)state!), cancel))
            using (_owner.Closing.Register(static state => CoreNative.megapdf_cancel_raise((IntPtr)state!), cancel))
                status = CoreNative.megapdf_page_regeneration_verdict_cancellable(_core, cancel, out verdict);
            if (status == CoreNative.ErrCancelled)
                throw new OperationCanceledException(cancellationToken.IsCancellationRequested ? cancellationToken : CancellationToken.None);
            if (status < 0)
                throw new InvalidOperationException("The page could not be judged.");
            return ToVerdict(verdict);
        }
        finally
        {
            CoreNative.megapdf_cancel_free(cancel);
            _owner.EndUse();
        }
    }

    public LayoutVerdict? GetCachedPageRegenerationVerdict()
    {
        ThrowIfDisposed();
        var status = CoreNative.megapdf_page_regeneration_verdict_cached(_core, out var verdict);
        return status is 0 or 1 ? ToVerdict(verdict) : null;
    }

    private static LayoutVerdict ToVerdict(CoreNative.megapdf_layout_verdict v) =>
        new(v.editable != 0, (LayoutCause)v.cause, (LayoutArea)v.where, v.changed_pixels, v.total_pixels, v.max_shift_pt);

    private TextEditOutcome ApplyTextEdit(int objectIndex, string newText, bool forceSubstitute, out IntPtr replaced)
    {
        var status = CoreNative.megapdf_set_text(_core, objectIndex, newText,
            forceSubstitute ? CoreNative.SetTextForceSubstitute : 0, out var outcome, out replaced);
        ThrowForEditStatus(status, objectIndex);
        return outcome == CoreNative.EditSubstituted ? TextEditOutcome.EditedWithSubstitutedFont : TextEditOutcome.EditedInPlace;
    }

    private static void ThrowForEditStatus(int status, int objectIndex)
    {
        if (status == CoreNative.ErrLayout)
        {
            // Read on this thread, straight after the refused call (#128).
            CoreNative.megapdf_last_layout_verdict(out var verdict);
            throw new TextEditException(TextEditFailure.LayoutWouldChange, CoreNative.LastErrorMessage(), ToVerdict(verdict));
        }
        if (status == CoreNative.ErrNoFont)
            throw new TextEditException(TextEditFailure.NoUsableFont, CoreNative.LastErrorMessage());
        if (status != 0)
            throw new InvalidOperationException($"Object {objectIndex} is no longer a text object.");
    }

    // One run is a line of one: the hidden copies drawn under it leave with it (#136).
    public DetachedTextRun DetachTextRun(PdfTextRun run) => DetachTextRuns([run]);

    public DetachedTextRun DetachObjectAt(int objectIndex)
    {
        ThrowIfDisposed();
        if (CoreNative.megapdf_object_type(_core, objectIndex) < 0)
            throw new InvalidOperationException($"No page object at index {objectIndex}.");
        return DetachObject(objectIndex);
    }

    private DetachedTextRun DetachObject(int objectIndex)
    {
        // The core removes the object and keeps it alive for a possible undo (#109);
        // a handle never restored is freed when the document closes.
        var handle = CoreNative.megapdf_detach_object(_core, objectIndex);
        if (handle == IntPtr.Zero)
            throw new InvalidOperationException("Could not remove the object.");
        return Wrap(handle);
    }

    public int AppendWhiteout(PdfRect bounds)
    {
        ThrowIfDisposed();
        var rect = ViewToCrop(bounds);
        if (CoreNative.megapdf_add_whiteout(_core, ref rect, out var index) != 0)
            throw new InvalidOperationException("Could not place the whiteout.");
        return index;
    }

    public IReadOnlyList<(int ObjectIndex, PdfRect Bounds)> GetWhiteouts()
    {
        ThrowIfDisposed();
        var count = (int)CoreNative.megapdf_whiteouts(_core, null, 0);
        if (count == 0)
            return [];
        var buffer = new CoreNative.ObjectRect[count];
        var filled = (int)CoreNative.megapdf_whiteouts(_core, buffer, (nuint)count);
        var whiteouts = new List<(int, PdfRect)>(filled);
        for (var i = 0; i < filled; i++)
            whiteouts.Add((buffer[i].ObjectIndex, CropToView(buffer[i].Bounds.Left, buffer[i].Bounds.Bottom, buffer[i].Bounds.Right, buffer[i].Bounds.Top)));
        return whiteouts;
    }


    // Contract 8: redaction marks (#173). Nothing here touches the page: a mark is the
    // core's own and is never written to the file, so the view draws it itself.

    public int MarkForRedaction(PdfRect bounds)
    {
        ThrowIfDisposed();
        var rect = ViewToCrop(bounds);
        if (CoreNative.megapdf_redaction_mark(_core, ref rect, out var markId) != 0)
            throw new InvalidOperationException("Could not mark the area for redaction.");
        return markId;
    }

    public IReadOnlyList<int> MarkTextForRedaction(PdfRect selection)
    {
        ThrowIfDisposed();
        var rect = ViewToCrop(selection);
        // This call MAKES the marks, so it is not count-then-fill: asking for a size first
        // would make them twice. One call, with room for more lines than a drag can select.
        var buffer = new int[64];
        var made = (int)CoreNative.megapdf_redaction_mark_text(_core, ref rect, buffer, (nuint)buffer.Length);
        if (made == 0)
            return [];
        if (made <= buffer.Length)
            return buffer.Take(made).ToList();
        // A selection across more lines than the buffer holds: read the rest back.
        return GetRedactionMarks().TakeLast(made).Select(m => m.MarkId).ToList();
    }

    public IReadOnlyList<RedactionMark> GetRedactionMarks()
    {
        ThrowIfDisposed();
        var count = (int)CoreNative.megapdf_redaction_marks(_core, null, 0);
        if (count == 0)
            return [];
        var buffer = new CoreNative.RedactionArea[count];
        var filled = (int)CoreNative.megapdf_redaction_marks(_core, buffer, (nuint)count);
        var marks = new List<RedactionMark>(filled);
        for (var i = 0; i < filled; i++)
        {
            marks.Add(new RedactionMark(buffer[i].MarkId,
                CropToView(buffer[i].Bounds.Left, buffer[i].Bounds.Bottom, buffer[i].Bounds.Right,
                           buffer[i].Bounds.Top)));
        }
        return marks;
    }

    public bool MoveRedactionMark(int markId, PdfRect bounds)
    {
        ThrowIfDisposed();
        var rect = ViewToCrop(bounds);
        return CoreNative.megapdf_redaction_move_mark(_core, markId, ref rect) == 0;
    }

    public void RemoveRedactionMark(int markId)
    {
        ThrowIfDisposed();
        CoreNative.megapdf_redaction_remove_mark(_core, markId);
    }

    public int AppendTextBox(string text, double fontSize, PdfPoint topLeft,
                             string fontName = StandardTextBoxFonts.Default)
    {
        ThrowIfDisposed();
        if (!StandardTextBoxFonts.IsSupported(fontName))
            throw new ArgumentOutOfRangeException(nameof(fontName), fontName,
                "Text boxes are limited to the three standard faces (#43).");
        // The baseline sits one font size below the top-left the caller gave; the
        // core writes the MegaPDFTextBox mark with the id and the face (#109).
        var id = $"text:{Guid.NewGuid()}";
        if (CoreNative.megapdf_add_text_box(_core, -1, text, fontName, fontSize,
                topLeft.X, Height - (topLeft.Y + fontSize), id, out var index) != 0)
            throw new InvalidOperationException("Could not place the text box.");
        return index;
    }

    /// <summary>MegaPDF-added text boxes on this page, as their underlying text runs.</summary>
    public IReadOnlyList<PdfTextRun> GetTextBoxes()
    {
        ThrowIfDisposed();
        // The runs that carry the MegaPDFTextBox mark, with their id and face — the
        // core reads the marks with the runs (#106), and skips everything else.
        var text = CoreNative.megapdf_text_load(_core, CoreNative.TextBoxesOnly);
        if (text == IntPtr.Zero)
            return [];
        try
        {
            return ReadRuns(text, boxesOnly: true).Select(r => r.Run).ToList();
        }
        finally
        {
            CoreNative.megapdf_text_free(text);
        }
    }

    public void MoveTextBox(int objectIndex, PdfRect newBounds)
    {
        ThrowIfDisposed();
        // Translate in place so the bounds' bottom-left lands on the target (the core
        // keeps scale and rotation); callers pass bounds of the box's own size.
        if (CoreNative.megapdf_move_text_box(_core, objectIndex, newBounds.X, Height - newBounds.Bottom) != 0)
            throw new InvalidOperationException($"Object {objectIndex} is no longer a text object.");
    }

    public void RestoreTextRun(DetachedTextRun detached, int objectIndex)
    {
        ThrowIfDisposed();
        // A run taken with its hidden copies (#136) goes back as it was taken: each object at its own index.
        if (detached.Parts.Count > 1)
        {
            RestoreDetached(detached);
            return;
        }
        if (CoreNative.megapdf_restore_object(_core, detached.Handle, objectIndex) != 0)
            throw new InvalidOperationException("Could not restore the text.");
    }

    public void InsertStyledTextBox(int objectIndex, string text, string fontName,
                                    double fontSize, PdfPoint anchor, string id)
    {
        ThrowIfDisposed();
        if (!StandardTextBoxFonts.IsSupported(fontName))
            throw new ArgumentOutOfRangeException(nameof(fontName), fontName,
                "Text boxes are limited to the three standard faces (#43).");
        // The id-preserving restyle (#45), in the core: insert at the index, then
        // normalise onto the bounds anchor so a 12pt → 18pt change grows upward.
        if (CoreNative.megapdf_restyle_text_box(_core, objectIndex, text, fontName, fontSize,
                anchor.X, Height - anchor.Y, id) != 0)
            throw new InvalidOperationException("The restyled text box could not be placed.");
    }

    public void InsertTextRun(int objectIndex, string text, string fontName, double fontSize, PdfRect bounds)
    {
        ThrowIfDisposed();
        // Crash-recovery replay: bounds.Bottom is the baseline, the face the closest
        // standard one to the journalled name (#112).
        var status = CoreNative.megapdf_insert_text_run(_core, objectIndex, text, fontName, fontSize, bounds.X, Height - bounds.Bottom);
        if (status == CoreNative.ErrNoFont)
            throw new InvalidOperationException("No substitute font could be loaded.");
        if (status != 0)
            throw new InvalidOperationException("Could not insert the recreated text.");
    }

    internal static bool IsSubsetFontName(string baseName) => CoreNative.megapdf_is_subset_font_name(baseName) != 0;

    /// <summary>Maps an original font name to the closest standard-14 face (SDD §3.1 tier 2), as the core does.</summary>
    internal static string MapToStandardFont(string originalName)
    {
        var buffer = new byte[64];
        var length = (int)CoreNative.megapdf_map_to_standard_font(originalName, buffer, (nuint)buffer.Length);
        return System.Text.Encoding.UTF8.GetString(buffer, 0, length);
    }

    /// <summary>Test hook: runs the tier-2 substitution path unconditionally.</summary>
    internal void ForceSubstituteForTest(PdfTextRun run, string newText)
    {
        ApplyTextEdit(run.ObjectIndex, newText, forceSubstitute: true, out var replaced);
        CoreNative.megapdf_discard_detached(replaced);
    }

    public void SetFormFieldValue(PdfFormField field, string value)
    {
        ThrowIfDisposed();
        // Click to focus, select all, replace, release — in the core (#107).
        var (x, y) = FieldCentreInCropSpace(field);
        CoreNative.megapdf_form_set_text(_core, x, y, value);
    }

    public void ToggleCheckbox(PdfFormField field)
    {
        ThrowIfDisposed();
        // A simulated click is the same path the Chrome PDF viewer uses:
        // PDFium updates /V, /AS, and radio-group siblings consistently.
        var (x, y) = FieldCentreInCropSpace(field);
        CoreNative.megapdf_form_click(_core, x, y);
    }

    /// <summary>The field's centre in the core's crop space (bottom-left origin).</summary>
    private (double X, double Y) FieldCentreInCropSpace(PdfFormField field)
    {
        var centre = field.Bounds.Center;
        return (centre.X, Height - centre.Y);
    }

    public string AddImageStamp(ReadOnlyMemory<byte> bgra, int pixelWidth, int pixelHeight, PdfRect bounds, string? stampId = null)
    {
        ThrowIfDisposed();
        if (bgra.Length != pixelWidth * pixelHeight * 4)
            throw new ArgumentException("BGRA buffer size must be width*height*4.", nameof(bgra));

        var id = stampId ?? "sig:" + Guid.NewGuid().ToString("N");
        var rect = ViewToCrop(bounds);
        int status;
        unsafe
        {
            fixed (byte* pixels = bgra.Span)
                status = CoreNative.megapdf_add_image_stamp(_core, pixels, pixelWidth, pixelHeight, ref rect, id);
        }
        if (status != 0)
            throw new InvalidOperationException("Could not place the signature.");
        return id;
    }

    public StampImage? GetStampImage(string annotationId)
    {
        ThrowIfDisposed();
        var stamp = GetMegaPdfStamps().FirstOrDefault(s => s.Id == annotationId);
        if (stamp.Id is null)
            return null;
        // Native pixel size, not placement size, so repeated move cycles never lose
        // resolution — the core's rule.
        var image = CoreNative.megapdf_stamp_image_load(_core, stamp.AnnotIndex);
        if (image == IntPtr.Zero)
            return null;
        try
        {
            var width = CoreNative.megapdf_image_width(image);
            var height = CoreNative.megapdf_image_height(image);
            var pixels = new byte[(int)CoreNative.megapdf_image_pixels(image, null, 0)];
            CoreNative.megapdf_image_pixels(image, pixels, (nuint)pixels.Length);
            return new StampImage(pixels, width, height);
        }
        finally
        {
            CoreNative.megapdf_image_free(image);
        }
    }

    public void MoveStampAnnotation(string annotationId, PdfRect newBounds)
    {
        ThrowIfDisposed();
        // Extract at native resolution, remove, re-add under the same id — in the core,
        // because updating the annotation in place wipes its appearance stream.
        var rect = ViewToCrop(newBounds);
        if (CoreNative.megapdf_move_image_stamp(_core, annotationId, ref rect) != 0)
            throw new InvalidOperationException("Only image stamps (signatures) can be moved.");
    }

    public void RemoveStampAnnotation(string annotationId)
    {
        ThrowIfDisposed();
        var status = CoreNative.megapdf_remove_stamp(_core, annotationId);
        if (status == -1)
            throw new KeyNotFoundException($"No MegaPDF stamp with id {annotationId} on page {Index}.");
        if (status != 0)
            throw new InvalidOperationException("Could not remove the mark.");
    }

    public void Dispose()
    {
        if (_disposed)
            return;
        _disposed = true;
        lock (PdfiumLibrary.Lock)
        {
            // A page still open when its document closed went with it under the old contract:
            // megapdf_close freed the handle, and closing it again was a use after free (#145).
            // Since #536 the document waits for every page it handed out, so this can only be
            // a page whose use was never counted — it stays as the guard it always was rather
            // than a claim that the window is gone.
            //
            // Since #578's dead-handle contract, megapdf_close_page() on a page whose document
            // has already closed finds `page` and `owner` already nulled and only frees this
            // ~64-byte shell, not a use after free — accepting a dead handle is the whole point
            // of that contract. So the call below no longer needs to be routed around; making
            // it either way is what stops the leak (#583). This binding and the core it links
            // are always built from the same commit (MegaPDF.Core.csproj rebuilds
            // megapdf_core.dll/.dylib/.so from core/*.cpp whenever those sources change, and
            // Android/iOS compile the same sources straight into their own binaries), so there
            // is no older core this call could run against.
            //
            // FORM_OnBeforeClosePage + FPDF_ClosePage, in the core.
            CoreNative.megapdf_close_page(_core);
            if (!_owner.IsClosed)
                // Under the same lock as the close, so the document's Dispose is never woken to
                // find the page it was waiting for still open (#536). Left conditional, unlike
                // the native free above: this is bookkeeping for the document's own wait loop,
                // which has already finished in the case this guards, so there is nothing left
                // for it to release.
                _owner.ReleaseUse();
        }
    }

    private void ThrowIfDisposed() => ObjectDisposedException.ThrowIf(_disposed, this);
}
