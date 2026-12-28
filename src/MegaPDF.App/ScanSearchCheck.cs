using System.Text;
using MegaPDF.Core.Engine;
using MegaPDF.Core.Engine.Pdfium;
using MegaPDF.Core.Viewing;
using Microsoft.UI.Xaml;

namespace MegaPDF.App;

/// <summary>
/// <c>--screenshot-state scan-search</c> (#676): Find on scanned pages through the real view
/// model and window, which is the half the Core tests cannot reach — the searcher built with the
/// document, the cache following a page move, the dashed highlight and the note under the find
/// bar. The exit code is the test.
///
/// Two parts. The first scripts the recogniser, so it runs the same on a hosted runner that has no
/// OCR language installed. The second is a genuine scan: the fixture's own first page rendered to
/// pixels and wrapped in a PDF with no text layer, read by the real <c>Windows.Media.Ocr</c>, with
/// the hit checked against where the engine's own search finds the same word on the original.
/// It is skipped, and says so, when the machine has no OCR language.
/// </summary>
internal static class ScanSearchCheck
{
    /// <summary>"scan page N" for the Nth read, which is page N-1 on a first search, because Find walks the pages in order.</summary>
    private sealed class Scripted : IPageRecogniser
    {
        public int Reads;
        /// <summary>Runs inside each read, with how many there have been: where the export's Stop is pressed.</summary>
        public Action<int>? OnRead;
        public int MaxPixelsPerSide => 10_000;

        public OcrPage? Read(RenderedPage image, double pageWidth, double pageHeight)
        {
            var n = Interlocked.Increment(ref Reads);
            OnRead?.Invoke(n);
            var text = $"scan page {n}";
            return new OcrPage([new OcrLine(text, [
                new OcrWord(0, 4, new PdfRect(72, 100, 40, 20)),
                new OcrWord(5, 9, new PdfRect(116, 100, 40, 20)),
                new OcrWord(10, text.Length, new PdfRect(160, 100, 12, 20))])]);
        }
    }

    public static async Task<bool> RunAsync(MainWindow window)
    {
        if (window.Shell.Active is not { IsDocumentOpen: true } fixtureTab
            || fixtureTab.DocumentPath is not { } fixturePath)
        {
            Console.Error.WriteLine("--screenshot-state scan-search needs a document.");
            return false;
        }

        var passed = 0;
        var failed = 0;
        void Check(string what, bool ok)
        {
            Console.Error.WriteLine($"{(ok ? "PASS" : "FAIL")}: {what}");
            if (ok) passed++; else failed++;
        }

        var scratch = Path.Combine(Path.GetTempPath(), "megapdf-selftest-scan-search");
        Directory.CreateDirectory(scratch);
        var original = DocumentViewModel.RecogniserFactory;
        // For a photograph of the result: leaves the real scan open, with the find bar up, and its
        // scratch directory for the caller to remove once the process has exited. Off by default.
        var keepMode = Environment.GetEnvironmentVariable("MEGAPDF_SCAN_SEARCH_KEEP");
        var keep = keepMode is "1" or "norec";
        try
        {
            if (keepMode == "norec")
            {
                // For a photograph of the #687 note: the scan, a search that met it, the find bar up.
                DocumentViewModel.RecogniserFactory = () => null;
                var shot = Path.Combine(scratch, "scan-shot.pdf");
                File.WriteAllBytes(shot, ScanPdf([Marked(306, 396)], 612, 792));
                var tab = await window.Shell.OpenInTabAsync(shot);
                await Task.Delay(1500);
                window.Shell.Active?.View?.ShowFindBar();
                await tab.SearchAsync("invoice");
                Check("the note is up for the photograph", tab.NoRecogniserNoteVisibility == Visibility.Visible);
            }
            else
            {
                await ScriptedAsync(window, scratch, Check);
                await ExportAsync(window, scratch, Check);
                await NoRecogniserAsync(window, fixturePath, scratch, Check);
                await RealAsync(window, fixturePath, scratch, Check);
            }
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"FAIL: the scan-search check threw: {ex}");
            failed++;
        }
        finally
        {
            DocumentViewModel.RecogniserFactory = original;
            if (keep)
            {
                window.Shell.Active?.View?.ShowFindBar();
                await Task.Delay(800);
                Console.Error.WriteLine($"kept: {scratch}");
            }
            else
            {
                foreach (var tab in window.Shell.Documents.Where(t => !ReferenceEquals(t, fixtureTab)).ToList())
                {
                    tab.HasUnsavedChanges = false;
                    await window.CloseTabAsync(tab);
                }
                try { Directory.Delete(scratch, recursive: true); } catch { /* best-effort scratch cleanup */ }
            }
        }

        Console.Error.WriteLine($"scan-search: {passed} passed, {failed} failed ({passed + failed} checks)");
        return failed == 0;
    }

    private static async Task ScriptedAsync(MainWindow window, string scratch, Action<string, bool> Check)
    {
        var script = new Scripted();
        DocumentViewModel.RecogniserFactory = () => script;   // before the open: the searcher is made with the document
        var path = Path.Combine(scratch, "scan3.pdf");
        File.WriteAllBytes(path, ScanPdf(Enumerable.Range(0, 3).Select(_ => Marked(306, 396)).ToList(), 612, 792));
        var tab = await window.Shell.OpenInTabAsync(path);
        await Task.Delay(1500);
        Check("a three-page scan opened", tab.IsDocumentOpen && tab.Pages.Count == 3);

        await tab.SearchAsync("scan page");
        Check("Find reads every page of the scan and finds a hit on each", tab.SearchMatchCount == 3);
        Check("  the recogniser was asked once per page", script.Reads == 3);
        Check("  the note under the find bar is up while the current hit was read from a scan",
              tab.ScanNoteVisibility == Visibility.Visible);
        Check("  and the page draws that hit with a dashed edge",
              tab.Pages[0].Highlights.Count == 1 && tab.Pages[0].Highlights[0].FromScan
              && tab.Pages[0].Highlights[0].Dashes.Count > 0);

        await tab.SearchAsync("scan page 2");
        Check("a narrower term is found from what was read", tab.SearchMatchCount == 1);
        Check("  without reading anything again", script.Reads == 3);

        await tab.MovePageAsync(0, 2);
        await Task.Delay(500);
        await tab.SearchAsync("scan page 1");
        Check("after a move, the text went with its page", tab.SearchMatchCount == 1
              && tab.Pages[2].Highlights.Count == 1 && tab.Pages[0].Highlights.Count == 0);
        Check("  and a move reads nothing again", script.Reads == 3);

        tab.ClearSearch();
        Check("the note is gone when the search is cleared", tab.ScanNoteVisibility == Visibility.Collapsed);
    }

    /// <summary>
    /// #683: Save As → Markdown on a scan, after the picker. The question and its answers, Stop, and
    /// the machine with no recogniser. An export that writes nothing must leave a file the person
    /// chose to replace as it was, and no empty file where there was none.
    /// </summary>
    private static async Task ExportAsync(MainWindow window, string scratch, Action<string, bool> Check)
    {
        var script = new Scripted();
        DocumentViewModel.RecogniserFactory = () => script;
        var path = Path.Combine(scratch, "export-scan3.pdf");
        File.WriteAllBytes(path, ScanPdf(Enumerable.Range(0, 3).Select(_ => Marked(306, 396)).ToList(), 612, 792));
        var plain = PlainMarkdown(path);
        const string Marker = "is a scanned image, read by text recognition: the text may contain mistakes]";
        const string Before = "the file that was there before";
        var target = Path.Combine(scratch, "export.md");
        var tab = await window.Shell.OpenInTabAsync(path);
        await Task.Delay(1500);
        Check("export: a three-page scan opened", tab.IsDocumentOpen && tab.Pages.Count == 3);

        string? announced = null;
        void OnAnnounced(string text) => announced = text;
        tab.Announced += OnAnnounced;
        var asked = new List<int>();
        Task<bool> Export(DocumentViewModel vm, ReadScansAnswer answer)
        {
            asked.Clear();
            announced = null;
            return vm.ExportMarkdownAsync(vm.CurrentDocument!, target, pages => { asked.Add(pages); return Task.FromResult(answer); });
        }

        File.WriteAllText(target, Before);
        Check("export: Cancel writes nothing", !await Export(tab, ReadScansAnswer.Cancel) && File.ReadAllText(target) == Before);
        Check("  it was asked once, with how many pages are scans", asked.SequenceEqual([3]));
        Check("  and nothing was read", script.Reads == 0);
        File.WriteAllText(target, "");   // what the picker may leave for a new name
        await Export(tab, ReadScansAnswer.Cancel);
        Check("  and an empty file the picker made is gone", !File.Exists(target));

        Check("export: without reading writes exactly what it always wrote",
              await Export(tab, ReadScansAnswer.WithoutReading) && File.ReadAllText(target) == plain);
        Check("  and reads nothing", script.Reads == 0);
        Check($"  and says Exported (\"{announced}\")", announced == Strings.ExportedAnnouncement("export.md"));

        // Stop is pressed on the UI thread, as a person does, while the second page is being read.
        File.WriteAllText(target, Before);
        script.OnRead = n =>
        {
            if (n != 2)
                return;
            using var pressed = new ManualResetEventSlim();
            window.DispatcherQueue.TryEnqueue(() => { tab.Busy.RequestCancel(); pressed.Set(); });
            pressed.Wait(TimeSpan.FromSeconds(10));
        };
        var stopped = !await Export(tab, ReadScansAnswer.Read);
        script.OnRead = null;
        Check("export: Stop on the second page writes nothing", stopped && File.ReadAllText(target) == Before);
        Check("  it stopped there, not at the end", script.Reads == 2);
        Check($"  and says it was stopped (\"{announced}\")", announced == Strings.WorkStopped);
        Check("  with nothing left running", !tab.Busy.IsWorking && !tab.Busy.CanCancel);

        var done = await Export(tab, ReadScansAnswer.Read);
        var written = File.ReadAllText(target);
        Check("export: reading marks every page as read by text recognition", done && written.Split(Marker).Length - 1 == 3);
        Check("  with each page's text quoted under its note", Enumerable.Range(1, 3).All(n => written.Contains($"> scan page {n}")));
        Check("  reading only the page that Stop left unread", script.Reads == 3);
        await tab.SearchAsync("scan page");
        Check("  and Find uses what the export read", tab.SearchMatchCount == 3 && script.Reads == 3);
        tab.ClearSearch();
        Check("export: the document is unchanged", !tab.HasUnsavedChanges && tab.DocumentPath == path);
        tab.Announced -= OnAnnounced;

        // The question's own words and buttons.
        var one = DocumentViewModel.ReadScansDialog(1);
        var many = DocumentViewModel.ReadScansDialog(12);
        Check("export: the question has its own words for one page, and counts several",
              Equals(one.Content, Strings.ReadScansBodyOne) && Equals(many.Content, Strings.ReadScansBodyMany(12)));
        Check("  and reading is its default button", many.DefaultButton == Microsoft.UI.Xaml.Controls.ContentDialogButton.Primary
              && many.PrimaryButtonText == Strings.ReadScansRead);

        DocumentViewModel.RecogniserFactory = () => null;   // Windows with no text-recognition language
        var bare = Path.Combine(scratch, "export-norec.pdf");
        File.Copy(path, bare, overwrite: true);
        var without = await window.Shell.OpenInTabAsync(bare);
        await Task.Delay(1500);
        done = await Export(without, ReadScansAnswer.Read);
        Check("export, no recogniser: nothing is asked, and the file is what it always was",
              done && asked.Count == 0 && File.ReadAllText(target) == plain);
        Check("  and a notice says the pages were not read",
              without.IsPageToolNoticeOpen && without.PageToolNotice == Strings.ExportedScansNotRead("export.md"));
    }

    private static string PlainMarkdown(string path)
    {
        using var document = new PdfiumEngine().Open(path);
        using var ms = new MemoryStream();
        document.WriteMarkdown(ms);
        return Encoding.UTF8.GetString(ms.ToArray());
    }

    /// <summary>
    /// #687: with no OCR language, Find on a scan says so and offers Settings. Never with a
    /// recogniser, never on a document that has text, and gone when the search is cleared.
    /// </summary>
    private static async Task NoRecogniserAsync(MainWindow window, string fixturePath, string scratch, Action<string, bool> Check)
    {
        DocumentViewModel.RecogniserFactory = () => null;   // Windows with no text-recognition language
        var scanPath = Path.Combine(scratch, "scan-norec.pdf");
        File.WriteAllBytes(scanPath, ScanPdf(Enumerable.Range(0, 2).Select(_ => Marked(306, 396)).ToList(), 612, 792));
        var textPath = Path.Combine(scratch, "text-norec.pdf");
        File.Copy(fixturePath, textPath, overwrite: true);

        var scan = await window.Shell.OpenInTabAsync(scanPath);
        await Task.Delay(1500);
        Check("no recogniser: a scan opened", scan.IsDocumentOpen && scan.Pages.Count == 2);
        Check("  no note before any search", scan.NoRecogniserNoteVisibility == Visibility.Collapsed);
        await scan.SearchAsync("anything");
        Check("  a search on the scan shows the note", scan.NoRecogniserNoteVisibility == Visibility.Visible);
        Check("  and finds nothing, as before", scan.SearchMatchCount == 0 && scan.ScanNoteVisibility == Visibility.Collapsed);
        var button = scan.View?.NoRecogniserButtonState();
        Check("  the Settings button exists and is labelled", button is { Exists: true, HasLabel: true });
        Check("  and it is shown with the note", button is { Shown: true });
        scan.ClearSearch();
        Check("  clearing the search hides the note", scan.NoRecogniserNoteVisibility == Visibility.Collapsed);
        Check("  and the button with it", scan.View?.NoRecogniserButtonState() is { Shown: false });

        var text = await window.Shell.OpenInTabAsync(textPath);
        await Task.Delay(1500);
        Check("no recogniser: a document with text opened", text.IsDocumentOpen);
        await text.SearchAsync("fixture");
        Check("  Find finds its text", text.SearchMatchCount >= 1);
        Check("  and shows no note", text.NoRecogniserNoteVisibility == Visibility.Collapsed);
        await text.SearchAsync("zzzqqq-not-in-the-fixture");
        Check("  not even for a term that is not there", text.SearchMatchCount == 0
              && text.NoRecogniserNoteVisibility == Visibility.Collapsed);

        DocumentViewModel.RecogniserFactory = () => new Scripted();   // a recogniser exists: before the open
        var recPath = Path.Combine(scratch, "scan-rec.pdf");
        File.Copy(scanPath, recPath, overwrite: true);   // a second path: the first is already open, and would only be activated
        var read = await window.Shell.OpenInTabAsync(recPath);
        await Task.Delay(1500);
        await read.SearchAsync("scan page");
        Check("with a recogniser: the scan is read and no note shows",
              read.SearchMatchCount == 2 && read.NoRecogniserNoteVisibility == Visibility.Collapsed);
    }

    private static async Task RealAsync(MainWindow window, string fixturePath, string scratch, Action<string, bool> Check)
    {
        DocumentViewModel.RecogniserFactory = WindowsOcrRecogniser.TryCreate;
        if (WindowsOcrRecogniser.TryCreate() is null)
        {
            Console.Error.WriteLine("SKIP: the real recogniser — this machine has no OCR language installed");
            return;
        }

        // A genuine scan: the fixture's own first page as pixels, with no text layer behind it.
        using var engine = new PdfiumEngine().Open(fixturePath);
        RenderedPage render;
        PdfRect? original;
        double pageWidth, pageHeight;
        using (var page = engine.GetPage(0))
        {
            pageWidth = page.Width;
            pageHeight = page.Height;
            render = page.Render((int)(page.Width * 150 / 72), (int)(page.Height * 150 / 72));
            original = page.FindText("fixture").FirstOrDefault()?.Rects.FirstOrDefault();
        }
        Check("the fixture's own search finds \"fixture\" on its first page", original is not null);
        if (original is null)
            return;

        var gray = new byte[render.PixelWidth * render.PixelHeight];
        for (var i = 0; i < gray.Length; i++)
            gray[i] = (byte)((render.Bgra[i * 4] + render.Bgra[i * 4 + 1] + render.Bgra[i * 4 + 2]) / 3);
        var path = Path.Combine(scratch, "real-scan.pdf");
        File.WriteAllBytes(path, ScanPdf([(render.PixelWidth, render.PixelHeight, gray)], pageWidth, pageHeight));

        var tab = await window.Shell.OpenInTabAsync(path);
        await Task.Delay(1500);
        Check("a real scan opened", tab.IsDocumentOpen && tab.Pages.Count == 1);
        using (var scan = new PdfiumEngine().Open(path))
        using (var page = scan.GetPage(0))
            Check("  and the engine's own search finds nothing on it", page.FindText("fixture").Count == 0);

        // #683: exported first, so the export and not Find is what reads it.
        var exportPath = Path.Combine(scratch, "real-scan.md");
        var exported = await tab.ExportMarkdownAsync(tab.CurrentDocument!, exportPath, _ => Task.FromResult(ReadScansAnswer.Read));
        Check("  and a Markdown export of it quotes \"fixture\" from what was read (#683)",
              exported && File.ReadAllLines(exportPath).Any(l => l.StartsWith("> ", StringComparison.Ordinal)
                                                                  && l.Contains("fixture", StringComparison.OrdinalIgnoreCase)));

        await tab.SearchAsync("fixture");
        Check("Find reads the scan with the real recogniser and finds \"fixture\"", tab.SearchMatchCount >= 1);
        Check("  marked as read, not as the document's own text", tab.ScanNoteVisibility == Visibility.Visible);
        if (tab.Pages[0].Highlights.FirstOrDefault(h => h.FromScan) is { } hit)
        {
            var toPoints = 72.0 / 96 / tab.ZoomFactor;
            var centre = new PdfPoint((hit.X + hit.Width / 2) * toPoints, (hit.Y + hit.Height / 2) * toPoints);
            var expected = original.Value.Center;
            Check($"  and it lands where the original has the word (within 25 pt): {centre} vs {expected}",
                  Math.Abs(centre.X - expected.X) < 25 && Math.Abs(centre.Y - expected.Y) < 25);
        }
        else
        {
            Check("  and the page draws a highlight for it", false);
        }
    }

    /// <summary>A grey page image with a black block on it, so it is not a blank sheet.</summary>
    private static (int W, int H, byte[] Gray) Marked(int w, int h)
    {
        var gray = new byte[w * h];
        Array.Fill(gray, (byte)255);
        for (var y = 80; y < 120; y++)
            for (var x = 60; x < 250; x++)
                gray[y * w + x] = 0;
        return (w, h, gray);
    }

    /// <summary>
    /// A PDF whose every page is only a picture: one raw 8-bit grey image stretched over the
    /// page, no text object anywhere. The shape of a scan.
    /// </summary>
    private static byte[] ScanPdf(IReadOnlyList<(int W, int H, byte[] Gray)> images, double pageWidth, double pageHeight)
    {
        var ms = new MemoryStream();
        var offsets = new List<int>();
        void Write(string s) => ms.Write(Encoding.ASCII.GetBytes(s));
        void Begin() { offsets.Add((int)ms.Length); Write($"{offsets.Count} 0 obj\n"); }
        var inv = System.Globalization.CultureInfo.InvariantCulture;

        Write("%PDF-1.4\n");
        Begin(); Write("<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
        var kids = string.Join(" ", images.Select((_, i) => $"{3 + i * 3} 0 R"));
        Begin(); Write($"<< /Type /Pages /Kids [{kids}] /Count {images.Count} >>\nendobj\n");
        for (var i = 0; i < images.Count; i++)
        {
            var (w, h, gray) = images[i];
            var page = 3 + i * 3;
            Begin();
            Write(string.Create(inv, $"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 {pageWidth} {pageHeight}] "
                + $"/Resources << /XObject << /Im0 {page + 2} 0 R >> >> /Contents {page + 1} 0 R >>\nendobj\n"));
            var content = string.Create(inv, $"q {pageWidth} 0 0 {pageHeight} 0 0 cm /Im0 Do Q");
            Begin(); Write($"<< /Length {content.Length} >>\nstream\n{content}\nendstream\nendobj\n");
            Begin();
            Write($"<< /Type /XObject /Subtype /Image /Width {w} /Height {h} /ColorSpace /DeviceGray "
                + $"/BitsPerComponent 8 /Length {gray.Length} >>\nstream\n");
            ms.Write(gray);
            Write("\nendstream\nendobj\n");
        }
        var xref = (int)ms.Length;
        Write($"xref\n0 {offsets.Count + 1}\n0000000000 65535 f \n");
        foreach (var o in offsets)
            Write($"{o:D10} 00000 n \n");
        Write($"trailer\n<< /Size {offsets.Count + 1} /Root 1 0 R >>\nstartxref\n{xref}\n%%EOF\n");
        return ms.ToArray();
    }
}
