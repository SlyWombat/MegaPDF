using MegaPDF.Core.Engine;
using MegaPDF.Core.Services;
using MegaPDF.Core.Viewing;
using Microsoft.UI.Xaml.Controls;

namespace MegaPDF.App;

/// <summary>What to do about the scanned pages of a Markdown export (#683).</summary>
internal enum ReadScansAnswer
{
    /// <summary>Read them first and put the text in the export.</summary>
    Read,
    /// <summary>Export what the document's own text gives, as before.</summary>
    WithoutReading,
    /// <summary>Export nothing.</summary>
    Cancel,
}

/// <summary>
/// Save As → Markdown (#386), and its offer to read scanned pages first (#683).
///
/// One-way: a .md can't hold the edits a re-open would need, so this never becomes DocumentPath and
/// never clears HasUnsavedChanges — the "Unsaved changes" close prompt must stay accurate about the
/// PDF, which this did not save. See SaveAsExport.ClearsUnsavedChanges.
/// </summary>
public sealed partial class DocumentViewModel
{
    /// <summary>
    /// Writes the export to <paramref name="path"/>. False when nothing was written because the
    /// person cancelled or stopped it; a failure throws. Split from the picker so the self-test can
    /// drive it. The question comes after the picker because the picker cannot hold a checkbox.
    /// </summary>
    internal async Task<bool> ExportMarkdownAsync(IPdfDocument document, string path, Func<int, Task<ReadScansAnswer>> askReadScans)
    {
        var scanner = _scanSearcher;
        var built = await BuildMarkdownAsync(document, null);
        if (built.UnreadScannedPages.Count > 0 && scanner is not null)
        {
            var answer = await askReadScans(built.UnreadScannedPages.Count);
            if (answer == ReadScansAnswer.Cancel || Busy.IsBusy || !ReferenceEquals(document, _document))
            {
                DeleteIfEmpty(path);
                return false;
            }
            if (answer == ReadScansAnswer.Read)
            {
                var read = await ReadScansAsync(scanner, built.UnreadScannedPages);
                if (read is null || !ReferenceEquals(document, _document))
                {
                    DeleteIfEmpty(path);
                    if (read is null)
                        Announced?.Invoke(Strings.WorkStopped);
                    return false;
                }
                built = await BuildMarkdownAsync(document, read);
            }
        }

        using (Busy.Begin(Strings.BusyExportingMarkdown))
            await Task.Run(() => AtomicFileWriter.Write(path, stream => stream.Write(built.Markdown)));

        // With no text-recognition language nothing could be offered. Shown as well as spoken:
        // the export looks complete, and it is missing those pages.
        var name = Path.GetFileName(path);
        if (scanner is null && built.UnreadScannedPages.Count > 0)
            ShowPageToolNotice(Strings.ExportedScansNotRead(name));
        else
            Announced?.Invoke(Strings.ExportedAnnouncement(name));
        return true;
    }

    private async Task<MarkdownWithScans> BuildMarkdownAsync(IPdfDocument document, IReadOnlyDictionary<int, OcrPage>? read)
    {
        using var busy = Busy.Begin(Strings.BusyExportingMarkdown);
        return await Task.Run(() => document.WriteMarkdownWithScans(read));
    }

    /// <summary>Reads the pages Find has not read yet, and keeps them for it. Null when stopped.</summary>
    private async Task<IReadOnlyDictionary<int, OcrPage>?> ReadScansAsync(ScanSearcher scanner, IReadOnlyList<int> pages)
    {
        using var busy = Busy.Begin(Strings.BusyReadingScans, cancellable: true,
                                    progressFormat: (done, total) => Strings.BusyPageOfPages(done, total));
        var token = busy.CancellationToken;
        return await Task.Run(() =>
        {
            var read = new Dictionary<int, OcrPage>();
            for (var i = 0; i < pages.Count; i++)
            {
                if (token.IsCancellationRequested)
                    return null;
                if (scanner.Page(pages[i]) is { } page)
                    read[pages[i]] = page;
                busy.Report(i + 1, pages.Count);
            }
            return token.IsCancellationRequested ? null : read;
        });
    }

    /// <summary>
    /// The save picker may create the file it returns. An export that writes nothing must not leave
    /// that empty file behind. A file with anything in it is never touched.
    /// </summary>
    private static void DeleteIfEmpty(string path)
    {
        try
        {
            if (new FileInfo(path) is { Exists: true, Length: 0 } empty)
                empty.Delete();
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
            // An empty file left over is not worth an error about an export that was cancelled.
        }
    }

    /// <summary>The question itself. Reading is the default (Dave, 2026-10-21).</summary>
    private async Task<ReadScansAnswer> AskReadScansAsync(int scannedPages)
    {
        if (window.Content?.XamlRoot is not { } xamlRoot)
            return ReadScansAnswer.WithoutReading;
        var dialog = ReadScansDialog(scannedPages);
        dialog.XamlRoot = xamlRoot;
        return await dialog.ShowOneAtATimeAsync() switch
        {
            ContentDialogResult.Primary => ReadScansAnswer.Read,
            ContentDialogResult.Secondary => ReadScansAnswer.WithoutReading,
            _ => ReadScansAnswer.Cancel,
        };
    }

    internal static ContentDialog ReadScansDialog(int scannedPages) => new()
    {
        Title = Strings.ReadScansTitle,
        Content = scannedPages == 1 ? Strings.ReadScansBodyOne : Strings.ReadScansBodyMany(scannedPages),
        PrimaryButtonText = Strings.ReadScansRead,
        SecondaryButtonText = Strings.ReadScansWithoutReading,
        CloseButtonText = Strings.Cancel,
        DefaultButton = ContentDialogButton.Primary,
    };
}
