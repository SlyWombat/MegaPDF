using System.Collections.ObjectModel;
using Avalonia.Media.Imaging;
using Avalonia.Threading;
using CommunityToolkit.Mvvm.ComponentModel;
using MegaPDF.Avalonia.Rendering;
using MegaPDF.Core.Engine;
using MegaPDF.Core.Viewing;

namespace MegaPDF.Avalonia.ViewModels;

/// <summary>
/// One page. Knows its size in points from the moment the document opens, so the
/// scroll extent is right before anything rasterises, and rasterises only when the
/// view actually realises it (SDD §4.5: opening a long document must not cost a
/// render per page).
///
/// Deliberately does NOT hold a live <see cref="IPdfPage"/>. Every edit operation
/// opens its own page handle and mutates the document underneath, so a cached
/// handle goes stale the moment a checkbox is ticked. Opening one per render is the
/// cost of being able to edit at all.
///
/// Rasterising happens off the UI thread (#95): a poster-sized scan takes seconds
/// to decode, and doing that inside <c>ContainerPrepared</c> froze the window for
/// the whole of it. A render request carries a generation number; whichever
/// request is newest when a raster arrives is the one that gets shown, and a
/// raster for a zoom that has since changed triggers the next render itself.
///
/// The generation number decides which raster is *shown*; it decides nothing about
/// the document underneath. That lifetime is the engine's rule (#536): a page handle
/// is a use of its document, and a document cannot close while one is outstanding —
/// so the handle this render opens on the pool thread outlives nothing, and closing
/// the tab in the middle of a render waits rather than freeing the page under it.
/// </summary>
public sealed partial class PageViewModel : ObservableObject, IDisposable
{
    private readonly IPdfDocument _document;
    private double _renderedZoom;
    private double _renderedDpiScale;
    private PageTint _renderedTint;
    private double _pendingZoom = -1;
    private double _pendingDpiScale = -1;
    private PageTint _pendingTint;
    private int _renderGeneration;
    private bool _disposed;

    /// <summary>
    /// The raster of a page too large to render at its ideal size (see
    /// <see cref="RenderLimits"/>), kept across zoom steps and scroll-outs: past the
    /// clamp every zoom asks for the same pixels, and below it the view scales the
    /// same raster down, so decoding the page once is enough until an edit (#94).
    /// </summary>
    private WriteableBitmap? _cappedImage;

    internal PageViewModel(IPdfDocument document, int index, double pointWidth, double pointHeight)
    {
        _document = document;
        Index = index;
        PointWidth = pointWidth;
        PointHeight = pointHeight;
    }

    /// <summary>
    /// Where this page stands in the document. Not readonly since #174: delete, reorder,
    /// insert and combine renumber pages, and the core's own contract 10 says the app
    /// renumbers its own index-keyed state after each one. Rebuilding the whole collection
    /// instead would cost an engine call per page — a thousand of them on #147's big file,
    /// to move one page — so the page objects survive and their indices follow them.
    /// </summary>
    public int Index { get; private set; }

    /// <summary>Page size in PDF points — the intrinsic size, before zoom.</summary>
    public double PointWidth { get; private set; }
    public double PointHeight { get; private set; }

    /// <summary>Its new index after a page operation (#174). Nothing else about the page changes.</summary>
    internal void Renumber(int index)
    {
        if (Index == index)
            return;
        Index = index;
        OnPropertyChanged(nameof(Index));
        OnPropertyChanged(nameof(PageNumberLabel));
        OnPropertyChanged(nameof(ThumbnailAccessibleName));
    }

    /// <summary>
    /// The page's size in points after a rotation (#174): the core reports the *rotated* size,
    /// so a quarter turn swaps width and height and the layout, the raster and the thumbnail
    /// are all wrong until they are told. The raster is dropped rather than scaled — the pixels
    /// are of the other way up.
    /// </summary>
    internal void Resize(double pointWidth, double pointHeight)
    {
        if (Math.Abs(PointWidth - pointWidth) < 0.01 && Math.Abs(PointHeight - pointHeight) < 0.01)
            return;
        PointWidth = pointWidth;
        PointHeight = pointHeight;
        ReleaseRetained();
        // Every rectangle the core reports for this page is in the rotated crop space now
        // (#439), so the interaction map has to be read again rather than turned by hand.
        Regions = [];
        OnPropertyChanged(nameof(PointWidth));
        OnPropertyChanged(nameof(PointHeight));
        OnPropertyChanged(nameof(LayoutWidth));
        OnPropertyChanged(nameof(LayoutHeight));
        OnPropertyChanged(nameof(ThumbnailWidth));
        OnPropertyChanged(nameof(ThumbnailHeight));
    }

    /// <summary>
    /// Layout size in device-independent pixels. Bound by the item template so a page
    /// that has not been rasterised yet still occupies the right space — without this,
    /// virtualization collapses the scrollbar as you scroll.
    /// </summary>
    public double LayoutWidth => PointWidth * PageBitmap.PointsToPixels * Zoom;
    public double LayoutHeight => PointHeight * PageBitmap.PointsToPixels * Zoom;

    [ObservableProperty]
    [NotifyPropertyChangedFor(nameof(LayoutWidth))]
    [NotifyPropertyChangedFor(nameof(LayoutHeight))]
    private double _zoom = 1.0;

    /// <summary>
    /// Reading mode's page colours (#511). The tint is baked into the raster by the
    /// core, so — unlike a highlight or a redaction mark — changing it really does mean
    /// a re-render: see <see cref="OnTintChanged"/>, which is also where the retained
    /// clamped raster is dropped, since it holds the old tint's pixels.
    /// </summary>
    [ObservableProperty]
    private PageTint _tint;

    partial void OnTintChanged(PageTint value)
    {
        // The retained raster (#94) is a whole page's pixels in the previous tint;
        // keeping it would serve sepia pixels to a night page for as long as the page
        // stays clamped. Dropped here rather than in StartRender, so the next render
        // is a real one.
        ReleaseRetained();
        // Only a realised page re-renders: the rest pick the new tint up when the view
        // realises them, which is what "switching tint re-renders the visible window
        // only" means (#511 — and what keyed the cache on tint in the first place).
        if (Image is not null)
            Rerender(_renderedDpiScale > 0 ? _renderedDpiScale : 1.0);
    }

    // Highlights are positioned in the same space as the page surface rather than
    // baked into the raster, so a zoom change repositions them without forcing a
    // re-render — and searching never invalidates a single bitmap.
    partial void OnZoomChanged(double value)
    {
        RebuildHighlights();
        // Marks are positioned the same way and were left out of this: a mark stayed at
        // the size and place the last zoom gave it, so zooming in left it sitting beside
        // the words it covers rather than over them (#173). Found in a real window; the
        // headless checks never zoom.
        RebuildRedactionMarks();
        RebuildTextSelection(); // and so is the text selection (#710)
        PlaceBusy();
    }

    // --- Selected text (#710) ---

    /// <summary>The selected text's highlight on this page, one rectangle per line, in device-independent pixels.</summary>
    public ObservableCollection<SelectionRect> TextSelectionRects { get; } = [];

    private IReadOnlyList<PdfRect> _textSelection = [];

    /// <summary>This page's share of the selection, in page points; empty for none.</summary>
    internal void SetTextSelection(IReadOnlyList<PdfRect> rects)
    {
        if (rects.Count == 0 && _textSelection.Count == 0)
            return;
        _textSelection = rects;
        RebuildTextSelection();
    }

    /// <summary>What is highlighted here now, in page points, for the self-test.</summary>
    internal IReadOnlyList<PdfRect> TextSelectionForTest => _textSelection;

    private void RebuildTextSelection()
    {
        TextSelectionRects.Clear();
        var scale = PageBitmap.PointsToPixels * Zoom;
        foreach (var r in _textSelection)
            TextSelectionRects.Add(new SelectionRect(r.X * scale, r.Y * scale, Math.Max(1, r.Width * scale), Math.Max(1, r.Height * scale)));
    }

    // --- Page-level busy work (#145): the #139 check, the text-edit check, applying a change ---

    private PdfRect? _busyArea;

    /// <summary>A spinner on this page, with no particular line: at the top of the page.</summary>
    [ObservableProperty]
    private bool _showsBusyOnPage;

    /// <summary>A spinner under one line: the text-edit check, or the edit it gates.</summary>
    [ObservableProperty]
    private bool _showsBusyOnLine;

    [ObservableProperty]
    private string _busyLabel = "";

    [ObservableProperty]
    private global::Avalonia.Thickness _busyMargin;

    [ObservableProperty]
    private double _busyWidth = 48;

    /// <summary>Set by the main view model from its busy state.</summary>
    internal void ShowBusy(bool show, PdfRect? area, string label)
    {
        _busyArea = area;
        BusyLabel = label;
        ShowsBusyOnLine = show && area is not null;
        ShowsBusyOnPage = show && area is null;
        PlaceBusy();
    }

    /// <summary>Under the line, in the page surface's device-independent pixels.</summary>
    private void PlaceBusy()
    {
        if (_busyArea is not { } area)
            return;
        var scale = PageBitmap.PointsToPixels * Zoom;
        BusyMargin = new global::Avalonia.Thickness(area.X * scale, (area.Y + area.Height) * scale + 2, 0, 0);
        BusyWidth = Math.Max(48, area.Width * scale);
    }

    /// <summary>Search hits on this page, in device-independent pixels.</summary>
    public ObservableCollection<Highlight> Highlights { get; } = [];

    private IReadOnlyList<(PdfRect Rect, bool FromScan)> _matchRects = [];
    private int _currentMatch = -1;

    internal void SetMatches(IReadOnlyList<(PdfRect Rect, bool FromScan)> rects, int currentIndex)
    {
        _matchRects = rects;
        _currentMatch = currentIndex;
        RebuildHighlights();
        RebuildRedactionMarks();
    }

    private void RebuildHighlights()
    {
        Highlights.Clear();
        var scale = PageBitmap.PointsToPixels * Zoom;
        for (var i = 0; i < _matchRects.Count; i++)
        {
            var (r, fromScan) = _matchRects[i];
            Highlights.Add(new Highlight(
                r.X * scale, r.Y * scale, r.Width * scale, r.Height * scale, i == _currentMatch, fromScan));
        }
    }

    /// <summary>
    /// Areas marked for redaction on this page (#173), in device-independent pixels.
    ///
    /// Drawn over the page rather than into it, because a mark is not page content and is
    /// never written to the file: the core keeps it, the view shows it. That also means
    /// marking costs no re-render — the raster is untouched — so marking a dozen words on
    /// a heavy page is instant.
    /// </summary>
    public ObservableCollection<RedactionMarkView> RedactionMarks { get; } = [];

    private IReadOnlyList<RedactionMark> _marks = [];
    private int _selectedMark = -1;

    internal void SetRedactionMarks(IReadOnlyList<RedactionMark> marks, int selectedMarkId)
    {
        _marks = marks;
        _selectedMark = selectedMarkId;
        RebuildRedactionMarks();
    }

    private void RebuildRedactionMarks()
    {
        RedactionMarks.Clear();
        var scale = PageBitmap.PointsToPixels * Zoom;
        foreach (var mark in _marks)
        {
            RedactionMarks.Add(new RedactionMarkView(mark.MarkId, mark.Bounds.X * scale, mark.Bounds.Y * scale,
                mark.Bounds.Width * scale, mark.Bounds.Height * scale, mark.MarkId == _selectedMark));
        }
    }

    // --- The thumbnail, for the Pages sidebar (#174) --------------------------
    //
    // Its own small raster, not a scaled copy of the page's: the page raster only exists
    // while the view has realised the page, and is up to 128 MB when it does. A thumbnail
    // is ~40 KB, is drawn once per page and survives scrolling the document, which is what
    // makes a strip of them affordable on #147's thousand-page file. Lazily, and only for
    // the thumbnails the strip has actually realised — the strip virtualizes like the page
    // list does, so opening a long document costs no thumbnail at all until it is opened.

    /// <summary>The thumbnail's width in device-independent pixels; its height follows the page.</summary>
    public const double ThumbnailBoxWidth = 104;

    /// <summary>Laid out before the raster exists, so the strip's extent is right from the start.</summary>
    public double ThumbnailWidth => PointWidth >= PointHeight
        ? ThumbnailBoxWidth
        : ThumbnailBoxWidth * PointWidth / PointHeight;

    public double ThumbnailHeight => PointWidth >= PointHeight
        ? ThumbnailBoxWidth * PointHeight / PointWidth
        : ThumbnailBoxWidth;

    [ObservableProperty]
    private WriteableBitmap? _thumbnail;

    private bool _thumbnailPending;

    /// <summary>Counts invalidations, so a thumbnail begun before one never lands after it (#923).</summary>
    private int _thumbnailGeneration;

    /// <summary>The page number under the thumbnail: the number alone, as both desktops show it.</summary>
    public string PageNumberLabel => (Index + 1).ToString(System.Globalization.CultureInfo.CurrentCulture);

    /// <summary>
    /// What a screen reader reads for the row. "3" alone is what a sighted person needs under a
    /// picture of the page and is useless without it, so the row says "Page 3".
    /// </summary>
    public string ThumbnailAccessibleName => Strings.PageThumbnailName(Index + 1);

    /// <summary>
    /// Draws the thumbnail if it is missing. Called when the strip realises the row; cheap to
    /// call again, which is what lets the same call sit on a rotation and on a realisation.
    /// </summary>
    internal void EnsureThumbnail()
    {
        if (_disposed || _thumbnailPending || Thumbnail is not null)
            return;
        _thumbnailPending = true;
        var generation = _thumbnailGeneration;
        var document = _document;
        var index = Index;
        var (pixelWidth, pixelHeight) = RenderLimits.Fit(
            ThumbnailWidth * PageBitmap.PointsToPixels, ThumbnailHeight * PageBitmap.PointsToPixels);
        Task.Run(() =>
        {
            if (_disposed)
                return (RenderedPage?)null;
            using var page = document.GetPage(index);
            // Untinted, always: the strip is a map of the document, not a second view of it.
            return page.Render(Math.Max(1, pixelWidth), Math.Max(1, pixelHeight));
        }).ContinueWith(task => Dispatcher.UIThread.Post(() =>
        {
            if (generation != _thumbnailGeneration)
                return; // of the page as it was before it changed
            _thumbnailPending = false;
            if (_disposed || task.IsFaulted || task.Result is not { } rendered)
                return;
            var previous = Thumbnail;
            Thumbnail = PageBitmap.FromRenderedPage(rendered);
            previous?.Dispose();
        }), TaskScheduler.Default);
    }

    /// <summary>Throws away the thumbnail so the next realisation draws it again (a rotation, an edit).</summary>
    internal void InvalidateThumbnail()
    {
        _thumbnailGeneration++;
        _thumbnailPending = false;
        var previous = Thumbnail;
        Thumbnail = null;
        previous?.Dispose();
        OnPropertyChanged(nameof(PageNumberLabel));
        OnPropertyChanged(nameof(ThumbnailAccessibleName));
    }

    [ObservableProperty]
    private WriteableBitmap? _image;

    /// <summary>
    /// The engine could not rasterise this page (#93). The slot says so instead of
    /// staying a blank sheet, and stops asking until something changes.
    /// </summary>
    [ObservableProperty]
    private bool _renderFailed;

    /// <summary>Whether the view has realised this page and it currently holds a raster.</summary>
    internal bool IsRealised => Image is not null;

    /// <summary>Whether a raster is on its way for the current zoom (tests and diagnostics).</summary>
    internal bool IsRenderPending => _pendingZoom >= 0;

    /// <summary>
    /// Rasterises at the current zoom if what we have isn't already that, or already
    /// on its way. Cheap to call on every scroll or zoom tick — the equality guards
    /// are what make it so.
    /// </summary>
    internal void EnsureRendered(double dpiScale)
    {
        // The tint joins zoom and DPI scale in both guards (#511): what is on screen is
        // only "already that" if it was drawn in the tint that is current now, and a
        // request already in flight only counts if it is for this tint.
        if (Image is not null && _renderedZoom == Zoom && _renderedDpiScale == dpiScale && _renderedTint == Tint)
            return;
        if (_pendingZoom == Zoom && _pendingDpiScale == dpiScale && _pendingTint == Tint)
            return;
        StartRender(dpiScale, invalidate: false);
    }

    /// <summary>
    /// What is interactive on this page, in HitTest priority order. Built once per
    /// raster and consulted in memory, so telling the cursor what it is over costs
    /// nothing — hit-testing the engine on every pointer move would mean opening a
    /// page per mouse movement (SDD §2.2: the cursor is the mode).
    /// </summary>
    internal IReadOnlyList<(PdfRect Bounds, PageHitKind Kind)> Regions { get; private set; } = [];

    /// <summary>
    /// Builds the interaction map if it is missing, WITHOUT rasterising.
    ///
    /// The two were coupled at first — the map was a by-product of Rerender — which
    /// made keyboard traversal (#2) force a full page render just to learn what was
    /// on a page, and made it impossible to test at all without a graphics stack.
    /// The map only needs the engine; the raster is a separate concern.
    /// </summary>
    internal void EnsureRegions()
    {
        if (Regions.Count > 0)
            return;
        using var page = _document.GetPage(Index);
        Regions = BuildRegions(page);
    }

    private static List<(PdfRect, PageHitKind)> BuildRegions(IPdfPage page)
    {
        var regions = new List<(PdfRect, PageHitKind)>();

        foreach (var stamp in page.GetStamps())
            regions.Add((stamp.Bounds, PageHitKind.StampAnnotation));
        // Before body text, so hovering added text offers the move affordance rather
        // than a caret.
        foreach (var box in page.GetTextBoxes())
            regions.Add((box.Bounds, PageHitKind.TextBox));
        foreach (var field in page.GetFormFields())
        {
            var kind = field.Kind switch
            {
                FormFieldKind.Text => PageHitKind.FormTextField,
                FormFieldKind.Checkbox or FormFieldKind.RadioButton => PageHitKind.FormCheckbox,
                _ => PageHitKind.None,
            };
            if (kind != PageHitKind.None)
                regions.Add((field.Bounds, kind));
        }
        foreach (var line in page.GetTextLines())
            regions.Add((line.Bounds, PageHitKind.TextRun));
        foreach (var whiteout in page.GetWhiteouts())
            regions.Add((whiteout.Bounds, PageHitKind.Whiteout));
        foreach (var square in page.DetectCheckboxSquares())
            regions.Add((square, PageHitKind.DrawnCheckbox));

        return regions;
    }

    /// <summary>
    /// The same regions in reading order — top to bottom, then left to right within
    /// a line — which is what Tab traversal needs (#2). <see cref="Regions"/> is
    /// ordered by hit-test priority instead, because a click wants the topmost
    /// thing and the keyboard wants the next thing.
    ///
    /// The ordering itself lives in Core (<see cref="PageReadingOrder"/>) so the
    /// Windows app tabs through a page in exactly the same order.
    /// </summary>
    internal IReadOnlyList<(PdfRect Bounds, PageHitKind Kind)> RegionsInReadingOrder() =>
        PageReadingOrder.Order(Regions);

    /// <summary>What is under this point, in page space. Empty means bare page.</summary>
    internal PageHitKind KindAt(PdfPoint point)
    {
        foreach (var (bounds, kind) in Regions)
        {
            if (point.X >= bounds.X && point.X <= bounds.X + bounds.Width
                && point.Y >= bounds.Y && point.Y <= bounds.Y + bounds.Height)
                return kind;
        }
        return PageHitKind.None;
    }

    /// <summary>
    /// Unconditional re-raster — what an edit needs, since the zoom hasn't changed.
    /// The current raster stays on screen until the new one arrives.
    /// </summary>
    internal void Rerender(double dpiScale) => StartRender(dpiScale, invalidate: true);

    /// <summary>
    /// Every picture of this page is of content a redaction has just removed (#923): the one on
    /// screen, one still being drawn, one kept for later, and the thumbnail.
    /// </summary>
    internal void RedrawAfterRedaction(double dpiScale)
    {
        if (IsRealised || IsRenderPending)
            Rerender(dpiScale);
        else
            ReleaseRetained();

        var hadThumbnail = Thumbnail is not null || _thumbnailPending;
        InvalidateThumbnail();
        if (hadThumbnail)
            EnsureThumbnail();
    }

    private void StartRender(double dpiScale, bool invalidate)
    {
        if (_disposed)
            return;

        var zoom = Zoom;
        var tint = Tint;
        var generation = ++_renderGeneration;
        _pendingZoom = zoom;
        _pendingDpiScale = dpiScale;
        _pendingTint = tint;

        if (invalidate)
        {
            // The page changed, so a retained raster is wrong now. It may still be
            // the one on screen; it is disposed when the replacement lands.
            _cappedImage = null;
        }
        else if (_cappedImage is { } kept)
        {
            // Served from the retained raster at any zoom (#94); the view scales it.
            // Only ever reached in the tint it was drawn in — OnTintChanged drops it.
            Apply(kept, Regions, zoom, dpiScale, tint, generation, wasCapped: true);
            return;
        }

        var idealWidth = PointWidth * PageBitmap.PointsToPixels * zoom * dpiScale;
        var idealHeight = PointHeight * PageBitmap.PointsToPixels * zoom * dpiScale;
        var capped = RenderLimits.IsCapped(idealWidth, idealHeight);
        var (pixelWidth, pixelHeight) = RenderLimits.Fit(idealWidth, idealHeight);
        var document = _document;
        var index = Index;
        // An empty slot gets a quarter-size preview first (#94): a sixteenth of the
        // work for anything fill-rate bound, so a heavy page shows something within a
        // frame or two. A slot that already has a raster needs none — the item
        // template stretches the old raster to the new layout size until the full
        // render lands, which is the same effect for free.
        var wantPreview = Image is null && !capped;
        var (previewWidth, previewHeight) = RenderLimits.Fit(idealWidth / 4, idealHeight / 4);

        Task.Run(() =>
        {
            // A cheap way out for a raster nobody will look at: closing the tab disposes
            // every page before the document, so a request still queued here when that
            // happens costs nothing rather than opening a page handle the close then has
            // to wait for (#536). Only an economy — the document itself is what makes the
            // close safe, and GetPage below refuses once it has begun closing.
            if (_disposed)
                return ((RenderedPage?)null, (IReadOnlyList<(PdfRect, PageHitKind)>)[]);
            using var page = document.GetPage(index);
            if (wantPreview)
            {
                var small = page.Render(previewWidth, previewHeight, tint);
                Dispatcher.UIThread.Post(() => ApplyPreview(small, dpiScale, generation));
            }
            var rendered = page.Render(pixelWidth, pixelHeight, tint);
            // Refreshed alongside the raster, because an edit changes both.
            var regions = (IReadOnlyList<(PdfRect, PageHitKind)>)BuildRegions(page);
            return ((RenderedPage?)rendered, regions);
        }).ContinueWith(task => Dispatcher.UIThread.Post(() =>
        {
            if (_disposed || generation != _renderGeneration)
                return; // superseded by a newer request, or the document is gone
            if (task.IsFaulted)
            {
                Console.Error.WriteLine($"page {index + 1}: render failed: {task.Exception?.GetBaseException().Message}");
                _pendingZoom = -1;
                _pendingDpiScale = -1;
                RenderFailed = true;
                return;
            }
            var (rendered, regions) = task.Result;
            if (rendered is null)
                return; // the page was disposed before this request reached the engine
            Apply(PageBitmap.FromRenderedPage(rendered), regions, zoom, dpiScale, tint, generation, capped);
        }), TaskScheduler.Default);
    }

    /// <summary>UI thread: the stand-in raster, shown only while the slot is still empty.</summary>
    private void ApplyPreview(RenderedPage small, double dpiScale, int generation)
    {
        if (_disposed || generation != _renderGeneration || Image is not null)
            return;
        // Not recorded as rendered: EnsureRendered keeps treating the page as pending
        // until the full raster arrives through Apply.
        Image = PageBitmap.FromRenderedPage(small);
    }

    /// <summary>UI thread: shows a raster, then chases the zoom if it moved while rendering.</summary>
    private void Apply(WriteableBitmap next, IReadOnlyList<(PdfRect, PageHitKind)> regions,
                       double zoom, double dpiScale, PageTint tint, int generation, bool wasCapped)
    {
        if (_disposed || generation != _renderGeneration)
            return;

        var previous = Image;
        Image = next;
        Regions = regions;
        RenderFailed = false;
        _renderedZoom = zoom;
        _renderedDpiScale = dpiScale;
        _renderedTint = tint;
        _pendingZoom = -1;
        _pendingDpiScale = -1;
        if (wasCapped)
        {
            var displaced = _cappedImage;
            _cappedImage = next;
            if (!ReferenceEquals(displaced, next) && !ReferenceEquals(displaced, previous))
                displaced?.Dispose();
            RetainedRasters.Touch(this);
        }
        if (!ReferenceEquals(previous, next) && !ReferenceEquals(previous, _cappedImage))
            previous?.Dispose();

        // The zoom — or the tint (#511) — moved while this was rendering; the page is
        // on screen, so it follows up itself rather than waiting for a scroll to notice.
        if (Zoom != zoom || Tint != tint)
            EnsureRendered(dpiScale);
    }

    /// <summary>Drops the raster but keeps the page, for when it scrolls out of view.</summary>
    internal void Unrender()
    {
        _renderGeneration++; // an in-flight raster for a page nobody is looking at is dropped
        _pendingZoom = -1;
        _pendingDpiScale = -1;
        var previous = Image;
        Image = null;
        _renderedZoom = 0;
        if (!ReferenceEquals(previous, _cappedImage))
            previous?.Dispose();
    }

    /// <summary>Lets go of the retained raster; what is on screen stays until it is replaced.</summary>
    private void ReleaseRetained()
    {
        var capped = _cappedImage;
        _cappedImage = null;
        if (capped is not null && !ReferenceEquals(capped, Image))
            capped.Dispose();
    }

    public void Dispose()
    {
        _disposed = true;
        _renderGeneration++;
        RetainedRasters.Forget(this);
        var image = Image;
        Image = null;
        var capped = _cappedImage;
        _cappedImage = null;
        var thumbnail = Thumbnail;
        Thumbnail = null;
        image?.Dispose();
        if (!ReferenceEquals(capped, image))
            capped?.Dispose();
        thumbnail?.Dispose();
    }

    /// <summary>
    /// Bounds how many clamped rasters stay alive across the whole app: each is up
    /// to 128 MB, and a scanned book could otherwise retain one per page. UI thread only.
    /// </summary>
    private static class RetainedRasters
    {
        private const int Capacity = 2;
        private static readonly LinkedList<PageViewModel> Recent = new();

        public static void Touch(PageViewModel page)
        {
            Recent.Remove(page);
            Recent.AddFirst(page);
            while (Recent.Count > Capacity)
            {
                var oldest = Recent.Last!.Value;
                Recent.RemoveLast();
                oldest.ReleaseRetained();
            }
        }

        public static void Forget(PageViewModel page) => Recent.Remove(page);
    }
}

/// <summary>
/// One search hit, already in device-independent pixels relative to the page
/// surface. <paramref name="IsCurrent"/> distinguishes the hit the user is on from
/// the rest, which is the difference between "there are 40 matches" and "you are
/// looking at match 7".
/// </summary>
/// <summary>
/// One area marked for redaction, already in device-independent pixels relative to the page
/// surface (#173). Translucent with an outline, so the user can still read what they are
/// about to remove — which is the whole point of marking before applying.
/// </summary>
public sealed record RedactionMarkView(int MarkId, double X, double Y, double Width, double Height, bool IsSelected)
{
    /// <summary>Positioned as a margin, for the reason <see cref="Highlight.Margin"/> gives.</summary>
    public global::Avalonia.Thickness Margin => new(X, Y, 0, 0);
}

/// <summary>One line of the selected text's highlight (#710), placed the way <see cref="Highlight"/> is.</summary>
public sealed record SelectionRect(double X, double Y, double Width, double Height)
{
    public global::Avalonia.Thickness Margin => new(X, Y, 0, 0);
}

public sealed record Highlight(double X, double Y, double Width, double Height, bool IsCurrent, bool FromScan = false)
{
    /// <summary>
    /// Position expressed as a margin inside a top-left aligned panel, rather than
    /// Canvas.Left/Top. An attached property set from an ItemContainerTheme resolves
    /// its binding against the enclosing x:DataType — the page, not the hit — so
    /// compiled bindings reject it. A margin is bound on the item itself and needs
    /// no container theme at all.
    /// </summary>
    public global::Avalonia.Thickness Margin => new(X, Y, 0, 0);
}
