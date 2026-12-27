using System.Collections.ObjectModel;
using System.Runtime.InteropServices.WindowsRuntime;
using CommunityToolkit.Mvvm.ComponentModel;
using CommunityToolkit.Mvvm.Input;
using MegaPDF.Core.Editing;
using MegaPDF.Core.Engine;
using MegaPDF.Core.Engine.Pdfium;
using MegaPDF.Core.Imaging;
using MegaPDF.Core.Recovery;
using MegaPDF.Core.Services;
using MegaPDF.Core.Viewing;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Automation;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Media;
using Microsoft.UI.Xaml.Media.Imaging;
using Windows.Storage.Pickers;

namespace MegaPDF.App;

/// <summary>A clickable area on a page, cached so hover affordances don't hit the engine.</summary>
public sealed record InteractiveRegion(PdfRect Bounds, PageHitKind Kind);

/// <summary>
/// One page slot: geometry is always present; the bitmap and interaction map exist
/// only while the page is inside the render window (SDD §4.2 virtualization).
/// </summary>
public sealed record PageView(
    int Index,
    ImageSource? Source,
    double PointsWidth,
    double PointsHeight,
    double Width,
    double Height,
    IReadOnlyList<InteractiveRegion> Regions)
{
    /// <summary>Narrator/UIA name for the page surface.</summary>
    public string AccessibleName => Strings.PageN(Index + 1);

    /// <summary>Find-match highlights at this slot's zoom; empty when no search is active.</summary>
    public IReadOnlyList<SearchHighlight> Highlights { get; init; } = [];

    /// <summary>
    /// The engine could not rasterise this page (#93). The slot says so instead of
    /// staying a blank sheet, and the viewport loop stops asking for it.
    /// </summary>
    public bool RenderFailed { get; init; }

    /// <summary>
    /// The bitmap is a stand-in — a quarter-size raster, or the previous zoom's
    /// raster stretched to the new size — and the full render is still owed (#94).
    /// </summary>
    public bool IsPreview { get; init; }

    /// <summary>
    /// The page colours this slot's bitmap was drawn in (#510). Carried on the slot so
    /// a tint change can be noticed by the viewport loop the same way a stale preview
    /// is — which means the page keeps showing its old pixels until the new ones
    /// arrive, instead of blanking while it re-renders.
    /// </summary>
    public PageTint Tint { get; init; }

    public Visibility FailedVisibility => RenderFailed ? Visibility.Visible : Visibility.Collapsed;
    public string FailedMessage => Strings.PageRenderFailed;
}

/// <summary>
/// One document-wide find hit: the page and the rectangles that cover it. <paramref name="FromScan"/> is a hit
/// the OS recogniser read off a scanned page (#676) rather than one the document's own text holds:
/// machine-derived, can be wrong, so the page draws it differently.
/// </summary>
internal readonly record struct FoundMatch(int PageIndex, IReadOnlyList<PdfRect> Rects, bool FromScan = false);

/// <summary>One find-match rectangle on a page, in DIPs (zoom baked in at creation).</summary>
public sealed record SearchHighlight(double X, double Y, double Width, double Height, bool IsCurrent, bool FromScan = false)
{
    public Thickness Margin => new(X, Y, 0, 0);

    /// <summary>
    /// Hue, not opacity, separates "one of forty hits" from "the hit you are on":
    /// cyan for every match, brand blue for the current one (issue #26, and
    /// docs/design-tokens.md §1.2). Two strengths of one colour are hard to tell
    /// apart on a dark scan; two colours are not. The tokens carry their own alpha.
    /// </summary>
    public Brush Fill => Brand.Brush(IsCurrent ? "BrandFindMatchCurrentBrush" : "BrandFindMatchBrush");

    /// <summary>
    /// The current match is also outlined so it stands out beside its neighbors. A hit read from a
    /// scan has a dashed edge (#676): a shape, not a colour, so it survives dark mode and colour
    /// blindness. Over the current hit's outline the dashes are white, or the outline would hide them.
    /// </summary>
    public Brush Stroke => IsCurrent && FromScan
        ? new SolidColorBrush(Microsoft.UI.Colors.White)
        : IsCurrent || FromScan
            ? Brand.Brush("BrandAccentBrush")
            : new SolidColorBrush(Microsoft.UI.Colors.Transparent);

    public double StrokeThickness => IsCurrent || FromScan ? 1.5 : 0;

    public Microsoft.UI.Xaml.Media.DoubleCollection Dashes => FromScan ? [4, 3] : [];
}

/// <summary>
/// A library signature shown in the flyout. The thumbnail arrives after the card does
/// (#402): it is decoded from bytes the app has read, on the UI thread, never from a file
/// URI XAML would go and open on its own — a PNG deleted under that decode failed inside
/// XAML, which is where the one RPC_E_WRONG_THREAD crash came from.
/// </summary>
/// <param name="isMissing">
/// The index names this signature but its image is gone (#402): the card says so, offers
/// Delete, and cannot be picked or renamed.
/// </param>
public sealed partial class SignatureItem(Guid id, string name, string pngPath, bool isMissing) : ObservableObject
{
    public Guid Id { get; } = id;
    public string PngPath { get; } = pngPath;

    [ObservableProperty]
    [NotifyPropertyChangedFor(nameof(AccessibleName))]
    private string _name = name;

    [ObservableProperty]
    private ImageSource? _thumbnail;

    [ObservableProperty]
    [NotifyPropertyChangedFor(nameof(AccessibleName), nameof(IsPresent), nameof(MissingVisibility), nameof(NameOpacity))]
    private bool _isMissing = isMissing;

    /// <summary>The image is there: the card can be picked and the name changed.</summary>
    public bool IsPresent => !IsMissing;

    public Visibility MissingVisibility => IsMissing ? Visibility.Visible : Visibility.Collapsed;

    /// <summary>A missing signature's name is dimmed, the way a missing recent document's is (#165).</summary>
    public double NameOpacity => IsMissing ? 0.6 : 1;

    /// <summary>Narrator name for the card: the signature's name, then what it is, then that the image is gone.</summary>
    public string AccessibleName => IsMissing ? Strings.SignatureCardMissingName(Name) : Strings.SignatureCardName(Name);
}

/// <summary>
/// A recent document on the empty state (#165): its name, and where it lives, so two
/// files called "scan.pdf" can be told apart without hovering.
/// </summary>
/// <param name="Location">The folder, as Explorer names it: "Documents › Clients › Smith".</param>
/// <param name="IsMissing">The file is no longer there; the row says so and offers to remove it.</param>
public sealed record RecentDocument(string Name, string Path, string Location, bool IsMissing)
{
    /// <summary>Narrator reads the name and where it is, since the names repeat.</summary>
    public string AccessibleName => IsMissing
        ? Strings.RecentItemMissingName(Name, Location)
        : Strings.RecentItemName(Name, Location);

    /// <summary>A missing file's name and icon are dimmed, the way Explorer greys one out.</summary>
    public double MissingOpacity => IsMissing ? 0.5 : 1.0;

    /// <summary>The location line, prefixed with "Not found" when the file has gone.</summary>
    public string LocationLine => IsMissing ? $"{Strings.RecentNotFound} · {Location}" : Location;
}

/// <param name="host">
/// The window hosting this document right now — dialogs need its <c>XamlRoot</c>, pickers its
/// hwnd, rendering its display scale. A function, not a window, so a tab torn out into another
/// window (#711) takes its document with it: <see cref="SetHost"/> re-points it, and every read
/// goes through <c>window</c> below, so nothing caches the old window.
/// </param>
/// <param name="settings">
/// Shared with every other document in the process (#348 §6.3): each used to construct its
/// own <see cref="AppSettings"/>, and whichever saved last silently overwrote every setting
/// the others had changed. Now there is exactly one instance per process, owned by
/// <see cref="App"/> and handed down through <see cref="ShellViewModel"/>.
/// </param>
/// <param name="recentFiles">Shared for the same reason as <paramref name="settings"/> — one <see cref="RecentFiles"/> list, not one per document.</param>
/// <param name="signatureLibrary">Shared for the same reason — a signature added in one tab must appear in every other tab's flyout.</param>
public partial class DocumentViewModel(Func<Window> host, AppSettings settings, RecentFiles recentFiles, SignatureLibrary signatureLibrary) : ObservableObject, IDisposable
{
    private static readonly IPdfEngine Engine = new PdfiumEngine();

    private Func<Window> _host = host;

    /// <summary>The window this document is in now (#711). Always read through here, never kept.</summary>
    private Window window => _host();

    /// <summary>
    /// Re-homes the document in another window (#711): the tab moved, the document did not. Dialogs,
    /// pickers and the render scale follow from the next call on.
    /// </summary>
    internal void SetHost(Func<Window> newHost) => _host = newHost;

    private readonly UndoStack _undoStack = new();

    /// <summary>Pages already asked about in this document (#139): the warning comes once per page.</summary>
    private readonly PageRegenerationWarnings _pageWarnings = new();
    private readonly RecoveryJournal _journal = new();

    // --- Busy state (#145) ---

    /// <summary>
    /// The document's busy state: editing and file commands wait at once, the strip under the
    /// toolbar (or a spinner on the page) shows after 0.5 s. Created with the window, on the UI thread.
    /// </summary>
    public BusyState Busy { get; } = new();

    /// <summary>Nothing blocking is running.</summary>
    public bool IsIdle => !Busy.IsBusy;

    /// <summary>Counts edits, undos and redos: a save marks the document saved only if none ran meanwhile (D3, #145).</summary>
    private int _editCount;

    /// <summary>Called once by the window: commands and flags follow the busy state.</summary>
    public void WatchBusyState() => Busy.PropertyChanged += (_, e) =>
    {
        if (e.PropertyName != nameof(BusyState.IsBusy))
            return;
        OnPropertyChanged(nameof(IsIdle));
        OnPropertyChanged(nameof(IsEditingAllowed));
        OnPropertyChanged(nameof(IsSigningAllowed));
        OnPropertyChanged(nameof(IsTextBoxAllowed));
        OnPropertyChanged(nameof(IsPrintAllowed));
        SaveCommand.NotifyCanExecuteChanged();
        SaveAsCommand.NotifyCanExecuteChanged();
        SecurityCommand.NotifyCanExecuteChanged();
        ShrinkForEmailCommand.NotifyCanExecuteChanged();
        UndoCommand.NotifyCanExecuteChanged();
        RedoCommand.NotifyCanExecuteChanged();
        RaisePageCommands();   // #174: every page tool waits too, like every other tool
    };

    private static string SaveStageLabel(VerifiedSave.SaveStage stage) =>
        stage == VerifiedSave.SaveStage.Verifying ? Strings.BusyCheckingSavedFile : Strings.BusySaving;

    /// <summary>
    /// Starts the #139 check for a page in the background (#145): when it is first shown, when
    /// Add text or Whiteout is armed on it, and when an added box or cover is selected on it, so
    /// the answer is usually ready by the change.
    /// </summary>
    public void PreparePageCheck(int pageIndex)
    {
        if (_document is not { } document || pageIndex < 0 || pageIndex >= Pages.Count)
            return;
        if (!Capabilities.CanEditContent && !Capabilities.CanAddText)
            return;
        _pageWarnings.Prepare(document, pageIndex);
    }

    partial void OnCurrentPageChanged(int value)
    {
        PreparePageCheck(value - 1);
        // #174: with nothing selected in the Pages pane, the page commands act on the page in
        // view, so which page that is decides whether Move Page Earlier (say) can run at all.
        if (!HasPageSelection)
            RaisePageCommands();
    }

    /// <summary>
    /// Save, Don't save or Cancel when the open document has unsaved changes — before closing
    /// and, since #145 (D5), before another document replaces it. True when the caller may go
    /// on: nothing unsaved, saved, or Don't save. Waits for a save still running first.
    /// </summary>
    public async Task<bool> ConfirmSaveChangesAsync()
    {
        await Busy.WhenIdleAsync();
        if (_document is null || !HasUnsavedChanges || window.Content?.XamlRoot is not { } xamlRoot)
            return true;

        var dialog = new ContentDialog
        {
            Title = Strings.SaveChangesTitle(OpenDocumentName),
            Content = Strings.SaveChangesBody,
            PrimaryButtonText = Strings.Save,
            SecondaryButtonText = Strings.DontSave,
            CloseButtonText = Strings.Cancel,
            DefaultButton = ContentDialogButton.Primary,
            XamlRoot = xamlRoot,
        };
        switch (await dialog.ShowOneAtATimeAsync())
        {
            case ContentDialogResult.Primary:
                // #633: the document is going, and its history with it, so this save does not ask.
                _savingFromSaveChangesPrompt = true;
                try { await SaveCommand.ExecuteAsync(null); }
                finally { _savingFromSaveChangesPrompt = false; }
                return !HasUnsavedChanges;
            case ContentDialogResult.Secondary:
                return true;
            default:
                return false;
        }
    }

    /// <summary>
    /// The text-edit check before the line editor opens (#118): a dry run of the rewrite, about
    /// three seconds on a heavy page. Off the UI thread, under a spinner on the line, while
    /// clicks are ignored (#145). Null when every run of the line can be changed.
    /// </summary>
    public async Task<LayoutVerdict?> CheckLineAsync(int pageIndex, PdfTextLine line)
    {
        using (Busy.Begin(Strings.BusyCheckingPage, scope: BusyScope.Page, pageIndex: pageIndex, area: line.Bounds))
            return await Task.Run(() => LineLayoutRefusal(pageIndex, line));
    }

    // --- Settings (SDD §2.2 flyout; deliberately tiny) ---

    public CheckMarkStyle MarkStyle
    {
        get => settings.MarkStyle;
        set => settings.MarkStyle = value;
    }

    public string ThemeSetting
    {
        get => settings.Theme;
        set => settings.Theme = value;
    }

    /// <summary>"" follows Windows; otherwise a BCP-47 tag such as "fr-CA". Applied at startup by App.</summary>
    public string LanguageSetting
    {
        get => settings.Language;
        set => settings.Language = value;
    }

    public bool ReopenLastFile
    {
        get => settings.ReopenLastFile;
        set => settings.ReopenLastFile = value;
    }

    public bool FlattenOnSave
    {
        get => settings.FlattenOnSave;
        set => settings.FlattenOnSave = value;
    }

    // --- Per-document view state (SDD §3.4: restore last scroll position) ---

    /// <summary>Kept current by the scroll handler; persisted on close/switch.</summary>
    public double CurrentScrollOffset { get; set; }

    /// <summary>Raised after a document opens with a remembered scroll position.</summary>
    public event Action<double>? ScrollRestoreRequested;

    public void SaveViewState()
    {
        if (DocumentPath is { } path)
            recentFiles.UpdateViewState(path, CurrentScrollOffset, ZoomPercent);
    }

    private IPdfDocument? _document;
    private int _openGeneration;

    /// <summary>
    /// Something worth saying out loud happened (#190). The window raises it as a UI
    /// Automation notification on the pages pane, the same way a focus move is announced.
    /// </summary>
    public event Action<string>? Announced;

    /// <summary>
    /// Raised after this document is added to (or updated in) the shared recent-files list
    /// (#348 phase 1) — <see cref="ShellViewModel"/> owns the recents shown on the empty
    /// state now (one shared list, not one per tab) and reloads it from this.
    /// </summary>
    public event EventHandler? RecentFilesChanged;

    /// <summary>
    /// The <see cref="DocumentView"/> realized for this tab (#348 phase 1) — set once, by
    /// that view itself when it loads. <see cref="MainWindow"/> uses this to reach the
    /// active tab's pages area (the find bar, the page scroller, the focus/picker hooks)
    /// without walking the TabView's visual tree.
    /// </summary>
    /// <summary>
    /// This tab's page view, made once, the first time a tab container shows it (#696). The
    /// TabView's item template shows this rather than declaring a DocumentView of its own:
    /// TabView reuses a closed tab's container for the next tab it adds, and a view declared in
    /// the template went with the container, wired once (on Loaded) to the closed document, so
    /// every document opened after a tab was closed drew nothing. 2.2.0 shipped that way. Owned
    /// by its document, the view is never rebound, which is what <see cref="DocumentView"/>
    /// assumes.
    /// </summary>
    public DocumentView TabContent => _tabContent ??= new DocumentView { ViewModel = this };
    private DocumentView? _tabContent;

    /// <summary>
    /// Lets go of this tab's page view so the next <see cref="TabContent"/> makes a new one (#711).
    /// A WinUI element cannot move between windows (each has its own <c>XamlRoot</c>), so a document
    /// that changes window gets a new view; everything the view showed lives on this object, and the
    /// file is not read again. Returns what the old view was showing that only it knew.
    /// </summary>
    internal (bool Open, string Query) ReleaseView()
    {
        var find = _view?.FindBarState ?? (false, "");
        (_tabContent ?? _view)?.Detach();
        _tabContent = null;
        _view = null;
        return find;
    }

    /// <summary>The scale pages were last drawn at, so a move to a display of another scale can redraw.</summary>
    private double _renderScale = 1.0;

    /// <summary>For the tab-move self-test (#711).</summary>
    internal double RenderScaleForTest => _renderScale;

    /// <summary>
    /// After a move (#711): the new window may be on a display with another scale, in which case the
    /// bitmaps drawn for the old one are the wrong size. Drops them and draws the visible pages again;
    /// the document is not touched.
    /// </summary>
    internal void RedrawIfScaleChanged()
    {
        var now = window.Content?.XamlRoot?.RasterizationScale ?? 1.0;
        if (Math.Abs(now - _renderScale) < 0.001)
            return;
        EvictBackgroundRenders();
        _ = ReactivateRendersAsync();
    }

    internal DocumentView? View
    {
        get => _view;
        set
        {
            _view = value;
            if (value is not null)
                ViewAttached?.Invoke(this, EventArgs.Empty);
        }
    }
    private DocumentView? _view;

    /// <summary>
    /// Raised once <see cref="View"/> is set — a brand-new tab's TabViewItem is not
    /// realized (and so has no <see cref="DocumentView"/> yet) at the instant it becomes
    /// <see cref="ShellViewModel.Active"/>, so a window re-syncs its per-active-tab wiring
    /// (picker sync, focus fallbacks) off this too, not only off Active changing.
    /// </summary>
    internal event EventHandler? ViewAttached;

    /// <summary>
    /// Raised once this document's own open (or a crash-recovery restore) has finished
    /// settling — every property an open touches (<see cref="DocumentPath"/>, <see
    /// cref="Capabilities"/>, and anything <see cref="Busy"/> does along the way) has reached
    /// its final value (#427). <see cref="ShellViewModel.AddDocument"/> becomes <see
    /// cref="ShellViewModel.Active"/> synchronously, before its open has even started — a tab
    /// opened by the external-open redirect (#348 phase 2) or crash recovery runs through
    /// <c>DocumentPath</c>, <c>Capabilities</c> and several <c>Busy</c> transitions in a burst
    /// fast enough (no splash, no dialog, nothing else on the UI thread in between) that
    /// WinUI's x:Bind sometimes drops one of the PropertyChanged notifications it fires in
    /// that burst — verified live on GPD-DAVE (#427): the toolbar's {x:Bind
    /// Shell.Active.IsSigningAllowed} et al. stayed at the value from the instant the tab
    /// became Active (everything disabled) even though <see cref="IsSigningAllowed"/> and
    /// friends had already settled to their correct, final value on the view-model side —
    /// three of eight redirect attempts on one run, all fixed the instant the tab was
    /// reselected. Reselecting works because it raises <c>Active</c> itself again, which
    /// forces x:Bind to resubscribe and refresh from scratch; this event lets <see
    /// cref="ShellViewModel"/> do that same forced refresh once, right when the burst is
    /// over, without waiting for the user to click a tab. This is not "poke the bindings
    /// on a timer" — it fires exactly once, tied to the one moment (the open settling) the
    /// race can leave stale, the same way <see cref="ViewAttached"/> already does for the
    /// unrelated view-realization gap.
    /// </summary>
    internal event EventHandler? OpenSettled;

    public ObservableCollection<PageView> Pages { get; } = [];

    [ObservableProperty]
    [NotifyCanExecuteChangedFor(nameof(ZoomInCommand), nameof(ZoomOutCommand))]
    [NotifyPropertyChangedFor(nameof(WindowTitle), nameof(TabTitle), nameof(TabAccessibleName), nameof(OpenDocumentName), nameof(DocumentVisibility), nameof(IsDocumentOpen))]
    [NotifyPropertyChangedFor(nameof(IsEditingAllowed), nameof(IsSigningAllowed), nameof(IsTextBoxAllowed), nameof(IsPrintAllowed))]
    [NotifyCanExecuteChangedFor(nameof(SaveCommand), nameof(SaveAsCommand), nameof(ShrinkForEmailCommand), nameof(SecurityCommand))]
    private string? _documentPath;

    /// <summary>The live document — printing renders what's on screen, unsaved edits included.</summary>
    internal IPdfDocument? CurrentDocument => _document;

    [ObservableProperty]
    [NotifyPropertyChangedFor(nameof(WindowTitle), nameof(TabTitle), nameof(TabAccessibleName), nameof(SaveButtonLabel))]
    private bool _hasUnsavedChanges;

    [ObservableProperty]
    [NotifyPropertyChangedFor(nameof(PageIndicator))]
    private int _pageCount;

    [ObservableProperty]
    [NotifyPropertyChangedFor(nameof(PageIndicator))]
    private int _currentPage = 1;

    public bool IsDocumentOpen => DocumentPath is not null;

    // --- Reading mode (#504 tier 1, #510 tier 2) ---

    /// <summary>
    /// Whether the window showing this tab is in reading mode (#504).
    ///
    /// The mode itself belongs to the *window* — the chrome it hides is the window's,
    /// and Ctrl+Tab still switches tabs inside it (plan §2 tier 1, decision 2 on #168)
    /// — so <see cref="MainWindow"/> owns it and mirrors it onto every tab it holds.
    /// It lives here because what it changes is what a click on the page means:
    /// <c>DocumentView.RoutePageActivationAsync</c> returns without dispatching while
    /// it is on, which is the "suppressed, not rerouted" the plan asks for. Nothing
    /// about the document changes, the unsaved dot stays as it was, and undo and redo
    /// stay live — they act on the document, not on the page.
    /// </summary>
    [ObservableProperty]
    [NotifyPropertyChangedFor(nameof(PagesPaneVisibility))]   // #174: the pane is chrome the mode hides
    private bool _isReadingMode;

    /// <summary>
    /// Reading mode's page colours (#510), as the engine's render flag. App-level, not
    /// a property of this document: the window pushes <c>AppSettings.PageTint</c> down
    /// to every tab it holds. Changing it re-renders the pages that are realised and
    /// nothing else — see <see cref="OnTintChanged"/> and <see cref="PageView.Tint"/>.
    /// </summary>
    [ObservableProperty]
    private PageTint _tint;

    partial void OnTintChanged(PageTint value)
    {
        if (_document is null || Pages.Count == 0)
            return;
        // Not a clear and not a placeholder sweep: every realised slot still shows the
        // old tint's pixels until its replacement arrives, and the viewport loop picks
        // stale-tint slots up because PageView carries the tint it was drawn in. Pages
        // outside the window are placeholders already, so this is exactly "the visible
        // window re-renders, the document does not" (#510).
        _ = UpdateViewportAsync(_viewFirst, _viewLast);
    }

    // --- Document security (#131, ADR-004 §2, §3) ---

    /// <summary>
    /// What this open of the document may do. Read from the document on every open, so
    /// an owner-restricted document is not an editing loophole; every tool until then.
    /// </summary>
    [ObservableProperty]
    [NotifyPropertyChangedFor(nameof(IsEditingAllowed), nameof(IsSigningAllowed), nameof(IsTextBoxAllowed), nameof(IsPrintAllowed))]
    [NotifyPropertyChangedFor(nameof(CanAssemblePages), nameof(CanExtractPages))]
    [NotifyCanExecuteChangedFor(nameof(ShrinkForEmailCommand))]
    private DocumentCapabilities _capabilities = DocumentCapabilities.Unprotected;

    // Each also waits while blocking work runs (#145): a save, an open, a change on its way.

    /// <summary>Editing the document's own text and whiteout (modify).</summary>
    public bool IsEditingAllowed => IsDocumentOpen && Capabilities.CanEditContent && !Busy.IsBusy;

    /// <summary>Signatures and check marks (fill forms or annotate).</summary>
    public bool IsSigningAllowed => IsDocumentOpen && Capabilities.CanSign && !Busy.IsBusy;

    /// <summary>Adding and changing text boxes (modify, fill forms or annotate).</summary>
    public bool IsTextBoxAllowed => IsDocumentOpen && Capabilities.CanAddText && !Busy.IsBusy;

    public bool IsPrintAllowed => IsDocumentOpen && Capabilities.CanPrint && !Busy.IsBusy;

    /// <summary>The owner restricted this document; the notice offers the owner password.</summary>
    [ObservableProperty]
    private bool _isRestrictedNoticeOpen;

    /// <summary>Opened with a password, so nothing is journaled (#135, ADR-004 §7).</summary>
    [ObservableProperty]
    private bool _isRecoveryOffNoticeOpen;

    [ObservableProperty]
    private bool _isSecurityNoticeOpen;

    /// <summary>"Password set." and its siblings. Never carries the password itself.</summary>
    [ObservableProperty]
    private string _securityNotice = "";

    /// <summary>What Shrink for email finished with (#632): the smaller copy's sizes, or that
    /// there was nothing to shrink. A notice, not a dialog: nothing failed, nothing to decide.</summary>
    [ObservableProperty]
    private string _shrinkNoticeTitle = "";

    [ObservableProperty]
    private string _shrinkNotice = "";

    [ObservableProperty]
    private InfoBarSeverity _shrinkNoticeSeverity = InfoBarSeverity.Success;

    [ObservableProperty]
    private bool _isShrinkNoticeOpen;

    private void ShowShrinkNotice(string title, string message, InfoBarSeverity severity)
    {
        ShrinkNoticeTitle = title;
        ShrinkNotice = message;
        ShrinkNoticeSeverity = severity;
        IsShrinkNoticeOpen = true;
        // Spoken as well: a bar at the foot of the page is easy to miss (as ShowPageToolNotice).
        Announced?.Invoke(message);
    }

    /// <summary>The "shrinking would not make it smaller" half of <see cref="ShrinkForEmailAsync"/> (#6).
    /// Informational: nothing failed, nothing was saved, and there is nothing to decide. Split out so
    /// the self-test can raise it without the save picker.</summary>
    internal void ReportShrinkNotSmaller() =>
        ShowShrinkNotice(Strings.CouldNotShrinkTitle, Strings.ShrinkNotSmallerBody, InfoBarSeverity.Informational);

    /// <summary>The success half of <see cref="ShrinkForEmailAsync"/>, split out so the
    /// self-test can raise it without the save picker, which cannot be driven headless.</summary>
    internal void ReportSmallerCopySaved(long originalBytes, long newBytes, string fileName) =>
        ShowShrinkNotice(Strings.SmallerCopySavedTitle,
            Strings.SmallerCopySavedNotice(originalBytes / 1024.0 / 1024, newBytes / 1024.0 / 1024, fileName),
            InfoBarSeverity.Success);

    /// <summary>
    /// True for the life of this open when the document is dynamic XFA (#456, #457):
    /// it opens, reports a plausible page count and draws a page, but that page is
    /// Adobe's own placeholder — the real form is an XFA template PDFium never
    /// renders. Unlike <see cref="IsDynamicXfaNoticeOpen"/> this never goes false on
    /// its own, so a tool that would otherwise silently do nothing can still explain
    /// (<see cref="SelectSignatureForPlacement"/>) even after the notice is closed.
    /// </summary>
    [ObservableProperty]
    private bool _isDynamicXfa;

    /// <summary>The dynamic-XFA notice's open/closed state; starts open, closable like the others.</summary>
    [ObservableProperty]
    private bool _isDynamicXfaNoticeOpen;

    /// <summary>
    /// True for the life of this open when the document carries an existing digital
    /// signature (#476, #481): <c>megapdf_save()</c>'s full rewrite cannot preserve one, so
    /// saving over this document's own file will invalidate it. Deliberately not a banner
    /// on open — Dave's framing is that the common path, saving a copy under your own
    /// name, is already safe, so this is read quietly here and only shown at the point
    /// that matters: <see cref="SaveAsync"/> warning before it overwrites the original.
    /// </summary>
    [ObservableProperty]
    private bool _isSigned;

    /// <summary>
    /// True when at least one of the document's signatures is a certification signature
    /// (`/DocMDP`) rather than an ordinary approval one. Always accompanied by
    /// <see cref="IsSigned"/>. A certification signature can declare the document closed
    /// to modification outright, not merely be invalidated by one — measured 33/33 on
    /// #476's real signed corpus — so the overwrite warning's wording differs when this is
    /// true; it is the case a real document is expected to hit, not the rare one.
    /// </summary>
    [ObservableProperty]
    private bool _isSignedCertification;

    /// <summary>
    /// Whether a click on this kind of region may do anything. When it may not, the
    /// restricted notice says why rather than the click silently doing nothing.
    /// </summary>
    public bool AllowsInteraction(PageHitKind kind)
    {
        if (Capabilities.Allows(kind))
            return true;
        IsRestrictedNoticeOpen = true;
        return false;
    }

    public string OpenDocumentName => DocumentPath is null ? "" : Path.GetFileName(DocumentPath);

    // Unsaved-changes dot convention (SDD §2.2). The product is "MegaPDF" on every
    // platform (Dave, 2026-09-18). "Mega PDF" with the space survives only as the
    // reserved Store name, so the manifest's DisplayName keeps it — the Store checks
    // that against the reservation — while the app itself never says it.
    public const string AppName = "MegaPDF";

    public string WindowTitle =>
        DocumentPath is null ? AppName
        : $"{(HasUnsavedChanges ? "● " : "")}{OpenDocumentName} — {AppName}";

    /// <summary>
    /// The tab header (#348 phase 1): the dirty dot and the file name, without the
    /// " — MegaPDF" suffix <see cref="WindowTitle"/> carries — the app name is the window's
    /// to say once, not every tab's to repeat.
    /// </summary>
    public string TabTitle =>
        DocumentPath is null ? AppName : $"{(HasUnsavedChanges ? "● " : "")}{OpenDocumentName}";

    /// <summary>Narrator name for the tab header (#348 phase 1).</summary>
    public string TabAccessibleName => HasUnsavedChanges
        ? Strings.TabAccessibleNameUnsaved(OpenDocumentName)
        : Strings.TabAccessibleName(DocumentPath is null ? AppName : OpenDocumentName);

    public string SaveButtonLabel => HasUnsavedChanges ? Strings.SaveWithDot : Strings.Save;

    public string PageIndicator => PageCount > 0 ? Strings.PageOf(CurrentPage, PageCount) : "";

    public Visibility DocumentVisibility => IsDocumentOpen ? Visibility.Visible : Visibility.Collapsed;

    /// <param name="initialPassword">
    /// Tried first, without prompting — how the document reopens after its password was
    /// set or changed (#131). Held only for the length of the open; the core keeps what
    /// the document was opened with, and nothing here stores it.
    /// </param>
    public async Task OpenDocumentAsync(string path, string? initialPassword = null)
    {
        if (Busy.IsBusy)
            return;
        // D5 (#145): another document replaces this one, so its unsaved changes are asked about first.
        if (!await ConfirmSaveChangesAsync())
            return;

        SaveViewState(); // remember where we left the previous document
        var generation = ++_openGeneration;

        IPdfDocument doc;
        var password = initialPassword;
        while (true)
        {
            try
            {
                var attempt = password;
                using (Busy.Begin(Strings.BusyOpening))
                    doc = await Task.Run(() => Engine.Open(path, attempt));
                break;
            }
            catch (PdfLoadException ex) when (ex.IsPasswordError)
            {
                var fileName = Path.GetFileName(path);
                password = await ShowPasswordPromptAsync(Strings.PasswordRequiredTitle, Strings.PasswordPrompt(fileName),
                    Strings.PasswordWrong, Strings.Open, wrongPassword: password is not null);
                if (password is null)
                    return; // user cancelled
            }
            catch (Exception ex)
            {
                await ShowErrorAsync(Strings.CouldNotOpenTitle, UserFacing.Describe(ex));
                return;
            }
        }

        await AdoptDocumentAsync(doc, path, openedWithPassword: password is not null, generation);
    }

    /// <summary>Makes a loaded document the open one: state, journal, notices, pages.</summary>
    private async Task AdoptDocumentAsync(IPdfDocument doc, string path, bool openedWithPassword, int generation)
    {
        if (generation != _openGeneration)
        {
            // A newer open superseded this one while it loaded.
            doc.Dispose();
            return;
        }

        var rememberedView = recentFiles.FindEntry(path);
        DisposeDocument(); // the document this tab held until now (#543) — same path Dispose() uses
        _document = doc;
        _scanSearcher = CreateScanSearcher(doc);
        OpenSelectableText(doc); // #710: and its text, for selecting

        // Permissions first, so nothing bound to the new path sees the old document's (#131).
        Capabilities = DocumentCapabilities.From(doc.Security);
        if (!Capabilities.CanEditContent)
        {
            IsWhiteoutMode = false;
            IsRedactMode = false;
        }
        if (!Capabilities.CanAddText)
            IsTextBoxMode = false;
        if (!Capabilities.CanSign)
            PendingSignature = null;
        IsRestrictedNoticeOpen = Capabilities.IsRestricted;
        IsRecoveryOffNoticeOpen = openedWithPassword;
        IsSecurityNoticeOpen = false;
        IsShrinkNoticeOpen = false;
        // #457: read alongside Capabilities/Security, the other document-level facts
        // this open reads once. A hybrid-XFA document, an ordinary AcroForm, or one
        // with no form at all never sets this.
        IsDynamicXfa = doc.IsDynamicXfa;
        IsDynamicXfaNoticeOpen = IsDynamicXfa;
        // #476, #481: read the same way — a save that overwrites this document will
        // invalidate its signature. Not a banner on open (Dave's framing: the common
        // path, saving a copy, is already safe) — just facts this open remembers so
        // SaveAsync can warn at the point that actually matters.
        IsSigned = doc.IsSigned;
        IsSignedCertification = doc.IsSignedCertification;

        DocumentPath = path;
        HasUnsavedChanges = false;
        DiscardHeldPages();   // #174: pages the previous document's history was holding for an undo
        _undoStack.Clear();
        _undoLossAcknowledged = false;   // #633: a reopened document asks again
        _pageWarnings.Reset();
        ResetPagesPane();     // #174: nothing of the previous document is selected or tiled
        // Marks belong to the document that carried them (#329): the old count and the old
        // overlays must not outlive it. Set rather than refreshed off the new document, which
        // `Pages` does not describe yet — a redraw now would ask a stale page canvas for a
        // page the new document may not have.
        RedactionMarkCount = 0;
        RedactionMarksChanged?.Invoke(this, EventArgs.Empty);
        ClearSearch(); // matches belong to the previous document
        // Not journaled when opened with a password: its text must not reach disk
        // unencrypted (#135). The notice above says so (ADR-004 §7).
        _journal.BeginSession(path, contentIsProtected: openedWithPassword);
        recentFiles.Add(path);
        _ = JumpListRecents.RecordAsync(path); // the taskbar's Recent list (#165)
        if (rememberedView is not null)
        {
            // The document's own remembered zoom (#528), not a zoom the user aimed
            // anywhere in this window — the same reasoning the Avalonia leg's
            // FitOnOpen guard uses. Correcting it at the viewport's centre would
            // scroll a document that just (re)opened away from its own top. Pages
            // here still belongs to whatever this tab showed before (Pages.Clear()
            // is below), so there would be nothing meaningful to correct against
            // even unguarded.
            SuppressZoomAnchor = true;
            try
            {
                ZoomPercent = Math.Clamp(rememberedView.ZoomPercent, MinZoom, MaxZoom);
            }
            finally
            {
                SuppressZoomAnchor = false;
            }
        }
        RecentFilesChanged?.Invoke(this, EventArgs.Empty);
        ResetPageFocus(); // keyboard focus and maps belong to the previous document (#2)
        Pages.Clear();
        PageCount = doc.PageCount;
        CurrentPage = 1;

        // Fast size-only pass: geometry for every page, no rendering (SDD §4.2).
        List<(double W, double H)> sizes;
        using (Busy.Begin(Strings.BusyOpening))
        {
            sizes = await Task.Run(() =>
            {
                var list = new List<(double W, double H)>(doc.PageCount);
                for (var i = 0; i < doc.PageCount; i++)
                {
                    using var page = doc.GetPage(i);
                    list.Add((page.Width, page.Height));
                }
                return list;
            });
        }
        if (generation != _openGeneration)
            return;

        for (var i = 0; i < sizes.Count; i++)
            Pages.Add(Placeholder(i, sizes[i].W, sizes[i].H));
        BuildThumbnails(doc, sizes);   // #174: geometry only — no tile is drawn until the pane asks
        RaisePageCommands();
        PreparePageCheck(0); // the first page is shown: its #139 check starts now (#145)

        await UpdateViewportAsync(0, Math.Min(2, PageCount - 1));

        if (rememberedView is { ScrollOffset: > 0 })
            ScrollRestoreRequested?.Invoke(rememberedView.ScrollOffset);

        OpenSettled?.Invoke(this, EventArgs.Empty); // #427: force a resync once the burst above is over
    }

    /// <summary>
    /// Releases this tab's engine document, if it holds one (#543): the PDFium document,
    /// its form environment, every page still loaded, and the core's file source with the
    /// document's bytes. <see cref="PdfiumDocument.Dispose"/> (#542) waits for any render
    /// still holding one of this document's page handles before it frees anything, so this
    /// is safe to call while a background render for this tab is in flight — that wait
    /// lives in the shared engine layer, not here.
    ///
    /// The one place both a replacement document (<see cref="AdoptDocumentAsync"/>) and a
    /// tab going away for good (<see cref="Dispose"/>) let go of the document that was
    /// here — one mechanism, not the second one #543 found growing beside it.
    /// </summary>
    private void DisposeDocument()
    {
        _scanSearcher?.Clear();
        _scanSearcher = null;
        CloseSelectableText(); // #710
        _document?.Dispose();
        _document = null;
        _cappedRenders.Clear();
    }

    /// <summary>
    /// This tab is gone for good (#543): closed (<see cref="ShellViewModel.RemoveDocument"/>),
    /// or its window closed with it still open (<see cref="MainWindow"/>'s <c>Closed</c>
    /// handler, which covers both the multi-tab window-close path and the last-tab-closes-
    /// the-window path — neither goes through <c>RemoveDocument</c>). Idempotent, so it is
    /// safe to call from more than one of those paths on the same tab.
    /// </summary>
    public void Dispose()
    {
        if (_disposed)
            return;
        _disposed = true;
        DisposeDocument();
        Pages.Clear();
        // #174: the tiles hold rasters, and the document that could have drawn more is gone.
        // Any page a delete in the history was holding goes with the document itself.
        ResetPagesPane();
    }

    private bool _disposed;

    // --- Fit zoom presets ---

    public async Task FitWidthAsync(double viewportWidthDips)
    {
        if (Pages.Count == 0)
            return;
        var page = Pages[Math.Clamp(CurrentPage - 1, 0, Pages.Count - 1)];
        var pageWidthAt100 = page.PointsWidth * 96 / 72;
        await SetZoomAsync((int)((viewportWidthDips - 64) / pageWidthAt100 * 100));
    }

    public async Task FitPageAsync(double viewportWidthDips, double viewportHeightDips)
    {
        if (Pages.Count == 0)
            return;
        var page = Pages[Math.Clamp(CurrentPage - 1, 0, Pages.Count - 1)];
        var widthFit = (viewportWidthDips - 64) / (page.PointsWidth * 96 / 72);
        var heightFit = (viewportHeightDips - 56) / (page.PointsHeight * 96 / 72);
        await SetZoomAsync((int)(Math.Min(widthFit, heightFit) * 100));
    }

    private PageView Placeholder(int index, double pointsWidth, double pointsHeight) =>
        new(index, null, pointsWidth, pointsHeight,
            pointsWidth * 96 / 72 * ZoomFactor, pointsHeight * 96 / 72 * ZoomFactor, [])
        { Highlights = HighlightsFor(index, ZoomFactor), Tint = Tint };

    // --- Viewport-window rendering (SDD §4.2: visible pages ± 2, evict the rest) ---

    private const int RenderMargin = 2;
    private int _viewFirst;
    private int _viewLast = 2;
    private bool _viewportUpdateRunning;
    private bool _viewportDirty;

    public async Task UpdateViewportAsync(int firstVisible, int lastVisible)
    {
        if (_document is null || Pages.Count == 0)
            return;
        _viewFirst = Math.Clamp(firstVisible, 0, Pages.Count - 1);
        _viewLast = Math.Clamp(lastVisible, _viewFirst, Pages.Count - 1);

        if (_viewportUpdateRunning)
        {
            _viewportDirty = true; // the running loop picks up the new window
            return;
        }

        _viewportUpdateRunning = true;
        try
        {
            do
            {
                _viewportDirty = false;
                var generation = _openGeneration;
                var doc = _document;
                if (doc is null)
                    return;
                var lo = Math.Max(0, _viewFirst - RenderMargin);
                var hi = Math.Min(Pages.Count - 1, _viewLast + RenderMargin);

                // Evict bitmaps that left the window — memory stays bounded.
                for (var i = 0; i < Pages.Count; i++)
                {
                    if ((i < lo || i > hi) && Pages[i].Source is not null)
                        Pages[i] = Placeholder(i, Pages[i].PointsWidth, Pages[i].PointsHeight);
                }

                // Render missing pages, nearest-to-viewport-center first.
                var center = (_viewFirst + _viewLast) / 2;
                var order = Enumerable.Range(lo, hi - lo + 1).OrderBy(i => Math.Abs(i - center)).ToList();

                // Two passes (#94): first a quarter-size preview of every empty slot, so a
                // heavy page shows something within a frame or two, then the full raster
                // for every slot still holding a preview (including the stretched previous
                // zoom SetZoomAsync leaves behind).
                foreach (var preview in new[] { true, false })
                {
                    foreach (var i in order)
                    {
                        if (generation != _openGeneration)
                            return;
                        var slot = Pages[i];
                        // A slot drawn in another tint is stale in exactly the way a
                        // preview is (#510) — it has pixels, they are the wrong ones —
                        // so it is re-rendered by the full pass and skipped by the
                        // preview one, which is what keeps the old page on screen
                        // rather than blanking it while the new tint arrives.
                        var stale = slot.Source is null || slot.IsPreview || slot.Tint != Tint;
                        if (!slot.RenderFailed && (preview ? slot.Source is null : stale))
                            Pages[i] = await RenderPageAsync(doc, i, preview);
                        if (_viewportDirty)
                            break; // the window moved — restart with the new one
                    }
                    if (_viewportDirty)
                        break;
                }
            } while (_viewportDirty);
        }
        finally
        {
            _viewportUpdateRunning = false;
        }
    }

    /// <summary>
    /// Frees this tab's rendered bitmaps when it stops being the active one (#348 phase
    /// 1, plan §6.2): every realized page becomes a placeholder again and the capped-
    /// render cache is dropped, the same eviction <see cref="RestoreSessionAsync"/> and a
    /// viewport move already do — wired to tab deactivation here rather than only to
    /// those two call sites. A background tab keeps its scroll position and geometry
    /// (<see cref="_viewFirst"/>/<see cref="_viewLast"/>), just not its pixels.
    /// </summary>
    internal void EvictBackgroundRenders()
    {
        if (Pages.Count == 0)
            return;
        for (var i = 0; i < Pages.Count; i++)
        {
            if (Pages[i].Source is not null)
                Pages[i] = Placeholder(i, Pages[i].PointsWidth, Pages[i].PointsHeight);
        }
        _cappedRenders.Clear();
    }

    /// <summary>Re-renders this tab's viewport after it becomes the active one again.</summary>
    internal Task ReactivateRendersAsync() => UpdateViewportAsync(_viewFirst, _viewLast);

    private async Task<PageView> RenderPageAsync(IPdfDocument doc, int pageIndex, bool preview = false)
    {
        // Render at monitor rasterization scale × zoom so pages stay crisp.
        var rasterScale = window.Content?.XamlRoot?.RasterizationScale ?? 1.0;
        _renderScale = rasterScale;
        var scale = rasterScale * ZoomFactor;
        var zoom = ZoomFactor;
        // Read on the UI thread and carried into the render, so the slot records the
        // tint it was actually drawn in even if the choice changes mid-render (#510).
        var tint = Tint;

        RenderedPage rendered;
        double pointsW, pointsH;
        List<InteractiveRegion> regions;
        bool isPreview;
        try
        {
            (rendered, pointsW, pointsH, regions, isPreview) = await Task.Run(() => RenderPage(doc, pageIndex, scale, preview, tint));
        }
        catch (Exception ex)
        {
            // A page the engine cannot rasterise (a broken content stream, or PDFium
            // refusing the bitmap) used to escape this fire-and-forget loop as an
            // unhandled exception and leave a blank sheet behind (#93). The slot now
            // says what happened and is not asked for again until it re-enters the
            // render window.
            System.Diagnostics.Debug.WriteLine($"page {pageIndex + 1} could not be rendered: {ex}");
            var slot = Pages[pageIndex];
            return new PageView(pageIndex, null, slot.PointsWidth, slot.PointsHeight,
                slot.PointsWidth * 96 / 72 * zoom, slot.PointsHeight * 96 / 72 * zoom, [])
            { Highlights = HighlightsFor(pageIndex, zoom), RenderFailed = true, Tint = tint };
        }

        var bitmap = new WriteableBitmap(rendered.PixelWidth, rendered.PixelHeight);
        using (var pixelStream = bitmap.PixelBuffer.AsStream())
            pixelStream.Write(rendered.Bgra, 0, rendered.Bgra.Length);
        bitmap.Invalidate();

        return new PageView(pageIndex, bitmap, pointsW, pointsH,
            pointsW * 96 / 72 * zoom, pointsH * 96 / 72 * zoom, regions)
        { Highlights = HighlightsFor(pageIndex, zoom), IsPreview = isPreview, Tint = tint };
    }

    /// <summary>
    /// Rasters of pages too large to render at their ideal size (see
    /// <see cref="RenderLimits"/>), kept so a zoom step does not decode the page
    /// again. Cleared on open, and per page when an edit touches it.
    /// </summary>
    private readonly CappedRenderCache _cappedRenders = new(capacity: 2);

    /// <summary>
    /// Off the UI thread: the page raster and its interaction map.
    ///
    /// The raster is clamped to <see cref="RenderLimits"/> and the view scales it up
    /// the rest of the way (#93). Past the clamp every zoom level asks for the same
    /// pixels, and below it the view can scale the same raster down, so a page that
    /// ever needed clamping is rendered once and served from
    /// <see cref="_cappedRenders"/> at every zoom until an edit invalidates it. That
    /// is the difference between 20 s and 0 s per zoom click on an 88 MB scan (#94).
    /// </summary>
    private (RenderedPage Rendered, double PointsW, double PointsH, List<InteractiveRegion> Regions, bool IsPreview)
        RenderPage(IPdfDocument doc, int pageIndex, double scale, bool preview, PageTint tint)
    {
        using var page = doc.GetPage(pageIndex);

        // Keyed on the tint too (#510): a kept raster holds the colours it was drawn
        // in, so serving it to another tint would show sepia pixels on a night page.
        if (_cappedRenders.TryGet(pageIndex, tint, out var kept))
            return (kept, page.Width, page.Height, BuildRegions(page), false);

        var idealW = page.Width * 96 / 72 * scale;
        var idealH = page.Height * 96 / 72 * scale;
        if (preview)
        {
            // A quarter of the size is a sixteenth of the work for anything
            // fill-rate bound, and the interaction map can wait for the full pass.
            var (pw, ph) = RenderLimits.Fit(idealW / 4, idealH / 4);
            return (page.Render(pw, ph, tint), page.Width, page.Height, [], true);
        }

        var regions = BuildRegions(page);
        var (w, h) = RenderLimits.Fit(idealW, idealH);
        var rendered = page.Render(w, h, tint);
        if (RenderLimits.IsCapped(idealW, idealH))
            _cappedRenders.Put(pageIndex, tint, rendered);
        return (rendered, page.Width, page.Height, regions, false);
    }

    /// <summary>Interaction map in HitTest priority order: stamps, form fields, squares, text.</summary>
    private static List<InteractiveRegion> BuildRegions(IPdfPage page)
    {
        var regions = new List<InteractiveRegion>();
        foreach (var stamp in page.GetStamps())
            regions.Add(new InteractiveRegion(stamp.Bounds, PageHitKind.StampAnnotation));
        // Before body text, so hovering a text box shows the move affordance, not the caret.
        foreach (var box in page.GetTextBoxes())
            regions.Add(new InteractiveRegion(box.Bounds, PageHitKind.TextBox));
        foreach (var field in page.GetFormFields())
        {
            var kind = field.Kind switch
            {
                FormFieldKind.Text => PageHitKind.FormTextField,
                FormFieldKind.Checkbox or FormFieldKind.RadioButton => PageHitKind.FormCheckbox,
                _ => PageHitKind.None,
            };
            if (kind != PageHitKind.None)
                regions.Add(new InteractiveRegion(field.Bounds, kind));
        }
        foreach (var line in page.GetTextLines())
            regions.Add(new InteractiveRegion(line.Bounds, PageHitKind.TextRun));
        foreach (var whiteout in page.GetWhiteouts())
            regions.Add(new InteractiveRegion(whiteout.Bounds, PageHitKind.Whiteout));
        foreach (var square in page.DetectCheckboxSquares())
            regions.Add(new InteractiveRegion(square, PageHitKind.DrawnCheckbox));
        return regions;
    }

    // --- Zoom (SDD §2.2 toolbar) ---

    public const int MinZoom = 50;
    public const int MaxZoom = 300;
    private const int ZoomStep = 25;

    [ObservableProperty]
    [NotifyPropertyChangedFor(nameof(ZoomLabel))]
    [NotifyCanExecuteChangedFor(nameof(ZoomInCommand), nameof(ZoomOutCommand))]
    private int _zoomPercent = 100;

    public double ZoomFactor => ZoomPercent / 100.0;

    /// <summary>"100%" — or "100 %" in French — on the toolbar's zoom menu button (#144).</summary>
    public string ZoomLabel => Strings.ZoomPercent(ZoomPercent);

    /// <summary>The fixed levels the zoom menu offers under Actual size and the fits (#144).</summary>
    public static IReadOnlyList<int> ZoomPresets { get; } = [50, 75, 100, 125, 150, 200, 300];

    /// <summary>A level from the zoom menu, or Actual size (100).</summary>
    public Task SetZoomPercentAsync(int percent) => SetZoomAsync(percent);

    /// <summary>
    /// An added text box on a page, found again after an edit rewrote it (#144): by its
    /// id where it has one, which survives a restyle, else by object index.
    /// </summary>
    public PdfTextRun? FindTextBox(int pageIndex, string? textBoxId, int objectIndex)
    {
        if (_document is null || pageIndex < 0 || pageIndex >= Pages.Count)
            return null;
        using var page = _document.GetPage(pageIndex);
        return page.GetTextBoxes().FirstOrDefault(b => textBoxId is not null
            ? b.TextBoxId == textBoxId
            : b.ObjectIndex == objectIndex);
    }

    /// <summary>The most recently added text box on a page, for the `textbox` screenshot state.</summary>
    public PdfTextRun? LastTextBoxOn(int pageIndex)
    {
        if (_document is null || pageIndex < 0 || pageIndex >= Pages.Count)
            return null;
        using var page = _document.GetPage(pageIndex);
        return page.GetTextBoxes().LastOrDefault();
    }

    /// <summary>Every added text box on a page, for the `whiteout-text` self-test (#4): a
    /// multi-line note is more than one of these, each meant to stay individually selectable.</summary>
    public IReadOnlyList<PdfTextRun> TextBoxesOn(int pageIndex)
    {
        if (_document is null || pageIndex < 0 || pageIndex >= Pages.Count)
            return [];
        using var page = _document.GetPage(pageIndex);
        return page.GetTextBoxes();
    }

    [RelayCommand(CanExecute = nameof(CanZoomIn))]
    private async Task ZoomInAsync() => await SetZoomAsync(ZoomPercent + ZoomStep);

    [RelayCommand(CanExecute = nameof(CanZoomOut))]
    private async Task ZoomOutAsync() => await SetZoomAsync(ZoomPercent - ZoomStep);

    // Zoom needs something to zoom (#170): with no document open the two buttons were the
    // only enabled commands on the row besides Open, which a screen reader reads out as
    // choices that do nothing.
    private bool CanZoomIn() => IsDocumentOpen && ZoomPercent < MaxZoom;
    private bool CanZoomOut() => IsDocumentOpen && ZoomPercent > MinZoom;

    /// <summary>
    /// True while a <see cref="ZoomPercent"/> change should not be corrected at the
    /// viewport's centre by <see cref="DocumentView"/> (#528) — either because the
    /// caller already anchored the offset on something more specific itself (the
    /// pointer, for Ctrl+wheel — see <c>DocumentView.ApplyAnchoredZoomAsync</c>) or
    /// because this change is not a zoom the user aimed anywhere in this window (the
    /// remembered zoom a freshly reopened document restores, below) — the same
    /// reasoning the Avalonia leg's <c>_reanchoringZoom</c> guards <c>FitOnOpen</c>
    /// with. <see cref="DocumentView"/> is the only other thing in this assembly that
    /// reads or sets it.
    /// </summary>
    internal bool SuppressZoomAnchor { get; set; }

    private async Task SetZoomAsync(int percent)
    {
        ZoomPercent = Math.Clamp(percent, MinZoom, MaxZoom);
        if (_document is null)
            return;
        await UpdateViewportAsync(_viewFirst, _viewLast);
    }

    /// <summary>
    /// Resizes every page slot for the zoom <see cref="ZoomPercent"/>'s own generated
    /// setter just committed (#528). Runs from that setter, before it raises
    /// <c>PropertyChanged</c> — CommunityToolkit.Mvvm's source generator calls an
    /// <c>On&lt;Property&gt;Changed</c> partial method before the notification, the
    /// same ordering the Avalonia leg's own <c>OnZoomChanged</c> relies on — so by the
    /// time <see cref="DocumentView"/>'s <c>PropertyChanged</c> handler runs its
    /// zoom-anchor correction and forces a layout pass to read the new extent, these
    /// sizes are already the ones that pass produces. Moved out of the old
    /// <see cref="SetZoomAsync"/> rather than left there for exactly that reason: a
    /// resize that happened after <c>ZoomPercent</c>'s own notification, as it used to,
    /// is a resize the correction cannot see yet.
    /// </summary>
    partial void OnZoomPercentChanged(int value)
    {
        if (_document is null)
            return;
        // Resize every slot and re-render just the viewport. A slot that already has
        // a raster keeps it, stretched to the new size, as the preview the full render
        // replaces (#94) — a zoom step no longer flashes to blank paper first.
        for (var i = 0; i < Pages.Count; i++)
        {
            var slot = Pages[i];
            Pages[i] = slot.Source is null || slot.RenderFailed
                ? Placeholder(i, slot.PointsWidth, slot.PointsHeight)
                : slot with
                {
                    Width = slot.PointsWidth * 96 / 72 * ZoomFactor,
                    Height = slot.PointsHeight * 96 / 72 * ZoomFactor,
                    IsPreview = true,
                    Highlights = HighlightsFor(i, ZoomFactor),
                };
        }
    }

    private async Task RefreshPageAsync(int pageIndex)
    {
        if (_document is null || pageIndex < 0 || pageIndex >= Pages.Count)
            return;
        // A cover, a stamp or a text box changes what the page shows: what was read from it is stale (#676).
        _scanSearcher?.PageChanged(pageIndex);
        _selectableText?.PageChanged(pageIndex); // and so is its selectable text (#710)
        _cappedRenders.Remove(pageIndex); // the edit changed what the page looks like
        _keyboardMaps.TryRemove(pageIndex, out _); // and what is on it (#2)
        Pages[pageIndex] = await RenderPageAsync(_document, pageIndex);
    }

    // --- Find in document (Ctrl+F, issue #26: simple search) ---

    /// <summary>
    /// What has been read of the open document's scans (#676). In memory only and gone with the
    /// document: never written to the file or to disk. Null when this machine has no OCR language
    /// installed, and then Find on a scan behaves exactly as it always has.
    /// </summary>
    private ScanSearcher? _scanSearcher;

    /// <summary>How a rendered page is read. Replaceable so a test or a self-test state can substitute its own.</summary>
    internal static Func<IPageRecogniser?> RecogniserFactory { get; set; } = () => SharedRecogniser.Value;

    private static readonly Lazy<IPageRecogniser?> SharedRecogniser = new(WindowsOcrRecogniser.TryCreate);

    private static ScanSearcher? CreateScanSearcher(IPdfDocument doc) =>
        RecogniserFactory() is { } recogniser
            ? new ScanSearcher(i => ScanReader.HasOwnText(doc, i), i => ScanReader.Read(doc, i, recogniser))
            : null;

    private readonly List<FoundMatch> _searchMatches = [];
    private string _searchTerm = "";
    private int _searchGeneration;

    [ObservableProperty]
    [NotifyPropertyChangedFor(nameof(SearchStatus), nameof(HasSearchResults))]
    private int _searchMatchCount;

    /// <summary>1-based position of the current match; 0 when there is none.</summary>
    [ObservableProperty]
    [NotifyPropertyChangedFor(nameof(SearchStatus), nameof(ScanNoteVisibility))]
    private int _currentSearchMatch;

    /// <summary>
    /// The note under the find bar while the current hit was read from a scanned page (#676): the
    /// text is the recogniser's guess, and this app does not imply more certainty than it has.
    /// </summary>
    public Visibility ScanNoteVisibility =>
        CurrentSearchMatch > 0 && CurrentSearchMatch <= _searchMatches.Count
        && _searchMatches[CurrentSearchMatch - 1].FromScan
            ? Visibility.Visible : Visibility.Collapsed;

    /// <summary>
    /// Set when the last search met a page that needs reading and this machine has no OCR language
    /// (#687): Find skipped it, and without this the person cannot tell "no match" from "could not
    /// read". Cleared with the search.
    /// </summary>
    private bool _scansUnreadable;

    public Visibility NoRecogniserNoteVisibility => _scansUnreadable ? Visibility.Visible : Visibility.Collapsed;

    private void SetScansUnreadable(bool value)
    {
        _scansUnreadable = value;
        OnPropertyChanged(nameof(NoRecogniserNoteVisibility));
    }

    public bool HasSearchResults => SearchMatchCount > 0;

    /// <summary>The find bar's readout: "N of M", "No results", or blank without a term.</summary>
    public string SearchStatus =>
        _searchTerm.Length == 0 ? ""
        : SearchMatchCount == 0 ? Strings.NoResults
        : Strings.MatchOf(CurrentSearchMatch, SearchMatchCount);

    /// <summary>Raised when navigation lands on a match — the view scrolls it into view.</summary>
    /// <summary>Where the current match sits in the scroll content, in DIPs.</summary>
    public readonly record struct SearchScrollTarget(double X, double Y, double Width, double Height);

    public event Action<SearchScrollTarget>? SearchScrollRequested;

    /// <summary>
    /// Whole-document search (as-you-type; the view debounces the calls).
    ///
    /// Measured at 1.27 s over 2,000 text-heavy pages (#145) — the one long operation with both
    /// an honest denominator and nothing at stake in abandoning it, so it carries the full
    /// progress-and-Stop treatment: it counts the page it is on against the page count, and it
    /// can be stopped mid-walk. A search that is stopped keeps the matches it already had rather
    /// than clearing them — stopping is asking for the work to end, not for the find to be
    /// thrown away; a *superseded* search (a newer term) still does clear them below, because the
    /// newer search owns the result from then on.
    /// </summary>
    public async Task SearchAsync(string term)
    {
        _searchTerm = term;
        var generation = ++_searchGeneration;
        var openGeneration = _openGeneration;
        var doc = _document;

        if (doc is null || term.Length == 0)
        {
            ResetSearchState();
            return;
        }

        // Page by page off the UI thread, abandoning as soon as a newer search
        // (or document) supersedes this one — same idea as viewport rendering.
        // "Searching…" shows on a long document; typing on is never blocked (#145).
        var operation = Busy.Begin(Strings.BusySearching, blocksEditing: false, cancellable: true,
                                   progressFormat: (done, total) => Strings.BusyPageOfPages(done, total));
        var token = operation.CancellationToken;
        List<FoundMatch>? found;
        var scanner = _scanSearcher;
        var unreadable = false;
        try
        {
            using (operation)
            {
                found = await Task.Run(() =>
                {
                    var list = new List<FoundMatch>();
                    IReadOnlySet<int>? pictures = null;   // one pass over the document, on the first page that needs it (#687)
                    for (var i = 0; i < doc.PageCount; i++)
                    {
                        if (generation != _searchGeneration || openGeneration != _openGeneration)
                            return null;
                        token.ThrowIfCancellationRequested();
                        IReadOnlyList<PdfSearchMatch> own;
                        using (var page = doc.GetPage(i))
                            own = page.FindText(term);
                        var onPage = own.Select(m => new FoundMatch(i, m.Rects)).ToList();
                        // A page with no text of its own may be a scan: read it (once per open
                        // document) and look in what was read (#676). A text box added over a scan is
                        // found above, as ordinary text, and the scan under it is still read.
                        if (scanner is not null)
                        {
                            var read = scanner.Hits(i, term, own.SelectMany(m => m.Rects).ToList());
                            if (read.Count > 0)
                            {
                                onPage.AddRange(read.Select(m => new FoundMatch(i, m.Rects, FromScan: true)));
                                // Top of the page first, so "next match" walks a page the way it is read.
                                onPage = [.. onPage.OrderBy(m => m.Rects[0].Y).ThenBy(m => m.Rects[0].X)];
                            }
                        }
                        // No recogniser: note whether any page was left unread, stopping at the first (#687).
                        // Asked only on a page with no match, so on a machine without an OCR language a
                        // search pays one pass over the document's pictures (0.4-0.5 s on 92-151 pages,
                        // GPD-DAVE), off the UI thread. Pictures first: checking each page for text of
                        // its own instead cost more on the same documents (0.6-1.3 s).
                        else if (!unreadable && own.Count == 0)
                            unreadable = ScanReader.NeedsReading(doc, i, pictures ??= ScanReader.PagesWithPictures(doc));
                        list.AddRange(onPage);
                        // After the page, not before it: "page 1 of N" while page 1 is still
                        // being read would be a bar that finishes before the work does.
                        operation.Report(i + 1, doc.PageCount);
                    }
                    return list;
                });
            }
        }
        catch (OperationCanceledException) when (token.IsCancellationRequested)
        {
            if (generation == _searchGeneration)
                Announced?.Invoke(Strings.SearchCancelled);
            return; // the matches from before the search stay as they were
        }
        catch (Exception ex)
        {
            // A document closed under the search, or a page the engine could not read: no
            // matches rather than an unhandled exception from the find bar's timer (#145).
            System.Diagnostics.Debug.WriteLine($"search failed: {ex}");
            if (generation == _searchGeneration)
                ResetSearchState();
            return;
        }

        if (found is null || generation != _searchGeneration || openGeneration != _openGeneration)
            return;

        SetScansUnreadable(unreadable);
        _searchMatches.Clear();
        _searchMatches.AddRange(found);
        SearchMatchCount = _searchMatches.Count;
        CurrentSearchMatch = SearchMatchCount > 0 ? 1 : 0;
        OnPropertyChanged(nameof(SearchStatus));
        ApplySearchHighlights();
        if (CurrentSearchMatch > 0)
            ScrollToCurrentMatch();
    }

    /// <summary>Next/previous match (+1/−1), wrapping around the document ends.</summary>
    public void MoveToMatch(int delta)
    {
        if (SearchMatchCount == 0)
            return;
        CurrentSearchMatch = (CurrentSearchMatch - 1 + delta + SearchMatchCount) % SearchMatchCount + 1;
        ApplySearchHighlights();
        ScrollToCurrentMatch();
    }

    /// <summary>Close/Esc: drop the term, the matches, and every highlight.</summary>
    public void ClearSearch()
    {
        _searchGeneration++;
        _searchTerm = "";
        ResetSearchState();
    }

    private void ResetSearchState()
    {
        _searchMatches.Clear();
        SetScansUnreadable(false);
        SearchMatchCount = 0;
        CurrentSearchMatch = 0;
        OnPropertyChanged(nameof(SearchStatus));
        ApplySearchHighlights();
    }

    /// <summary>Highlight rectangles for one page slot, in DIPs at the given zoom.</summary>
    private IReadOnlyList<SearchHighlight> HighlightsFor(int pageIndex, double zoom)
    {
        if (_searchMatches.Count == 0)
            return [];
        var toDip = 96.0 / 72 * zoom;
        var highlights = new List<SearchHighlight>();
        for (var m = 0; m < _searchMatches.Count; m++)
        {
            if (_searchMatches[m].PageIndex != pageIndex)
                continue;
            foreach (var rect in _searchMatches[m].Rects)
                highlights.Add(new SearchHighlight(
                    rect.X * toDip, rect.Y * toDip, rect.Width * toDip, rect.Height * toDip,
                    IsCurrent: m == CurrentSearchMatch - 1, FromScan: _searchMatches[m].FromScan));
        }
        return highlights;
    }

    /// <summary>Re-stamps every page slot whose highlights changed (bitmaps are kept).</summary>
    private void ApplySearchHighlights()
    {
        OnPropertyChanged(nameof(ScanNoteVisibility));
        for (var i = 0; i < Pages.Count; i++)
        {
            var highlights = HighlightsFor(i, ZoomFactor);
            if (!highlights.SequenceEqual(Pages[i].Highlights))
                Pages[i] = Pages[i] with { Highlights = highlights };
        }
    }

    private void ScrollToCurrentMatch()
    {
        var match = _searchMatches[CurrentSearchMatch - 1];
        SearchScrollRequested?.Invoke(ContentTargetFor(match.PageIndex, match.Rects));
    }

    /// <summary>
    /// Where page-space rectangles sit in the scroll content, in DIPs — for a search
    /// hit, and for the keyboard-focused region (#2), which is revealed by the same rules.
    /// </summary>
    internal SearchScrollTarget ContentTargetFor(int pageIndex, IReadOnlyList<PdfRect> rects)
    {
        var toDip = 96.0 / 72 * ZoomFactor;

        // Mirrors the layout math in OnPagesScrollViewChanged: 24 panel padding,
        // 16 spacing. The panel is centre-aligned, so a page's left edge sits at the
        // padding whenever the content is wide enough to scroll at all — which is the
        // only case the horizontal offset matters.
        var top = 24d;
        for (var i = 0; i < pageIndex && i < Pages.Count; i++)
            top += Pages[i].Height + 16;

        // A match can wrap across lines; take the union so the whole hit is targeted.
        var left = rects.Min(r => r.X) * toDip;
        var right = rects.Max(r => r.X + r.Width) * toDip;
        var matchTop = rects.Min(r => r.Y) * toDip;
        var matchBottom = rects.Max(r => r.Y + r.Height) * toDip;

        return new SearchScrollTarget(
            24 + left, top + matchTop, right - left, matchBottom - matchTop);
    }

    /// <summary>Hit-tests a click (page-space points, top-left origin): form fields, then body text.</summary>
    public PageHit HitTestPage(int pageIndex, PdfPoint point)
    {
        if (_document is null)
            return new PageHit(PageHitKind.None);
        using var page = _document.GetPage(pageIndex);
        return page.HitTest(point);
    }

    public async Task ToggleCheckboxAsync(int pageIndex, PdfFormField field)
    {
        if (_document is null)
            return;
        await DoEditAsync(new CheckboxToggleOperation(_document, pageIndex, field));
    }

    public async Task ApplyFormTextAsync(int pageIndex, PdfFormField field, string newValue)
    {
        if (_document is null || newValue == field.Value)
            return;
        await DoEditAsync(new FormTextEditOperation(_document, pageIndex, field, newValue));
    }

    public async Task AddMarkAsync(int pageIndex, PdfRect squareBounds)
    {
        if (_document is null)
            return;
        await DoEditAsync(new AddMarkOperation(_document, pageIndex, squareBounds, MarkStyle));
    }

    public async Task MoveSignatureAsync(int pageIndex, string annotationId, PdfRect oldBounds, PdfRect newBounds)
    {
        if (_document is null || oldBounds == newBounds)
            return;
        await DoEditAsync(new MoveSignatureOperation(_document, pageIndex, annotationId, oldBounds, newBounds));
    }

    /// <summary>Removes a MegaPDF stamp — routes by id prefix (mark vs. signature).</summary>
    public async Task RemoveStampAsync(int pageIndex, string annotationId, PdfRect bounds)
    {
        if (_document is null)
            return;
        IPageEditOperation op = annotationId.StartsWith("sig:", StringComparison.Ordinal)
            ? new RemoveSignatureOperation(_document, pageIndex, annotationId, bounds)
            : new RemoveMarkOperation(_document, pageIndex, annotationId, bounds, MarkStyle);
        await DoEditAsync(op);
    }

    // --- Signature library & placement (SDD §3.3) ---

    public ObservableCollection<SignatureItem> Signatures { get; } = [];

    [ObservableProperty]
    [NotifyPropertyChangedFor(nameof(PlacementHintVisibility), nameof(PlacementHint))]
    private SignatureItem? _pendingSignature;

    [ObservableProperty]
    [NotifyPropertyChangedFor(nameof(PlacementHintVisibility), nameof(PlacementHint))]
    private bool _isWhiteoutMode;

    [ObservableProperty]
    [NotifyPropertyChangedFor(nameof(PlacementHintVisibility), nameof(PlacementHint))]
    private bool _isTextBoxMode;

    /// <summary>The Redact tool is armed (#173): the next drag marks rather than covers.</summary>
    [ObservableProperty]
    [NotifyPropertyChangedFor(nameof(PlacementHintVisibility), nameof(PlacementHint))]
    private bool _isRedactMode;

    public Visibility PlacementHintVisibility =>
        PendingSignature is not null || IsWhiteoutMode || IsTextBoxMode || IsRedactMode
            ? Visibility.Visible : Visibility.Collapsed;

    public string PlacementHint =>
        PendingSignature is not null ? Strings.PlaceSignatureHint(PendingSignature.Name)
        : IsWhiteoutMode ? Strings.WhiteoutHint
        : IsRedactMode ? Strings.RedactHint
        : IsTextBoxMode ? Strings.TextBoxHint
        : "";

    public void StartWhiteoutMode()
    {
        if (Busy.IsBusy)
            return;
        if (!Capabilities.CanEditContent)
        {
            IsRestrictedNoticeOpen = true; // #131: the owner does not allow changes
            return;
        }
        CancelPlacementModes();
        IsWhiteoutMode = true;
        PreparePageCheck(CurrentPage - 1); // a tool armed: its page's #139 check starts now (#145)
    }

    /// <summary>
    /// Arms the Redact tool (#173). Redaction changes the document, so it needs the modify
    /// permission, exactly as covering does (ADR-004 decision 2).
    /// </summary>
    public void StartRedactMode()
    {
        if (Busy.IsBusy)
            return;
        if (!Capabilities.CanEditContent)
        {
            IsRestrictedNoticeOpen = true;
            return;
        }
        CancelPlacementModes();
        IsRedactMode = true;
        PreparePageCheck(CurrentPage - 1);
    }

    public void StartTextBoxMode()
    {
        if (Busy.IsBusy)
            return;
        if (!Capabilities.CanAddText)
        {
            IsRestrictedNoticeOpen = true;
            return;
        }
        CancelPlacementModes();
        IsTextBoxMode = true;
        PreparePageCheck(CurrentPage - 1);
    }

    public void CancelPlacementModes()
    {
        PendingSignature = null;
        IsWhiteoutMode = false;
        IsTextBoxMode = false;
        IsRedactMode = false;
    }

    public async Task AddWhiteoutAsync(int pageIndex, PdfRect bounds)
    {
        if (_document is null || bounds.Width < 4 || bounds.Height < 4)
            return;
        await DoEditAsync(new AddWhiteoutOperation(_document, pageIndex, bounds));
    }

    public async Task RemoveWhiteoutAsync(int pageIndex, int objectIndex, PdfRect bounds)
    {
        if (_document is null)
            return;
        await DoEditAsync(new RemoveWhiteoutOperation(_document, pageIndex, objectIndex, bounds));
    }

    /// <summary>
    /// Moves or resizes a whiteout (drag or corner handle, #3) — the same gesture as a
    /// signature. Unlike a signature or an added text box, a whiteout has no native "move
    /// in place": it is page content, not an annotation, so <see cref="MoveWhiteoutOperation"/>
    /// detaches the rectangle that is there and appends a fresh one, the same two primitives
    /// <see cref="AddWhiteoutOperation"/> and <see cref="RemoveWhiteoutOperation"/> already
    /// use — byte for byte the "redraw it by hand" workaround the old remove-only chrome
    /// forced. That means the object index the caller passed in is only good until this
    /// returns: the caller re-selects on <c>NewObjectIndex</c>, never the one it started with.
    /// </summary>
    public async Task<(bool Moved, int NewObjectIndex)> MoveWhiteoutAsync(
        int pageIndex, int objectIndex, PdfRect oldBounds, PdfRect newBounds)
    {
        if (_document is null || oldBounds == newBounds)
            return (false, objectIndex);
        var op = new MoveWhiteoutOperation(_document, pageIndex, objectIndex, oldBounds, newBounds);
        var moved = await DoEditAsync(op);
        return (moved, op.CurrentObjectIndex);
    }

    // --- Redaction (SDD §3.8 / F7, #173) ---

    /// <summary>
    /// How many areas are marked across the document: what the save path asks before it
    /// offers the confirmation.
    /// </summary>
    [ObservableProperty]
    [NotifyPropertyChangedFor(nameof(HasRedactionMarks))]
    private int _redactionMarkCount;

    public bool HasRedactionMarks => RedactionMarkCount > 0;

    /// <summary>
    /// Raised whenever the document's marks may have changed, so the overlays redraw (#329).
    /// The marks are not part of the page's raster, so nothing else would tell the view.
    /// </summary>
    public event EventHandler? RedactionMarksChanged;

    /// <summary>
    /// Marks the dragged area (#173). Nothing is removed and nothing on the page changes: a
    /// mark is the core's own and is never written to the file.
    ///
    /// One gesture is one undo step however many marks it made (#329): a drag across six
    /// lines is six core marks and one press of Undo.
    /// </summary>
    public async Task AddRedactionMarkAsync(int pageIndex, PdfRect bounds)
    {
        if (_document is not { } document || bounds.Width < 4 || bounds.Height < 4)
            return;
        await DoMarkEditAsync(document, () => MarkForRedactionOperation.Place(document, pageIndex, bounds), appliedByMake: true);
    }

    /// <summary>The marks on a page, for the overlay that draws them.</summary>
    public IReadOnlyList<RedactionMark> RedactionMarksOn(int pageIndex)
    {
        // A redraw can be asked for while the pages are changing under it (a document being
        // adopted), so a page the document no longer has is answered with nothing rather
        // than by throwing out of a page canvas.
        if (_document is not { } document || pageIndex < 0 || pageIndex >= document.PageCount)
            return [];
        using var page = document.GetPage(pageIndex);
        return page.GetRedactionMarks();
    }

    public void RefreshRedactionMarks()
    {
        RedactionMarkCount = _document?.RedactionMarkCount ?? 0;
        RedactionMarksChanged?.Invoke(this, EventArgs.Empty);
    }

    /// <summary>The mark under the point, if any — what a click on a page selects (#329).</summary>
    public (int PageIndex, int MarkId, PdfRect Bounds)? RedactionMarkAt(int pageIndex, PdfPoint point)
    {
        if (_document is null)
            return null;
        using var page = _document.GetPage(pageIndex);
        foreach (var mark in page.GetRedactionMarks())
        {
            var b = mark.Bounds;
            if (point.X >= b.X && point.X <= b.X + b.Width && point.Y >= b.Y && point.Y <= b.Y + b.Height)
                return (pageIndex, mark.MarkId, b);
        }
        return null;
    }

    /// <summary>
    /// Takes a mark off the page (#329). Nothing is removed from the document — a mark was
    /// never in it — so this is undoable and leaves the file untouched.
    /// </summary>
    public async Task<bool> RemoveRedactionMarkAsync(int pageIndex, int markId, PdfRect bounds) =>
        _document is { } document && await DoMarkEditAsync(document,
            () => new RemoveRedactionMarkOperation(document, pageIndex, markId, bounds), appliedByMake: false);

    /// <summary>Moves or resizes a mark, as one undo step like every other edit.</summary>
    public async Task<bool> MoveRedactionMarkAsync(int pageIndex, int markId, PdfRect from, PdfRect to) =>
        _document is { } document && await DoMarkEditAsync(document,
            () => new MoveRedactionMarkOperation(document, pageIndex, markId, from, to), appliedByMake: false);

    /// <summary>
    /// Drops every mark on the document as one step (#329), the ⋮ item's action. Undo puts
    /// them all back where they were.
    /// </summary>
    public async Task<bool> ClearRedactionMarksAsync(int pageIndex) =>
        _document is { } document && await DoMarkEditAsync(document,
            // Captured before the clear: only the core knows the rectangles, and a clear
            // that could not be undone would be the bug this exists to fix.
            () => ClearRedactionMarksOperation.Capture(document, pageIndex), appliedByMake: false);

    /// <summary>
    /// Sizes offered for added text (#43). A short list, not a free-entry number box:
    /// the job is "match the form I am filling in", and six presets cover it.
    /// </summary>
    public static IReadOnlyList<double> TextSizes { get; } = [8, 10, 12, 14, 18, 24];

    /// <summary>
    /// The persona-simple S/M/L choice the inline editor's own chips offer (#4), alongside
    /// <see cref="TextSizes"/>' full point-size list on the toolbar — someone adding a quick
    /// note should not have to think in points. All three are already values on
    /// <see cref="TextSizes"/>, which is what keeps a chip's choice and the toolbar's
    /// SizePicker showing the same thing afterwards. Not 8/12/18 or the Avalonia leg's own
    /// 9/12/18: this app's own list has no 9, and a chip choosing a size the SizePicker
    /// cannot show would desync the two controls the chips exist to keep in step.
    /// </summary>
    public const double TextSizeSmall = 10;

    /// <summary>The size added text already defaults to.</summary>
    public const double TextSizeMedium = 12;

    public const double TextSizeLarge = 18;

    /// <summary>
    /// The size and face the last added box was given. Sticky for the session, so
    /// filling six fields on one form is not six trips through the pickers. Not
    /// persisted — a new document is usually a new job.
    /// </summary>
    public TextStyleChoice LastTextStyle { get; private set; } =
        new(12, StandardTextBoxFonts.Default);

    /// <summary>
    /// Adds a text box with the given face and size (SDD §3.1). A Shift+Enter note (#4)
    /// arrives here as one string with embedded newlines — the view is where the key is
    /// caught, this is where it becomes objects. More than one line becomes that many text
    /// boxes, one per line (<see cref="AddTextBoxesOperation"/>), because there is no
    /// multi-line text object in the format this app writes; a single line takes the older,
    /// simpler operation unchanged. Either way it is one undo step.
    /// </summary>
    public async Task AddTextBoxAsync(int pageIndex, PdfPoint topLeft, string text,
                                      string fontName = StandardTextBoxFonts.Default,
                                      double fontSize = 12)
    {
        if (_document is null || string.IsNullOrWhiteSpace(text))
            return;
        LastTextStyle = new TextStyleChoice(fontSize, fontName);
        // WinUI's TextBox hands back a lone "\r" for a line break rather than "\n" or
        // "\r\n" (the Win32 EDIT control's own convention) — normalize all three before
        // splitting, or a Shift+Enter note silently stays one text box with an embedded
        // control character instead of becoming two (caught by the self-test's own
        // "a two-line note becomes two objects" check).
        var lines = text.Replace("\r\n", "\n").Replace('\r', '\n').Split('\n');
        IPageEditOperation op = lines.Length > 1
            ? new AddTextBoxesOperation(_document, pageIndex, lines, fontSize, topLeft, fontName)
            : new AddTextBoxOperation(_document, pageIndex, text.Trim(), fontSize, topLeft, fontName);
        await DoEditAsync(op);
    }

    /// <summary>
    /// Changes an added box's text, size and face together (#43) — one undoable edit,
    /// anchored to the corner the box already sits on so it does not wander.
    /// </summary>
    public async Task RestyleTextBoxAsync(int pageIndex, PdfTextRun run, string text,
                                          string fontName, double fontSize)
    {
        if (_document is null || string.IsNullOrWhiteSpace(text))
            return;
        var trimmed = text.Trim();
        if (trimmed == run.Text && fontName == (run.TextBoxFont ?? StandardTextBoxFonts.Default)
            && Math.Abs(fontSize - run.FontSize) < 0.01)
        {
            return;
        }
        LastTextStyle = new TextStyleChoice(fontSize, fontName);
        await DoEditAsync(new RestyleTextBoxOperation(
            _document, pageIndex, run.ObjectIndex, run, trimmed, fontName, fontSize));
    }

    /// <summary>Repositions an added text box (drag/nudge, SDD §3.3). False when nothing moved (#139: Cancel).</summary>
    public async Task<bool> MoveTextBoxAsync(int pageIndex, int objectIndex, PdfRect oldBounds, PdfRect newBounds)
    {
        if (_document is null || oldBounds == newBounds)
            return false;
        return await DoEditAsync(new MoveTextBoxOperation(_document, pageIndex, objectIndex, oldBounds, newBounds));
    }

    /// <summary>Removes an added text box (✕/Delete on the selection).</summary>
    public async Task RemoveTextBoxAsync(int pageIndex, int objectIndex, PdfRect bounds)
    {
        if (_document is null)
            return;
        // The run's text/font is only needed to recreate it during crash-recovery replay.
        var run = HitTestPage(pageIndex, bounds.Center).TextRun
            ?? new PdfTextRun(objectIndex, "", bounds, "Helvetica", 12);
        await DoEditAsync(new RemoveTextBoxOperation(_document, pageIndex, objectIndex, run));
    }

    /// <summary>
    /// Rebuilds the flyout's list from the library as it is on disk now (#402): a tab
    /// activation calls this, so a library changed underneath the app — a sync tool, a
    /// restore, an image deleted by hand — is what the next flyout shows. Entries whose
    /// image has gone are listed last and say so; the thumbnails of the others fill in
    /// as their bytes are read and decoded.
    /// </summary>
    public void LoadSignatures()
    {
        signatureLibrary.Reload();
        Signatures.Clear();
        foreach (var entry in signatureLibrary.All)
        {
            var item = ToItem(entry, isMissing: false);
            Signatures.Add(item);
            _ = LoadThumbnailAsync(item);
        }
        foreach (var entry in signatureLibrary.Missing)
            Signatures.Add(ToItem(entry, isMissing: true));
        Signatures.CollectionChanged -= OnSignaturesChanged;
        Signatures.CollectionChanged += OnSignaturesChanged;
        OnSignaturesChanged(this, null);
    }

    /// <summary>
    /// Reads the PNG and decodes it into the card's thumbnail (#402). Everything that
    /// touches XAML runs on the UI thread: the file read is awaited from it and resumes on
    /// it (the dispatcher's synchronization context, as every other await in this class),
    /// the <see cref="BitmapImage"/> is created there, and <see cref="BitmapImage.SetSourceAsync"/>
    /// is handed a stream of bytes the app already holds, so there is no file for XAML to
    /// open and nothing on disk can vanish halfway through its decode. A read or decode
    /// that fails marks the card missing rather than leaving a blank box.
    /// </summary>
    /// <param name="png">The bytes when the caller already has them (a signature just added).</param>
    private static async Task LoadThumbnailAsync(SignatureItem item, byte[]? png = null)
    {
        try
        {
            png ??= await File.ReadAllBytesAsync(item.PngPath);
            using var stream = new Windows.Storage.Streams.InMemoryRandomAccessStream();
            await stream.WriteAsync(png.AsBuffer());
            stream.Seek(0);
            var image = new BitmapImage();
            await image.SetSourceAsync(stream);
            item.Thumbnail = image;
        }
        catch (Exception)
        {
            // Gone between the reload and the read, unreadable, or not a PNG any more: the
            // card stays and says so; nothing here may bring the process down.
            item.IsMissing = true;
        }
    }

    /// <summary>The flyout shows either the library or the empty-state copy, never both (#100).</summary>
    public Visibility HasSignaturesVisibility => Signatures.Count > 0 ? Visibility.Visible : Visibility.Collapsed;
    public Visibility NoSignaturesVisibility => Signatures.Count > 0 ? Visibility.Collapsed : Visibility.Visible;

    private void OnSignaturesChanged(object? sender, System.Collections.Specialized.NotifyCollectionChangedEventArgs? e)
    {
        OnPropertyChanged(nameof(HasSignaturesVisibility));
        OnPropertyChanged(nameof(NoSignaturesVisibility));
    }

    /// <summary>Renames a library signature in place; the card keeps its position.</summary>
    public async Task RenameSignatureAsync(SignatureItem item, string newName)
    {
        newName = newName.Trim();
        if (newName.Length == 0 || newName == item.Name || item.IsMissing)
            return;
        try
        {
            signatureLibrary.Rename(item.Id, newName);
            item.Name = newName;
            if (PendingSignature == item)
                OnPropertyChanged(nameof(PlacementHint)); // the hint carries the name
        }
        catch (Exception ex)
        {
            await ShowErrorAsync(Strings.CouldNotRenameSignatureTitle, UserFacing.Describe(ex));
        }
    }

    private static SignatureItem ToItem(SignatureEntry entry, bool isMissing) =>
        new(entry.Id, entry.Name, entry.PngPath, isMissing);

    public async Task AddSignatureFromImageAsync(SignatureImage image, string name)
    {
        try
        {
            var png = await SignatureImageProcessor.EncodePngAsync(image);
            var entry = signatureLibrary.Add(name, png);
            var item = ToItem(entry, isMissing: false);
            Signatures.Add(item);
            await LoadThumbnailAsync(item, png); // the bytes are in hand: no trip back to disk
        }
        catch (Exception ex)
        {
            await ShowErrorAsync(Strings.CouldNotAddSignatureTitle, UserFacing.Describe(ex));
        }
    }

    public void RemoveSignatureFromLibrary(SignatureItem item)
    {
        signatureLibrary.Remove(item.Id);
        Signatures.Remove(item);
        if (PendingSignature == item)
            PendingSignature = null;
    }

    public void SelectSignatureForPlacement(SignatureItem item)
    {
        if (item.IsMissing)
            return; // nothing to place (#402): the card already says the image is gone
        if (!Capabilities.CanSign)
        {
            IsRestrictedNoticeOpen = true; // #131: the owner does not allow annotations
            return;
        }
        if (IsDynamicXfa)
        {
            // #457: signing/checkmarks are this app's way of filling in a form that has
            // no real AcroForm fields to click — exactly the situation a dynamic-XFA
            // document is in, except its visible page is Adobe's placeholder, not the
            // real form, so placing a mark on it would land nowhere meaningful. Explain
            // rather than arm placement and let it quietly go nowhere.
            IsDynamicXfaNoticeOpen = true;
            return;
        }
        PendingSignature = item;
    }

    public void CancelSignaturePlacement() => PendingSignature = null;

    /// <summary>Places the pending signature centered on the clicked point (SDD §3.3: 180pt default width).</summary>
    public async Task PlacePendingSignatureAsync(int pageIndex, PdfPoint point)
    {
        if (_document is null || PendingSignature is null)
            return;
        var pending = PendingSignature;
        PendingSignature = null;

        try
        {
            var image = await SignatureImageProcessor.LoadPngAsync(pending.PngPath);

            const double defaultWidthPoints = 180;
            var width = defaultWidthPoints;
            var height = width * image.Height / image.Width;

            // Clamp within the page, in points. PageView's size is the page as drawn — at the
            // current zoom — so it is divided back out: at Fit page (62 %) the old conversion
            // took a Letter page for 491 pt tall and lifted any signature dropped on its lower
            // part, the signature line included, up the page.
            var pageView = Pages[pageIndex];
            var toPoint = 72.0 / 96 / ZoomFactor;
            double pageW = pageView.Width * toPoint, pageH = pageView.Height * toPoint;
            var x = Math.Clamp(point.X - width / 2, 0, Math.Max(0, pageW - width));
            var y = Math.Clamp(point.Y - height / 2, 0, Math.Max(0, pageH - height));

            await DoEditAsync(new AddSignatureOperation(
                _document, pageIndex, image.Bgra, image.Width, image.Height, new PdfRect(x, y, width, height)));
        }
        catch (Exception ex)
        {
            await ShowErrorAsync(Strings.CouldNotPlaceSignatureTitle, UserFacing.Describe(ex));
        }
    }

    /// <summary>Applies an edit through the undo stack; false when it was not applied (restricted, or Cancel on the #139 warning).</summary>
    /// <remarks>
    /// One change at a time (#145): while a change waits on its page check or its warning is
    /// on screen, a second is refused rather than queued, so a second ContentDialog — which
    /// WinUI throws on — is never asked for. A failure other than the text guard's refusal is
    /// reported here rather than escaping an async handler.
    /// </remarks>
    private async Task<bool> DoEditAsync(IPageEditOperation op)
    {
        // The central gate (#131): every entry point above checks first so no editor
        // opens, and this is what holds if one is ever missed.
        if (!Capabilities.Allows(op))
        {
            IsRestrictedNoticeOpen = true;
            return false;
        }
        if (Busy.IsBusy || _document is not { } document)
            return false;

        // A structure operation (#174) is about the document, not about one page: the index it
        // carries is only the first page it touched (a combine's is the insertion point, usually
        // off-screen; a delete's is a page ApplyPageShifts is about to dispose), which is why
        // AfterEdit is handed -1 for it rather than that index. Reporting it with
        // scope: BusyScope.Page and pageIndex: -1, as this used to, put the busy state on a page
        // spinner that DocumentView.UpdatePageBusyIndicator refuses to draw for a negative index
        // (busy.PageIndex < 0) — so it reported nowhere at all, the same defect #563 found and
        // fixed on the Mac and Linux leg (#145). It now reports in the strip under the toolbar,
        // named for what it is doing rather than the generic "Applying…".
        using (var busy = op is IPageStructureOperation structureOp
            ? Busy.Begin(StructureBusyLabel(structureOp), scope: BusyScope.Document)
            : Busy.Begin(Strings.BusyApplying, scope: BusyScope.Page, pageIndex: op.PageIndex))
        {
            try
            {
                // #139: whiteouts and text boxes make PDFium rewrite the page, which on a few
                // pages changes parts the person never touched. Never refused; asked once per
                // page. The page's check started when it was shown; the change waits for it at
                // most 1.5 s and then applies without a warning (#145).
                if (PageRegenerationWarnings.RegeneratesUnjudged(op) && !_pageWarnings.IsSettled(op.PageIndex))
                {
                    busy.SetLabel(Strings.BusyCheckingPage);
                    var answer = await _pageWarnings.AskAsync(document, op);
                    if (!ReferenceEquals(document, _document))
                        return false;
                    if (answer == PageCheckAnswer.WouldChange)
                    {
                        if (!await ConfirmPageRewriteAsync() || !ReferenceEquals(document, _document))
                            return false;
                        _pageWarnings.Settle(op.PageIndex);
                    }
                    busy.SetLabel(Strings.BusyApplying);
                }
                await Task.Run(() => _undoStack.Do(op));
            }
            catch (TextEditException)
            {
                throw; // the text guard's refusal: the caller words it
            }
            catch (PageToolException ex)
            {
                // #174: the engine's typed refusals, said in the person's words — the refused
                // field hierarchy and the last page above all. Nothing was changed either way,
                // so this is a notice over the page and not a dialog with a decision in it.
                ShowPageToolNotice(DescribePageToolFailure(ex));
                return false;
            }
            catch (Exception ex)
            {
                await ShowErrorAsync(Strings.CouldNotEditTitle, UserFacing.Describe(ex));
                return false;
            }
        }
        if (!ReferenceEquals(document, _document))
            return false;
        _journal.Record(op.ToJournalEntry(inverse: false));
        _editCount++;
        HasUnsavedChanges = true;
        UndoCommand.NotifyCanExecuteChanged();
        RedoCommand.NotifyCanExecuteChanged();
        if (op is IPageStructureOperation structure)
        {
            // #174: pages were renumbered, so what this owes the view is the renumbering.
            // Re-rendering "the operation's page index" would draw whichever page has since
            // moved into that slot — or a slot that is no longer there.
            await ApplyPageShiftsAsync(structure.Shifts, structure.ChangedPages);
        }
        else
        {
            await RefreshPageAsync(op.PageIndex);
        }
        return true;
    }

    /// <summary>
    /// A page operation (#174) through the very same pipeline every other edit uses, with the
    /// sentence to announce once it has happened. Nothing is announced for an operation that was
    /// refused: <see cref="DoEditAsync"/> has already said why.
    /// </summary>
    private async Task<bool> DoPageEditAsync(IPageStructureOperation op, string announcement)
    {
        var applied = await DoEditAsync(op);
        if (applied)
            Announced?.Invoke(announcement);
        return applied;
    }

    /// <summary>
    /// An edit that does not change the file (#329): a redaction mark placed, moved, removed
    /// or cleared. Everything else goes through <see cref="DoEditAsync"/>.
    ///
    /// For a new mark (<see cref="MarkForRedactionOperation.Place"/>) only, the mark is made
    /// **inside <paramref name="make"/>** rather than by this method, because the engine call
    /// that answers "did this drag cover text?" makes the marks as it answers — so the work is
    /// done by the time that operation exists, and <paramref name="appliedByMake"/> says so
    /// rather than this method applying it on top of itself. Move, Remove and Clear are the
    /// opposite: seeing <paramref name="appliedByMake"/>'s own remark below matters here,
    /// because assuming every operation arrives pre-applied is exactly the bug it describes.
    ///
    /// What a mark deliberately does not do: raise the unsaved flag, write a recovery entry,
    /// or spend a re-render. A mark lives in the core and is never written to the file
    /// (ADR-005 decision 1), so the overlay redraw is the whole visible change. It is still
    /// an undo step, so Save stays live through <c>HasRedactionMarks</c>.
    ///
    /// <paramref name="make"/> runs off the UI thread and returns null when the gesture made
    /// nothing — a gesture to forget rather than an entry in the history that undoes to nothing.
    ///
    /// <paramref name="appliedByMake"/> is true only for <see cref="MarkForRedactionOperation.Place"/>,
    /// whose factory performs the mark as the price of answering "did this cover text?". Move,
    /// Remove and Clear build a plain operation object that does nothing until its own
    /// <c>Apply()</c> runs (#590: found by the `redact` self-test, which selected a mark,
    /// "moved" it, and watched <c>RedactionMarkAt</c> say it had never left — this method
    /// recorded every one of them as already applied, which was true of Place alone, so a
    /// drag's chrome landed on the new rectangle while the mark underneath stayed exactly where
    /// it was until the next overlay refresh pulled the chrome back to it. Removing a mark and
    /// Clear all marks had the same defect: the chip disappeared and the ⋮ menu reported
    /// success, and the mark was still on the page). Undo and Redo were never affected — they
    /// call <c>Revert()</c>/<c>Apply()</c> directly — which is why this was invisible to
    /// anything that only pressed Ctrl+Z afterwards.
    /// </summary>
    private async Task<bool> DoMarkEditAsync(IPdfDocument document, Func<IPageEditOperation?> make, bool appliedByMake)
    {
        if (!Capabilities.CanEditContent)
        {
            IsRestrictedNoticeOpen = true;
            return false;
        }
        if (Busy.IsBusy || !ReferenceEquals(document, _document))
            return false;

        IPageEditOperation? op;
        using (Busy.Begin(Strings.BusyApplying, scope: BusyScope.Page, pageIndex: -1))
        {
            try
            {
                op = await Task.Run(make);
                // The liveness check has to land here, before Apply() ever touches the page —
                // not after, the way it used to sit right below this block. Another document
                // can replace _document during the Task.Run hop above (a reopen after a save,
                // a crash-recovery restore); applying a Move/Remove/Clear to a page that is no
                // longer this call's own document would mutate it anyway, then this method
                // would discard the result without recording it — a change with no undo entry
                // and no overlay refresh, rather than the inert no-op a discarded op used to be
                // for every kind except Place (whose factory always mutates regardless).
                if (op is null || !ReferenceEquals(document, _document))
                    return false;
                if (!appliedByMake)
                    await Task.Run(op.Apply);
            }
            catch (Exception ex)
            {
                await ShowErrorAsync(Strings.CouldNotEditTitle, UserFacing.Describe(ex));
                return false;
            }
        }

        _undoStack.Record(op);
        UndoCommand.NotifyCanExecuteChanged();
        RedoCommand.NotifyCanExecuteChanged();
        RefreshRedactionMarks();
        return true;
    }

    /// <summary>The #139 warning: Continue applies the change, Cancel leaves the page as it is.</summary>
    private async Task<bool> ConfirmPageRewriteAsync()
    {
        if (window.Content?.XamlRoot is not { } xamlRoot)
            return true;
        var dialog = new ContentDialog
        {
            Title = Strings.PageRewriteWarningTitle,
            Content = Strings.PageRewriteWarning,
            PrimaryButtonText = Strings.Continue,
            CloseButtonText = Strings.Cancel,
            DefaultButton = ContentDialogButton.Primary,
            XamlRoot = xamlRoot,
        };
        return await dialog.ShowOneAtATimeAsync() == ContentDialogResult.Primary;
    }

    public async Task ApplyLineEditAsync(int pageIndex, PdfTextLine line, string newText)
    {
        if (_document is null || string.IsNullOrEmpty(newText) || newText == line.Text)
            return;

        var op = new LineEditOperation(_document, pageIndex, line, newText);
        try
        {
            await DoEditAsync(op);
        }
        catch (TextEditException ex)
        {
            await ShowErrorAsync(Strings.CannotEditTextTitle, UserFacing.Describe(ex));
            return;
        }

        // Non-modal, non-blocking notice per SDD §3.1 tier 2.
        IsFontNoticeOpen = op.LastOutcome == TextEditOutcome.EditedWithSubstitutedFont;
    }

    /// <summary>Removes a whole visual line (the user cleared it in the inline editor).</summary>
    public async Task DeleteLineAsync(int pageIndex, PdfTextLine line)
    {
        if (_document is null)
            return;
        try
        {
            await DoEditAsync(new DeleteLineOperation(_document, pageIndex, line));
        }
        catch (TextEditException ex)
        {
            await ShowErrorAsync(Strings.CannotEditTextTitle, UserFacing.Describe(ex));
        }
    }

    /// <summary>
    /// The layout guard's refusal of the first run of <paramref name="line"/> that cannot be
    /// changed without PDFium disturbing the rest of the page (#118), or null when every run
    /// can. Asked before the editor opens, so the person is told why before they type (#128).
    /// </summary>
    public LayoutVerdict? LineLayoutRefusal(int pageIndex, PdfTextLine line)
    {
        if (_document is null)
            return NotJudged;
        using var page = _document.GetPage(pageIndex);
        foreach (var run in line.Runs)
        {
            if (run.TextBoxId is not null)
                continue;
            // A run that is no longer text is refused, as IsTextEditable always has.
            var verdict = page.GetLayoutVerdict(run.ObjectIndex) ?? NotJudged;
            if (!verdict.Editable)
                return verdict;
        }
        return null;
    }

    private static readonly LayoutVerdict NotJudged = new(false, LayoutCause.RewriteFailed, LayoutArea.None, 0, 0, 0);

    public Task ShowLayoutRefusalAsync(LayoutVerdict refusal) =>
        ShowErrorAsync(Strings.CannotEditTextTitle, UserFacing.DescribeLayout(refusal));

    [ObservableProperty]
    private bool _isFontNoticeOpen;

    /// <summary>SDD §3.1 tier 3: clicking a scanned page explains why nothing is editable.</summary>
    [ObservableProperty]
    private bool _isScannedHintOpen;

    private bool CanSave() => IsDocumentOpen && !Busy.IsBusy;

    /// <summary>
    /// Removes every digital signature from the open document, in memory, on the person's
    /// explicit say-so (#576), and answers whether any went. The file on disk is untouched;
    /// this reaches only what a save writes next, which is what the signed-save question
    /// promises — parity with the tick Avalonia's desktops already have
    /// (<c>MegaPDF.Avalonia.ViewModels.DocumentViewModel.RemoveDigitalSignatures</c>).
    ///
    /// <para>The document is marked dirty, and <see cref="IsSigned"/> goes false, because
    /// the open document is now genuinely different from its file — telling the truth about
    /// that matters more than the removal usually being followed immediately by a save.
    /// Nothing calls this on its own: a save that was not asked to remove the signature
    /// behaves exactly as it did before #576.</para>
    /// </summary>
    private bool RemoveDigitalSignatures()
    {
        if (_document is not { } document || !IsSigned)
            return false;
        if (document.RemoveDigitalSignatures() <= 0)
            return false;
        IsSigned = document.IsSigned;
        IsSignedCertification = document.IsSignedCertification;
        HasUnsavedChanges = true;
        return true;
    }

    /// <summary>#633: the flatten question was answered Save for this open document; reset when one is adopted.</summary>
    private bool _undoLossAcknowledged;

    /// <summary>#633: this save answers "Save changes?" before the document goes (close, replace, unlock) — the history goes too, so nothing is asked.</summary>
    private bool _savingFromSaveChangesPrompt;

    /// <summary>For the `undo-loss` self-test: answers the question instead of showing it.</summary>
    internal Func<UndoLossReason, bool>? AnswerUndoLossForTest { get; set; }

    /// <summary>How many times the question has been put. For the self-test.</summary>
    internal int UndoLossAsked { get; private set; }

    /// <summary>
    /// #633: before a step that clears the undo history, says so. True to go on. Asks only when
    /// there is something to undo; for the flatten reason, only while FlattenOnSave is on and
    /// only once per open document.
    /// </summary>
    private async Task<bool> ConfirmUndoLossAsync(UndoLossReason reason)
    {
        if (!_undoStack.CanUndo || _savingFromSaveChangesPrompt)
            return true;
        if (reason == UndoLossReason.Flatten && (!FlattenOnSave || _undoLossAcknowledged))
            return true;

        UndoLossAsked++;
        bool goOn;
        if (AnswerUndoLossForTest is { } answer)
            goOn = answer(reason);
        else
        {
            if (window.Content?.XamlRoot is not { } xamlRoot)
                return true;
            // The action is the default and Cancel is Escape: the document is saved either
            // way, so Enter must never be the key that silently does not save.
            var dialog = new ContentDialog
            {
                Title = Strings.UndoLossTitle,
                Content = reason == UndoLossReason.Flatten ? Strings.UndoLossFlattenBody : Strings.UndoLossPasswordBody,
                PrimaryButtonText = reason == UndoLossReason.Flatten ? Strings.Save : Strings.Continue,
                CloseButtonText = Strings.Cancel,
                DefaultButton = ContentDialogButton.Primary,
                XamlRoot = xamlRoot,
            };
            goOn = await dialog.ShowOneAtATimeAsync() == ContentDialogResult.Primary;
        }
        if (goOn && reason == UndoLossReason.Flatten)
            _undoLossAcknowledged = true;
        return goOn;
    }

    /// <summary>
    /// #476, #481: the warning before Save overwrites a signed original — the one
    /// destructive path (Dave's framing: filling in a form and saving a copy under your
    /// own name is the common case and is already safe, so this never appears there).
    /// Explains what saving here will do, offers Save a copy as the prominent, DEFAULT
    /// choice, and requires a deliberate secondary choice to overwrite anyway. Nothing is
    /// refused: overwriting a signed document is available, it just cannot be an accident.
    /// Returns true when the caller should go on and overwrite; false when Save a copy
    /// already handled the save (or the user cancelled), so the caller must not save again.
    ///
    /// <para>#576 adds a tick to this same conversation rather than a fourth button or a
    /// second dialog: save the copy, or overwrite, without the signature. Dave's reasoning,
    /// carried over from the Avalonia dialog this mirrors — a button is a different
    /// destination that would compete with the two already here, while a tick modifies
    /// whichever of those the person has already chosen. Ticked by default: by the time
    /// this box matters, the save has already ended the signature (it cannot be preserved
    /// across MegaPDF's full-file rewrite), so the tick is choosing between a file that
    /// admits it is unsigned and a file that goes on claiming a signature it cannot
    /// support — not choosing whether to delete the author's signature.</para>
    /// </summary>
    private async Task<bool> ConfirmOverwriteSignedAsync()
    {
        if (_document is null || !IsSigned || window.Content?.XamlRoot is not { } xamlRoot)
            return true;

        var removeCheck = new CheckBox
        {
            Content = Strings.SignedSaveRemoveSignature,
            IsChecked = true,
        };
        var panel = new StackPanel { Spacing = 8 };
        panel.Children.Add(new TextBlock
        {
            Text = IsSignedCertification ? Strings.CertifiedSaveWarningBody : Strings.SignedSaveWarningBody,
            TextWrapping = TextWrapping.Wrap,
        });
        panel.Children.Add(removeCheck);
        panel.Children.Add(new TextBlock
        {
            Text = Strings.SignedSaveRemoveOffer,
            TextWrapping = TextWrapping.Wrap,
            Opacity = 0.85,
        });

        var dialog = new ContentDialog
        {
            Title = IsSignedCertification ? Strings.CertifiedSaveWarningTitle : Strings.SignedSaveWarningTitle,
            Content = panel,
            // Save a copy is primary/default because it is the safe path and the common
            // one (Dave's framing); overwriting needs a deliberate secondary click.
            PrimaryButtonText = Strings.SaveACopyButton,
            SecondaryButtonText = Strings.OverwriteSignedButton,
            CloseButtonText = Strings.Cancel,
            DefaultButton = ContentDialogButton.Primary,
            XamlRoot = xamlRoot,
        };
        switch (await dialog.ShowOneAtATimeAsync())
        {
            case ContentDialogResult.Primary:
                await SaveAsCoreAsync(removeSignature: removeCheck.IsChecked == true);
                return false;   // the copy path has saved; the caller must not save again
            case ContentDialogResult.Secondary:
                // Deliberate: overwrite the signed original anyway. The tick takes effect
                // here, before the bytes are written, and only on the open document in
                // memory — the file on disk is replaced by the save that follows, not by
                // this.
                if (removeCheck.IsChecked == true)
                    RemoveDigitalSignatures();
                return true;    // deliberate: overwrite the signed original anyway
            default:
                return false;   // cancelled: nothing saved, and the tick means nothing
        }
    }

    /// <summary>
    /// Opens the signed-save warning and leaves it open, for the `signed-save`
    /// screenshot state (#476, #481) — a ContentDialog is a popup RenderTargetBitmap
    /// cannot see, so it is photographed from outside during --hold, the same as `more`.
    /// Fire-and-forget on purpose: nothing in a capture run will ever click a button on
    /// it, so awaiting <see cref="ConfirmOverwriteSignedAsync"/> would hang forever.
    /// </summary>
    internal void ShowSignedSaveWarningForScreenshot() => _ = ConfirmOverwriteSignedAsync();

    /// <summary>
    /// The confirmation #173 asks for, before either save path writes anything: what
    /// redaction does, that it cannot be undone once saved, and Save as a copy as the
    /// DEFAULT action. Returns false when the user cancelled or the redaction refused, in
    /// which case nothing was removed and nothing must be written.
    /// </summary>
    private async Task<bool> ConfirmAndApplyRedactionsAsync(bool alreadySavingACopy)
    {
        if (_document is null || !HasRedactionMarks || window.Content?.XamlRoot is not { } xamlRoot)
            return true;

        var dialog = new ContentDialog
        {
            Title = Strings.RedactConfirmTitle,
            Content = Strings.RedactConfirmBody + "\n\n" +
                      (RedactionMarkCount == 1 ? Strings.RedactMarkCountOne : Strings.RedactMarkCount(RedactionMarkCount)),
            // Save as a copy is primary because redaction cannot be taken back once saved:
            // the reversible choice should be the one Enter lands on.
            PrimaryButtonText = alreadySavingACopy ? Strings.Save : Strings.RedactSaveCopy,
            SecondaryButtonText = alreadySavingACopy ? null : Strings.RedactOverwrite,
            CloseButtonText = Strings.Cancel,
            DefaultButton = ContentDialogButton.Primary,
            XamlRoot = xamlRoot,
        };
        switch (await dialog.ShowOneAtATimeAsync())
        {
            case ContentDialogResult.Primary when !alreadySavingACopy:
                // Apply first: a refusal must not open a picker for a file that will not be
                // written. Then hand the whole save over to the copy path.
                if (!await ApplyRedactionsAsync())
                    return false;
                await SaveAsCommand.ExecuteAsync(null);
                return false;   // the copy path has saved; the caller must not save again
            case ContentDialogResult.Primary:
            case ContentDialogResult.Secondary:
                return await ApplyRedactionsAsync();
            default:
                return false;
        }
    }

    /// <summary>
    /// Applies every mark and says what happened. True when the document was redacted and
    /// may be saved; false when the redaction refused, and then NOTHING was removed.
    /// </summary>
    public async Task<bool> ApplyRedactionsAsync()
    {
        if (_document is not { } document || !HasRedactionMarks)
            return true;
        try
        {
            RedactionReport report;
            using (Busy.Begin(Strings.BusyApplying))
                report = await Task.Run(document.ApplyRedactions);
            if (!report.Applied)
            {
                var refusal = report.Refusals.Count > 0 ? report.Refusals[0] : default;
                await ShowErrorAsync(Strings.RedactRefusedTitle,
                    Strings.RedactRefusedBody(refusal.PageIndex + 1) + "\n\n" + DescribeRefusal(refusal));
                RefreshRedactionMarks();
                return false;
            }
            // The removed content is gone, and so is every way back to it: the undo stack
            // held the very objects the redaction freed (#173), and the journal starts again.
            DiscardHeldPages();   // #174: and any page a delete in that history was holding
            _undoStack.Clear();
            UndoCommand.NotifyCanExecuteChanged();
            RedoCommand.NotifyCanExecuteChanged();
            // Text a redaction removed must not stay findable (#676), or selectable (#710).
            _scanSearcher?.Clear();
            _selectableText?.Clear();
            RefreshRedactionMarks();
            await RefreshPagesAfterRedactionAsync();
            RedactionSummaryText = DescribeRedaction(report.Counts);
            IsRedactionSummaryOpen = true;
            return true;
        }
        catch (DocumentRestrictedException)
        {
            await ShowErrorAsync(Strings.RedactRefusedTitle, Strings.RedactNeedsPermission);
            return false;
        }
        catch (RedactionFailedException)
        {
            await ShowErrorAsync(Strings.RedactRefusedTitle, Strings.RedactFailed);
            return false;
        }
    }

    /// <summary>Every page's raster is stale once content has been removed.</summary>
    private async Task RefreshPagesAfterRedactionAsync()
    {
        _keyboardMaps.Clear();
        for (var i = 0; i < Pages.Count; i++)
        {
            if (Pages[i].Source is not null)
                Pages[i] = Placeholder(i, Pages[i].PointsWidth, Pages[i].PointsHeight);
        }
        await UpdateViewportAsync(_viewFirst, _viewLast);
    }

    /// <summary>The summary after saving, e.g. "3 areas redacted: 41 characters, 1 image".</summary>
    [ObservableProperty]
    private string _redactionSummaryText = "";

    [ObservableProperty]
    private bool _isRedactionSummaryOpen;

    internal static string DescribeRedaction(RedactionCounts counts)
    {
        var removed = RedactionSummary.Removed(counts,
            (kind, n) => kind switch
            {
                RedactionSummary.RedactionKind.Characters => Strings.RedactedCharacters(n),
                RedactionSummary.RedactionKind.Images => Strings.RedactedImages(n),
                RedactionSummary.RedactionKind.FormFields => Strings.RedactedFormFields(n),
                RedactionSummary.RedactionKind.Attachments => Strings.RedactedAttachments(n),
                RedactionSummary.RedactionKind.FormCopy => Strings.RedactedFormCopy,
                _ => Strings.RedactedAnnotations(n),
            },
            kind => kind switch
            {
                RedactionSummary.RedactionKind.Characters => Strings.RedactedCharactersOne,
                RedactionSummary.RedactionKind.Images => Strings.RedactedImagesOne,
                RedactionSummary.RedactionKind.FormFields => Strings.RedactedFormFieldsOne,
                RedactionSummary.RedactionKind.Attachments => Strings.RedactedAttachmentsOne,
                RedactionSummary.RedactionKind.FormCopy => Strings.RedactedFormCopy,
                _ => Strings.RedactedAnnotationsOne,
            },
            Strings.RedactedNothing);
        return counts.Areas == 1 ? Strings.RedactSummaryOne(removed) : Strings.RedactSummaryMany(counts.Areas, removed);
    }

    internal static string DescribeRefusal(RedactionRefusal refusal) => refusal.Reason switch
    {
        RedactionRefusalReason.Type3Font or RedactionRefusalReason.FontCannotRedraw => Strings.RedactRefusedFont,
        RedactionRefusalReason.FormXObject => Strings.RedactRefusedShared,
        RedactionRefusalReason.LayoutGuard => Strings.RedactRefusedLayout,
        RedactionRefusalReason.XfaForm => Strings.DynamicXfaCannotFill,
        _ => Strings.RedactRefusedOther,
    };

    [RelayCommand(CanExecute = nameof(CanSave))]
    private async Task SaveAsync()
    {
        if (_document is null || DocumentPath is null || Busy.IsBusy)
            return;

        // #476, #481: warn before overwriting a signed original, ahead of the redaction
        // confirmation — either dialog choosing Save a copy already hands the whole save
        // to SaveAsAsync, so only one of them should ever fire per Save click.
        if (!await ConfirmOverwriteSignedAsync())
            return;

        if (!await ConfirmAndApplyRedactionsAsync(alreadySavingACopy: false))
            return;

        // #633: after every other confirmation, immediately before the write. Not inside
        // SaveCoreAsync, which the self-tests call directly.
        if (!await ConfirmUndoLossAsync(UndoLossReason.Flatten))
            return;

        await SaveCoreAsync();
    }

    /// <summary>
    /// The actual overwrite write, split out from <see cref="SaveAsync"/> so the #576
    /// self-test can drive it directly once the tick's answer is already decided — the same
    /// bypass <see cref="SetPasswordForTestAsync"/> uses for the password dialog, because
    /// WinUI gives this process no way to press a ContentDialog's button itself (#462).
    /// </summary>
    private async Task<bool> SaveCoreAsync()
    {
        if (_document is null || DocumentPath is null)
            return false;

        var document = _document;
        var path = DocumentPath;
        var editsBefore = _editCount;
        try
        {
            bool flattened;
            // "Saving…", then "Checking the saved file…", with editing and file commands waiting (#145).
            using (var busy = Busy.Begin(Strings.BusySaving))
            {
                flattened = await FlattenIfConfiguredAsync(document);
                // Atomic save protocol (SDD §3.4): temp file in place, flush, swap.
                await Task.Run(() => VerifiedSave.ToPath(Engine, document, path, stage => busy.SetLabel(SaveStageLabel(stage))));
            }
            // D3 (#145): an edit made while the save ran is not in the file, so the document
            // stays unsaved and its journal keeps it.
            if (_editCount == editsBefore)
            {
                HasUnsavedChanges = false;
                _journal.MarkSaved(path);
            }
            // Nothing on screen changes except the dot on Save, so a screen reader had no
            // way to know the save finished — NVDA said nothing at all (#190).
            Announced?.Invoke(Strings.SavedAnnouncement(Path.GetFileName(path)));
            if (flattened)
                await OnDocumentFlattenedAsync();
            return true;
        }
        catch (Exception ex)
        {
            await ShowErrorAsync(Strings.CouldNotSaveTitle, $"{UserFacing.Describe(ex)}\n\n{Strings.TrySaveAsHint}");
            return false;
        }
    }

    /// <summary>
    /// For the `signed-save-remove` self-test (#576): the write path a ticked Overwrite
    /// button in <see cref="ConfirmOverwriteSignedAsync"/> would have run, driven directly
    /// the way <see cref="SetPasswordForTestAsync"/> drives the password write path — see
    /// that method's doc comment for why. The dialog itself (its title, the real CheckBox
    /// and its ticked-by-default state) is exercised separately by opening it and reading
    /// <see cref="MegaPDF.App.DialogGate.Current"/>, which this bypasses rather than proves.
    /// </summary>
    internal async Task<bool> OverwriteSignedForTestAsync(bool removeSignature)
    {
        if (removeSignature)
            RemoveDigitalSignatures();
        return await SaveCoreAsync();
    }

    /// <summary>Applies the flatten-on-save setting. Returns true when the document was baked.</summary>
    private async Task<bool> FlattenIfConfiguredAsync(IPdfDocument document)
    {
        if (!FlattenOnSave)
            return false;
        await Task.Run(document.FlattenAllPages);
        return true;
    }

    /// <summary>After flattening, prior edits reference annotations that no longer exist.</summary>
    private async Task OnDocumentFlattenedAsync()
    {
        DiscardHeldPages();   // #174
        _undoStack.Clear();
        UndoCommand.NotifyCanExecuteChanged();
        RedoCommand.NotifyCanExecuteChanged();
        _keyboardMaps.Clear(); // stamps are page content now (#2)
        _selectableText?.Clear(); // and so is any text box's text (#710)
        for (var i = 0; i < Pages.Count; i++)
        {
            if (Pages[i].Source is not null)
                Pages[i] = Placeholder(i, Pages[i].PointsWidth, Pages[i].PointsHeight);
        }
        await UpdateViewportAsync(_viewFirst, _viewLast);
    }

    [RelayCommand(CanExecute = nameof(CanSave))]
    private async Task SaveAsAsync() => await SaveAsCoreAsync(removeSignature: false);

    /// <summary>
    /// The actual Save As, split out from the <see cref="SaveAsCommand"/> entry point so
    /// <see cref="ConfirmOverwriteSignedAsync"/>'s Save-a-copy branch can call it with the
    /// signed-save tick's answer already in hand (#576), the same split
    /// <see cref="SaveCoreAsync"/> makes for the overwrite path.
    /// </summary>
    /// <param name="removeSignature">
    /// #576: leave the document's digital signature out of the copy, because the person
    /// said so in the signed-save question. Applied after the picker and immediately
    /// before the write, never before — a removal ahead of a picker the person then
    /// cancels would have taken the signature out of the open document for nothing.
    /// </param>
    private async Task SaveAsCoreAsync(bool removeSignature)
    {
        if (_document is null || DocumentPath is null)
            return;

        // Marks still on the document mean this Save As is the first time they are applied;
        // the confirmation then offers the copy, which is what this already is.
        var wasRedacted = HasRedactionMarks;
        if (wasRedacted && !await ConfirmAndApplyRedactionsAsync(alreadySavingACopy: true))
            return;

        var picker = new FileSavePicker();
        picker.FileTypeChoices.Add(Strings.PdfDocumentFilter, [".pdf"]);
        // #386: Markdown is a one-way text export, not an alternate save format — see
        // SaveAsExport for the shared semantics (never clears HasUnsavedChanges, never
        // becomes DocumentPath) and its "Exporting…"/"Exported" wording, matched to #386's
        // iOS implementation (PR #390: "Export as Markdown", not "Save a copy").
        picker.FileTypeChoices.Add(Strings.MarkdownDocumentFilter, [SaveAsExport.MarkdownExtension]);
        picker.SuggestedFileName = wasRedacted || RedactionSummaryText.Length > 0
            ? Path.GetFileNameWithoutExtension(DocumentPath) + Strings.RedactedFileSuffix
            : Strings.EditedFileName(Path.GetFileNameWithoutExtension(DocumentPath));
        WinRT.Interop.InitializeWithWindow.Initialize(picker, WinRT.Interop.WindowNative.GetWindowHandle(window));

        var file = await picker.PickSaveFileAsync();
        if (file is null)
            return;

        var document = _document;
        if (Busy.IsBusy || !ReferenceEquals(document, _document))
            return;

        var kind = SaveAsExport.KindForPath(file.Path);
        if (kind == SaveAsExportKind.Markdown)
        {
            try
            {
                using (Busy.Begin(Strings.BusyExportingMarkdown))
                    await Task.Run(() => AtomicFileWriter.Write(file.Path, stream => document.WriteMarkdown(stream)));
                // One-way export (#386): a .md can't hold the edits a re-open would need, so
                // this never becomes DocumentPath and never clears HasUnsavedChanges — the
                // "Unsaved changes" close prompt must stay accurate about the PDF, which this
                // did not save. See SaveAsExport.ClearsUnsavedChanges.
                Announced?.Invoke(Strings.ExportedAnnouncement(Path.GetFileName(file.Path)));
            }
            catch (Exception ex)
            {
                await ShowErrorAsync(Strings.CouldNotExportTitle, UserFacing.Describe(ex));
            }
            return;
        }

        // #633: after the picker (a Markdown export, above, never flattens and is never asked)
        // and before RemoveDigitalSignatures, so a Cancel does not take the signature out for nothing.
        if (!await ConfirmUndoLossAsync(UndoLossReason.Flatten))
            return;

        // #576: the picker is past, so this is the moment the person's answer takes effect.
        // It reaches only the bytes about to be written — the file the document was opened
        // from is not touched by it, which is what the signed-save question promised.
        var wasSigned = IsSigned;
        var removed = removeSignature && RemoveDigitalSignatures();

        var editsBefore = _editCount;
        try
        {
            bool flattened;
            using (var busy = Busy.Begin(Strings.BusySaving))
            {
                flattened = await FlattenIfConfiguredAsync(document);
                await Task.Run(() => VerifiedSave.ToPath(Engine, document, file.Path, stage => busy.SetLabel(SaveStageLabel(stage))));
            }
            // The newly saved file becomes the active document (SDD §3.4).
            DocumentPath = file.Path;
            if (_editCount == editsBefore) // D3 (#145)
            {
                HasUnsavedChanges = false;
                _journal.MarkSaved(file.Path);
            }
            if (flattened)
                await OnDocumentFlattenedAsync();
            // #476, #481, #576: said quietly, once, then out of the way — the common,
            // already-safe path (Dave's framing) still deserves the one fact about what
            // became of the signature, but never a dialog to dismiss. The signature
            // dictionary does carry over into a copy that keeps it (FPDF_SaveAsCopy
            // re-serialises it) — only its validity does not, which is why this no longer
            // says the signature "doesn't carry over".
            if (removed)
            {
                SecurityNotice = Strings.SignatureRemovedNotice;
                IsSecurityNoticeOpen = true;
            }
            else if (wasSigned)
            {
                SecurityNotice = Strings.SignatureNotCarriedNotice;
                IsSecurityNoticeOpen = true;
            }
        }
        catch (Exception ex)
        {
            await ShowErrorAsync(Strings.CouldNotSaveTitle, UserFacing.Describe(ex));
        }
    }

    // --- Shrink for email: a smaller COPY, original untouched ---

    private const double EmailTargetDpi = 150;
    private const double JpegQuality = 0.75;

    /// <summary>Shrinking rewrites the document's images, which is modify (#131).</summary>
    private bool CanShrink() => IsDocumentOpen && Capabilities.CanShrink && !Busy.IsBusy;

    /// <summary>
    /// Re-encodes <paramref name="copy"/>'s oversized images in place, cancellable and reporting
    /// progress (#145): the longest operation either desktop has, measured 7.1 s over a 280 MB
    /// scan's 100 images, 12.5 s over 400 and <b>39.7 s over the 1,000 images of a 2.5 GB
    /// document</b>. Forty seconds behind an indeterminate bar with no way out is
    /// indistinguishable from a hung app.
    ///
    /// Counts images considered, not images replaced: most of the loop's cost is the render and
    /// the encode, but the cheap skips still have to be walked, and a bar that only moved for a
    /// replacement would stall on a document full of pictures not worth touching.
    ///
    /// Cancelling is free of consequence: every caller runs this on a copy opened for the
    /// purpose and throws the copy away on that path, so nothing of the person's is half-done.
    /// A caller that ever ran this on a document someone is editing must not offer Cancel.
    ///
    /// Split out from <see cref="ShrinkForEmailAsync"/> so the self-test can drive the loop on a
    /// copy of its own, watch what the busy state reports, and stop it — without a file picker
    /// in the way, which cannot be driven headless.
    /// </summary>
    internal async Task<int> ReplaceOversizedImagesAsync(IPdfDocument copy)
    {
        using var busy = Busy.Begin(Strings.BusyShrinking, cancellable: true,
                                    progressFormat: (done, total) => Strings.BusyPictureOfPictures(done, total));
        var token = busy.CancellationToken;
        var images = await Task.Run(copy.GetImages);
        busy.Report(0, images.Count);
        var replaced = 0;
        var considered = 0;
        foreach (var image in images)
        {
            token.ThrowIfCancellationRequested();
            considered++;
            try
            {
                var targetWidth = (int)Math.Round(image.DisplayWidthPoints / 72 * EmailTargetDpi);
                var targetHeight = (int)Math.Round(image.DisplayHeightPoints / 72 * EmailTargetDpi);
                var oversized = image.PixelWidth > targetWidth * 1.2;
                if ((!oversized && image.StoredByteLength < 100_000) || image.StoredByteLength < 8_000)
                    continue;

                // Nothing this small is worth re-encoding, and clamping it would throw:
                // Math.Clamp requires min <= max, so Clamp(n, 8, 4) is an ArgumentException
                // that would abandon every remaining image in the document (#64, pre-existing
                // and caught only now while this loop was being split out for #145). A 4x4
                // divider carrying a fat ICC profile is enough to reach here.
                if (image.PixelWidth < ImageShrinker.MinTargetPixels || image.PixelHeight < ImageShrinker.MinTargetPixels)
                    continue;

                targetWidth = Math.Clamp(targetWidth, ImageShrinker.MinTargetPixels, image.PixelWidth);
                targetHeight = Math.Clamp(targetHeight, ImageShrinker.MinTargetPixels, image.PixelHeight);

                var img = image;
                var pixels = await Task.Run(() => copy.RenderImageAt(img, targetWidth, targetHeight));
                var jpeg = await SignatureImageProcessor.EncodeJpegAsync(
                    new SignatureImage(pixels.Bgra, pixels.PixelWidth, pixels.PixelHeight), JpegQuality);
                if (jpeg.Length >= image.StoredByteLength * 0.9)
                    continue; // not worth it

                await Task.Run(() => copy.ReplaceImageWithJpeg(img, jpeg));
                replaced++;
            }
            finally
            {
                // However the loop body leaves — replaced, skipped, or about to throw for the
                // next image — one more image has been considered.
                busy.Report(considered, images.Count);
            }
        }
        return replaced;
    }

    /// <summary>
    /// Serialises the shrunk <paramref name="copy"/> to a temporary file and compares its bytes with
    /// <paramref name="baselineBytes"/>, the file on disk (what the person would otherwise attach).
    /// Returns the staged copy when it is strictly smaller. When it is not, deletes it, raises the
    /// "wouldn't make this document any smaller" notice and returns null: the caller must open no
    /// save picker and save nothing (#6). Split out so the self-test can drive it picker-free.
    /// </summary>
    internal async Task<VerifiedSave.StagedCopy?> StageSmallerCopyAsync(IPdfDocument copy, long baselineBytes)
    {
        VerifiedSave.StagedCopy? staged;
        using (Busy.Begin(Strings.BusyShrinking))
            staged = await Task.Run(() => SmallerCopyGate.StageIfSmaller(Engine, copy, baselineBytes));
        if (staged is null)
            ReportShrinkNotSmaller();
        return staged;
    }

    [RelayCommand(CanExecute = nameof(CanShrink))]
    private async Task ShrinkForEmailAsync()
    {
        if (DocumentPath is null || Busy.IsBusy)
            return;
        if (HasUnsavedChanges)
        {
            await ShowErrorAsync(Strings.SaveFirstTitle, Strings.SaveFirstBody);
            return;
        }

        var sourcePath = DocumentPath;
        var original = _document;
        if (original is null)
            return;
        var originalBytes = new FileInfo(sourcePath).Length;

        // Work on a fresh copy from disk so the open document is never degraded. Opened
        // like the document, so a protected one opens with its own password (#134).
        IPdfDocument copy;
        try
        {
            using (Busy.Begin(Strings.BusyShrinking))
                copy = await Task.Run(() => Engine.OpenLike(original, sourcePath));
        }
        catch (Exception ex)
        {
            await ShowErrorAsync(Strings.CouldNotShrinkTitle, UserFacing.Describe(ex));
            return;
        }

        try
        {
            int replaced;
            try
            {
                replaced = await ReplaceOversizedImagesAsync(copy);
            }
            catch (OperationCanceledException)
            {
                // Free of consequence: the work happens on `copy`, a second open of the file made
                // for this purpose, so a cancel here has touched nothing the person has open (#145).
                Announced?.Invoke(Strings.WorkStopped);
                return;
            }

            if (replaced == 0)
            {
                ShowShrinkNotice(Strings.NothingToShrinkTitle, Strings.NothingToShrinkBody, InfoBarSeverity.Informational);
                return;
            }

            // Serialise first and compare bytes, before any picker: replacing images does not mean
            // the file got smaller (#6). Not smaller means nothing is offered or saved.
            VerifiedSave.StagedCopy? staged;
            try
            {
                staged = await StageSmallerCopyAsync(copy, originalBytes);
            }
            catch (Exception ex)
            {
                await ShowErrorAsync(Strings.CouldNotShrinkTitle, UserFacing.Describe(ex));
                return;
            }
            if (staged is null)
                return;

            using (staged)
            {
                var picker = new FileSavePicker();
                picker.FileTypeChoices.Add(Strings.PdfDocumentFilter, [".pdf"]);
                picker.SuggestedFileName = Strings.SmallerFileName(Path.GetFileNameWithoutExtension(sourcePath));
                WinRT.Interop.InitializeWithWindow.Initialize(picker, WinRT.Interop.WindowNative.GetWindowHandle(window));
                var file = await picker.PickSaveFileAsync();
                if (file is null)
                    return;

                try
                {
                    // The staged copy was written and read back above; this puts it at the chosen
                    // path through AtomicFileWriter's swap, as the save did before.
                    using (Busy.Begin(Strings.BusySaving))
                        await Task.Run(() => staged.WriteToPath(file.Path));
                }
                catch (Exception ex)
                {
                    // Save and Save As both catch here; this one did not, and the
                    // difference was not cosmetic. App.UnhandledException sets
                    // Handled = false, so a throw after the save dialog terminated
                    // the process — no message, no file, and nothing in WER because
                    // the crash log goes to GetTempPath(). Observed 2026-07-24 in the
                    // packaged build and mistaken for a shrink-specific failure.
                    await ShowErrorAsync(Strings.CouldNotShrinkTitle, UserFacing.Describe(ex));
                    return;
                }

                var newBytes = new FileInfo(file.Path).Length;
                ReportSmallerCopySaved(originalBytes, newBytes, Path.GetFileName(file.Path));
            }
        }
        finally
        {
            copy.Dispose();
        }
    }

    private bool CanUndo() => _undoStack.CanUndo && !Busy.IsBusy;
    private bool CanRedo() => _undoStack.CanRedo && !Busy.IsBusy;

    [RelayCommand(CanExecute = nameof(CanUndo))]
    private async Task UndoAsync()
    {
        if (Busy.IsBusy || !_undoStack.CanUndo)
            return;
        var op = _undoStack.PeekUndo;
        using (Busy.Begin(Strings.BusyApplying, scope: BusyScope.Page, pageIndex: (op as IPageEditOperation)?.PageIndex ?? -1))
        {
            try
            {
                await Task.Run(() => _undoStack.Undo());
            }
            catch (Exception ex)
            {
                await ShowErrorAsync(Strings.CouldNotEditTitle, UserFacing.Describe(ex));
                return;
            }
        }
        AfterHistoryChange(op, inverse: true);
        await AfterHistoryRedrawAsync(op, inverse: true);
    }

    [RelayCommand(CanExecute = nameof(CanRedo))]
    private async Task RedoAsync()
    {
        if (Busy.IsBusy || !_undoStack.CanRedo)
            return;
        var op = _undoStack.PeekRedo;
        using (Busy.Begin(Strings.BusyApplying, scope: BusyScope.Page, pageIndex: (op as IPageEditOperation)?.PageIndex ?? -1))
        {
            try
            {
                await Task.Run(() => _undoStack.Redo());
            }
            catch (Exception ex)
            {
                await ShowErrorAsync(Strings.CouldNotEditTitle, UserFacing.Describe(ex));
                return;
            }
        }
        AfterHistoryChange(op, inverse: false);
        await AfterHistoryRedrawAsync(op, inverse: false);
    }

    /// <summary>
    /// What an undo or a redo owes the view once the operation itself has been reversed or
    /// re-applied. For an ordinary edit that is the one page it touched; for a page operation
    /// (#174) it is the renumbering, which for an undo is exactly the inverse of the shifts the
    /// operation reported, and for a redo is those shifts again as they were.
    /// </summary>
    private async Task AfterHistoryRedrawAsync(IEditOperation? op, bool inverse)
    {
        if (op is IPageStructureOperation structure)
        {
            await ApplyPageShiftsAsync(inverse ? PageShift.Invert(structure.Shifts) : structure.Shifts,
                                       structure.ChangedPages);
            return;
        }
        if (op is IPageEditOperation pageEdit && pageEdit.ChangesTheFile)
            await RefreshPageAsync(pageEdit.PageIndex);
    }

    /// <summary>
    /// The bookkeeping an undo or a redo owes, split on whether the operation reaches the
    /// file (#329). A redaction mark never does: it is not written, so it raises no unsaved
    /// flag and writes no recovery entry — but it did change, so its overlay is redrawn.
    /// Undoing a mark is how a mis-drag is taken back, and it must not leave a dot on the tab.
    /// </summary>
    private void AfterHistoryChange(IEditOperation? op, bool inverse)
    {
        UndoCommand.NotifyCanExecuteChanged();
        RedoCommand.NotifyCanExecuteChanged();
        var pageEdit = op as IPageEditOperation;
        if (pageEdit is { ChangesTheFile: false })
        {
            RefreshRedactionMarks();
            return;
        }
        _editCount++;
        HasUnsavedChanges = true;
        if (pageEdit is not null)
            _journal.Record(pageEdit.ToJournalEntry(inverse));
    }

    // --- Crash recovery (SDD §3.4) ---

    /// <summary>Crashed sessions found on disk, newest first.</summary>
    public IReadOnlyList<RecoverableSession> FindRecoverableSessions() => _journal.FindRecoverableSessions();

    /// <summary>Reopens the crashed session's document and replays its journal.</summary>
    public async Task RestoreSessionAsync(RecoverableSession session)
    {
        // Load before OpenDocumentAsync — BeginSession truncates this same file.
        IReadOnlyList<JournalEntry> entries;
        try
        {
            entries = RecoveryJournal.LoadEntries(session.JournalPath);
        }
        catch (Exception ex)
        {
            await ShowErrorAsync(Strings.CouldNotRestoreTitle, UserFacing.Describe(ex));
            return;
        }

        await OpenDocumentAsync(session.DocumentPath);
        if (_document is null || DocumentPath != session.DocumentPath || entries.Count == 0)
            return;

        var doc = _document;
        // Re-journalled before the replay, not after (#145): the open truncated the journal
        // they came from, so a replay that fails part way must not lose them a second time.
        foreach (var entry in entries)
            _journal.Record(entry);

        int applied;
        try
        {
            using (Busy.Begin(Strings.BusyRestoring))
                applied = await Task.Run(() => JournalReplayer.Replay(doc, entries));
        }
        catch (Exception ex)
        {
            // This used to escape as an unhandled exception and end the app (#145).
            applied = entries.Count;
            await ShowErrorAsync(Strings.CouldNotRestoreTitle, UserFacing.Describe(ex));
        }
        if (!ReferenceEquals(doc, _document))
            return;

        _editCount++;
        HasUnsavedChanges = applied > 0;
        _keyboardMaps.Clear(); // the replay changed what is on the pages (#2)
        _selectableText?.Clear(); // #710
        // Drop any already-rendered bitmaps (they predate the replay) and re-render the viewport.
        for (var i = 0; i < Pages.Count; i++)
        {
            if (Pages[i].Source is not null)
                Pages[i] = Placeholder(i, Pages[i].PointsWidth, Pages[i].PointsHeight);
        }
        await UpdateViewportAsync(_viewFirst, _viewLast);

        // #427/#404: the replay above is its own burst of Busy transitions on top of the
        // OpenDocumentAsync burst OpenSettled already fired for — a second nudge here closes
        // the same gap for a crash-recovery restore, which OfferCrashRecoveryAsync drives
        // straight from AddDocument rather than through ShellViewModel.OpenInTabAsync.
        OpenSettled?.Invoke(this, EventArgs.Empty);
    }

    /// <summary>Called when the window closes with the user's consent — nothing left to recover.</summary>
    public void EndJournalSession() => _journal.EndSession();

    // --- Password: unlock, set, change, remove (#131, ADR-004 §3, §5, §6) ---

    /// <summary>
    /// Offers the owner password for a restricted document and reopens it with full
    /// access. A password that opens it but not as its owner (the user password) is
    /// wrong for this purpose, and says so like any other wrong password.
    /// </summary>
    public async Task UnlockAsync()
    {
        if (_document is null || DocumentPath is null || Busy.IsBusy)
            return;
        // Unlocking reopens the document from its file: unsaved changes would stay behind (#145).
        if (!await ConfirmSaveChangesAsync())
            return;

        var path = DocumentPath;
        var fileName = Path.GetFileName(path);
        var wrong = false;
        while (true)
        {
            var ownerPassword = await ShowPasswordPromptAsync(Strings.UnlockTitle, Strings.UnlockPrompt(fileName),
                Strings.UnlockWrong, Strings.Unlock, wrongPassword: wrong);
            if (ownerPassword is null)
                return; // cancelled: the document stays open, restricted

            IPdfDocument doc;
            try
            {
                using (Busy.Begin(Strings.BusyOpening))
                    doc = await Task.Run(() => Engine.Open(path, ownerPassword));
            }
            catch (PdfLoadException ex) when (ex.IsPasswordError)
            {
                wrong = true;
                continue;
            }
            catch (Exception ex)
            {
                await ShowErrorAsync(Strings.CouldNotOpenTitle, UserFacing.Describe(ex));
                return;
            }

            if (!doc.Security.HasFullAccess)
            {
                doc.Dispose();
                wrong = true;
                continue;
            }

            if (DocumentPath != path)
            {
                doc.Dispose(); // another document opened while the prompt was up
                return;
            }

            SaveViewState();
            await AdoptDocumentAsync(doc, path, openedWithPassword: true, ++_openGeneration);
            return;
        }
    }

    /// <summary>
    /// The toolbar's Password command. Without full access it can only offer the owner
    /// password; otherwise it sets a password on an unprotected document, or changes or
    /// removes the one it has (ADR-004 §5: one password, every permission).
    /// </summary>
    [RelayCommand(CanExecute = nameof(CanSave))]
    private async Task SecurityAsync()
    {
        if (_document is null || DocumentPath is null)
            return;

        var security = _document.Security;
        if (!security.HasFullAccess)
        {
            await UnlockAsync();
            return;
        }

        // #633: every branch below writes and reopens the document, which clears the undo history.
        if (!await ConfirmUndoLossAsync(UndoLossReason.PasswordChange))
            return;

        var fileName = Path.GetFileName(DocumentPath);
        if (!security.IsEncrypted)
        {
            if (await ShowNewPasswordDialogAsync(Strings.SetPasswordTitle, Strings.SetPasswordButton, fileName) is { } password)
                await ApplySecurityAsync(password, Strings.PasswordSetNotice);
            return;
        }

        switch (await ShowProtectedDialogAsync(fileName))
        {
            case ContentDialogResult.Primary:
                if (await ShowNewPasswordDialogAsync(Strings.ChangePasswordTitle, Strings.ChangePasswordButton, fileName) is { } changed)
                    await ApplySecurityAsync(changed, Strings.PasswordChangedNotice);
                break;
            case ContentDialogResult.Secondary:
                await ApplySecurityAsync(null, Strings.PasswordRemovedNotice);
                break;
        }
    }

    /// <summary>
    /// #476, #481: setting, changing or removing security is a save (ADR-004 §6) that by
    /// default overwrites the document's own file, exactly like <see cref="SaveAsync"/> —
    /// so a signed document gets the same warning first, with the same Save-a-copy
    /// alternative, this time writing the changed security to a picked file rather than
    /// discarding it. Returns the path to write to, or null when the user cancelled.
    ///
    /// <para>#576: the same removal tick <see cref="ConfirmOverwriteSignedAsync"/> offers,
    /// applied directly here rather than threaded through the return value — this method
    /// only hands back a path, not a save, so by the time anything is written the choice
    /// has already been made the same way: after the picker (if any), never before.</para>
    /// </summary>
    private async Task<string?> ConfirmSecurityWriteTargetAsync(string fileName)
    {
        if (DocumentPath is not { } current)
            return null;
        if (!IsSigned || window.Content?.XamlRoot is not { } xamlRoot)
            return current;

        var removeCheck = new CheckBox
        {
            Content = Strings.SignedSaveRemoveSignature,
            IsChecked = true,
        };
        var panel = new StackPanel { Spacing = 8 };
        panel.Children.Add(new TextBlock
        {
            Text = IsSignedCertification ? Strings.CertifiedSaveWarningBody : Strings.SignedSaveWarningBody,
            TextWrapping = TextWrapping.Wrap,
        });
        panel.Children.Add(removeCheck);
        panel.Children.Add(new TextBlock
        {
            Text = Strings.SignedSaveRemoveOffer,
            TextWrapping = TextWrapping.Wrap,
            Opacity = 0.85,
        });

        var dialog = new ContentDialog
        {
            Title = IsSignedCertification ? Strings.CertifiedSaveWarningTitle : Strings.SignedSaveWarningTitle,
            Content = panel,
            PrimaryButtonText = Strings.SaveACopyButton,
            SecondaryButtonText = Strings.OverwriteSignedButton,
            CloseButtonText = Strings.Cancel,
            DefaultButton = ContentDialogButton.Primary,
            XamlRoot = xamlRoot,
        };
        switch (await dialog.ShowOneAtATimeAsync())
        {
            case ContentDialogResult.Primary:
                // Save a copy: the changed security goes to a picked file, so the signed
                // original at `current` is never touched at all.
                var picker = new FileSavePicker();
                picker.FileTypeChoices.Add(Strings.PdfDocumentFilter, [".pdf"]);
                picker.SuggestedFileName = Strings.EditedFileName(Path.GetFileNameWithoutExtension(fileName));
                WinRT.Interop.InitializeWithWindow.Initialize(picker, WinRT.Interop.WindowNative.GetWindowHandle(window));
                var file = await picker.PickSaveFileAsync();
                if (file is null)
                    return null;
                // #576: after the picker, never before — a removal ahead of a picker the
                // person then cancels would have taken the signature out for nothing.
                if (removeCheck.IsChecked == true)
                    RemoveDigitalSignatures();
                return file.Path;
            case ContentDialogResult.Secondary:
                if (removeCheck.IsChecked == true)
                    RemoveDigitalSignatures();
                return current;    // deliberate: overwrite the signed original anyway
            default:
                return null;        // cancelled: nothing written, security unchanged
        }
    }

    /// <summary>
    /// For the `security` self-test (#590): the write path behind the Set/Change/Remove
    /// Password dialog's own button click — <see cref="ApplySecurityAsync"/> — driven
    /// directly, the same way <see cref="DocumentViewModel.SaveToPathForTestAsync"/> drives
    /// <c>VerifiedSave</c> directly rather than a real Save click. WinUI offers no public way
    /// to invoke an ad hoc <c>ContentDialog</c>'s Primary button short of UI Automation on a
    /// live desktop session, which a CI runner does not reliably have (#462) — the same honest
    /// limit <see cref="DocumentView.DragSelectionForTest"/> already documents for a gesture
    /// this process cannot synthesize either. The dialog itself is exercised separately by
    /// opening it and reading <see cref="MegaPDF.App.DialogGate.Current"/> — its title and its
    /// two real password fields, not the Primary click or the empty/mismatch validation that
    /// click runs (<c>ShowNewPasswordDialogAsync</c>'s own handler), which this bypasses
    /// rather than proves. That validation is still nobody's test, on any platform.
    /// </summary>
    internal Task SetPasswordForTestAsync(string password) => ApplySecurityAsync(password, Strings.PasswordSetNotice);

    /// <summary>
    /// Setting, changing or removing security is a save (ADR-004 §6): the document,
    /// unsaved edits included, goes to its own file through the same atomic, verified
    /// write Save uses — checked by opening the copy with the new password, or without one
    /// — and the saved file is reopened, so the open document matches what is on disk.
    /// A refusal or failed write leaves the original untouched. #476, #481: `path` may be
    /// a freshly picked file rather than the document's own, when a signed document's
    /// warning was answered with Save a copy — <see cref="ConfirmSecurityWriteTargetAsync"/>.
    /// </summary>
    /// <param name="newPassword">The new password, or null to remove security.</param>
    private async Task ApplySecurityAsync(string? newPassword, string doneMessage)
    {
        if (_document is null || DocumentPath is null || Busy.IsBusy)
            return;

        var document = _document;
        if (await ConfirmSecurityWriteTargetAsync(Path.GetFileName(DocumentPath)) is not { } path)
            return;
        // The confirmation above awaited a dialog (and, for Save a copy, a file picker):
        // another document may have opened in the meantime (#145's D3 shape).
        if (!ReferenceEquals(document, _document) || Busy.IsBusy)
            return;
        var flattened = false;
        try
        {
            // A save like any other (#145): "Saving…", "Checking the saved file…", editing and file commands waiting.
            using var busy = Busy.Begin(Strings.BusySaving);
            flattened = await FlattenIfConfiguredAsync(document);
            await Task.Run(() =>
            {
                if (newPassword is null)
                    VerifiedSave.ToPathWithoutSecurity(Engine, document, path, stage => busy.SetLabel(SaveStageLabel(stage)));
                else
                    VerifiedSave.ToPathWithSecurity(Engine, document, path, newPassword, ownerPassword: null, PdfPermissions.All,
                        stage => busy.SetLabel(SaveStageLabel(stage)));
            });
        }
        catch (Exception ex)
        {
            if (flattened)
                await OnDocumentFlattenedAsync();
            await ShowErrorAsync(Strings.CouldNotChangeSecurityTitle, UserFacing.Describe(ex));
            return;
        }

        HasUnsavedChanges = false;
        _journal.MarkSaved(path);
        await OpenDocumentAsync(path, newPassword);
        if (_document is not null && DocumentPath == path)
        {
            SecurityNotice = doneMessage;
            IsSecurityNoticeOpen = true;
        }
    }

    /// <summary>New password and its confirmation; null on cancel. Validates before closing.</summary>
    private async Task<string?> ShowNewPasswordDialogAsync(string title, string primaryText, string fileName)
    {
        if (window.Content?.XamlRoot is not { } xamlRoot)
            return null;

        var first = new PasswordBox { PlaceholderText = Strings.NewPasswordPlaceholder };
        var second = new PasswordBox { PlaceholderText = Strings.ConfirmPasswordPlaceholder };
        AutomationProperties.SetName(first, Strings.NewPasswordPlaceholder);
        AutomationProperties.SetName(second, Strings.ConfirmPasswordPlaceholder);
        var problem = new TextBlock
        {
            TextWrapping = TextWrapping.Wrap,
            Foreground = (Brush)Application.Current.Resources["SystemFillColorCriticalBrush"],
            Visibility = Visibility.Collapsed,
        };
        AutomationProperties.SetLiveSetting(problem, Microsoft.UI.Xaml.Automation.Peers.AutomationLiveSetting.Assertive);

        var panel = new StackPanel { Spacing = 8 };
        panel.Children.Add(new TextBlock { Text = Strings.SetPasswordBody(fileName), TextWrapping = TextWrapping.Wrap });
        panel.Children.Add(first);
        panel.Children.Add(second);
        panel.Children.Add(problem);

        var dialog = new ContentDialog
        {
            Title = title,
            Content = panel,
            PrimaryButtonText = primaryText,
            CloseButtonText = Strings.Cancel,
            DefaultButton = ContentDialogButton.Primary,
            XamlRoot = xamlRoot,
        };
        dialog.PrimaryButtonClick += (_, args) =>
        {
            var message = first.Password.Length == 0 ? Strings.PasswordEmpty
                : first.Password != second.Password ? Strings.PasswordsDontMatch
                : null;
            if (message is null)
                return;
            args.Cancel = true;
            problem.Text = message;
            problem.Visibility = Visibility.Visible;
        };
        first.Loaded += (_, _) => first.Focus(FocusState.Programmatic);

        return await dialog.ShowOneAtATimeAsync() == ContentDialogResult.Primary ? first.Password : null;
    }

    /// <summary>A protected document with full access: Primary changes, Secondary removes.</summary>
    private async Task<ContentDialogResult> ShowProtectedDialogAsync(string fileName)
    {
        if (window.Content?.XamlRoot is not { } xamlRoot)
            return ContentDialogResult.None;

        var dialog = new ContentDialog
        {
            Title = Strings.DocumentPasswordTitle,
            Content = new TextBlock { Text = Strings.ProtectedBody(fileName), TextWrapping = TextWrapping.Wrap },
            PrimaryButtonText = Strings.ChangePasswordEllipsis,
            SecondaryButtonText = Strings.RemovePassword,
            CloseButtonText = Strings.Cancel,
            DefaultButton = ContentDialogButton.Primary,
            XamlRoot = xamlRoot,
        };
        return await dialog.ShowOneAtATimeAsync();
    }

    /// <summary>Password prompt: opening a protected PDF, or unlocking a restricted one. Returns null on cancel.</summary>
    private async Task<string?> ShowPasswordPromptAsync(string title, string prompt, string wrongPrompt, string primaryText, bool wrongPassword)
    {
        if (window.Content?.XamlRoot is not { } xamlRoot)
            return null;

        var box = new PasswordBox { PlaceholderText = Strings.PasswordPlaceholder };
        var panel = new StackPanel { Spacing = 8 };
        panel.Children.Add(new TextBlock
        {
            Text = wrongPassword ? wrongPrompt : prompt,
            TextWrapping = Microsoft.UI.Xaml.TextWrapping.Wrap,
        });
        panel.Children.Add(box);

        var dialog = new ContentDialog
        {
            Title = title,
            Content = panel,
            PrimaryButtonText = primaryText,
            CloseButtonText = Strings.Cancel,
            DefaultButton = ContentDialogButton.Primary,
            XamlRoot = xamlRoot,
        };
        box.Loaded += (_, _) => box.Focus(FocusState.Programmatic);

        return await dialog.ShowOneAtATimeAsync() == ContentDialogResult.Primary && box.Password.Length > 0
            ? box.Password
            : null;
    }

    internal async Task ShowErrorAsync(string title, string message)
    {
        if (window.Content?.XamlRoot is not { } xamlRoot)
            return;
        var dialog = new ContentDialog
        {
            Title = title,
            Content = message,
            CloseButtonText = Strings.OK,
            XamlRoot = xamlRoot,
        };
        await dialog.ShowOneAtATimeAsync();
    }
}

/// <summary>The size and face an added text box is being given (#43).</summary>
public sealed record TextStyleChoice(double FontSize, string FontName);

/// <summary>Why a step is about to clear the undo history (#633).</summary>
internal enum UndoLossReason { Flatten, PasswordChange }
