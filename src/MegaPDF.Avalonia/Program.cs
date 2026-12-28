using System.Globalization;
using Avalonia;
using Avalonia.Automation;
using Avalonia.Controls;
using Avalonia.Headless;
using Avalonia.Input;
using Avalonia.LogicalTree;
using Avalonia.VisualTree;
using MegaPDF.Avalonia.ViewModels;
using MegaPDF.Core.Engine;
using MegaPDF.Core.Imaging;
using MegaPDF.Core.Engine.Pdfium;
using MegaPDF.Core.Services;

namespace MegaPDF.Avalonia;

internal static class Program
{
    // Avalonia's initialisation must not be moved into Main's body — the visual
    // designer and `dotnet run` both look for BuildAvaloniaApp by convention.
    [STAThread]
    public static int Main(string[] args)
    {
        // Before anything reads a setting or writes a temporary file — the first
        // happens as the window is built, and the second before a save touches the
        // document (#193, #195). Linux only; it returns at once anywhere else.
        Platform.LinuxPaths.PrepareUserDirectories();

        // #717: every automation launch — the self-test and the launches it makes of itself,
        // the screenshot states, the capture rigs, every diagnostic — keeps its settings,
        // recents, signatures and recovery journal in a folder of its own, made fresh under
        // the temporary folder and deleted at exit (or the folder MEGAPDF_USER_DATA names).
        // Never the person's. Before anything builds a service; after PrepareUserDirectories,
        // which on Linux moves the temporary folder off a RAM-backed /tmp.
        var isolation = args.Any(App.IsAutomationArgument) ? AutomationUserData.Begin() : null;

        // Before anything reads a string: the toolbar labels are resolved when the
        // window is built, and the diagnostics below print Strings.* too.
        ApplyLanguage(args);

        var code = args.Contains("--render-check") ? RenderCheck(args)
                 : args.Contains("--self-test") ? SelfTest(args)
                 : args.Contains("--portal-print-check") ? PortalPrintCheck(args)
                 : args.Contains("--print-check") ? PrintCheck(args)
                 : args.Contains("--language-check") ? LanguageCheck()
                 : args.Contains("--install-kind") ? InstallKind()
                 : RunDesktopApp(args);

        // The guard: the folder in use was not the person's, and the person's is byte-identical
        // to what it was at launch. Said in full where a person reads the output (the self-test,
        // the screenshot states, the launch checks); elsewhere only if it fails, because
        // scripts compare some diagnostics' output whole.
        var verbose = args.Contains("--self-test") || args.Contains("--screenshot")
                      || args.Contains("--open-check") || args.Contains("--window-tabs-check");
        return isolation?.Finish(code, verbose ? Console.Out : Console.Error, quietWhenClean: !verbose) ?? code;
    }

    /// <summary>
    /// What every other launch (a person double-clicking a file, an ordinary
    /// `megapdf`, the capture rigs, `--brand-check`) reaches: the Linux
    /// single-instance handshake (#348 phase 2 Part B), then the real app.
    ///
    /// Linux only, and skipped outright for any diagnostic/automation argument —
    /// <see cref="App.IsAutomationArgument"/>'s list, the same one App.axaml.cs
    /// itself uses to decide whether a launch is a rig rather than a person. This is
    /// load-bearing: a capture run, a CI job or `--self-test` must never be
    /// redirected into a running instance's window — each needs its own process,
    /// every time, or the thing it is meant to check would not even be the process
    /// it just started.
    /// </summary>
    private static int RunDesktopApp(string[] args)
    {
        if (OperatingSystem.IsLinux() && !args.Any(App.IsAutomationArgument))
        {
            var pdfPaths = args
                .Where(a => a.EndsWith(".pdf", StringComparison.OrdinalIgnoreCase) && File.Exists(a))
                .Select(a => { try { return Path.GetFullPath(a); } catch (Exception) { return a; } })
                .ToList();
            if (Platform.SingleInstance.TryRedirectOrBecomePrimary(pdfPaths))
                return 0;
        }
        return BuildAvaloniaApp().StartWithClassicDesktopLifetime(args);
    }

    /// <summary>
    /// Which language the app runs in (#91). `--language fr-CA` wins, so a
    /// French run can be checked on an English machine; otherwise, on macOS, the
    /// language the person chose in System Settings — .NET's own default comes
    /// from the POSIX locale, which a Dock-launched .app is not given; and on
    /// Linux the POSIX locale environment read in full, because .NET reads all of
    /// it except LANGUAGE, which is the one a desktop sets when the display
    /// language differs from the formats (#158). Anywhere else .NET's default
    /// stands.
    ///
    /// Never fatal: a tag that does not parse is ignored, and the app comes up in
    /// whatever .NET picked. There is no English-only fallback to force, because
    /// the neutral catalogue *is* English.
    /// </summary>
    private static void ApplyLanguage(string[] args)
    {
        try
        {
            string? tag = null;
            var flag = Array.IndexOf(args, "--language");
            if (flag >= 0 && flag + 1 < args.Length)
                tag = args[flag + 1];
            else if (OperatingSystem.IsMacOS())
                tag = Platform.MacLanguage.PreferredLanguageTag();
            else if (OperatingSystem.IsLinux())
                tag = Platform.LinuxLanguage.PreferredLanguageTag();

            if (string.IsNullOrWhiteSpace(tag))
                return;

            var culture = CultureInfo.GetCultureInfo(tag);
            // Both halves: the UI culture picks the catalogue, the culture formats
            // the numbers and dates that go into it.
            CultureInfo.DefaultThreadCurrentUICulture = culture;
            CultureInfo.DefaultThreadCurrentCulture = culture;
            CultureInfo.CurrentUICulture = culture;
            CultureInfo.CurrentCulture = culture;
        }
        catch (Exception)
        {
            // A bad tag must never stop the app.
        }
    }

    /// <summary>Where --screenshot writes, read by App once the window is up.</summary>
    internal static string? ScreenshotPath;

    public static AppBuilder BuildAvaloniaApp()
    {
        var builder = AppBuilder.Configure<App>()
            .UsePlatformDetect()
            .LogToTrace();

        // Name the macOS UI font explicitly (#160). Left to itself, Avalonia resolves
        // a face on macOS that has no precomposed capital accented glyphs and silently
        // drops the accent: "Échap pour annuler" was drawn as "Echap pour annuler",
        // and "À partir d'une photo" as "A partir d'une photo". Only marks *above* the
        // letter were lost — Ç kept its cedilla and every lower-case accent was fine —
        // which is why it went unnoticed for so long.
        //
        // The note below this method says macOS gets San Francisco. It never did, and
        // asking for it by name does not help: ".AppleSystemUIFont" and ".SF NS" both
        // draw the accented capitals correctly but mis-advance U+2026, so every "…" in
        // the app collides with the character after it — "Password…" came out as
        // "Password..", and the app is full of "Opening…", "Saving…", "Save As…".
        // "SF Pro" and "SF Pro Text" just fall back to the broken default.
        //
        // Helvetica Neue is the one that gets both right, and it is all but what the
        // app already draws: the default Avalonia was picking is a Helvetica, not San
        // Francisco. `--brand-check` prints the resolved family so this is checkable
        // rather than a claim. Genuine San Francisco would need the accent and advance
        // bugs fixed upstream in Avalonia, not a different string here.
        //
        // global:: because this file's own namespace is MegaPDF.Avalonia, so a bare
        // Avalonia.Media here would be read as MegaPDF.Avalonia.Media.
        if (OperatingSystem.IsMacOS())
            builder = builder.With(new global::Avalonia.Media.FontManagerOptions
            {
                DefaultFamilyName = "Helvetica Neue",
            });

        // The application menu is ours, all of it (#191). Left to itself Avalonia
        // appends Services, Hide, Hide Others, Show All and Quit to whatever app menu
        // it finds, with English titles compiled into the framework — so a French run
        // read "À propos de MegaPDF" above "Hide MegaPDF", and no amount of work on
        // our side could reach those four words. App.BuildAppMenu adds them itself,
        // with the wording macOS uses and Apple's shortcuts.
        if (OperatingSystem.IsMacOS())
            builder = builder.With(new MacOSPlatformOptions { DisableDefaultApplicationMenuItems = true });

        // A flyout is normally its own OS window, which RenderTargetBitmap cannot
        // see, so the `sign` screenshot state (#100) would capture a closed library.
        // Drawing popups inside the main window for capture runs only keeps the
        // shipped behaviour untouched.
        if (Environment.GetCommandLineArgs().Contains("--screenshot"))
        {
            builder = builder
                .With(new Win32PlatformOptions { OverlayPopups = true })
                .With(new X11PlatformOptions { OverlayPopups = true })
                .With(new AvaloniaNativePlatformOptions { OverlayPopups = true });
        }
        return builder;
    }
    // No .WithInterFont(): bundling Inter would make the app look the same
    // everywhere, which is the opposite of what we want. The system default is
    // San Francisco on macOS and Segoe UI on Windows — each native to its host.

    /// <summary>
    /// Headless diagnostic: open a PDF, rasterise page 1, report. No window, so it
    /// runs on a CI machine with no display.
    ///
    /// This is what lets the macOS workflow prove a freshly built .app *launches
    /// and loads its native PDFium* rather than merely that it assembled — the
    /// failure mode a bundle-and-upload job would otherwise ship straight to a
    /// user. Deliberately not a hidden feature: it renders nothing to disk and
    /// changes no state.
    /// </summary>
    private static int RenderCheck(string[] args)
    {
        var path = args.FirstOrDefault(a => a.EndsWith(".pdf", StringComparison.OrdinalIgnoreCase));
        if (path is null || !File.Exists(path))
        {
            Console.Error.WriteLine("usage: MegaPDF --render-check <file.pdf>");
            return 2;
        }

        try
        {
            using var engine = new PdfiumEngine();
            using var document = engine.Open(path);
            using var page = document.GetPage(0);

            var pixelWidth = (int)Math.Round(page.Width * Rendering.PageBitmap.PointsToPixels);
            var pixelHeight = (int)Math.Round(page.Height * Rendering.PageBitmap.PointsToPixels);
            var rendered = page.Render(pixelWidth, pixelHeight);

            var distinct = new HashSet<uint>();
            for (var i = 0; i + 3 < rendered.Bgra.Length && distinct.Count <= 8; i += 4)
                distinct.Add(BitConverter.ToUInt32(rendered.Bgra, i));

            Console.WriteLine($"render-check: {Path.GetFileName(path)}, {document.PageCount} page(s), "
                              + $"page 1 -> {rendered.PixelWidth}x{rendered.PixelHeight} px, "
                              + $"{distinct.Count} distinct pixel values");

            if (distinct.Count < 2)
            {
                Console.Error.WriteLine("::error::render-check: the page came back blank.");
                return 1;
            }

            Console.WriteLine("render-check: PASS");
            return 0;
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::render-check: {ex.GetType().Name}: {ex.Message}");
            return 1;
        }
    }

    /// <summary>
    /// Verifies the macOS printing interop without printing anything.
    ///
    /// Every step up to the print panel is checkable headlessly, and the last one is
    /// the point: it reads the page count back through PDFKit and compares it with
    /// what PdfiumEngine says about the same file. A wrong objc_msgSend signature
    /// returns a plausible-looking pointer rather than failing, so only comparing a
    /// value against a known-good number proves the marshalling is actually correct.
    ///
    /// It stops before runOperation — the modal panel is the one part CI cannot reach.
    /// </summary>
    /// <summary>
    /// Hands a real PDF to <c>org.freedesktop.portal.Print</c> and reports how far
    /// the conversation got (#158). The route it exercises is the one a Flatpak
    /// build takes, and it is the only way to check that route from a terminal:
    /// the portal owns the dialog, so a person is the last step.
    ///
    /// Three outcomes, and all three are useful:
    ///
    /// * **no portal** — this session offers no Print interface. Nothing to test.
    /// * **accepted** — the portal took the file descriptor and opened its dialog,
    ///   and nobody answered it inside the timeout. Everything the app is
    ///   responsible for worked.
    /// * **answered** — somebody used the dialog. 0 printed, 1 cancelled.
    ///
    /// `--seconds N` sets how long to wait for an answer; the default is short,
    /// because unattended there will not be one.
    /// </summary>
    private static int PortalPrintCheck(string[] args)
    {
        if (!OperatingSystem.IsLinux())
        {
            Console.WriteLine("portal-print-check: skipped (not Linux)");
            return 0;
        }

        var version = Platform.PortalPrinter.VersionAsync(TimeSpan.FromSeconds(5))
                                            .GetAwaiter().GetResult();
        Console.WriteLine(version is null
            ? "portal-print-check: no org.freedesktop.portal.Print on this session"
            : $"portal-print-check: org.freedesktop.portal.Print version {version}");
        if (version is null)
            return 1;

        var path = args.FirstOrDefault(a => a.EndsWith(".pdf", StringComparison.OrdinalIgnoreCase));
        if (path is null || !File.Exists(path))
        {
            Console.WriteLine("portal-print-check: PASS (portal present; pass a .pdf to hand one over)");
            return 0;
        }

        var seconds = 8;
        var index = Array.IndexOf(args, "--seconds");
        if (index >= 0 && index + 1 < args.Length && int.TryParse(args[index + 1], out var given))
            seconds = Math.Clamp(given, 1, 600);

        var (outcome, stage) = Platform.PortalPrinter
            .HandOverAsync(path, Path.GetFileName(path), TimeSpan.FromSeconds(seconds))
            .GetAwaiter().GetResult();
        Console.WriteLine($"portal-print-check: stage={stage} — {outcome.Message}");
        switch (stage)
        {
            case Platform.PortalStage.Accepted:
                Console.WriteLine("portal-print-check: PASS — the portal took the "
                                  + "file descriptor and opened its dialog. The "
                                  + "dialog is the desktop's, so an unattended run "
                                  + "ends here by design.");
                return 0;
            case Platform.PortalStage.Answered:
                Console.WriteLine(outcome.Ok
                    ? "portal-print-check: PASS — printed."
                    : "portal-print-check: PASS — the dialog was answered without printing.");
                return 0;
            default:
                Console.Error.WriteLine("::error::portal-print-check FAILED — the "
                                        + "portal did not take the document.");
                return 1;
        }
    }

    private static int PrintCheck(string[] args)
    {
        // Linux prints through CUPS' lp rather than a framework, so there is no
        // marshalling to prove — what can be wrong is the lpstat parsing that
        // decides which queues exist and which is the default, and whether the
        // client tools are installed at all (#158). Checked against a fixed sample,
        // because a build runner has no printers and a probe that only asked the
        // machine would pass by finding nothing.
        if (OperatingSystem.IsLinux())
        {
            var linux = Platform.LinuxPrinter.Probe();
            Console.WriteLine($"print-check: {linux.Message}");
            if (!linux.Ok)
            {
                Console.Error.WriteLine("::error::print-check FAILED — the CUPS printing route is not sound.");
                return 1;
            }
            Console.WriteLine("print-check: PASS");
            return 0;
        }

        if (!OperatingSystem.IsMacOS())
        {
            Console.WriteLine("print-check: skipped (not macOS)");
            return 0;
        }

        var path = args.FirstOrDefault(a => a.EndsWith(".pdf", StringComparison.OrdinalIgnoreCase));
        if (path is null || !File.Exists(path))
        {
            Console.Error.WriteLine("usage: MegaPDF --print-check <file.pdf>");
            return 2;
        }

        int pageCount;
        try
        {
            using var engine = new PdfiumEngine();
            using var document = engine.Open(path);
            pageCount = document.PageCount;
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::print-check: could not read the fixture: {ex.Message}");
            return 1;
        }

        var outcome = Platform.MacPrinter.Probe(path, pageCount);
        Console.WriteLine($"print-check: {outcome.Message}");

        if (!outcome.Ok)
        {
            Console.Error.WriteLine("::error::print-check FAILED — the PDFKit/AppKit interop is not sound.");
            return 1;
        }

        Console.WriteLine("print-check: PASS");
        return 0;
    }

    /// <summary>
    /// Headless diagnostic: which language the app would run in, and — on Linux —
    /// that the POSIX locale environment is read the way the rest of the desktop
    /// reads it (#91, #158).
    ///
    /// The Linux half is the part with rules worth asserting, and they are asserted
    /// against a table rather than against the machine's own environment, so the
    /// check means the same thing on a French desktop and on an English CI runner.
    /// </summary>
    /// <summary>
    /// Which Linux package this is, as the About window decides it (#158). The package
    /// checks assert it: a .deb that believed it was the tarball would send people to the
    /// download page for updates their package manager already brings.
    /// </summary>
    private static int InstallKind()
    {
        Console.WriteLine($"install-kind: {MegaPDF.Core.Services.LinuxInstall.Current(AppContext.BaseDirectory)}");
        return 0;
    }

    private static int LanguageCheck()
    {
        Console.WriteLine($"language-check: the app would run in {CultureInfo.CurrentUICulture.Name} "
                          + $"(formats {CultureInfo.CurrentCulture.Name})");

        if (OperatingSystem.IsMacOS())
        {
            Console.WriteLine("language-check: System Settings says "
                              + (Platform.MacLanguage.PreferredLanguageTag() ?? "(unreadable)"));
            Console.WriteLine("language-check: PASS");
            return 0;
        }

        if (!OperatingSystem.IsLinux())
        {
            Console.WriteLine("language-check: no platform rules to check here (.NET's own default stands)");
            Console.WriteLine("language-check: PASS");
            return 0;
        }

        // (what the locale environment holds, what the app must run in, why it matters)
        (Dictionary<string, string> Variables, string? Expected, string Why)[] cases =
        [
            (new() { ["LANG"] = "fr_CA.UTF-8" }, "fr-CA",
             "a plain French Canadian desktop"),
            (new() { ["LANG"] = "fr_FR.UTF-8" }, "fr-FR",
             "France French, which falls back to the neutral fr catalogue"),
            (new() { ["LANG"] = "en_CA.UTF-8", ["LANGUAGE"] = "fr_CA:fr" }, "fr-CA",
             "GNOME's display language set to French with Canadian English formats — "
             + "the case .NET alone gets wrong, because it never reads LANGUAGE"),
            (new() { ["LANGUAGE"] = "fr:en", ["LANG"] = "en_US.UTF-8" }, "fr",
             "a bare language with no territory"),
            (new() { ["LC_ALL"] = "fr_CA.UTF-8", ["LANG"] = "en_US.UTF-8" }, "fr-CA",
             "LC_ALL outranks LANG"),
            (new() { ["LC_MESSAGES"] = "fr_CA.UTF-8", ["LANG"] = "en_US.UTF-8" }, "fr-CA",
             "LC_MESSAGES outranks LANG"),
            (new() { ["LC_ALL"] = "C", ["LANGUAGE"] = "fr_CA:fr" }, null,
             "LC_ALL=C vetoes LANGUAGE, so a script asking for stable output gets it"),
            (new() { ["LANG"] = "POSIX" }, null,
             "the untranslated locale asks for no translation"),
            (new() { ["LANG"] = "fr_CA.UTF-8@euro" }, "fr-CA",
             "a codeset and a modifier are dropped, not translated"),
            (new(), null,
             "an empty environment leaves .NET's own default alone"),
            // Spanish (#724).
            (new() { ["LANG"] = "es_MX.UTF-8" }, "es-MX",
             "a Mexican Spanish desktop, which falls back to the neutral es catalogue (Latin American)"),
            (new() { ["LANG"] = "es_ES.UTF-8" }, "es-ES",
             "Spain"),
            (new() { ["LANG"] = "en_US.UTF-8", ["LANGUAGE"] = "es_MX:es" }, "es-MX",
             "Spanish display language with English formats"),
        ];

        var failures = 0;
        foreach (var (variables, expected, why) in cases)
        {
            var got = Platform.LinuxLanguage.PreferredLanguageTag(
                name => variables.TryGetValue(name, out var value) ? value : null);
            var ok = string.Equals(got, expected, StringComparison.Ordinal);
            if (!ok) failures++;
            var shown = string.Join(" ", variables.Select(v => v.Key + "=" + v.Value));
            Console.WriteLine($"  [{(ok ? "PASS" : "FAIL")}] {why}");
            Console.WriteLine($"          {(shown.Length == 0 ? "(nothing set)" : shown)} -> {got ?? "(.NET's default)"}"
                              + (ok ? "" : $", expected {expected ?? "(.NET's default)"}"));
        }

        // And that every tag the table produces is a culture .NET actually has, so a
        // pass here cannot mean "resolved to a custom culture with no resources".
        foreach (var tag in new[] { "fr-CA", "fr", "fr-FR", "en-CA", "es", "es-419", "es-MX", "es-ES" })
        {
            var culture = CultureInfo.GetCultureInfo(tag);
            var ok = !culture.Equals(CultureInfo.InvariantCulture);
            if (!ok) failures++;
            Console.WriteLine($"  [{(ok ? "PASS" : "FAIL")}] {tag} resolves to a real culture ({culture.EnglishName})");
        }

        // Spanish on the desktops (#724): every Latin American culture reaches the
        // neutral "es" catalogue through its parent, and both Spanish satellite
        // assemblies are really in the build. If either failed, a Mexican desktop
        // would quietly read English.
        foreach (var tag in new[] { "es-MX", "es-419" })
        {
            var parent = CultureInfo.GetCultureInfo(tag).Parent.Name;
            var ok = parent == "es";
            if (!ok) failures++;
            Console.WriteLine($"  [{(ok ? "PASS" : "FAIL")}] {tag}'s parent culture is es (got \"{parent}\")");
        }
        foreach (var tag in new[] { "es", "es-ES" })
        {
            bool ok;
            try
            {
                typeof(Strings).Assembly.GetSatelliteAssembly(CultureInfo.GetCultureInfo(tag));
                ok = true;
            }
            catch (Exception)
            {
                ok = false;
            }
            if (!ok) failures++;
            Console.WriteLine($"  [{(ok ? "PASS" : "FAIL")}] the {tag} satellite assembly is in the build");
        }

        Console.WriteLine($"language-check: {(failures == 0 ? "PASS" : $"FAIL — {failures} check(s)")}");
        return failures == 0 ? 0 : 1;
    }

    /// <summary>
    /// End-to-end check of the fill-check-sign path, with no window: hit-test a
    /// checkbox, click it, save, reopen, and confirm the edit is really in the bytes.
    ///
    /// This exists because clicking is the one thing CI cannot do, and "the app
    /// launches" says nothing about whether ticking a box works. It drives the real
    /// DocumentViewModel, so it exercises the same routing a click does, and it verifies
    /// through a fresh engine open of the saved file rather than by asking the object
    /// that just did the work.
    ///
    /// Coordinates come from tools/gen_test_fixtures.py, in top-left page space:
    /// fixture.pdf's drawn square is (72,600)-(84,612) in PDF space on a 792-tall
    /// page, so 180-192 from the top; forms.pdf's "agree" widget is (100,600)-(115,615)
    /// => 177-192.
    /// </summary>
    /// <summary>
    /// Whether the document still says the canary, read back through a save. Used before a
    /// redaction is applied, to prove that marking alone removes nothing (#173).
    /// </summary>
    private static bool DocumentSaysCanary(DocumentViewModel vm, string scratchPath)
    {
        using (var file = File.Create(scratchPath))
            vm.SaveTo(file);
        using var engine = new PdfiumEngine();
        using var document = engine.Open(scratchPath);
        using var page = document.GetPage(0);
        return page.GetTextRuns().Any(r => r.Text.Contains("CANARY", StringComparison.Ordinal));
    }

    /// <summary>
    /// Whether two rectangles are the same area. A mark's rectangle goes through the core as
    /// a float, so an undo that restores it exactly is asked for within half a point (#329)
    /// rather than by equality — what the person is owed is the area they saw.
    /// </summary>
    private static bool SameRect(PdfRect a, PdfRect b) =>
        Math.Abs(a.X - b.X) < 0.5 && Math.Abs(a.Y - b.Y) < 0.5
        && Math.Abs(a.Width - b.Width) < 0.5 && Math.Abs(a.Height - b.Height) < 0.5;

    private static int SelfTest(string[] args)
    {
        // Where the checks save their documents: the temp folder, unless `--save-dir
        // <dir>` names another. tools/linux/check-snap.sh points it at the top of the
        // home folder, the one place a snap may write a document but no hidden file
        // beside it (#158), so every save below is also a save the snap has to make.
        var saveFlag = Array.IndexOf(args, "--save-dir");
        var saveDir = saveFlag >= 0 && saveFlag + 1 < args.Length ? args[saveFlag + 1] : Path.GetTempPath();
        var dir = args.Where((_, i) => saveFlag < 0 || i != saveFlag + 1).FirstOrDefault(a => Directory.Exists(a));
        if (dir is null || !Directory.Exists(saveDir))
        {
            Console.Error.WriteLine("usage: MegaPDF --self-test <fixtures-dir> [--save-dir <dir>]");
            return 2;
        }

        // English, whatever the machine speaks: the checks compare against
        // Strings.* so they hold in any language, but the PASS/FAIL lines are read
        // by people in CI logs, and a French runner must not make them differ.
        var english = CultureInfo.GetCultureInfo("en-US");
        CultureInfo.DefaultThreadCurrentUICulture = english;
        CultureInfo.DefaultThreadCurrentCulture = english;
        CultureInfo.CurrentUICulture = english;
        CultureInfo.CurrentCulture = english;

        // Isolated state, wiped afterwards: the checks change settings (flatten,
        // mark style) and add signatures, and none of that belongs in the real
        // per-user files of whoever runs this.
        var state = Path.Combine(Path.GetTempPath(), $"megapdf-selftest-state-{Guid.NewGuid():N}");

        var failures = 0;
        void Check(string what, bool ok)
        {
            Console.WriteLine($"  [{(ok ? "PASS" : "FAIL")}] {what}");
            if (!ok) failures++;
        }

        // --- Drawn checkbox: hit-test, click, save, reopen ---
        Console.WriteLine("drawn checkbox (SDD §3.2 heuristic):");
        var drawnCentre = new PdfPoint(78, 186);
        var savedPath = Path.Combine(saveDir, $"megapdf-selftest-{Guid.NewGuid():N}.pdf");
        try
        {
            using var vm = new DocumentViewModel(state);
            vm.Open(Path.Combine(dir, "fixture.pdf"));
            Check("document opened", vm.IsDocumentOpen);
            Check("the square reads as a drawn checkbox",
                  vm.HitTest(0, drawnCentre).Kind == PageHitKind.DrawnCheckbox);

            vm.HandlePageClick(0, drawnCentre);
            Check("clicking it marks the document dirty", vm.IsDirty);
            Check("and is undoable", vm.CanUndo);

            using (var file = File.Create(savedPath))
                vm.SaveTo(file);
            Check("saving clears the dirty flag", !vm.IsDirty);

            using var engine = new PdfiumEngine();
            using var reopened = engine.Open(savedPath);
            using var page = reopened.GetPage(0);
            var stamps = page.GetStamps();
            Check("the mark survived save and reopen",
                  stamps.Any(st => st.Id.StartsWith("mark:", StringComparison.Ordinal)));
            Check("clicking the mark again would clear it",
                  vm.HitTest(0, drawnCentre).Kind == PageHitKind.StampAnnotation);

            vm.UndoCommand.Execute(null);
            Check("undo removes the mark",
                  vm.HitTest(0, drawnCentre).Kind == PageHitKind.DrawnCheckbox);
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::drawn checkbox: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }
        finally
        {
            if (File.Exists(savedPath)) File.Delete(savedPath);
        }

        // --- Save in place, by path: the Save command on Linux (MainWindow.SaveAsync) ---
        // Everything else here saves through a stream. Save on Linux goes by path, through
        // AtomicFileWriter's temporary file and swap, and that is the save the snap's home
        // plug can refuse: it allows ~/form.pdf and no hidden file beside it (#158). So it
        // is made in --save-dir, which tools/linux/check-snap.sh sets to the top of the home
        // folder.
        Console.WriteLine("save in place, by path:");
        var inPlacePath = Path.Combine(saveDir, $"megapdf-selftest-inplace-{Guid.NewGuid():N}.pdf");
        try
        {
            File.Copy(Path.Combine(dir, "fixture.pdf"), inPlacePath);
            using (var vm = new DocumentViewModel(state))
            {
                vm.Open(inPlacePath);
                vm.HandlePageClick(0, drawnCentre);
                Check("a tick makes the document dirty", vm.IsDirty);
                var saved = vm.SaveToPathAsync(inPlacePath).GetAwaiter().GetResult();
                Check($"Save by path writes it ({vm.Status})", saved && !vm.IsDirty);
            }
            using (var engine = new PdfiumEngine())
            using (var reopened = engine.Open(inPlacePath))
            using (var page = reopened.GetPage(0))
                Check("and the tick reads back from the file",
                      page.GetStamps().Any(st => st.Id.StartsWith("mark:", StringComparison.Ordinal)));
            var prefix = Path.GetFileName(inPlacePath);
            Check("no temporary file is left beside it",
                  !Directory.EnumerateFiles(saveDir)
                            .Any(f => Path.GetFileName(f).TrimStart('.').StartsWith(prefix + ".", StringComparison.Ordinal)));
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::save in place: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }
        finally
        {
            if (File.Exists(inPlacePath)) File.Delete(inPlacePath);
        }

        // --- AcroForm checkbox ---
        Console.WriteLine("AcroForm checkbox:");
        try
        {
            using var vm = new DocumentViewModel(state);
            vm.Open(Path.Combine(dir, "forms.pdf"));
            var widgetCentre = new PdfPoint(107, 184);
            var hit = vm.HitTest(0, widgetCentre);
            Check("the widget reads as a form checkbox", hit.Kind == PageHitKind.FormCheckbox);
            Check("and starts unchecked", hit.Field is { IsChecked: false });

            vm.HandlePageClick(0, widgetCentre);
            Check("clicking it ticks the field",
                  vm.HitTest(0, widgetCentre).Field is { IsChecked: true });

            vm.UndoCommand.Execute(null);
            Check("undo unticks it",
                  vm.HitTest(0, widgetCentre).Field is { IsChecked: false });
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::AcroForm checkbox: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }

        // --- Signature placement (SDD §3.3) ---
        Console.WriteLine("signature placement:");
        var signedPath = Path.Combine(saveDir, $"megapdf-selftest-sig-{Guid.NewGuid():N}.pdf");
        try
        {
            using var vm = new DocumentViewModel(state);
            vm.Open(Path.Combine(dir, "fixture.pdf"));

            // A 40x20 block of opaque ink. Synthesised rather than loaded so this runs
            // with no graphics stack initialised — the PNG round-trip is Avalonia's
            // job and is exercised by the app itself, the geometry is what matters here.
            const int w = 40, h = 20;
            var bgra = new byte[w * h * 4];
            for (var i = 0; i < bgra.Length; i += 4)
            {
                bgra[i] = bgra[i + 1] = bgra[i + 2] = 0x20;
                bgra[i + 3] = 255;
            }

            var at = new PdfPoint(300, 400);
            vm.PlaceSignature(0, at, new SignatureBitmap(bgra, w, h), "placed");
            Check("placing a signature marks the document dirty", vm.IsDirty);

            using (var file = File.Create(signedPath))
                vm.SaveTo(file);

            using var engine = new PdfiumEngine();
            using var reopened = engine.Open(signedPath);
            using var page = reopened.GetPage(0);
            var sig = page.GetStamps().FirstOrDefault(st => st.Id.StartsWith("sig:", StringComparison.Ordinal));
            Check("the signature survived save and reopen", sig is not null);

            if (sig is not null)
            {
                // 180pt wide, aspect preserved (40x20 => 90pt tall), centred on the
                // click. Same geometry as the WinUI app, so a document signed on one
                // desktop looks the same on the other.
                Check("it is 180pt wide", Math.Abs(sig.Bounds.Width - 180) < 0.5);
                Check("its aspect ratio is preserved", Math.Abs(sig.Bounds.Height - 90) < 0.5);
                Check("and it is centred on the click", Math.Abs(sig.Bounds.X - (300 - 90)) < 0.5);
            }

            vm.UndoCommand.Execute(null);
            Check("undo removes the signature",
                  vm.HitTest(0, at).Kind != PageHitKind.StampAnnotation);
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::signature placement: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }
        finally
        {
            if (File.Exists(signedPath)) File.Delete(signedPath);
        }

        // --- Dynamic XFA (#456, #457): the document opens, looks fine, and stays fully
        // usable except for filling it in, which explains rather than silently doing
        // nothing when a filling tool (Signatures) is armed. Needs dynamic-xfa.pdf and
        // hybrid-xfa.pdf (tools/gen_xfa_fixtures.py) beside the other fixtures. ---
        Console.WriteLine("dynamic XFA (#457):");
        try
        {
            var dynamicPath = Path.Combine(dir, "dynamic-xfa.pdf");
            var hybridPath = Path.Combine(dir, "hybrid-xfa.pdf");
            if (!File.Exists(dynamicPath) || !File.Exists(hybridPath))
            {
                Console.Error.WriteLine(
                    "::error::dynamic XFA: dynamic-xfa.pdf/hybrid-xfa.pdf not in the fixtures dir " +
                    "-- run tools/gen_xfa_fixtures.py against it too");
                failures++;
            }
            else
            {
                using var vm = new DocumentViewModel(state);
                vm.Open(dynamicPath);
                Check("dynamic-xfa.pdf opens", vm.IsDocumentOpen);
                Check("IsDynamicXfa is true", vm.IsDynamicXfa);
                Check("its one page still loads", vm.Pages.Count == 1);
                Check("printing is still available", vm.CanPrint);
                // Save.CanExecute needs an actual change to act on (unrelated to #457,
                // and nothing here makes one) -- SaveTo itself, the always-available
                // primitive every Save/Save As route runs through, is the real proof
                // nothing about being dynamic-XFA gates saving.
                var xfaSavePath = Path.Combine(saveDir, $"megapdf-selftest-xfa-{Guid.NewGuid():N}.pdf");
                try
                {
                    using (var file = File.Create(xfaSavePath))
                        vm.SaveTo(file);
                    Check("saving still writes a real file", new FileInfo(xfaSavePath).Length > 0);
                }
                finally
                {
                    if (File.Exists(xfaSavePath)) File.Delete(xfaSavePath);
                }
                Check("signing is still available (the tool itself, not what it does)", vm.CanSign);

                // Arming Signatures -- the closest thing this app has to a "fill this
                // form in" tool for a document with no real AcroForm fields to click --
                // must explain rather than silently arm a placement that would land on
                // nothing meaningful.
                var entry = new SignatureEntry(Guid.NewGuid(), "XFA test", "/nonexistent.png", DateTime.UtcNow);
                vm.BeginPlacing(entry);
                Check("arming Signatures does not arm placement", vm.PendingSignature is null);
                Check("it explains instead of silently doing nothing", vm.Status == Strings.DynamicXfaCannotFill);

                using var hybrid = new DocumentViewModel(state);
                hybrid.Open(hybridPath);
                Check("hybrid-xfa.pdf opens", hybrid.IsDocumentOpen);
                Check("hybrid-xfa.pdf does NOT set IsDynamicXfa", !hybrid.IsDynamicXfa);
                hybrid.BeginPlacing(entry);
                Check("arming Signatures on hybrid-xfa.pdf arms placement normally",
                      hybrid.PendingSignature is not null);
            }
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::dynamic XFA: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }

        // --- Signed document (#476, #481): megapdf_document_flags() detection, read into
        // IsSigned/IsSignedCertification the same way IsDynamicXfa is above. The actual
        // overwrite warning (ConfirmOverwriteSignedAsync) lives in MainWindow.axaml.cs, the
        // View, not here -- this checks the fact the View reads and that nothing at the
        // view-model/engine level refuses a save just because the document is signed.
        // Needs signed-approval.pdf/signed-certified.pdf (tools/gen_signature_fixtures.py)
        // beside the other fixtures. ---
        Console.WriteLine("signed document (#481):");
        try
        {
            var approvalPath = Path.Combine(dir, "signed-approval.pdf");
            var certifiedPath = Path.Combine(dir, "signed-certified.pdf");
            if (!File.Exists(approvalPath) || !File.Exists(certifiedPath))
            {
                Console.Error.WriteLine(
                    "::error::signed document: signed-approval.pdf/signed-certified.pdf not in the fixtures dir " +
                    "-- run tools/gen_signature_fixtures.py against it too");
                failures++;
            }
            else
            {
                using var approval = new DocumentViewModel(state);
                approval.Open(approvalPath);
                Check("signed-approval.pdf opens", approval.IsDocumentOpen);
                Check("IsSigned is true", approval.IsSigned);
                Check("IsSignedCertification is false (no /DocMDP)", !approval.IsSignedCertification);

                using var certified = new DocumentViewModel(state);
                certified.Open(certifiedPath);
                Check("signed-certified.pdf opens", certified.IsDocumentOpen);
                Check("IsSigned is true", certified.IsSigned);
                Check("IsSignedCertification is true (/DocMDP permission 1)", certified.IsSignedCertification);

                // #481's whole point: nothing is refused -- overwriting a signed document
                // is available at the engine/view-model level, it just needs the View's
                // warning to make doing so deliberate rather than an accident.
                var sigSavePath = Path.Combine(saveDir, $"megapdf-selftest-sig-{Guid.NewGuid():N}.pdf");
                try
                {
                    using (var file = File.Create(sigSavePath))
                        certified.SaveTo(file);
                    Check("saving a signed/certified document still writes a real file", new FileInfo(sigSavePath).Length > 0);
                }
                finally
                {
                    if (File.Exists(sigSavePath)) File.Delete(sigSavePath);
                }

                using var plain = new DocumentViewModel(state);
                plain.Open(Path.Combine(dir, "fixture.pdf"));
                Check("fixture.pdf opens", plain.IsDocumentOpen);
                Check("an unsigned document does NOT set IsSigned", !plain.IsSigned);
                Check("an unsigned document does NOT set IsSignedCertification", !plain.IsSignedCertification);
            }
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::signed document: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }

        // --- Find in document (SDD §3.6) ---
        Console.WriteLine("find in document:");
        try
        {
            using var vm = new DocumentViewModel(state);
            vm.Open(Path.Combine(dir, "fixture.pdf"));

            // fixture.pdf page 1 says "The square below is a drawn checkbox candidate."
            vm.Search("checkbox");
            Check("a term in the document is found", vm.MatchCount > 0);
            Check("and the first hit is selected", vm.CurrentMatchIndex == 0);
            Check("the summary counts it", vm.MatchSummary == Strings.MatchOf(1, vm.MatchCount));

            var first = vm.CurrentMatchIndex;
            vm.FindNextCommand.Execute(null);
            Check("next advances, wrapping when there is only one",
                  vm.CurrentMatchIndex == (first + 1) % vm.MatchCount);

            vm.Search("case-insensitivity");
            var lower = vm.MatchCount;
            vm.Search("CHECKBOX");
            Check("search is case-insensitive", vm.MatchCount > 0);

            vm.Search("zzz-not-in-this-document");
            Check("a term that is absent reports none", vm.MatchCount == 0);
            Check("and says so in words", vm.MatchSummary == Strings.NotFound);

            vm.CloseFind();
            Check("closing find clears the term", vm.SearchTerm.Length == 0);
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::find: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }

        // --- Text boxes and whiteout (SDD §3.1, §3.3) ---
        Console.WriteLine("text boxes and cover:");
        var editedPath = Path.Combine(saveDir, $"megapdf-selftest-edit-{Guid.NewGuid():N}.pdf");
        try
        {
            using var vm = new DocumentViewModel(state);
            vm.Open(Path.Combine(dir, "fixture.pdf"));

            vm.TextFont = StandardTextBoxFonts.Serif;
            vm.TextSize = 18;
            vm.AddTextBox(0, new PdfPoint(120, 300), "Filled in on a Mac");
            Check("adding text marks the document dirty", vm.IsDirty);
            Check("and leaves placement mode", vm.Mode == DocumentViewModel.PageMode.Select);

            vm.AddWhiteout(0, new PdfRect(200, 200, 80, 20));

            using (var file = File.Create(editedPath))
                vm.SaveTo(file);

            using var engine = new PdfiumEngine();
            using var reopened = engine.Open(editedPath);
            using var page = reopened.GetPage(0);

            var boxes = page.GetTextBoxes();
            var mine = boxes.FirstOrDefault(b => b.Text.Contains("Filled in on a Mac", StringComparison.Ordinal));
            Check("the text box survived save and reopen", mine is not null);
            // SDD §6.2 contract 4: the face is recorded on the mark, so every
            // platform reads back exactly what was chosen rather than whatever
            // pdfium normalised the font name to.
            Check("it records the face that was chosen",
                  mine?.TextBoxFont == StandardTextBoxFonts.Serif);
            Check("the cover rectangle survived too", page.GetWhiteouts().Count > 0);

            vm.UndoCommand.Execute(null);
            vm.UndoCommand.Execute(null);
            Check("undo unwinds both edits", !vm.CanUndo);
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::text/cover: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }
        finally
        {
            if (File.Exists(editedPath)) File.Delete(editedPath);
        }

        // --- Text box ergonomics: font size and multi-line (#4) ---
        //
        // Shift+Enter in the inline editor arrives here as one string with an embedded
        // newline (MainWindow.ShowInlineEditor's tunnel key handler does the catching;
        // AddTextBox is where the string becomes objects), so driving it through the
        // view model directly is a faithful test of the split without a live window.
        Console.WriteLine("text box ergonomics (#4):");
        var notePath = Path.Combine(saveDir, $"megapdf-selftest-note-{Guid.NewGuid():N}.pdf");
        try
        {
            using var vm = new DocumentViewModel(state);
            vm.Open(Path.Combine(dir, "fixture.pdf"));

            // A two-line note, placed at Large (the toolbar's own point value — the
            // inline editor's S/M/L chips write the same TextSize the toolbar does).
            vm.TextFont = StandardTextBoxFonts.Sans;
            vm.TextSize = 18;
            vm.AddTextBox(0, new PdfPoint(120, 500), "First line\nSecond line");

            var first = vm.BoxesOn(0).FirstOrDefault(b => b.Text == "First line");
            var second = vm.BoxesOn(0).FirstOrDefault(b => b.Text == "Second line");
            Check("a two-line note becomes two objects, not one squeezed into one line",
                  first is not null && second is not null);
            Check("both are written at the chosen size",
                  first is not null && Math.Abs(first.FontSize - 18) < 0.01
                  && second is not null && Math.Abs(second.FontSize - 18) < 0.01);
            Check("the second line stands below the first",
                  first is not null && second is not null && second.Bounds.Y > first.Bounds.Y);
            Check("as two distinct objects",
                  first is not null && second is not null && first.ObjectIndex != second.ObjectIndex);

            // Each line stays individually editable afterwards — the acceptance test's
            // own words. Selecting one selects only it; editing it leaves the other alone.
            if (first is not null)
            {
                vm.HandlePageClick(0, new PdfPoint(first.Bounds.X + 5, first.Bounds.Y + 5));
                Check("the first line alone is selected",
                      vm.Selection is { Kind: DocumentViewModel.SelectionKind.TextBox, Run: { } run1 }
                      && run1.Text == "First line");
            }
            if (second is not null)
            {
                vm.HandlePageClick(0, new PdfPoint(second.Bounds.X + 5, second.Bounds.Y + 5));
                Check("the second line alone is selected",
                      vm.Selection is { Kind: DocumentViewModel.SelectionKind.TextBox, Run: { } run2 }
                      && run2.Text == "Second line");

                vm.RestyleTextBox(0, second, "Second line, edited", StandardTextBoxFonts.Sans, 18);
                Check("editing one line leaves the other untouched",
                      vm.BoxesOn(0).Any(b => b.Text == "First line")
                      && vm.BoxesOn(0).Any(b => b.Text == "Second line, edited"));

                vm.UndoCommand.Execute(null);
                Check("undoing that edit brings back just that line",
                      vm.BoxesOn(0).Any(b => b.Text == "Second line")
                      && !vm.BoxesOn(0).Any(b => b.Text == "Second line, edited"));
            }

            // Undo removes the whole note, both lines at once, as the one step that made them.
            vm.UndoCommand.Execute(null);
            Check("undo removes the whole note in one step",
                  !vm.BoxesOn(0).Any(b => b.Text is "First line" or "Second line") && !vm.CanUndo);

            // A plain one-line note is unaffected: still the older, simpler path.
            vm.AddTextBox(0, new PdfPoint(120, 300), "One line only");
            Check("a plain one-line note is still a single object",
                  vm.BoxesOn(0).Count(b => b.Text == "One line only") == 1);

            using (var file = File.Create(notePath))
                vm.SaveTo(file);
            using (var engine = new PdfiumEngine())
            using (var reopened = engine.Open(notePath))
            using (var page = reopened.GetPage(0))
                Check("the one-line note still round-trips through save and reopen",
                      page.GetTextBoxes().Any(b => b.Text == "One line only"));
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::text box ergonomics: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }
        finally
        {
            if (File.Exists(notePath)) File.Delete(notePath);
        }

        // --- Redaction (SDD §3.8 — F7, #173) ---
        //
        // The whole flow, in the view model the window binds to: arm the tool, mark, check
        // that nothing has been written yet, apply, and prove the words are gone from the
        // saved file rather than merely invisible in it.
        Console.WriteLine("redaction:");
        var redactedPath = Path.Combine(saveDir, $"megapdf-selftest-redact-{Guid.NewGuid():N}.pdf");
        try
        {
            using var vm = new DocumentViewModel(state);
            vm.Open(Path.Combine(dir, "text-partial-run.pdf"));
            Check("the redaction fixture opened", vm.IsDocumentOpen);

            vm.ToggleRedactCommand.Execute(null);
            Check("the Redact tool arms", vm.IsRedactMode);
            Check("and its hint says what a drag will do", vm.ModeHint == Strings.RedactHint);

            // The canary sits in the middle of the line; the KEEP words are either side.
            vm.AddRedactionMark(0, new PdfRect(120, 74, 150, 24));
            Check("marking leaves placement mode", vm.Mode == DocumentViewModel.PageMode.Select);
            Check("the document now carries a mark", vm.HasRedactionMarks);
            Check("and nothing has been removed yet: the text is still there",
                  DocumentSaysCanary(vm, redactedPath));

            // A mark is not content: a document saved with one carries none.
            using (var file = File.Create(redactedPath))
                vm.SaveTo(file);
            using (var engine = new PdfiumEngine())
            using (var withMarks = engine.Open(redactedPath))
            {
                Check("a document saved with marks on it carries none",
                      withMarks.RedactionMarkCount == 0);
            }

            var applied = vm.ApplyRedactionsAsync().GetAwaiter().GetResult();
            Check("applying succeeds", applied);
            Check("the marks are gone with it", !vm.HasRedactionMarks);
            Check("undo cannot put the removed content back", !vm.CanUndo);
            Check("and the summary says what went", vm.Status.Contains("redacted", StringComparison.Ordinal));

            using (var file = File.Create(redactedPath))
                vm.SaveTo(file);

            // The point of the whole feature: the words are not in the file, by any reading
            // of it. PDFium's extraction first, then the raw bytes.
            using (var engine = new PdfiumEngine())
            using (var reopened = engine.Open(redactedPath))
            using (var page = reopened.GetPage(0))
            {
                var text = string.Join(" ", page.GetTextRuns().Select(r => r.Text));
                Check("the canary no longer extracts", !text.Contains("CANARY", StringComparison.Ordinal));
                Check("and the words beside it are still there",
                      text.Contains("KEEP", StringComparison.Ordinal));
            }
            var bytes = File.ReadAllBytes(redactedPath);
            var canary = System.Text.Encoding.ASCII.GetBytes("CANARY-42-XYZ");
            Check("the canary is not in the file's bytes either",
                  bytes.AsSpan().IndexOf(canary) < 0);
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::redaction: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }
        finally
        {
            if (File.Exists(redactedPath)) File.Delete(redactedPath);
        }

        // --- Body text editing (SDD §3.1 — F1) ---
        Console.WriteLine("body text editing:");
        var retypedPath = Path.Combine(saveDir, $"megapdf-selftest-text-{Guid.NewGuid():N}.pdf");
        try
        {
            using var vm = new DocumentViewModel(state);
            vm.Open(Path.Combine(dir, "fixture.pdf"));

            var lines = vm.LinesOn(0);
            Check("the page's body text reads as lines", lines.Count > 0);

            var line = lines.FirstOrDefault(l => l.Text.Contains("fixture", StringComparison.OrdinalIgnoreCase));
            Check("a known line is found", line is not null);

            if (line is not null)
            {
                vm.EditLine(0, line, "Retyped on a Mac");
                Check("editing marks the document dirty", vm.IsDirty);

                using (var file = File.Create(retypedPath))
                    vm.SaveTo(file);

                using var engine = new PdfiumEngine();
                using var reopened = engine.Open(retypedPath);
                using var page = reopened.GetPage(0);
                var text = string.Join(" ", page.GetTextLines().Select(l => l.Text));
                Check("the new words are in the saved file", text.Contains("Retyped on a Mac", StringComparison.Ordinal));
                Check("and the old ones are gone", !text.Contains("engine fixture", StringComparison.Ordinal));

                vm.UndoCommand.Execute(null);
                var afterUndo = string.Join(" ", vm.LinesOn(0).Select(l => l.Text));
                Check("undo puts the original text back",
                      afterUndo.Contains("fixture", StringComparison.OrdinalIgnoreCase));
            }
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::body text: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }
        finally
        {
            if (File.Exists(retypedPath)) File.Delete(retypedPath);
        }

        // --- AcroForm text fields ---
        Console.WriteLine("form text fields:");
        var filledPath = Path.Combine(saveDir, $"megapdf-selftest-form-{Guid.NewGuid():N}.pdf");
        try
        {
            using var vm = new DocumentViewModel(state);
            vm.Open(Path.Combine(dir, "formtext.pdf"));

            // formtext.pdf's "fullname" widget is (100,600)-(300,620) in PDF space
            // on a 792-tall page => 172..192 from the top.
            var inTheBox = new PdfPoint(200, 182);
            var hit = vm.HitTest(0, inTheBox);
            Check("the widget reads as a form text field", hit.Kind == PageHitKind.FormTextField);
            Check("and starts empty", hit.Field is { Value: "" });

            if (hit.Field is { } field)
            {
                vm.SetFieldValue(0, field, "Pat Adams");
                Check("filling it marks the document dirty", vm.IsDirty);
                Check("and the value is readable back",
                      vm.HitTest(0, inTheBox).Field is { Value: "Pat Adams" });

                using (var file = File.Create(filledPath))
                    vm.SaveTo(file);

                using var engine = new PdfiumEngine();
                using var reopened = engine.Open(filledPath);
                using var page = reopened.GetPage(0);
                var saved = page.GetFormFields().FirstOrDefault(f => f.Name == "fullname");
                Check("the value survived save and reopen", saved is { Value: "Pat Adams" });

                vm.UndoCommand.Execute(null);
                Check("undo empties it again",
                      vm.HitTest(0, inTheBox).Field is { Value: "" });
            }
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::form fields: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }
        finally
        {
            if (File.Exists(filledPath)) File.Delete(filledPath);
        }

        // --- Selection, move, resize, restyle, delete, flatten, mark style ---
        Console.WriteLine("adjusting what has been placed:");
        var adjustedPath = Path.Combine(saveDir, $"megapdf-selftest-adj-{Guid.NewGuid():N}.pdf");
        var coverAdjustedPath = Path.Combine(saveDir, $"megapdf-selftest-cover-{Guid.NewGuid():N}.pdf");
        try
        {
            using var vm = new DocumentViewModel(state);
            vm.Open(Path.Combine(dir, "fixture.pdf"));

            // Place a signature, then select it by clicking it.
            const int w = 40, h = 20;
            var bgra = new byte[w * h * 4];
            for (var i = 0; i < bgra.Length; i += 4)
            {
                bgra[i] = bgra[i + 1] = bgra[i + 2] = 0x20;
                bgra[i + 3] = 255;
            }
            var at = new PdfPoint(300, 400);
            vm.PlaceSignature(0, at, new SignatureBitmap(bgra, w, h), "placed");

            vm.HandlePageClick(0, at);
            Check("clicking a signature selects it rather than deleting it",
                  vm.Selection is { Kind: DocumentViewModel.SelectionKind.Signature });
            Check("and it offers move and resize", vm.Selection is { CanMove: true, CanResize: true });

            var moved = new PdfRect(120, 500, 200, 100);
            vm.CommitSelectionBounds(moved);
            Check("moving and resizing it is committed",
                  vm.Selection is { } s2 && Math.Abs(s2.Bounds.X - 120) < 0.5 && Math.Abs(s2.Bounds.Width - 200) < 0.5);

            vm.UndoCommand.Execute(null);
            Check("undo puts it back", vm.HitTest(0, at).Kind == PageHitKind.StampAnnotation);

            // Cover: select it, move/resize it exactly like a signature, then remove it
            // (#3 — the chrome used to be remove-only; a mis-drawn cover meant taking it
            // off and drawing it again from scratch).
            var coverAt = new PdfPoint(490, 110);
            vm.AddWhiteout(0, new PdfRect(450, 100, 80, 20));
            vm.HandlePageClick(0, coverAt);
            Check("clicking a cover selects it rather than deleting it",
                  vm.Selection is { Kind: DocumentViewModel.SelectionKind.Whiteout });
            Check("and now offers move and resize, not just removal",
                  vm.Selection is { CanMove: true, CanResize: true });

            var coverMoved = new PdfRect(450, 250, 140, 50);
            vm.CommitSelectionBounds(coverMoved);
            Check("moving and resizing a cover is committed",
                  vm.Selection is { Kind: DocumentViewModel.SelectionKind.Whiteout } cs
                  && Math.Abs(cs.Bounds.X - 450) < 0.5 && Math.Abs(cs.Bounds.Y - 250) < 0.5
                  && Math.Abs(cs.Bounds.Width - 140) < 0.5 && Math.Abs(cs.Bounds.Height - 50) < 0.5);

            using (var file = File.Create(coverAdjustedPath))
                vm.SaveTo(file);
            using (var coverEngine = new PdfiumEngine())
            using (var coverReopened = coverEngine.Open(coverAdjustedPath))
            using (var coverPage = coverReopened.GetPage(0))
            {
                var whiteouts = coverPage.GetWhiteouts();
                Check("the moved cover is on the page at its new bounds",
                      whiteouts.Any(wo => Math.Abs(wo.Bounds.X - 450) < 1 && Math.Abs(wo.Bounds.Y - 250) < 1
                                        && Math.Abs(wo.Bounds.Width - 140) < 1 && Math.Abs(wo.Bounds.Height - 50) < 1));
                Check("and not still at the bounds it started from",
                      !whiteouts.Any(wo => Math.Abs(wo.Bounds.X - 450) < 1 && Math.Abs(wo.Bounds.Y - 100) < 1
                                         && Math.Abs(wo.Bounds.Width - 80) < 1));
            }

            vm.UndoCommand.Execute(null);
            Check("undo puts the cover back where it started",
                  vm.HitTest(0, coverAt).Kind == PageHitKind.Whiteout);

            vm.HandlePageClick(0, coverAt);
            Check("re-selecting the cover after undo still offers move and resize",
                  vm.Selection is { Kind: DocumentViewModel.SelectionKind.Whiteout, CanMove: true, CanResize: true });
            vm.DeleteSelection();
            Check("and the ✕/Delete path still removes a cover",
                  vm.HitTest(0, coverAt).Kind == PageHitKind.None);

            // Text box: select, restyle, delete.
            vm.TextFont = StandardTextBoxFonts.Sans;
            vm.TextSize = 12;
            vm.AddTextBox(0, new PdfPoint(100, 300), "before");
            var boxes = vm.BoxesOn(0);
            var mine = boxes.FirstOrDefault(b => b.Text.Contains("before", StringComparison.Ordinal));
            Check("the added box is found", mine is not null);

            if (mine is not null)
            {
                vm.RestyleTextBox(0, mine, "after", StandardTextBoxFonts.Mono, 16);
                var restyled = vm.BoxesOn(0).FirstOrDefault(b => b.Text.Contains("after", StringComparison.Ordinal));
                Check("restyling changes the words", restyled is not null);
                Check("and records the new face", restyled?.TextBoxFont == StandardTextBoxFonts.Mono);
                Check("keeping the box's id, which is contract 4's handle",
                      restyled?.TextBoxId is { Length: > 0 });
            }

            // Mark style is honoured when ticking a drawn square.
            vm.MarkStyle = CheckMarkStyle.Check;
            Check("the mark style setting persists", vm.MarkStyle == CheckMarkStyle.Check);
            vm.HandlePageClick(0, new PdfPoint(78, 186));
            Check("a square still ticks with a non-default mark", vm.IsDirty);

            // Flatten on save bakes it in.
            vm.FlattenOnSave = true;
            using (var file = File.Create(adjustedPath))
                vm.SaveTo(file);

            using var engine = new PdfiumEngine();
            using var reopened = engine.Open(adjustedPath);
            using var page = reopened.GetPage(0);
            Check("flattening leaves no interactive stamps behind", page.GetStamps().Count == 0);
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::adjusting: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }
        finally
        {
            if (File.Exists(adjustedPath)) File.Delete(adjustedPath);
            if (File.Exists(coverAdjustedPath)) File.Delete(coverAdjustedPath);
        }

        try
        {
            if (Directory.Exists(state))
                Directory.Delete(state, recursive: true);
        }
        catch (IOException)
        {
        }

        // --- Toolbar wiring (#58) ---
        //
        // This exists because the rest of the self-test could not have caught #58.
        // Every other check drives the view model directly, so it proves the logic
        // and never touches the command -> CanExecute -> IsEnabled chain that a
        // button actually binds to. Five features worked perfectly and could not be
        // clicked.
        //
        // A missing [NotifyCanExecuteChangedFor] does not change what CanExecute
        // RETURNS — it stops CanExecuteChanged from ever being raised, so the button
        // never re-queries. Only observing the event catches it.
        Console.WriteLine("toolbar wiring:");
        try
        {
            using var vm = new DocumentViewModel(state);

            var watched = new (string Name, System.Windows.Input.ICommand Command)[]
            {
                ("Save", vm.SaveCommand), ("Print", vm.PrintCommand),
                ("Add text", vm.ToggleAddTextCommand), ("Cover", vm.ToggleWhiteoutCommand),
                ("Zoom in", vm.ZoomInCommand), ("Zoom out", vm.ZoomOutCommand),
                ("Actual size", vm.ZoomResetCommand),
                ("Fit width", vm.FitWidthCommand), ("Fit page", vm.FitPageCommand),
            };

            var notified = new HashSet<string>();
            foreach (var (name, command) in watched)
                command.CanExecuteChanged += (_, _) => notified.Add(name);

            var shrinkNotified = false;
            vm.PropertyChanged += (_, e) =>
            {
                if (e.PropertyName == nameof(DocumentViewModel.CanShrink))
                    shrinkNotified = true;
            };

            vm.Open(Path.Combine(dir, "fixture.pdf"));

            foreach (var (name, _) in watched)
                Check($"opening a document re-enables \"{name}\"", notified.Contains(name));
            Check("and re-evaluates whether Shrink is available", shrinkNotified);
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::toolbar wiring: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }

        // --- The toolbar's contextual pickers and zoom menu (#144) ---
        //
        // The pickers are on the row only while there is text to style, and choosing a
        // size with a box selected restyles that box. The view shows and hides them from
        // IsTextStyleContext, so that flag and the restyle are what is checked here.
        Console.WriteLine("toolbar pickers and zoom menu (#144):");
        try
        {
            using var vm = new DocumentViewModel(state);
            vm.Open(Path.Combine(dir, "fixture.pdf"));
            Check("the pickers are away with nothing to style", !vm.IsTextStyleContext);

            vm.ToggleAddTextCommand.Execute(null);
            Check("arming Add text brings them", vm.IsTextStyleContext);

            vm.TextFont = StandardTextBoxFonts.Sans;
            vm.TextSize = 12;
            vm.AddTextBox(0, new PdfPoint(100, 300), "picker");
            Check("placing the text puts them away again", !vm.IsTextStyleContext);

            var box = vm.BoxesOn(0).FirstOrDefault(b => b.Text.Contains("picker", StringComparison.Ordinal));
            Check("the placed box is found", box is not null);
            if (box is not null)
            {
                vm.HandlePageClick(0, new PdfPoint(box.Bounds.X + (box.Bounds.Width / 2),
                                                   box.Bounds.Y + (box.Bounds.Height / 2)));
                Check("selecting the box brings them back",
                      vm.IsTextStyleContext && vm.Selection is { Kind: DocumentViewModel.SelectionKind.TextBox });

                vm.TextSize = 18;
                var restyled = vm.BoxesOn(0).FirstOrDefault(b => b.Text.Contains("picker", StringComparison.Ordinal));
                Check("choosing a size restyles the selected box",
                      restyled is not null && Math.Abs(restyled.FontSize - 18) < 0.5);
                Check("and the box stays selected at its new size",
                      vm.Selection is { Kind: DocumentViewModel.SelectionKind.TextBox, Run: { } run } && Math.Abs(run.FontSize - 18) < 0.5);

                vm.TextFont = StandardTextBoxFonts.Mono;
                Check("choosing a face restyles it too",
                      vm.BoxesOn(0).Any(b => b.Text.Contains("picker", StringComparison.Ordinal)
                                             && b.TextBoxFont == StandardTextBoxFonts.Mono));

                vm.ClearSelection();
                Check("deselecting puts the pickers away", !vm.IsTextStyleContext);

                vm.UndoCommand.Execute(null);
                vm.UndoCommand.Execute(null);
                Check("undo takes the box back to its size and face",
                      vm.BoxesOn(0).Any(b => b.Text.Contains("picker", StringComparison.Ordinal)
                                             && Math.Abs(b.FontSize - 12) < 0.5
                                             && (b.TextBoxFont ?? StandardTextBoxFonts.Default) == StandardTextBoxFonts.Sans));
            }

            vm.SetZoomCommand.Execute(1.5);
            Check("a zoom preset applies", Math.Abs(vm.Zoom - 1.5) < 0.001);
            Check("and the zoom button reads it", vm.ZoomPercentLabel == Strings.ZoomPercent(150));
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::toolbar pickers: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }

        // --- Save As adopts the copy (#68) ---
        Console.WriteLine("save as:");
        var copyPath = Path.Combine(saveDir, $"megapdf-selftest-copy-{Guid.NewGuid():N}.pdf");
        try
        {
            using var vm = new DocumentViewModel(state);
            vm.Open(Path.Combine(dir, "fixture.pdf"));
            vm.HandlePageClick(0, new PdfPoint(78, 186));   // tick a box so the copy differs
            Check("the document is dirty before saving a copy", vm.IsDirty);

            using (var file = File.Create(copyPath))
                vm.SaveAsTo(file, copyPath, Path.GetFileName(copyPath));

            Check("saving a copy clears the dirty flag", !vm.IsDirty);
            Check("and the copy becomes the document being edited",
                  vm.DocumentPath == copyPath);
            Check("named after the copy, not the original",
                  vm.DocumentName == Path.GetFileName(copyPath));

            // The bug this guards: Shrink reopens DocumentPath, so a stale path
            // silently shrinks the file the user saved FROM rather than the one
            // they just wrote.
            using var engine = new PdfiumEngine();
            using var reopened = engine.Open(vm.DocumentPath!);
            using var page = reopened.GetPage(0);
            Check("so re-reading it finds the edit that was just saved",
                  page.GetStamps().Any(st => st.Id.StartsWith("mark:", StringComparison.Ordinal)));
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::save as: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }
        finally
        {
            if (File.Exists(copyPath)) File.Delete(copyPath);
        }

        // --- Export as Markdown, one-way (#386) ---
        //
        // The real SaveFilePickerAsync has no headless substitute, so this drives
        // DocumentViewModel.ExportMarkdownAsync directly with a stub destination — the same
        // "openDestination" shape MainWindow.SaveAsAsync hands it once the (real) picker has
        // returned a .md file — and separately checks the extension test that decides whether
        // that method is the one to call at all.
        Console.WriteLine("export as markdown (#386):");
        Check("a .md file is the Markdown export path", Views.MainWindow.IsMarkdownExportTarget("copy.md"));
        Check("  case-insensitively", Views.MainWindow.IsMarkdownExportTarget("COPY.MD"));
        Check("a .pdf file keeps the exact existing save path", !Views.MainWindow.IsMarkdownExportTarget("copy.pdf"));
        Check("  and so does a name with no extension at all", !Views.MainWindow.IsMarkdownExportTarget("copy"));

        var exportPath = Path.Combine(saveDir, $"megapdf-selftest-export-{Guid.NewGuid():N}.md");
        try
        {
            using var vm = new DocumentViewModel(state);
            vm.Open(Path.Combine(dir, "fixture.pdf"));
            var pathBefore = vm.DocumentPath;
            var nameBefore = vm.DocumentName;
            vm.HandlePageClick(0, new PdfPoint(78, 186));   // tick a box: dirty, same as the save-as check above
            Check("the document is dirty before exporting", vm.IsDirty);

            bool exported;
            using (var file = File.Create(exportPath))
                exported = vm.ExportMarkdownAsync(() => Task.FromResult<Stream>(file)).GetAwaiter().GetResult();

            Check("the export reports success", exported);
            Check("exporting does NOT clear the dirty flag — a .md can't hold the edits (#386)", vm.IsDirty);
            Check("and does NOT retarget DocumentPath onto the export", vm.DocumentPath == pathBefore);
            Check("or DocumentName", vm.DocumentName == nameBefore);
            Check("the status line says Exported, not Saved", vm.Status == Strings.ExportedFile(nameBefore));

            var written = File.ReadAllText(exportPath);
            using var engine = new PdfiumEngine();
            using var reopened = engine.Open(Path.Combine(dir, "fixture.pdf"));
            using var expected = new MemoryStream();
            reopened.WriteMarkdown(expected);
            Check("and the bytes are exactly what WriteMarkdown produces for this document",
                  written == System.Text.Encoding.UTF8.GetString(expected.ToArray()));

            // A refusal must not truncate whatever the person picked (D2's own reasoning,
            // applied to export): the destination is opened only once the bytes are built.
            File.WriteAllText(exportPath, "unrelated content, must survive a failed export");
            vm.FailExportForTest = () => throw new InvalidOperationException("export failed (self-test)");
            var opened = false;
            var failedExport = vm.ExportMarkdownAsync(() =>
            {
                opened = true;
                return Task.FromResult<Stream>(File.Create(exportPath));
            }).GetAwaiter().GetResult();
            Check("an export that fails while building the text reports it",
                  !failedExport && vm.Status == Strings.WithDetail(Strings.CouldNotExport, "export failed (self-test)"));
            Check("and never opens the destination for writing", !opened);
            Check("so a file already there is untouched",
                  File.ReadAllText(exportPath) == "unrelated content, must survive a failed export");
            Check("and the document is still dirty, unaffected by the failed export", vm.IsDirty);
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::export as markdown: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }
        finally
        {
            if (File.Exists(exportPath)) File.Delete(exportPath);
        }

        // --- Keyboard traversal (SDD §2.2, #2) ---
        //
        // The acceptance criterion is "the persona task completes keyboard-only".
        // The view half — Tab reaching the handler, the focus ring drawing — needs
        // a window. What is checkable here is the part that decides everything:
        // that traversal reaches the interactive regions in reading order and that
        // activating one does the same thing a click does.
        Console.WriteLine("keyboard traversal:");
        var kbPath = Path.Combine(saveDir, $"megapdf-selftest-kb-{Guid.NewGuid():N}.pdf");
        try
        {
            using var vm = new DocumentViewModel(state);
            vm.Open(Path.Combine(dir, "fixture.pdf"));

            Check("focus starts off the page", vm.PageFocus is null);

            vm.MoveFocus(forward: true);
            Check("Tab puts focus on something", vm.PageFocus is not null);

            // Walk until the drawn checkbox is focused. fixture.pdf has a handful of
            // regions, so a bounded walk is enough and cannot spin.
            var found = false;
            for (var i = 0; i < 40 && !found; i++)
            {
                if (vm.PageFocus?.Kind == PageHitKind.DrawnCheckbox)
                    found = true;
                else
                    vm.MoveFocus(forward: true);
            }
            Check("tabbing reaches the drawn checkbox", found);

            if (found)
            {
                Check("and it announces itself meaningfully",
                      vm.PageFocus!.Describe(false) == Strings.RegionBoxToTick);

                vm.ActivateFocus();
                Check("Enter ticks it, exactly as a click would", vm.IsDirty);

                using (var file = File.Create(kbPath))
                    vm.SaveTo(file);

                using var engine = new PdfiumEngine();
                using var reopened = engine.Open(kbPath);
                using var page = reopened.GetPage(0);
                Check("and the tick is in the saved file",
                      page.GetStamps().Any(st => st.Id.StartsWith("mark:", StringComparison.Ordinal)));
            }

            // Reverse traversal has to be the inverse, or Shift+Tab strands people.
            var before = vm.PageFocus?.RegionIndex;
            vm.MoveFocus(forward: true);
            vm.MoveFocus(forward: false);
            Check("Shift+Tab undoes a Tab", vm.PageFocus?.RegionIndex == before);

            vm.ClearPageFocus();
            Check("Escape releases the page", vm.PageFocus is null);
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::keyboard: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }
        finally
        {
            if (File.Exists(kbPath)) File.Delete(kbPath);
        }

        // --- Saving, busy state and closing (#145) ---
        //
        // D2: Save under the sandbox opened (and so truncated) the file before the verified
        // save ran, so a failed flatten or read-back left it empty. D1: closing with unsaved
        // changes deleted their journal. And a window's view model now does its engine work
        // off the UI thread, which is checked here on the thread pool.
        Console.WriteLine("saving, busy state and closing (#145):");
        var busyState = Path.Combine(Path.GetTempPath(), $"megapdf-selftest-busy-{Guid.NewGuid():N}");
        var original = Path.Combine(saveDir, $"megapdf-selftest-d2-{Guid.NewGuid():N}.pdf");
        try
        {
            File.Copy(Path.Combine(dir, "fixture.pdf"), original);
            var before = File.ReadAllBytes(original);
            var box = new PdfPoint(78, 186);

            using (var vm = new DocumentViewModel(busyState))
            {
                vm.Open(original);
                vm.HandlePageClick(0, box);
                Check("a tick makes the document dirty", vm.IsDirty);

                vm.FailSaveForTest = () => throw new InvalidOperationException("flattening failed (self-test)");
                var opened = false;
                var saved = vm.SaveThroughAsync(() =>
                {
                    opened = true;
                    return Task.FromResult<Stream>(new FileStream(original, FileMode.Create));
                }).GetAwaiter().GetResult();
                Check("a save that fails while making the bytes reports it",
                      !saved && vm.Status == Strings.WithDetail(Strings.CouldNotSave, "flattening failed (self-test)"));
                Check("and never opens the file for writing (D2)", !opened);
                Check("so the original is untouched", File.ReadAllBytes(original).AsSpan().SequenceEqual(before));
                Check("and the document is still unsaved", vm.IsDirty);

                vm.FailSaveForTest = null;
                saved = vm.SaveThroughAsync(() => Task.FromResult<Stream>(new FileStream(original, FileMode.Create)))
                          .GetAwaiter().GetResult();
                Check("the same save then writes the file", saved && !vm.IsDirty
                      && !File.ReadAllBytes(original).AsSpan().SequenceEqual(before));
                using (var engine = new PdfiumEngine())
                using (var reopened = engine.Open(original))
                using (var page = reopened.GetPage(0))
                    Check("and what it wrote reads back with the tick", page.GetStamps().Any(st => st.Id.StartsWith("mark:", StringComparison.Ordinal)));

                // #147: that save wrote, in place, the file the document is read from on demand. The
                // document moved onto a copy first, so it still reads what it was opened on: the next
                // save, in place again, serialises it from that copy and reads back right.
                vm.HandlePageClick(0, box); // untick
                saved = vm.SaveThroughAsync(() => Task.FromResult<Stream>(new FileStream(original, FileMode.Create)))
                          .GetAwaiter().GetResult();
                Check("a second save in place, over the file the document reads, works (#147)", saved && !vm.IsDirty);
                using (var engine = new PdfiumEngine())
                using (var reopened = engine.Open(original))
                using (var page = reopened.GetPage(0))
                    Check("and reads back without the tick", reopened.PageCount == 2
                          && !page.GetStamps().Any(st => st.Id.StartsWith("mark:", StringComparison.Ordinal)));
                vm.HandlePageClick(0, box); // tick again, and save, for what follows
                saved = vm.SaveThroughAsync(() => Task.FromResult<Stream>(new FileStream(original, FileMode.Create)))
                          .GetAwaiter().GetResult();
                Check("and a third", saved && !vm.IsDirty);

                vm.HandlePageClick(0, box); // untick: dirty again
                var kindBefore = vm.HitTest(0, box).Kind;
                using (vm.Busy.Begin(Strings.BusySaving))
                {
                    Check("while a save runs, Save, editing and file commands are disabled at once",
                          vm.Busy.IsBusy && !vm.SaveCommand.CanExecute(null) && !vm.CanEditContent && !vm.CanSign && !vm.IsIdle);
                    vm.HandlePageClick(0, box);
                    Check("and a click on the page is ignored", vm.HitTest(0, box).Kind == kindBefore);
                }
                Check("afterwards they are back", vm.SaveCommand.CanExecute(null) && vm.CanEditContent && vm.IsIdle);
                vm.DiscardChanges();
            }

            using (var vm = new DocumentViewModel(busyState) { RunsInBackground = true })
            {
                vm.OpenAsync(original).GetAwaiter().GetResult();
                Check("with a window, a document opens off the UI thread", vm.IsDocumentOpen && vm.Pages.Count > 0);
                vm.SearchAsync("checkbox").GetAwaiter().GetResult();
                Check("and is searched off it", vm.MatchCount > 0);

                // #252: the find screenshot pose calls the *synchronous* Search(), not
                // SearchAsync, while RunsInBackground is true (a real window is open) — the
                // same combination as above, but through the sync wrapper the capture rig and
                // the self-test both rely on to read MatchCount without a wait of its own.
                // RunSynchronously forces the scan inline (DocumentViewModel's Inline check),
                // so this must come back with the count already final and nothing left
                // running; if a future change ever made Search() genuinely return before the
                // scan settles, this is what would catch it, rather than #252 quietly
                // reappearing only on a loaded capture runner.
                vm.Search("checkbox");
                Check("and Search(), the sync wrapper the find pose uses, also finishes before returning",
                      vm.MatchCount > 0 && !vm.Busy.IsWorking);

                vm.HandlePageClick(0, box);
                vm.Busy.WhenIdleAsync().GetAwaiter().GetResult();
                Check("and a click applies its change off it", vm.IsDirty && vm.CanUndo);
            } // closed with that change unsaved, and nobody agreed to lose it

            using (var vm = new DocumentViewModel(busyState))
            {
                Check("closing with unsaved changes keeps their journal (D1)", vm.FindRecoverableSessions().Count == 1);
                vm.Open(original);
                vm.HandlePageClick(0, box);
                vm.DiscardChanges();
            } // Don't Save
            using (var vm = new DocumentViewModel(busyState))
                Check("Don't Save lets the journal go", vm.FindRecoverableSessions().Count == 0);
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::saving and busy state: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }
        finally
        {
            if (File.Exists(original)) File.Delete(original);
            try
            {
                if (Directory.Exists(busyState))
                    Directory.Delete(busyState, recursive: true);
            }
            catch (IOException)
            {
            }
        }

        // --- Redact from the keyboard (#173) ---
        //
        // Its own document: the region Tab reaches on this fixture is the whole line,
        // so a mark left on it would swallow the KEEP words the checks above rely on.
        // The Windows real-window check found this route missing there; the Mac had the
        // same gap, because Enter went through HandlePageClick, which has no Redact
        // branch and opened the line editor over the text instead.
        Console.WriteLine("redact from the keyboard (#173):");
        var keyboardState = Path.Combine(Path.GetTempPath(), $"megapdf-selftest-redactkbd-{Guid.NewGuid():N}");
        try
        {
            using var vm = new DocumentViewModel(keyboardState);
            vm.Open(Path.Combine(dir, "text-partial-run.pdf"));
            Check("the fixture opened", vm.IsDocumentOpen);

            vm.MoveFocus(forward: true);
            var focused = vm.PageFocus;
            Check($"Tab reaches a page region ({focused?.Kind})", focused is not null);

            vm.ToggleRedactCommand.Execute(null);
            Check("Redact arms", vm.IsRedactMode);
            vm.ActivateFocus();
            Check($"Enter on it marks it ({vm.RedactionMarkCount} mark)", vm.RedactionMarkCount == 1);
            Check("  and marking leaves the tool, as a drag does", !vm.IsRedactMode);
            Check("  and nothing has been removed: a mark is not a change",
                  DocumentSaysCanary(vm, Path.Combine(Path.GetTempPath(),
                      $"megapdf-selftest-redactkbd-{Guid.NewGuid():N}.pdf")));

            // And off again, because nothing is written until a save is confirmed.
            var centre = new PdfPoint(focused!.Bounds.X + (focused.Bounds.Width / 2),
                                      focused.Bounds.Y + (focused.Bounds.Height / 2));
            Check("the mark selects", vm.SelectRedactionMarkAt(focused.PageIndex, centre));
            Check("  and comes off again", vm.RemoveSelectedRedactionMark() && vm.RedactionMarkCount == 0);
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::redact from the keyboard: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }
        finally
        {
            try
            {
                if (Directory.Exists(keyboardState))
                    Directory.Delete(keyboardState, recursive: true);
            }
            catch (IOException)
            {
            }
        }

        // --- The mark lifecycle: undo, clear, and scope (#329) ---
        //
        // The phones had this and the desktops did not: every check above marks and then
        // applies, so none of them could see that one gesture is one press of Undo, that
        // Undo takes the mark off the core rather than only off the screen, that clearing
        // every mark is one step rather than one per mark, or that a mark never makes the
        // document look unsaved. All of them are invisible in the file, which is exactly
        // why they are checked here instead of by eye.
        Console.WriteLine("redaction mark lifecycle (#329):");
        var markState = Path.Combine(Path.GetTempPath(), $"megapdf-selftest-marks-{Guid.NewGuid():N}");
        try
        {
            using var vm = new DocumentViewModel(markState);
            vm.Open(Path.Combine(dir, "text-partial-run.pdf"));
            Check("the fixture opened", vm.IsDocumentOpen);

            // The canary sits in the middle of the line — the same drag the redaction
            // section above makes.
            var centre = new PdfPoint(195, 86);
            vm.ToggleRedactCommand.Execute(null);
            vm.AddRedactionMark(0, new PdfRect(120, 74, 150, 24));
            var gesture = vm.RedactionMarkCount;
            Check($"a drag leaves a mark ({gesture})", gesture > 0);
            Check("  and leaves the tool, as it does for a person", !vm.IsRedactMode);
            Check("the mark is an undo step", vm.CanUndo);
            Check("but the document is not dirty: a mark is not a change", !vm.IsDirty);

            Check("the mark selects where it was drawn", vm.SelectRedactionMarkAt(0, centre));
            var marked = vm.Selection!.Bounds;

            vm.UndoCommand.Execute(null);
            Check("Undo takes the mark off the core", vm.RedactionMarkCount == 0 && !vm.HasRedactionMarks);
            Check("  without dirtying the document either", !vm.IsDirty);
            Check("  and the chrome lets go of a mark that is gone", vm.Selection is null);

            vm.RedoCommand.Execute(null);
            Check("Redo puts it back", vm.RedactionMarkCount == gesture);
            Check("  in the same place", vm.SelectRedactionMarkAt(0, centre)
                                        && SameRect(vm.Selection!.Bounds, marked));

            // Dragging one is a move like any other, and it costs nothing: still unwritten.
            var moved = new PdfRect(marked.X + 40, marked.Y + 25, marked.Width, marked.Height);
            vm.CommitSelectionBounds(moved);
            Check("a mark can be dragged", vm.RedactionMarkCount == gesture && !vm.IsDirty);
            Check("  and its chrome follows the core",
                  vm.Selection is not null && SameRect(vm.Selection!.Bounds, moved));

            vm.UndoCommand.Execute(null);
            Check("Undo takes the drag back", vm.SelectRedactionMarkAt(0, centre)
                                            && SameRect(vm.Selection!.Bounds, marked));

            // A corner drags its edges on their own (#329): an area is what the person is
            // deciding to cover, so a mark is not held to the shape it was drawn with.
            var resized = new PdfRect(marked.X, marked.Y, marked.Width * 2, marked.Height + 30);
            vm.CommitSelectionBounds(resized);
            Check("a mark resizes without keeping its shape",
                  vm.RedactionMarkCount == gesture
                  && vm.Selection is not null && SameRect(vm.Selection!.Bounds, resized));
            vm.UndoCommand.Execute(null);
            Check("  and that is undoable too", vm.SelectRedactionMarkAt(0, centre)
                                               && SameRect(vm.Selection!.Bounds, marked));

            // ✕ and Delete go through the one removal path (#329), and Undo puts the mark
            // back — under a fresh id, which is why a chrome must not keep the old one.
            Check("the mark is selected", vm.SelectRedactionMarkAt(0, centre));
            Check("Delete takes it off", vm.RemoveSelectedRedactionMark()
                                        && vm.RedactionMarkCount == gesture - 1);
            Check("  and the selection went with it", vm.Selection is null);
            vm.UndoCommand.Execute(null);
            Check("Undo puts it back", vm.RedactionMarkCount == gesture);
            Check("  with no chrome left holding the id it had", vm.Selection is null);

            // Clearing every mark is one action, not one per mark and not one per page.
            vm.ToggleRedactCommand.Execute(null);
            vm.AddRedactionMark(0, new PdfRect(120, 36, 150, 22));
            var both = vm.RedactionMarkCount;
            Check($"a second gesture adds more ({both})", both > gesture);
            Check("Clear all marks is live while there are marks",
                  vm.ClearRedactionMarksCommand.CanExecute(null));

            vm.ClearRedactionMarksCommand.Execute(null);
            Check("Clear all marks empties the core", vm.RedactionMarkCount == 0 && !vm.HasRedactionMarks);
            Check("  without dirtying the document", !vm.IsDirty);
            Check("  and the chrome lets go with it", vm.Selection is null);

            vm.UndoCommand.Execute(null);
            Check("one Undo brings every one of them back", vm.RedactionMarkCount == both);

            // And a mark belongs to the document that carries it (#329): the next document
            // starts clean, whatever the last one had marked — and the tool that marks does
            // not come over with it.
            vm.ToggleRedactCommand.Execute(null);
            vm.Open(Path.Combine(dir, "fixture.pdf"));
            Check("another document carries none of them",
                  vm.RedactionMarkCount == 0 && !vm.HasRedactionMarks);
            Check("  and the tool is not left armed over it", !vm.IsRedactMode);
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::redaction mark lifecycle: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }
        finally
        {
            try
            {
                if (Directory.Exists(markState))
                    Directory.Delete(markState, recursive: true);
            }
            catch (IOException)
            {
            }
        }

        // --- The toolbar menus, opened in a window (#144) ---
        //
        // Every check above drives the view model; none of them could see that More
        // and the zoom level's menu popped up as an empty sliver on a real Mac, with
        // every command still perfectly executable. This one clicks the buttons in a
        // real window on the headless platform and asks the menu that appeared what
        // it is showing, and how big it is. Last, because it starts that platform.
        Console.WriteLine("toolbar menus, opened in a window (#144):");
        try
        {
            CheckToolbarMenus(dir, state, Check);
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::toolbar menus: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }

        // --- Zoom anchoring, in one window (#528) ---
        //
        // Every zoom entry point used to grow the page from PageScroller's own
        // origin, so whatever you were looking at slid out from under the pointer,
        // the pinch or the click that asked for the zoom. This drives the menu's
        // zoom-in, a Ctrl+wheel notch and a synthesised trackpad-magnify event and
        // asserts, independently of MainWindow.Zoom.cs's own arithmetic, that the
        // content under the anchor each one used is still there afterwards.
        Console.WriteLine("zoom anchoring (#528):");
        try
        {
            CheckZoomAnchor(dir, state, Check);
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::zoom anchoring: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }

        // --- Closing while a render is outstanding (#536) ---
        //
        // Right after zoom anchoring, because that is the check that first made this
        // reproducible — five zoom steps in a row, each queuing a raster, then a
        // close — and the one whose PumpUntil wait used to hide it. The rule is the
        // engine's: a document cannot close while any page handle it handed out is
        // still in use.
        Console.WriteLine("closing while a render is outstanding (#536):");
        try
        {
            CheckCloseDuringRender(dir, state, Check);
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::close during render: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }

        // --- Tabs, in one window (#348 phase 1) ---
        //
        // Every check above (bar this file) drives a single document through a single
        // window. This is new behaviour none of them could exercise: two tabs open
        // at once, each with its own zoom, undo stack and dirty flag, switching
        // between them, closing one and finding the other untouched.
        Console.WriteLine("tabs, in one window (#348):");
        try
        {
            CheckTabs(dir, state, Check);
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::tabs: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }

        // --- The window with no tab (#412) ---
        //
        // The one state the tab checks above never look at: before the first tab and
        // after the last. Open must be enabled there, and the status line must say so.
        Console.WriteLine("the window with no tab (#412):");
        try
        {
            CheckEmptyWindow(dir, state, Check);
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::empty window: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }

        // --- The status line, spoken (#727) and whole (#816) ---
        Console.WriteLine("the status line is spoken (#727):");
        try
        {
            CheckStatusIsSpoken(dir, state, Check);
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::status line: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }

        // --- Quitting with more than one window open (#145 D1, #348 plan §5.6) ---
        //
        // App.axaml.cs's ShutdownRequested asks every window in turn; a Cancel on a later
        // window must not leave an earlier, already-confirmed window stuck that way forever.
        Console.WriteLine("quitting with more than one window open (#145 D1):");
        try
        {
            CheckMultiWindowQuitConfirmation(dir, state, Check);
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::multi-window quit: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }

        // --- Several files handed over at once (#348 phase 2) ---
        //
        // What a multi-select Finder "Open" or "Open With" delivers through a single
        // Activated call, and what the Linux single-instance socket delivers from one
        // connection: more than one path, routed through window.OpenFromSystem for
        // each, with nothing awaited in between. CheckTabs above only ever opens one
        // document at a time, so it could not see the race this catches.
        Console.WriteLine("several files handed over at once (#348 phase 2):");
        try
        {
            CheckMultiFileOpen(dir, state, Check);
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::multi-file open: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }

        // --- The window title follows the active tab on every route (#399) ---
        //
        // A tab is added, and made active, before its document has loaded, so the
        // title read at that moment is the empty one — and nothing forwarded the
        // active tab's later change. Every external open left "MegaPDF" in the title
        // bar until the next tab click; so did an edit's dirty bullet.
        Console.WriteLine("the window title follows the active tab (#399):");
        try
        {
            CheckWindowTitle(dir, state, Check);
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::window title: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }

        // --- The same file handed over twice, mid-load (#398) ---
        //
        // What a directly-launched macOS binary gets: its argv files once from the
        // app's own command-line routing and again from AppKit as open-file events,
        // the second landing while the first's load is still running. The
        // find-or-activate dedupe read DocumentPath, which is not set until the load
        // has finished, so it missed the tab already opening the file.
        Console.WriteLine("the same file handed over twice, mid-load (#398):");
        try
        {
            CheckDuplicateHandover(dir, state, Check);
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::duplicate hand-over: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }

        // --- Linux single-instance socket (#348 phase 2) ---
        //
        // The routing half only — Platform.SingleInstance.RoutePaths, exercised the
        // way App.axaml.cs wires it, without a second real OS process: this machine
        // may not even be Linux (the self-test runs on every platform), and the
        // socket mechanics themselves (bind, listen, connect, the newline protocol)
        // are exercised for real by tools/linux/check-single-instance.sh, which does
        // launch a second process.
        Console.WriteLine("Linux single-instance routing (#348 phase 2):");
        try
        {
            CheckSingleInstanceRouting(dir, state, Check);
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::single-instance routing: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }

        // --- Launching the binary with files on the command line (#398, #399) ---
        //
        // The one check in this file that starts a second, real process: on macOS,
        // AppKit hands a directly-launched binary's argv files over a second time, as
        // open-file events, on top of the app's own command-line routing — and only a
        // real NSApplication does that, so no headless harness can see it. The child
        // runs --open-check with two fixtures and reports its tabs and title.
        Console.WriteLine("launching the binary with files on the command line (#398, #399):");
        try
        {
            CheckLaunchWithArguments(dir, Check);
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::launch with arguments: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }

        // --- Switching tabs mid-gesture (#348 §2b/§4) ---
        //
        // The pages area, find bar and in-place editor are one shared control set
        // driven by whichever tab is Active, not a persistent DocumentView per tab.
        // The plan's own worry about that shape is exactly this: a gesture that is
        // "in progress" across more than one input event — an open text editor, a
        // whiteout/redaction drag mid-rubber-band, an unsettled find debounce — has
        // nowhere of its own to live when the active tab changes out from under it.
        // Each of these switches the active tab mid-gesture and checks that the
        // gesture is cleanly cancelled against the document it actually belongs to,
        // never silently committed or applied to whichever tab is active by the
        // time it resolves.
        Console.WriteLine("filling a form from the keyboard (#709, #712):");
        try
        {
            CheckFormFlow(dir, state, Check);
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::form flow: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }

        Console.WriteLine("the page after a redaction (#923):");
        try
        {
            CheckRedactionRedraw(dir, state, Check);
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::redaction redraw: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }

        Console.WriteLine("selecting text and copying it (#710):");
        try
        {
            CheckTextSelection(dir, state, Check);
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::text selection: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }

        Console.WriteLine("switching tabs mid-gesture (#348):");
        try
        {
            CheckTabTransitionSafety(dir, state, Check);
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::tab transitions: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }

        // --- A password prompt surviving a tab switch mid-load (#348) ---
        //
        // Not a view-only gesture like the ones above — DocumentViewModel.OpenAsync's own
        // async race, independent of which tab is active when it resolves. Fable's PR #351
        // review found the catch filter that starts the password prompt read a field this
        // window only wires up for the active tab, so a switch mid-load could unsubscribe it
        // before the filter ran and silently close the tab instead of asking.
        Console.WriteLine("a password prompt surviving a tab switch mid-load (#348):");
        try
        {
            CheckPasswordPromptAcrossTabSwitch(dir, state, Check);
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::password prompt across tab switch: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }

        // --- A tab moved into a window of its own (#711, Linux's shape) ---
        //
        // Move Tab to New Window and a drag off the strip: the same document object goes,
        // with its edit, its undo, its zoom, its scroll position and its file handle; both
        // windows go on drawing; external opens with two windows go where they should; and
        // the window left behind closes once its last tab has gone.
        Console.WriteLine("a tab moved into a window of its own (#711):");
        try
        {
            CheckMoveTabToNewWindow(dir, state, Check);
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::move tab to new window: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }

        // --- One document per window, the Mac's shape (#711) ---
        //
        // The shell the Mac now builds: a second document goes to a window of its own (which
        // AppKit then tabs — that half needs a real Mac, --window-tabs-check), the in-window
        // strip never shows, and closing, quitting and crash recovery all work window by
        // window. Headless here, so it runs on every desktop's CI.
        Console.WriteLine("one document per window, the Mac's shape (#711):");
        try
        {
            CheckOneDocumentPerWindow(dir, state, Check);
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::one document per window: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }

        // --- The window at its declared minimum (#237) ---
        //
        // 480×360 is a size the app offers, so it is a size the app has to draw. It
        // did not: the find bar ran off the right edge and the empty state ran under
        // the status line. Checked in all three languages, in a real window, because
        // the words are what decides whether the row fits.
        Console.WriteLine("the window at its 480x360 minimum (#237):");
        try
        {
            CheckMinimumWindow(dir, state, Check);
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::minimum window: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }

        // --- Recent documents say where each file lives (#165) ---
        //
        // Every row, not only the rows whose names clash: files from one template or
        // one scanner share a name, and a list that added the folder only sometimes
        // would rearrange itself as entries came and went. The rule that has to hold
        // whatever the folders are called is that a row's second line is a place, in
        // display names, and never a path.
        Console.WriteLine("recent documents (#165):");
        var recentsState = Path.Combine(Path.GetTempPath(), $"megapdf-selftest-recents-{Guid.NewGuid():N}");
        var recentsRoot = Path.Combine(Path.GetTempPath(), $"megapdf-selftest-recentfiles-{Guid.NewGuid():N}");
        try
        {
            // Two files of one name in sibling folders, and a third somewhere else.
            var paths = new[]
            {
                Path.Combine(recentsRoot, "Clients", "Smith", "agreement.pdf"),
                Path.Combine(recentsRoot, "Clients", "Jones", "agreement.pdf"),
                Path.Combine(recentsRoot, "Scans", "receipt.pdf"),
            };
            foreach (var path in paths)
            {
                Directory.CreateDirectory(Path.GetDirectoryName(path)!);
                File.Copy(Path.Combine(dir, "fixture.pdf"), path, overwrite: true);
            }

            using var shell = new ShellViewModel(recentsState);
            foreach (var path in paths)
                shell.RememberRecent(path, null);

            var rows = shell.Recents.ToList();
            Check($"every recent is listed ({rows.Count})", rows.Count == paths.Length);
            Check("and every one of them says where it lives",
                  rows.All(r => r.HasLocation));
            foreach (var row in rows)
                Console.WriteLine($"    {row.Name} — {row.Location}");

            // The whole point of the issue: the two agreements are told apart.
            var agreements = rows.Where(r => r.Name.StartsWith("agreement", StringComparison.Ordinal)).ToList();
            Check($"the two files called {agreements.FirstOrDefault()?.Name} have different locations",
                  agreements.Count == 2 && agreements[0].Location != agreements[1].Location);
            Check("  and the folder that separates them is in both lines",
                  agreements.Any(r => r.Location?.Contains("Smith", StringComparison.Ordinal) == true)
                  && agreements.Any(r => r.Location?.Contains("Jones", StringComparison.Ordinal) == true));

            // No paths anywhere a person can see them (#162 is what happens when there are).
            Check("no location is a path",
                  rows.All(r => r.Location?.Contains('/') != true && r.Location?.Contains('\\') != true));
            Check("and the help tag is the location in full, not the path either",
                  rows.All(r => r.Tip.Contains('/') != true && r.Tip != r.Path));
            Check("a screen reader hears the name and the place",
                  rows.All(r => r.AccessibleName.Contains(r.Name, StringComparison.Ordinal)
                                && r.AccessibleName.Contains(r.Location!.Split(" \u203a ")[^1], StringComparison.Ordinal)));
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::recent documents: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }
        finally
        {
            foreach (var path in new[] { recentsState, recentsRoot })
            {
                try
                {
                    if (Directory.Exists(path))
                        Directory.Delete(path, recursive: true);
                }
                catch (IOException)
                {
                }
            }
        }

        // --- About MegaPDF and the third-party notices (#176) ---
        //
        // The Mac shipped with Avalonia's "About Avalonia" in the first slot of the
        // first menu and no notices file anywhere in the bundle. The notices half is a
        // licence obligation, so it is checked here as well as by
        // tools/audit_macos_components.py at build time: this one proves the window
        // actually shows what the bundle carries, which the build check cannot.
        Console.WriteLine("About MegaPDF and its third-party notices (#176):");
        try
        {
            CheckAboutWindow(dir, state, Check);
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::About window: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }

        // --- Linux's own route to About and the third-party notices (#571) ---
        //
        // CheckAboutWindow above proves the window and the notices it leads to are
        // correct; it does not prove a Linux person can ever get there. It drives the
        // application menu's logical NativeMenu object directly — built on every
        // platform, so the headless check above passes on Linux CI too — but nothing
        // hosts that menu on screen off macOS (the same reason BindLinuxWindowShortcuts
        // exists for Close and Quit, #158). Before this fix there was no toolbar button,
        // More entry or key binding that reached either window on Linux at all: a person
        // could not find their version number, which is the first thing the support page
        // (#418) asks for, and had no way to read the third-party licences the app ships.
        //
        // Linux only, and not because the check is awkward elsewhere: the route itself is
        // Linux-only, added to More because the Mac already has it in the application
        // menu (CheckAboutWindow's own first assertion). Keeping the block inside the
        // same guard as the Close/Quit checks is what leaves the Mac's run exactly as
        // many checks as before.
        if (OperatingSystem.IsLinux())
        {
            Console.WriteLine("Linux's own route to About and the third-party notices (#571):");
            try
            {
                CheckLinuxAboutRoute(dir, state, Check);
            }
            catch (Exception ex)
            {
                Console.Error.WriteLine($"::error::Linux About route: {ex.GetType().Name}: {ex.Message}");
                failures++;
            }
        }

        // --- Reading mode (#505 tier 1, #511 tier 2) ---
        //
        // Every Windows defect in 2.2 that CI missed was found by hand afterwards, so
        // this one is checked where it lives: in a real window on the headless
        // platform, driving the menu items and the keys rather than the flags behind
        // them. Three things in particular are assertions and not assumptions —
        // that hidden chrome leaves the *tab order* and not merely the screen, that
        // Escape steps back exactly one level in the right order, and that the page
        // colours reach the engine — because each is a rule a later change can break
        // while everything still looks right.
        Console.WriteLine("reading mode (#505, #511):");
        try
        {
            CheckReadingMode(dir, Check);
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::reading mode: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }

        // --- a launch with a file, after a crash (#145, #153) ---
        //
        // The order these two happen in is the whole bug, and it is not visible to any
        // view-model check: the window is what sequences them. Opening the launched file
        // first meant the recovery offer never appeared — and when that file was the
        // crashed document, opening it began a new journal session over its own journal,
        // which truncates. The edits went for good. Driven in a real window on the
        // headless platform, with the two dialogs answered rather than shown.
        Console.WriteLine("a launch with a file, after a crash (#145, #153):");
        try
        {
            CheckLaunchAfterCrash(dir, Check);
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::launch after a crash: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }

        // --- the print portal's request path (#158) ---
        //
        // A Flatpak build prints by handing the desktop a file descriptor and
        // then listening for one signal, on a path it has to *predict*: the
        // sender's unique name with the colon dropped and the dots turned into
        // underscores, then the token. Predict it wrong and the print appears
        // to hang for ever, which is the least debuggable failure in the whole
        // route — and it needs no bus to check.
        if (OperatingSystem.IsLinux())
        {
            Console.WriteLine("The print portal's request path (#158):");
            Check("a unique name becomes a path element",
                  Platform.PortalPrinter.RequestPath(":1.10", "megapdf_abc")
                  == "/org/freedesktop/portal/desktop/request/1_10/megapdf_abc");
            Check("  every dot, not just the first",
                  Platform.PortalPrinter.RequestPath(":1.2.3", "t")
                  == "/org/freedesktop/portal/desktop/request/1_2_3/t");
            Check("  and a name that arrives without its colon is left alone",
                  Platform.PortalPrinter.RequestPath("1.10", "t")
                  == "/org/freedesktop/portal/desktop/request/1_10/t");
        }

        // --- Close and Quit from the keyboard, on Linux (#158) ---
        //
        // Linux only, and not because the check is awkward elsewhere: the bindings
        // themselves are Linux-only, because macOS answers ⌘W and ⌘Q through its real
        // menu bar and Windows has neither convention. Keeping the block inside the
        // same guard is what leaves the Mac's run exactly as many checks as before.
        if (OperatingSystem.IsLinux())
        {
            Console.WriteLine("Close and Quit from the keyboard (#158):");
            try
            {
                CheckLinuxCloseAndQuit(dir, state, Check);
            }
            catch (Exception ex)
            {
                Console.Error.WriteLine($"::error::Close and Quit: {ex.GetType().Name}: {ex.Message}");
                failures++;
            }
        }

        // --- page tools (#174) ---
        //
        // Rotate, delete, reorder, insert, combine and extract, driven through the real view
        // model. Three things here are assertions rather than assumptions, because each is a
        // rule a later change can break while the window still looks right:
        //
        //   1. Undo of a delete puts back the *page*, not a blank one — checked by hit-testing
        //      the restored page's drawn checkbox, which only the original page has.
        //   2. The app's own index-keyed state follows the renumbering (contract 10 says this
        //      is the app's job): the page list, the page sizes, the search hits, the strip's
        //      selection and the page indicator.
        //   3. The engine's two deliberate refusals reach the person as sentences that say
        //      what happened, not as "the change failed".
        Console.WriteLine("page tools (#174):");
        try
        {
            CheckPageTools(dir, saveDir, state, Check);
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::page tools: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }

        // --- progress, stopping long work, and what a page tool reports (#145 P2) ---
        //
        // Which operations are actually slow was measured, not guessed, against the synthetic
        // large fixtures tools/gen_large_fixtures.py builds (no corpus document is involved).
        // Worst cases, on a warm NVMe container:
        //
        //   shrink                        39.7 s   2.5 GB / 1,000 pictures   (12.5 s at 1 GB)
        //   combine (import 10,000 pages)  4.8 s
        //   the page strip's first 40 thumbnails
        //                                  2.6 s   280 MB scan  (already drawn one at a time,
        //                                                        off the UI thread: unchanged)
        //   save, full rewrite             1.4 s   2.5 GB
        //   extract 500 pages              1.35 s  → 1.3 GB out
        //   search                         1.27 s  2,000 text-heavy pages
        //   delete 200 pages               0.33 s  2.5 GB   ← under the indicator's own 0.5 s
        //   rotate 200 pages / open / render / page check / insert
        //                                 ≤ 0.13 s
        //
        // So: shrink and search count themselves and can be stopped; extract can be stopped but
        // has no count to give (one engine call); save is left alone — it already reports its two
        // stages and has no honest denominator, and a half-saved file is not a thing to leave
        // behind; combine is not stoppable because it is one FPDF_ImportPagesByIndex with no
        // interior at which a flag could be read; rotate, delete, move and insert finish inside
        // the 0.5 s before anything is drawn at all.
        //
        // And the defect this section exists for: every page tool reported *nowhere*.
        Console.WriteLine("progress, stopping long work, and what a page tool reports (#145):");
        try
        {
            CheckProgressAndCancel(dir, saveDir, state, Check);
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::progress and cancel: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }

        Console.WriteLine("Find on scanned pages (#676):");
        try
        {
            ScanSearchCheck.Run(dir, () => WatchableDocument(state), Check);
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::scan search: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }

        Console.WriteLine("the busy strip's bar, count and Stop, in a real window (#145):");
        try
        {
            CheckBusyStripControls(dir, Check);
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::busy strip controls: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }

        Console.WriteLine("a dead digital signature, and the choice to remove it (#576):");
        try
        {
            CheckDeadSignature(dir, saveDir, state, Check);
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::dead signature: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }

        Console.WriteLine("the signed-save question, in a real window (#576):");
        try
        {
            CheckSignedSaveQuestion(dir, state, Check);
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::signed-save question: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }

        Console.WriteLine("the undo-history question, in a real window (#633):");
        try
        {
            CheckUndoLossQuestion(dir, state, Check);
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"::error::undo-history question: {ex.GetType().Name}: {ex.Message}");
            failures++;
        }

        Console.WriteLine(failures == 0 ? "self-test: PASS" : $"::error::self-test: {failures} check(s) failed");
        return failures == 0 ? 0 : 1;
    }

    /// <summary>
    /// #576, the view-model and engine half: what a document says about its own signature,
    /// and what becomes of a save that was asked to leave it out.
    ///
    /// The defect this exists for is that MegaPDF's own saved output still reported as
    /// signed — measured at 98 of 98 rewritten documents in #476 §5a — so reopening a file
    /// MegaPDF wrote warned about a signature it had already destroyed. The strongest check
    /// here is therefore not that the removal happened but that the SAVED FILE, reopened
    /// through a fresh engine open the way the app opens any file, reports no signature.
    /// Its twin matters as much: a save that was not asked to remove anything must behave
    /// exactly as it did before, signature and all.
    ///
    /// Fixtures from tools/gen_signature_fixtures.py: signed-reason.pdf (a signing date and
    /// a signer's reason, the shape 33 of 33 of #476's real documents have) and
    /// signature-field-unsigned.pdf (a /FT /Sig field with no signature in it — the false
    /// positive #476 §5b measured, where the app warned about a signature that does not
    /// exist).
    /// </summary>
    private static void CheckDeadSignature(string dir, string saveDir, string state, Action<string, bool> check)
    {
        var reasonPath = Path.Combine(dir, "signed-reason.pdf");
        var unsignedFieldPath = Path.Combine(dir, "signature-field-unsigned.pdf");
        if (!File.Exists(reasonPath) || !File.Exists(unsignedFieldPath))
        {
            check("signed-reason.pdf and signature-field-unsigned.pdf are in the fixtures dir "
                  + "-- run tools/gen_signature_fixtures.py against it too", false);
            return;
        }

        // 1. The false positive: a signature field is not a signature.
        using (var fieldOnly = new DocumentViewModel(state))
        {
            fieldOnly.Open(unsignedFieldPath);
            check("a signature field with no signature in it opens", fieldOnly.IsDocumentOpen);
            check("  and does NOT report as signed", !fieldOnly.IsSigned);
            check("  and does NOT report as certified", !fieldOnly.IsSignedCertification);
            check("  and names no signature", fieldOnly.DigitalSignatures.Count == 0);
            check("  so there is nothing to remove", !fieldOnly.RemoveDigitalSignatures());
            check("  and the attempt leaves the document alone",
                  fieldOnly.IsDocumentOpen && !fieldOnly.IsDirty);
        }

        // 2. Naming the signature: the date it records and the reason its signer gave.
        //    Both are present on 33 of 33 of #476's real signed documents.
        using (var signed = new DocumentViewModel(state))
        {
            signed.Open(reasonPath);
            check("a signed document names its signature", signed.DigitalSignatures.Count == 1);
            var signature = signed.DigitalSignatures[0];
            check($"  the signing date is the one the document records ({signature.SignedOn})",
                  signature.SignedOn is { Year: 2026, Month: 3, Day: 4 });
            // The signer's own stated offset, not converted: a signature says when its
            // signer thought they signed, and -04:00 is part of that statement. A
            // conversion to this machine's zone would move the date on a UTC runner.
            check($"  kept at the signer's own stated offset ({signature.SignedOn?.Offset})",
                  signature.SignedOn?.Offset == TimeSpan.FromHours(-4));
            check("  the signer's reason is read back as written",
                  signature.Reason?.StartsWith("Example Corporation attests", StringComparison.Ordinal) == true);
            check($"  and it is as long as a real one ({signature.Reason?.Length} characters)",
                  signature.Reason?.Length > 80);
            check("  an approval signature is not a certification one", !signature.IsCertification);
            check("  so there is something to name the signature by", signature.HasDetail);
        }

        // A certification signature, and one that records no reason: the other fixture
        // shapes the question's wording has to cope with.
        using (var certified = new DocumentViewModel(state))
        {
            certified.Open(Path.Combine(dir, "signed-certified.pdf"));
            check("a certification signature reports itself as one",
                  certified.DigitalSignatures is [{ IsCertification: true }]);
        }
        using (var approval = new DocumentViewModel(state))
        {
            approval.Open(Path.Combine(dir, "signed-approval.pdf"));
            check("a signature with no reason still names its date",
                  approval.DigitalSignatures is [{ Reason: null, SignedOn: not null }]);
        }

        // 3. The heart of #576: removing it, and the file that is then written.
        var removedPath = Path.Combine(saveDir, $"megapdf-selftest-sig-removed-{Guid.NewGuid():N}.pdf");
        var keptPath = Path.Combine(saveDir, $"megapdf-selftest-sig-kept-{Guid.NewGuid():N}.pdf");
        try
        {
            using (var vm = new DocumentViewModel(state))
            {
                vm.Open(reasonPath);
                check("removing the signature says it removed one", vm.RemoveDigitalSignatures());
                check("  the open document no longer reports as signed", !vm.IsSigned);
                check("  and names no signature", vm.DigitalSignatures.Count == 0);
                // The open document now genuinely differs from its file, and saying so is
                // worth more than the removal usually being followed straight away by a save.
                check("  the document is marked changed, because it now differs from its file", vm.IsDirty);
                check("  removing again removes nothing", !vm.RemoveDigitalSignatures());
                using (var file = File.Create(removedPath))
                    vm.SaveAsTo(file, removedPath, Path.GetFileName(removedPath));
            }
            check("the saved file exists", new FileInfo(removedPath).Length > 0);
            using (var reopened = new DocumentViewModel(state))
            {
                reopened.Open(removedPath);
                check("  it opens", reopened.IsDocumentOpen);
                check("  it keeps its page", reopened.Pages.Count == 1);
                // #576 itself: before this, our own output still counted the signature we
                // had destroyed, so this reopen warned about it all over again.
                check("  and it does NOT report as signed", !reopened.IsSigned);
                check("  nor as certified", !reopened.IsSignedCertification);
                check("  and names no signature", reopened.DigitalSignatures.Count == 0);
            }

            // The twin: a save nobody asked to remove anything keeps the signature, exactly
            // as it did before #576. This is the check that would catch a removal creeping
            // into the save path itself, which is the one thing #576 decided against.
            using (var vm = new DocumentViewModel(state))
            {
                vm.Open(reasonPath);
                using var file = File.Create(keptPath);
                vm.SaveAsTo(file, keptPath, Path.GetFileName(keptPath));
            }
            using (var reopened = new DocumentViewModel(state))
            {
                reopened.Open(keptPath);
                check("a save that was not asked to remove the signature keeps it", reopened.IsSigned);
                check("  and the kept signature still names itself",
                      reopened.DigitalSignatures is [{ SignedOn: not null }]);
            }
        }
        finally
        {
            if (File.Exists(removedPath)) File.Delete(removedPath);
            if (File.Exists(keptPath)) File.Delete(keptPath);
        }
    }

    /// <summary>
    /// #576, the question itself, in a real window on the headless platform — the half that
    /// can be silently wrong while every view-model check above still passes (#412's
    /// lesson). What is proved here is what the person would have read, not only what
    /// happened next: a dialog whose whole job is to explain can lose its explanation
    /// without any behaviour changing.
    ///
    /// Dave's shape (#576, 2026-10-01): the three buttons #481 shipped stay exactly as they
    /// are and the removal is a tick in the body, because a button would be a different
    /// destination competing with the two already there while a tick modifies the
    /// destination already chosen. The tick is ticked by default — by the time it matters
    /// the save has already ended the signature (#476, 33 of 33, with no edit at all), so
    /// it chooses between a file that admits it is unsigned and a file that goes on
    /// claiming a signature it cannot support.
    /// </summary>
    private static void CheckSignedSaveQuestion(string dir, string state, Action<string, bool> check)
    {
        EnsureHeadlessPlatform();

        var reasonPath = Path.Combine(dir, "signed-reason.pdf");
        var certifiedPath = Path.Combine(dir, "signed-certified.pdf");
        var plainPath = Path.Combine(dir, "fixture.pdf");

        // A window per scenario, as CheckLinuxCloseAndQuit does: closing one disposes its
        // view model, so none can be reused.
        (ShellViewModel Shell, DocumentViewModel Vm, Views.MainWindow Window) Open(string path)
        {
            var shell = new ShellViewModel(state);
            var vm = shell.CreateDocument();
            vm.Open(path);
            shell.AddTab(vm);
            var window = new Views.MainWindow { DataContext = shell, Width = 1280, Height = 800 };
            window.SkipRecoveryOffer = true;
            window.Show();
            MenuProbe.Pump();
            return (shell, vm, window);
        }

        // 1. Saving a signed document puts the question, and the question says what it has
        //    to say. Every assertion here is on the text the person would have read.
        {
            var (shell, vm, window) = Open(reasonPath);
            Views.MainWindow.SignedSaveQuestion? asked = null;
            window.AnswerSignedSaveForTest = question =>
            {
                asked = question;
                return new Views.MainWindow.SignedSaveAnswer(
                    Views.ConfirmSignedSaveWindow.Decision.Cancel, RemoveSignature: false);
            };
            vm.SaveCommand.Execute(null);
            PumpUntil(() => window.SignedSaveAsked > 0, TimeSpan.FromSeconds(5));
            MenuProbe.Pump();
            check($"saving a signed document puts the question ({window.SignedSaveAsked} time(s))",
                  window.SignedSaveAsked == 1 && asked is not null);
            var q = asked ?? new Views.MainWindow.SignedSaveQuestion("", "", "", "", "", false);

            // #602: it is a *digital signature*, the PDF specification's term and Adobe's,
            // and never the bare "signed" the app also uses for the picture someone places.
            check($"  it calls the thing a digital signature (\"{q.Title}\")",
                  q.Title.Contains("digital signature", StringComparison.OrdinalIgnoreCase));
            check("  it says the save will leave the signature invalid",
                  q.Body.Contains("invalid", StringComparison.OrdinalIgnoreCase));
            check("  and that no way of saving can keep it valid",
                  q.Body.Contains("no way of saving", StringComparison.OrdinalIgnoreCase));
            check("  it still offers the copy that keeps the original intact",
                  q.Body.Contains("Save a copy", StringComparison.OrdinalIgnoreCase));

            // Naming what we can: the date the signature records and the signer's reason.
            check($"  it names the signature's own signing date (\"{q.Signature}\")",
                  q.Signature.Contains("2026", StringComparison.Ordinal)
                  && q.Signature.Contains("March", StringComparison.OrdinalIgnoreCase));
            check("  and the reason its signer gave",
                  q.Signature.Contains("Example Corporation attests", StringComparison.Ordinal));

            // The removal, and the three promises its wording has to keep.
            check($"  the removal is offered as a tick (\"{q.RemoveLabel}\")",
                  q.RemoveLabel.Contains("remove the signature", StringComparison.OrdinalIgnoreCase));
            check("  ticked, because the save ends the signature either way", q.RemoveTicked);
            check("  the wording says the document you opened is not changed",
                  q.RemoveOffer.Contains("not changed", StringComparison.OrdinalIgnoreCase));
            check("  and that the choice reaches only the file being written",
                  q.RemoveOffer.Contains("only the file being written", StringComparison.OrdinalIgnoreCase));
            // #602: a digital signature leaves the document readable to anyone, and nothing
            // here may let someone read it as encryption or as a password being removed.
            check("  and that the signature never kept anyone from opening the document",
                  q.RemoveOffer.Contains("never kept anyone from opening", StringComparison.OrdinalIgnoreCase));
            var everything = $"{q.Title} {q.Signature} {q.Body} {q.RemoveLabel} {q.RemoveOffer}";
            var forbidden = new[] { "encrypt", "password", "protect", "secure", "lock", "unlock" };
            var found = forbidden.Where(w => everything.Contains(w, StringComparison.OrdinalIgnoreCase)).ToList();
            check($"  and nothing in it can be read as the document being encrypted or protected "
                  + $"({(found.Count == 0 ? "no such word" : string.Join(", ", found))})",
                  found.Count == 0);

            // Cancel changes nothing at all: not the file, not the document, not the flag.
            check("  Cancel leaves the document signed and unchanged",
                  vm.IsSigned && !vm.IsDirty && vm.IsDocumentOpen);

            // And it is asked again next time: a cancel is not an answer to remember, and
            // neither is an answer (#558's grain — this is a decision about a document).
            vm.SaveCommand.Execute(null);
            PumpUntil(() => window.SignedSaveAsked > 1, TimeSpan.FromSeconds(5));
            MenuProbe.Pump();
            check($"  the next save asks again ({window.SignedSaveAsked} in all), nothing is remembered",
                  window.SignedSaveAsked == 2);

            window.SkipCloseConfirmation();
            window.Close();
            MenuProbe.Pump();
            shell.Dispose();
        }

        // 2. Overwrite with the tick left ticked: the signature goes before anything is
        //    written, so the bytes that replace the original carry none. Overwrite is the
        //    one path that needs no file picker, which is why it is the one driven here.
        {
            var (shell, vm, window) = Open(reasonPath);
            window.AnswerSignedSaveForTest = _ => new Views.MainWindow.SignedSaveAnswer(
                Views.ConfirmSignedSaveWindow.Decision.Overwrite, RemoveSignature: true);
            check("overwriting a signed document: it is signed to begin with", vm.IsSigned);
            vm.SaveCommand.Execute(null);
            PumpUntil(() => !vm.IsSigned, TimeSpan.FromSeconds(10));
            MenuProbe.Pump();
            check("  the tick took the signature out of what is being saved", !vm.IsSigned);
            check("  and the document names no signature any more", vm.DigitalSignatures.Count == 0);
            window.SkipCloseConfirmation();
            window.Close();
            MenuProbe.Pump();
            shell.Dispose();
        }

        // 3. Overwrite with the tick cleared: nothing is removed. The author's bytes are
        //    the author's until somebody says otherwise, which is the whole reason the
        //    question exists rather than a silent strip.
        {
            var (shell, vm, window) = Open(reasonPath);
            window.AnswerSignedSaveForTest = _ => new Views.MainWindow.SignedSaveAnswer(
                Views.ConfirmSignedSaveWindow.Decision.Overwrite, RemoveSignature: false);
            vm.SaveCommand.Execute(null);
            PumpUntil(() => window.SignedSaveAsked > 0, TimeSpan.FromSeconds(5));
            MenuProbe.Pump();
            check("clearing the tick keeps the signature, dead or not", vm.IsSigned);
            window.SkipCloseConfirmation();
            window.Close();
            MenuProbe.Pump();
            shell.Dispose();
        }

        // 4. A certification signature gets its own, stronger wording — measured as the
        //    common case on real signed documents, not the rare one (#476: 33 of 33).
        {
            var (shell, vm, window) = Open(certifiedPath);
            Views.MainWindow.SignedSaveQuestion? asked = null;
            window.AnswerSignedSaveForTest = question =>
            {
                asked = question;
                return new Views.MainWindow.SignedSaveAnswer(
                    Views.ConfirmSignedSaveWindow.Decision.Cancel, RemoveSignature: false);
            };
            vm.SaveCommand.Execute(null);
            PumpUntil(() => window.SignedSaveAsked > 0, TimeSpan.FromSeconds(5));
            MenuProbe.Pump();
            // The title states the certification and the body names the digital signature
            // (#602): "certified" is a word the Signatures feature never claims, so the
            // title does not have to carry the noun as well, and stays one line.
            check($"a certified document's title states the certification (\"{asked?.Title}\")",
                  asked?.Title.Contains("certified", StringComparison.OrdinalIgnoreCase) == true);
            check("  and its body says the author declared it closed to changes, naming the "
                  + "digital signature",
                  asked?.Body.Contains("digital signature certifies it", StringComparison.OrdinalIgnoreCase) == true
                  && asked.Body.Contains("should not be changed at all", StringComparison.OrdinalIgnoreCase));
            check("  and still says no way of saving can keep the signature valid",
                  asked?.Body.Contains("no way of saving", StringComparison.OrdinalIgnoreCase) == true);
            check("  and still offers the removal, with the same promises",
                  asked?.RemoveTicked == true
                  && asked.RemoveOffer.Contains("not changed", StringComparison.OrdinalIgnoreCase));
            // The certified case is the one real signed documents hit (#476: 33 of 33), so
            // it is held to the same rule as the approval case: nothing in it may be read
            // as the document being encrypted or protected.
            var certifiedText = $"{asked?.Title} {asked?.Signature} {asked?.Body} "
                                + $"{asked?.RemoveLabel} {asked?.RemoveOffer}";
            var certifiedFound = new[] { "encrypt", "password", "protect", "secure", "lock", "unlock" }
                .Where(w => certifiedText.Contains(w, StringComparison.OrdinalIgnoreCase)).ToList();
            check($"  and nothing in it can be read as the document being encrypted or protected "
                  + $"({(certifiedFound.Count == 0 ? "no such word" : string.Join(", ", certifiedFound))})",
                  certifiedFound.Count == 0);
            window.SkipCloseConfirmation();
            window.Close();
            MenuProbe.Pump();
            shell.Dispose();
        }

        // 5. An unsigned document is never asked — the question is not a tax on ordinary
        //    saving, which is what #481 was careful about in the first place.
        {
            var (shell, vm, window) = Open(plainPath);
            window.AnswerSignedSaveForTest = _ => new Views.MainWindow.SignedSaveAnswer(
                Views.ConfirmSignedSaveWindow.Decision.Cancel, RemoveSignature: false);
            vm.SaveCommand.Execute(null);
            MenuProbe.Pump();
            PumpFor(TimeSpan.FromMilliseconds(200));
            check($"an unsigned document is never asked ({window.SignedSaveAsked} question(s) put)",
                  window.SignedSaveAsked == 0);
            window.SkipCloseConfirmation();
            window.Close();
            MenuProbe.Pump();
            shell.Dispose();
        }
    }

    /// <summary>
    /// The strip's new controls, on the real controls in a real window (#145).
    ///
    /// <see cref="CheckProgressAndCancel"/> proves the view model and the busy state; this proves
    /// the four bindings between them and the window, which is the half that can be silently wrong
    /// while every view-model check still passes — #412's lesson, where the view model was right
    /// the whole time and the bindings were not. The operation is begun by hand rather than by
    /// running a real shrink: what is under test is the row, and a fixture whose pictures are
    /// already small enough would report nothing to draw it from.
    /// </summary>
    private static void CheckBusyStripControls(string dir, Action<string, bool> check)
    {
        var state = Path.Combine(Path.GetTempPath(), $"megapdf-selftest-strip-{Guid.NewGuid():N}");
        var shell = new ShellViewModel(state);
        Views.MainWindow? window = null;
        try
        {
            var vm = shell.CreateDocument();
            vm.Open(Path.Combine(dir, "fixture.pdf"));
            shell.AddTab(vm);
            window = new Views.MainWindow { DataContext = shell, Width = 1280, Height = 800 };
            window.SkipRecoveryOffer = true;
            window.Show();
            MenuProbe.Pump();
            check("  the strip is not up before any work", !window.BusyStrip.IsVisible);

            // Work that counts itself and can be stopped: shrink's shape.
            using (var operation = vm.Busy.Begin(Strings.BusyShrinking, cancellable: true,
                                                 progressFormat: (d, t) => Strings.BusyPictureOfPictures(d, t)))
            {
                operation.Report(250, 1000);
                // Waited for by its own condition, not by a margin: the 0.5 s before the indicator
                // appears is BusyState's documented rule and is the thing being relied on here.
                PumpUntil(() => window.BusyStrip.IsVisible, TimeSpan.FromSeconds(5));
                check("  work that lasts brings the strip up", window.BusyStrip.IsVisible);
                check($"  under its own label (\"{window.BusyLabel.Text}\")",
                      window.BusyLabel.Text == Strings.BusyShrinking);
                check("  the bar is determinate, not a barber's pole",
                      !window.BusyBar.IsIndeterminate);
                check($"  and stands a quarter of the way along ({window.BusyBar.Value:0.##})",
                      Math.Abs(window.BusyBar.Value - 0.25) < 0.001);
                check($"  the count says where it is (\"{window.BusyProgressText.Text}\")",
                      window.BusyProgressText.IsVisible
                      && window.BusyProgressText.Text == Strings.BusyPictureOfPictures(250, 1000));
                check("  Stop is on the strip and reachable by keyboard",
                      window.BusyCancelButton.IsVisible && window.BusyCancelButton.IsEffectivelyVisible
                      && window.BusyCancelButton.Focusable && window.BusyCancelButton.IsEnabled);
                check("  and says so out loud",
                      global::Avalonia.Automation.AutomationProperties
                            .GetName(window.BusyCancelButton) == Strings.CancelThisWork);
                check("  with nothing yet saying it is stopping",
                      !window.BusyCancellingLabel.IsVisible);

                // Pressed from the keyboard, which is a real activation of the real button and
                // proves the way in that a mouse click cannot: that Stop can be reached without
                // one. Clicking is the single thing this harness cannot do.
                window.BusyCancelButton.Focus();
                MenuProbe.Pump();
                HeadlessWindowExtensions.KeyPress(window, Key.Space, RawInputModifiers.None,
                                                  PhysicalKey.Space, " ");
                HeadlessWindowExtensions.KeyRelease(window, Key.Space, RawInputModifiers.None,
                                                   PhysicalKey.Space, " ");
                MenuProbe.Pump();
                check("  pressing Stop asks the work to stop",
                      operation.IsCancellationRequested && vm.Busy.IsCancelling);
                check("  the button goes, so it cannot be pressed twice",
                      !window.BusyCancelButton.IsVisible);
                check("  and \"Stopping…\" takes its place", window.BusyCancellingLabel.IsVisible);
            }

            // The work has ended; the indicator lives out its minimum with nothing left to stop.
            check("  once the work has ended there is nothing to stop",
                  !window.BusyCancelButton.IsVisible && !vm.Busy.CanCancel);
            PumpUntil(() => !window.BusyStrip.IsVisible, TimeSpan.FromSeconds(5));
            check("  and the strip goes", !window.BusyStrip.IsVisible);

            // Work that cannot count itself gets the indeterminate bar and no count line — the
            // save's shape, and the one every other operation has.
            using (vm.Busy.Begin(Strings.BusySaving))
            {
                PumpUntil(() => window.BusyStrip.IsVisible, TimeSpan.FromSeconds(5));
                check("  work that cannot count itself gets an indeterminate bar",
                      window.BusyBar.IsIndeterminate);
                check("  no count line", !window.BusyProgressText.IsVisible);
                check("  and no Stop", !window.BusyCancelButton.IsVisible);
            }
        }
        finally
        {
            if (window is not null)
            {
                window.SkipCloseConfirmation();
                window.Close();
                MenuProbe.Pump();
            }
            shell.Dispose();
            try
            {
                if (Directory.Exists(state))
                    Directory.Delete(state, recursive: true);
            }
            catch (IOException)
            {
            }
        }
    }

    /// <summary>
    /// A view model whose busy state raises its changes on whichever thread changes it —
    /// <see cref="BusyState"/>'s documented <c>context: null</c> mode — rather than posting them
    /// to Avalonia's dispatcher.
    ///
    /// Why this section needs it and no other does. The synchronous wrappers the self-test and the
    /// capture runs call (<c>Search</c>, the <c>Apply</c> path behind every page command,
    /// <c>PrepareShrunkCopy</c>) clear the synchronization context for the duration of the work,
    /// deliberately, so that work awaited inline never waits on a UI thread the caller may be
    /// blocking — see <c>DocumentViewModel.RunSynchronously</c>. With a context captured at
    /// construction, every <c>Publish</c> from inside that work is therefore <c>Post</c>ed to the
    /// dispatcher, which nothing pumps while the wrapper blocks, and the notifications arrive
    /// after the check that wanted to see them. That is not a bug in the app: with a window,
    /// <c>RunsInBackground</c> is set, the work is genuinely on the thread pool and the dispatcher
    /// is running, so they arrive on time.
    ///
    /// What is observed here is the real sequence the real busy state publishes — the same frames,
    /// in the order the work produced them, on the thread that produced them. Which is also what
    /// makes these checks free of any wait: a cancel asked for from inside a frame is asked for
    /// from inside the work.
    /// </summary>
    private static DocumentViewModel WatchableDocument(string state)
    {
        var previous = SynchronizationContext.Current;
        SynchronizationContext.SetSynchronizationContext(null);
        try
        {
            return new DocumentViewModel(state);
        }
        finally
        {
            SynchronizationContext.SetSynchronizationContext(previous);
        }
    }

    /// <summary>
    /// Everything the busy state published over one operation, in order (#145).
    ///
    /// Long work is watched rather than waited for. Without a window the view model runs its
    /// engine work inline (<c>DocumentViewModel.OffUiThread</c>), and BusyState publishes on the
    /// context it was built on, so every <c>Report</c> from inside a search's page loop raises
    /// PropertyChanged <b>synchronously, on the thread running the loop</b>. That is what lets
    /// these checks both observe progress mid-operation and cancel mid-operation without a single
    /// artificial wait: <see cref="StopWhen"/> runs inside the work it is stopping.
    /// </summary>
    private sealed class BusyWatcher : IDisposable
    {
        private readonly BusyState _busy;
        private readonly List<Frame> _frames = [];
        private Func<Frame, bool>? _stopWhen;
        private bool _stopped;

        internal readonly record struct Frame(BusyScope Scope, string Label, int PageIndex, bool HasProgress,
                                              int Done, int Total, string Text, bool CanCancel, bool IsCancelling);

        internal BusyWatcher(BusyState busy)
        {
            _busy = busy;
            _busy.PropertyChanged += OnChanged;
        }

        internal IReadOnlyList<Frame> Frames => _frames;

        /// <summary>Calls <c>RequestCancel</c> the first time a published frame matches — from inside the work.</summary>
        internal void StopWhen(Func<Frame, bool> predicate)
        {
            _stopWhen = predicate;
            _stopped = false;
        }

        internal void Forget()
        {
            _frames.Clear();
            _stopWhen = null;
            _stopped = false;
        }

        private void OnChanged(object? sender, System.ComponentModel.PropertyChangedEventArgs e)
        {
            var frame = new Frame(_busy.Scope, _busy.Label, _busy.PageIndex, _busy.HasProgress,
                                  _busy.ProgressDone, _busy.ProgressTotal, _busy.ProgressText,
                                  _busy.CanCancel, _busy.IsCancelling);
            _frames.Add(frame);
            // Once only: RequestCancel publishes, which re-enters this handler.
            if (_stopped || _stopWhen is not { } stop || !stop(frame))
                return;
            _stopped = true;
            _busy.RequestCancel();
        }

        /// <summary>Whether any frame over the watched work said this.</summary>
        internal bool Saw(Func<Frame, bool> predicate) => _frames.Any(predicate);

        /// <summary>The work reported in the strip under the toolbar, under this label.</summary>
        internal bool SawStrip(string label) =>
            Saw(f => f.Scope == BusyScope.Document && f.Label == label);

        public void Dispose() => _busy.PropertyChanged -= OnChanged;
    }

    /// <summary>
    /// Progress, Stop, and the page tools' missing report (#145 P2). See the call site for the
    /// measurements that decided which operation gets which.
    ///
    /// The two data-loss checks at the end are the point of the last group: Stop must not become
    /// a way round the unsaved-changes question, and stopping work must never leave a document
    /// that is still unsaved looking saved. #145's other half was a quit that discarded edits
    /// without asking, and adding a button that abandons work is exactly the kind of change that
    /// could reopen it through a new door.
    /// </summary>
    private static void CheckProgressAndCancel(string dir, string saveDir, string state, Action<string, bool> check)
    {
        var fixture = Path.Combine(dir, "fixture.pdf");
        var drawnCentre = new PdfPoint(78, 186);

        // --- a page tool reports in the strip, not on a page that may not be there ---
        using (var vm = WatchableDocument(state))
        {
            vm.Open(fixture);
            using var watcher = new BusyWatcher(vm.Busy);

            vm.SelectedPageIndices = [1];
            vm.RotatePagesRightCommand.Execute(null);
            check("  a rotate reports in the strip, and says it is turning pages",
                  watcher.SawStrip(Strings.BusyTurningPages));
            check("  and never as a spinner on a page",
                  !watcher.Saw(f => f.Scope == BusyScope.Page));
            vm.UndoCommand.Execute(null);

            watcher.Forget();
            vm.SelectedPageIndices = [1];
            vm.MovePage(1, 0);
            check("  a move reports in the strip", watcher.SawStrip(Strings.BusyMovingPage));
            vm.UndoCommand.Execute(null);

            watcher.Forget();
            vm.SelectedPageIndices = [0];
            vm.InsertBlankPageCommand.Execute(null);
            check("  an insert reports in the strip", watcher.SawStrip(Strings.BusyInsertingPage));
            vm.UndoCommand.Execute(null);

            // The one that reported nothing at all rather than merely reporting it out of sight:
            // a delete's own PageIndex is a page the delete removes, so ApplyPageShifts disposes
            // the PageViewModel the spinner was on and it never appears.
            watcher.Forget();
            vm.SelectedPageIndices = [1];
            vm.DeletePagesCommand.Execute(null);
            check("  a delete reports in the strip", watcher.SawStrip(Strings.BusyDeletingPages));
            check("  and not on the page it is deleting",
                  !watcher.Saw(f => f.Scope == BusyScope.Page && f.PageIndex == 1));
            vm.UndoCommand.Execute(null);

            watcher.Forget();
            vm.ImportPagesAsync(fixture).GetAwaiter().GetResult();
            check("  a combine reports in the strip, and says it is combining",
                  watcher.SawStrip(Strings.BusyCombiningPages));
            vm.UndoCommand.Execute(null);

            // The contrast that keeps the fix honest: an ordinary content edit is a change to one
            // page, and still says so on that page.
            watcher.Forget();
            vm.HandlePageClick(0, drawnCentre);
            check("  while an edit to one page still reports on that page",
                  watcher.Saw(f => f.Scope == BusyScope.Page && f.PageIndex == 0
                                   && f.Label == Strings.BusyApplying));
            vm.DiscardChanges();
        }

        // --- search counts the pages it has walked, and can be stopped ---
        using (var vm = WatchableDocument(state))
        {
            vm.Open(fixture);
            using var watcher = new BusyWatcher(vm.Busy);

            vm.Search("checkbox");
            check("  a search found something to begin with", vm.MatchCount > 0);
            check("  it counts itself against the page count",
                  watcher.Saw(f => f.HasProgress && f.Total == vm.Pages.Count));
            check("  it reaches the last page",
                  watcher.Saw(f => f.Done == vm.Pages.Count && f.Total == vm.Pages.Count));
            check("  and says where it is in words",
                  watcher.Saw(f => f.Text == Strings.BusyPageOfPages(1, vm.Pages.Count)));
            check("  a search offers Stop while it runs",
                  watcher.Saw(f => f.CanCancel && f.Label == Strings.BusySearching));
            check("  and offers nothing once it is over", !vm.Busy.CanCancel);

            // Stopped from inside its own page loop, at the first page it finishes: no wait, and
            // no dependence on how fast a page reads.
            var found = vm.MatchCount;
            watcher.Forget();
            watcher.StopWhen(f => f.Label == Strings.BusySearching && f.Done == 1);
            vm.Search("checkbox");
            check("  a search stopped part-way says so",
                  vm.Status == Strings.SearchCancelled);
            check("  and stops where it was, not at the end",
                  !watcher.Saw(f => f.Done == vm.Pages.Count && f.Total == vm.Pages.Count));
            check("  the matches it already had are still there",
                  vm.MatchCount == found);
            check("  and nothing is left running", !vm.Busy.IsWorking && !vm.Busy.CanCancel);

            // A *superseded* search is a different thing from a stopped one: the newer term owns
            // the result from then on, so it does clear the matches.
            watcher.Forget();
            vm.Search("thereisnosuchwordinthisdocument");
            check("  while a search for something absent does empty the matches", vm.MatchCount == 0);
        }

        // --- extract can be stopped, and leaves nothing behind when it is ---
        var extracted = Path.Combine(saveDir, $"megapdf-selftest-stop-extract-{Guid.NewGuid():N}.pdf");
        try
        {
            using var vm = WatchableDocument(state);
            vm.Open(fixture);
            using var watcher = new BusyWatcher(vm.Busy);

            watcher.StopWhen(f => f.Label == Strings.BusyExtractingPages && f.CanCancel);
            var saved = vm.ExtractPagesToPathAsync(extracted, [0]).GetAwaiter().GetResult();
            check("  extract offers Stop while it runs",
                  watcher.Saw(f => f.CanCancel && f.Label == Strings.BusyExtractingPages));
            check("  an extract that was stopped does not claim to have saved", !saved);
            check("  it says it was stopped", vm.Status == Strings.WorkStopped);
            // The one that matters: the engine's contract is "nothing left at out_path_utf8", and
            // this is the check that holds it to it. A stopped extract that left a truncated or
            // half-written PDF where the person asked for one would be worse than no Stop at all.
            check("  and leaves no file where the pages were going", !File.Exists(extracted));
            check("  the document itself is untouched",
                  vm.Pages.Count == 2 && !vm.IsDirty && !vm.CanUndo);

            // And the same extract, unstopped, still works — so Stop did not break the path it
            // was added to.
            watcher.Forget();
            saved = vm.ExtractPagesToPathAsync(extracted, [0]).GetAwaiter().GetResult();
            check("  while an extract nobody stops writes its file", saved && File.Exists(extracted));
        }
        finally
        {
            if (File.Exists(extracted)) File.Delete(extracted);
        }

        // --- shrink can be stopped, and the open document is never the thing it was working on ---
        var shrinkSource = Path.Combine(saveDir, $"megapdf-selftest-stop-shrink-{Guid.NewGuid():N}.pdf");
        try
        {
            File.Copy(fixture, shrinkSource);
            using var vm = WatchableDocument(state);
            vm.Open(shrinkSource);
            using var watcher = new BusyWatcher(vm.Busy);

            watcher.StopWhen(f => f.Label == Strings.BusyShrinking && f.CanCancel);
            var (result, copy, _) = vm.PrepareShrunkCopy();
            using (copy)
            {
                check("  shrink offers Stop while it runs",
                      watcher.Saw(f => f.CanCancel && f.Label == Strings.BusyShrinking));
                check("  a shrink that was stopped hands back no copy to write", copy is null);
                check("  and re-encoded nothing", result.ImagesReplaced == 0);
            }
            // Shrink works on its own second open of the file, so stopping it cannot have touched
            // the document on screen. Asserted rather than assumed, because the day that stops
            // being true is the day Stop starts destroying pictures.
            check("  the open document is unchanged and still unsaved-free",
                  vm.Pages.Count == 2 && !vm.IsDirty && vm.IsDocumentOpen);
            check("  and the file it came from is untouched",
                  File.ReadAllBytes(shrinkSource).AsSpan().SequenceEqual(File.ReadAllBytes(fixture)));
        }
        finally
        {
            if (File.Exists(shrinkSource)) File.Delete(shrinkSource);
        }

        // --- shrink on a document with no pictures is "nothing to shrink", not "not smaller" (#6) ---
        // The two answers are different sentences. This one must not raise the new one: nothing was
        // re-encoded, so there was no copy to weigh against the file on disk.
        var nothingSource = Path.Combine(saveDir, $"megapdf-selftest-nothing-shrink-{Guid.NewGuid():N}.pdf");
        try
        {
            File.Copy(fixture, nothingSource);
            using var vm = WatchableDocument(state);
            vm.Open(nothingSource);
            var (nothing, nothingCopy, nothingNotSmaller) = vm.PrepareShrunkCopy();
            using (nothingCopy)
            {
                check("shrink on a document with no pictures re-encodes nothing", nothing.ImagesReplaced == 0);
                check("  hands back no copy to save", nothingCopy is null);
                check("  and is not reported as 'not smaller': nothing was weighed", !nothingNotSmaller);
            }
        }
        finally
        {
            if (File.Exists(nothingSource)) File.Delete(nothingSource);
        }

        // --- Stop is offered only where it can be honoured, and is never a way round D1 ---
        var guarded = Path.Combine(saveDir, $"megapdf-selftest-stop-guard-{Guid.NewGuid():N}.pdf");
        var guardState = Path.Combine(Path.GetTempPath(), $"megapdf-selftest-stopguard-{Guid.NewGuid():N}");
        try
        {
            File.Copy(fixture, guarded);
            using (var vm = WatchableDocument(guardState))
            {
                vm.Open(guarded);

                // A save must not offer Stop. There is no honest half-saved file to leave behind,
                // and the strip must never offer a way out it cannot honour.
                using (vm.Busy.Begin(Strings.BusySaving))
                {
                    check("  a save offers no Stop", !vm.Busy.CanCancel);
                    vm.Busy.RequestCancel();
                    check("  and asking anyway changes nothing",
                          !vm.Busy.IsCancelling && vm.Busy.IsBusy);
                }
                check("  with nothing running there is nothing to stop", !vm.Busy.CanCancel);
                vm.Busy.RequestCancel();
                check("  and asking then is a no-op too", !vm.Busy.IsCancelling);

                // D1, through the newest door. A page tool is the most recent way to make a
                // document unsaved, and a stopped operation is the newest way to leave one that
                // way; neither may end up looking saved, because a window that closes without
                // asking is #145's other, worse half.
                vm.SelectedPageIndices = [1];
                vm.RotatePagesRightCommand.Execute(null);
                check("  a page tool leaves the document unsaved", vm.IsDirty);

                using var watcher = new BusyWatcher(vm.Busy);
                watcher.StopWhen(f => f.Label == Strings.BusySearching && f.Done == 1);
                vm.Search("checkbox");
                check("  and stopping work does not make it look saved", vm.IsDirty);
            } // closed with that rotation unsaved, and nobody agreed to lose it

            using (var vm = new DocumentViewModel(guardState))
                check("  so closing after a page tool keeps its journal (D1)",
                      vm.FindRecoverableSessions().Count == 1);
        }
        finally
        {
            if (File.Exists(guarded)) File.Delete(guarded);
            try
            {
                if (Directory.Exists(guardState))
                    Directory.Delete(guardState, recursive: true);
            }
            catch (IOException)
            {
            }
        }
    }


    /// <summary>
    /// Page tools (#174), through the view model: the Pages sidebar's state, every operation,
    /// every undo, the renumbering the app owes contract 10, the two refusals it has to admit
    /// to, and the recovery journal's replay of all of it.
    ///
    /// fixture.pdf is the starting point throughout — two pages, the first carrying the drawn
    /// checkbox square the very first check in this file relies on, which is what makes "the
    /// page that came back is the page that went" an assertion and not a page count.
    /// </summary>
    private static void CheckPageTools(string dir, string saveDir, string state, Action<string, bool> check)
    {
        var fixture = Path.Combine(dir, "fixture.pdf");
        var drawnCentre = new PdfPoint(78, 186);

        // --- the sidebar, and rotation ---
        using (var vm = new DocumentViewModel(state))
        {
            vm.Open(fixture);
            check("  the document opened with two pages", vm.Pages.Count == 2);
            check("  the Pages sidebar starts closed", !vm.IsPageStripOpen);
            vm.TogglePageStripCommand.Execute(null);
            check("  Pages opens it", vm.IsPageStripOpen);
            check("  every page has a row numbered from one",
                  vm.Pages.Select(p => p.PageNumberLabel).SequenceEqual(["1", "2"]));
            check("  and a row says which page it is out loud",
                  vm.Pages[1].ThumbnailAccessibleName == Strings.PageThumbnailName(2));

            var portrait = (vm.Pages[0].PointWidth, vm.Pages[0].PointHeight);
            check("  the first page arrives unrotated", vm.PageRotation(0) == 0);

            vm.SelectedPageIndices = [0];
            check("  selecting one thumbnail says which page", vm.SelectedPageSummary == Strings.PageSelected(1));
            vm.RotatePagesRightCommand.Execute(null);
            check("  Rotate Right turns it a quarter turn clockwise", vm.PageRotation(0) == 1);
            check("  the page's width and height swap with it",
                  Math.Abs(vm.Pages[0].PointWidth - portrait.PointHeight) < 0.5
                  && Math.Abs(vm.Pages[0].PointHeight - portrait.PointWidth) < 0.5);
            check("  it makes the document unsaved", vm.IsDirty);
            check("  and it is one undo step", vm.CanUndo);
            check($"  said in words ({vm.Status})", vm.Status == Strings.PageTurnedRight);

            vm.UndoCommand.Execute(null);
            check("  undo turns it back", vm.PageRotation(0) == 0);
            check("  and the page is its own size again",
                  Math.Abs(vm.Pages[0].PointWidth - portrait.PointWidth) < 0.5);
            vm.RedoCommand.Execute(null);
            check("  redo turns it again", vm.PageRotation(0) == 1);

            vm.UndoCommand.Execute(null);
            vm.SelectedPageIndices = [];
            vm.RotatePagesLeftCommand.Execute(null);
            check("  Rotate Left from square is three quarter turns", vm.PageRotation(0) == 3);
            vm.UndoCommand.Execute(null);

            // A selection of pages, turned as one step.
            vm.SelectedPageIndices = [0, 1];
            check("  selecting both says how many", vm.SelectedPageSummary == Strings.PagesSelected(2));
            vm.RotatePagesRightCommand.Execute(null);
            check("  a selection turns together", vm.PageRotation(0) == 1 && vm.PageRotation(1) == 1);
            vm.UndoCommand.Execute(null);
            check("  and comes back together, in one step",
                  vm.PageRotation(0) == 0 && vm.PageRotation(1) == 0 && !vm.CanUndo);
        }

        // --- rotation survives a save and a reopen ---
        var rotated = Path.Combine(saveDir, $"megapdf-selftest-rotate-{Guid.NewGuid():N}.pdf");
        try
        {
            using (var vm = new DocumentViewModel(state))
            {
                vm.Open(fixture);
                vm.SelectedPageIndices = [1];
                vm.RotatePagesRightCommand.Execute(null);
                using var file = File.Create(rotated);
                vm.SaveTo(file);
            }
            using var engine = new PdfiumEngine();
            using var reopened = engine.Open(rotated);
            check("  a rotation is in the saved file", reopened.GetPageRotation(1) == 1);
            check("  and only on the page that was turned", reopened.GetPageRotation(0) == 0);
        }
        finally
        {
            if (File.Exists(rotated)) File.Delete(rotated);
        }

        // --- delete, and the undo that puts the page itself back ---
        using (var vm = new DocumentViewModel(state))
        {
            vm.Open(fixture);
            check("  the drawn square is on the first page",
                  vm.HitTest(0, drawnCentre).Kind == PageHitKind.DrawnCheckbox);

            vm.SelectedPageIndices = [0];
            vm.DeletePagesCommand.Execute(null);
            check("  deleting a page leaves the other one", vm.Pages.Count == 1);
            check("  the page list is renumbered from zero", vm.Pages[0].Index == 0);
            check("  the page indicator follows", vm.PageIndicator == Strings.PageOf(1, 1));
            check("  nothing is selected in the strip any more", !vm.HasPageSelection);
            check($"  and it says Undo puts it back ({vm.Status})", vm.Status == Strings.PageDeleted);

            vm.UndoCommand.Execute(null);
            check("  undo puts the page back", vm.Pages.Count == 2);
            // The whole point of megapdf_page_restore: what comes back is the page that went,
            // not a blank sheet of the same size.
            check("  and it is the page that went, not a blank one",
                  vm.HitTest(0, drawnCentre).Kind == PageHitKind.DrawnCheckbox);
            vm.RedoCommand.Execute(null);
            check("  redo takes it off again", vm.Pages.Count == 1);

            // A PDF must have a page, and the engine says so rather than the button being
            // greyed out with no explanation.
            vm.SelectedPageIndices = [0];
            check("  Delete Page is off for the last page", !vm.DeletePagesCommand.CanExecute(null));
            using var onePageEngine = new PdfiumEngine();
            using var onePage = onePageEngine.Open(Path.Combine(dir, "forms.pdf"));
            var last = new MegaPDF.Core.Editing.DeletePagesOperation(onePage, [0]);
            try
            {
                last.Apply();
                check("  deleting the last page of a document is refused", false);
            }
            catch (PageToolException ex)
            {
                check("  deleting the last page of a document is refused",
                      ex.Reason == PageToolFailure.LastPage);
                check("  with the rule said out loud, and the way round it",
                      DocumentViewModel.DescribePageToolFailure(ex) == Strings.CannotDeleteLastPage);
            }
        }

        // --- reorder ---
        using (var vm = new DocumentViewModel(state))
        {
            vm.Open(fixture);
            // The first page is marked by turning it, so "the page moved" is an assertion about
            // that page and not about a page count.
            vm.SelectedPageIndices = [0];
            vm.RotatePagesRightCommand.Execute(null);
            vm.MovePageDownCommand.Execute(null);
            check("  Move Page Down moves the page, rotation and all",
                  vm.PageRotation(1) == 1 && vm.PageRotation(0) == 0);
            check("  the strip's selection follows the page, not the index",
                  vm.SelectedPageIndices is [1]);
            check($"  said in words ({vm.Status})", vm.Status == Strings.PageMoved(1, 2));
            vm.UndoCommand.Execute(null);
            check("  undo moves it back", vm.PageRotation(0) == 1 && vm.SelectedPageIndices is [0]);
            check("  Move Page Up is off for the first page", !vm.MovePageUpCommand.CanExecute(null));
            vm.SelectedPageIndices = [1];
            check("  and Move Page Down is off for the last", !vm.MovePageDownCommand.CanExecute(null));
        }

        // --- a blank page ---
        using (var vm = new DocumentViewModel(state))
        {
            vm.Open(fixture);
            var size = (vm.Pages[0].PointWidth, vm.Pages[0].PointHeight);
            vm.SelectedPageIndices = [0];
            vm.InsertBlankPageCommand.Execute(null);
            check("  a blank page goes in after the page you are on", vm.Pages.Count == 3);
            check("  it is the size of the page it follows",
                  Math.Abs(vm.Pages[1].PointWidth - size.PointWidth) < 0.5
                  && Math.Abs(vm.Pages[1].PointHeight - size.PointHeight) < 0.5);
            check("  and it is blank: the square is still on page 1 only",
                  vm.HitTest(0, drawnCentre).Kind == PageHitKind.DrawnCheckbox
                  && vm.HitTest(1, drawnCentre).Kind == PageHitKind.None);
            check($"  said in words ({vm.Status})", vm.Status == Strings.BlankPageInserted(2));
            vm.UndoCommand.Execute(null);
            check("  undo takes it out again", vm.Pages.Count == 2);
        }

        // --- combine: pages from another file ---
        using (var vm = new DocumentViewModel(state))
        {
            vm.Open(fixture);
            var ok = vm.ImportPagesAsync(Path.Combine(dir, "forms.pdf")).GetAwaiter().GetResult();
            check("  pages from another file are inserted", ok && vm.Pages.Count == 3);
            check("  it is one undo step", vm.CanUndo);
            vm.UndoCommand.Execute(null);
            check("  undo takes exactly the imported pages off", vm.Pages.Count == 2);
            check("  and leaves this document's own pages alone",
                  vm.HitTest(0, drawnCentre).Kind == PageHitKind.DrawnCheckbox);
        }

        // A form document combined with itself: the field names clash, which is the case the
        // engine renames rather than letting two fields merge into one.
        using (var vm = new DocumentViewModel(state))
        {
            var forms = Path.Combine(dir, "forms.pdf");
            var source = FirstFieldOf(forms);
            check($"  the source has a field to bring ({source?.Name})", source is not null);
            vm.Open(forms);
            check("  a form document combined with itself doubles its pages",
                  vm.ImportPagesAsync(forms).GetAwaiter().GetResult() && vm.Pages.Count == 2);
            // At the field's own measured bounds, not at a remembered point.
            var centre = source is { } f
                ? new PdfPoint(f.Bounds.X + (f.Bounds.Width / 2), f.Bounds.Y + (f.Bounds.Height / 2))
                : default;
            check("  the imported page came with its form field",
                  vm.HitTest(1, centre).Field is not null);
            check($"  renamed so the two never merge into one field ({vm.HitTest(1, centre).Field?.Name})",
                  vm.HitTest(1, centre).Field?.Name == $"{source?.Name}_2");
            check("  while this document's own field keeps its name",
                  vm.HitTest(0, centre).Field?.Name == source?.Name);
            vm.UndoCommand.Execute(null);
            check("  and undo leaves one page with one field",
                  vm.Pages.Count == 1 && vm.HitTest(0, centre).Field?.Name == source?.Name);
        }

        // --- the refusal the engine makes on purpose (MEGAPDF_ERR_FIELDS) ---
        //
        // A page whose form fields hang off a /Parent field cannot be copied by a PDFium
        // without patch 0033: the copy would name an object that is not the widget's parent,
        // and the form would quietly lose its field names. About 0.8% of a real corpus. Which
        // of the two behaviours a build has is fixed at compile time and cannot be asked for,
        // so both branches are asserted and the log says which one this build took. What is
        // checked unconditionally is the thing the interface owes: when it is refused, the
        // document is untouched and the person is told what happened and why.
        var hierarchy = Path.Combine(saveDir, $"megapdf-selftest-parentfields-{Guid.NewGuid():N}.pdf");
        var clashing = Path.Combine(saveDir, $"megapdf-selftest-person-{Guid.NewGuid():N}.pdf");
        try
        {
            File.WriteAllBytes(hierarchy, ParentFieldsPdf());
            File.WriteAllBytes(clashing, FlatPersonFieldPdf());
            using (var vm = new DocumentViewModel(state))
            {
                vm.Open(fixture);
                var imported = vm.ImportPagesAsync(hierarchy).GetAwaiter().GetResult();
                // With no name to clash with, a patched PDFium (0033) carries the hierarchy and
                // an unpatched one refuses the page whole. Which of the two this build is is
                // fixed at compile time and cannot be asked for, so both are accepted here and
                // the log says which — the refusal itself is asserted below, where it is certain.
                check($"  a hierarchy with no clash {(imported ? "imports" : "is refused")} on this build's PDFium",
                      imported ? vm.Pages.Count == 3 : vm.Pages.Count == 2 && !vm.IsDirty && !vm.CanUndo);
            }
            using (var vm = new DocumentViewModel(state))
            {
                // Certain on either build: a widget whose name lives on its /Parent has no /T of
                // its own to rename, so a hierarchy whose top-level name is already taken here
                // is refused whole and nothing is changed.
                vm.Open(clashing);
                var imported = vm.ImportPagesAsync(hierarchy).GetAwaiter().GetResult();
                check("  a form field the copy cannot carry refuses the whole import",
                      !imported);
                check("  and leaves the document exactly as it was",
                      vm.Pages.Count == 1 && !vm.IsDirty && !vm.CanUndo);
                // Truncated for the log line, never indexed blindly: a check whose *message*
                // throws reports as an exception instead of as the failure it is.
                check($"  saying what happened and what still works ({Shorten(vm.Status)})",
                      vm.Status == Strings.PagesRefusedFormFields);
            }
            // Deterministic whatever this build's PDFium does: the refusal a person would read.
            check("  the field-hierarchy refusal has its own wording",
                  DocumentViewModel.DescribePageToolFailure(
                      new PageToolException(PageToolFailure.FieldHierarchy, "x"))
                  == Strings.PagesRefusedFormFields);
            check("  and it is not the generic change-failed line",
                  Strings.PagesRefusedFormFields != Strings.ChangeFailed);
            check("  a restricted document's page tools say the author asked (#800)",
                  DocumentViewModel.DescribePageToolFailure(
                      new PageToolException(PageToolFailure.Restricted, "x")) == Strings.PageToolsRestricted);
        }
        finally
        {
            if (File.Exists(hierarchy)) File.Delete(hierarchy);
            if (File.Exists(clashing)) File.Delete(clashing);
        }

        // --- extract: some pages out to a new file ---
        var extracted = Path.Combine(saveDir, $"megapdf-selftest-extract-{Guid.NewGuid():N}.pdf");
        try
        {
            using (var vm = new DocumentViewModel(state))
            {
                vm.Open(fixture);
                vm.SelectedPageIndices = [1];
                var ok = vm.ExtractPagesToPathAsync(extracted).GetAwaiter().GetResult();
                check("  the selected page is written to a new file", ok && File.Exists(extracted));
                check("  the document itself is untouched", vm.Pages.Count == 2 && !vm.IsDirty);
                check("  and there is nothing to undo, because nothing was changed", !vm.CanUndo);
                check($"  said in words ({vm.Status})",
                      vm.Status == Strings.PageSavedAs(Path.GetFileName(extracted)));
            }
            using var engine = new PdfiumEngine();
            using var copy = engine.Open(extracted);
            check("  the new file holds exactly the pages that were selected", copy.PageCount == 1);
            // As the save-in-place check asks of a save (#158): the engine stages its write in a
            // sibling file, and under the Snap's `home` plug that sibling is refused — the plug
            // allows ~/pages.pdf and no hidden file beside it. This check runs in --save-dir,
            // which tools/linux/check-snap.sh points at the top of the home folder, so the snap
            // leg is where it bites. Nothing may be left behind either way.
            var prefix = Path.GetFileName(extracted);
            check("  and nothing is left beside it",
                  !Directory.EnumerateFiles(saveDir)
                            .Any(f => Path.GetFileName(f).TrimStart('.')
                                          .StartsWith(prefix + ".", StringComparison.Ordinal)));
        }
        finally
        {
            if (File.Exists(extracted)) File.Delete(extracted);
        }

        // The staged route, which is what a sandboxed destination takes — and, since the Snap's
        // `home` plug refuses the engine's hidden sibling temporary file, what an extract into
        // the home folder falls back to (#158). Exercised here rather than only on the snap leg:
        // a path that only one CI job can reach is a path nobody debugs.
        var through = Path.Combine(saveDir, $"megapdf-selftest-through-{Guid.NewGuid():N}.pdf");
        try
        {
            using (var vm = new DocumentViewModel(state))
            {
                vm.Open(fixture);
                var ok = vm.ExtractPagesThroughAsync(
                    () => Task.FromResult<Stream>(File.Create(through)),
                    Path.GetFileName(through), [0, 1]).GetAwaiter().GetResult();
                check("  extracting through a stream writes the file too", ok && File.Exists(through));
                check("  the document is still untouched", vm.Pages.Count == 2 && !vm.IsDirty);
            }
            using var engine = new PdfiumEngine();
            using var copy = engine.Open(through);
            check("  with both pages in it", copy.PageCount == 2);
            check("  and its own staging cleaned up",
                  !Directory.EnumerateFiles(Path.GetTempPath(), "megapdf-extract-staged-*.pdf").Any());
        }
        finally
        {
            if (File.Exists(through)) File.Delete(through);
        }

        check("  a run of pages is suggested as a range",
              DocumentViewModel.SuggestExtractedFileName("Form.pdf", [1, 2])
              == $"Form ({Strings.ExtractedPageRangeName(2, 3)}).pdf");
        check("  one page is suggested by its number",
              DocumentViewModel.SuggestExtractedFileName("Form.pdf", [4])
              == $"Form ({Strings.ExtractedOnePageName(5)}).pdf");
        check("  and a scattered selection by how many there are",
              DocumentViewModel.SuggestExtractedFileName("Form.pdf", [0, 2])
              == $"Form ({Strings.ExtractedPageCountName(2)}).pdf");

        // --- the app's own index-keyed state follows the renumbering (contract 10) ---
        using (var vm = new DocumentViewModel(state))
        {
            vm.Open(Path.Combine(dir, "demo.pdf"));
            vm.ImportPagesAsync(fixture, insertAt: 0).GetAwaiter().GetResult();
            check("  a combine can insert before the first page", vm.Pages.Count == 3);
            // A search hit on the demo page, which is now page 3.
            vm.Search("Agreement");
            var found = vm.MatchCount;
            check($"  there is something to find on the last page ({found} hit(s))",
                  found > 0);
            vm.SelectedPageIndices = [0];
            vm.DeletePagesCommand.Execute(null);
            check("  deleting a page before the hits keeps them", vm.MatchCount == found);
            check("  the page indicator counts the pages that are left",
                  vm.PageIndicator == Strings.PageOf(Math.Min(vm.CurrentPage, 2), 2));
        }

        // --- the recovery journal replays every page operation (contract 10) ---
        //
        // Front to back, each entry carrying the page index the document had when it was made,
        // which is why no entry needs a renumbering term. The insert entry is the one that
        // catches a replayer written the obvious way: its index may be the page count itself,
        // which is not a page to load.
        using (var engine = new PdfiumEngine())
        using (var replayed = engine.Open(fixture))
        {
            var entries = new MegaPDF.Core.Recovery.JournalEntry[]
            {
                new MegaPDF.Core.Recovery.PagesRotateEntry(0, [0], 1),
                new MegaPDF.Core.Recovery.PageInsertBlankEntry(2, 300, 400),   // appends: index == page count
                new MegaPDF.Core.Recovery.PageMoveEntry(2, 0),
                new MegaPDF.Core.Recovery.PagesDeleteEntry(0, [0]),
            };
            var applied = MegaPDF.Core.Recovery.JournalReplayer.Replay(replayed, entries, fixture);
            check($"  every page-operation entry replays ({applied} of {entries.Length})",
                  applied == entries.Length);
            check("  and lands the document where it was left", replayed.PageCount == 2);
            check("  with the rotation the first entry made", replayed.GetPageRotation(0) == 1);

            // The undo of a delete: a journal cannot carry a page, so contract 10 replays it by
            // importing that page back out of the file on disk.
            var restore = new MegaPDF.Core.Recovery.JournalEntry[]
            {
                new MegaPDF.Core.Recovery.PagesDeleteEntry(0, [0]),
                new MegaPDF.Core.Recovery.PagesRestoreEntry(0, [0]),
            };
            using var fresh = engine.Open(fixture);
            check("  a delete and its undo both replay",
                  MegaPDF.Core.Recovery.JournalReplayer.Replay(fresh, restore, fixture) == 2);
            check("  leaving the page count it started with", fresh.PageCount == 2);
            // Without the file there is nothing to import the page back out of, and a restore
            // entry is skipped rather than failing the whole recovery.
            using var noFile = engine.Open(fixture);
            check("  with no file to read the page back out of, the restore is skipped, not fatal",
                  MegaPDF.Core.Recovery.JournalReplayer.Replay(noFile, restore, null) == 1);
        }

        // --- every operation is undoable, all the way back ---
        using (var vm = new DocumentViewModel(state))
        {
            vm.Open(fixture);
            vm.SelectedPageIndices = [0];
            vm.RotatePagesRightCommand.Execute(null);
            vm.InsertBlankPageCommand.Execute(null);
            vm.SelectedPageIndices = [2];
            vm.MovePageUpCommand.Execute(null);
            vm.ImportPagesAsync(Path.Combine(dir, "forms.pdf")).GetAwaiter().GetResult();
            vm.SelectedPageIndices = [0];
            vm.DeletePagesCommand.Execute(null);
            check("  five page operations in a row", vm.Pages.Count == 3);
            var steps = 0;
            while (vm.CanUndo && steps < 10)
            {
                vm.UndoCommand.Execute(null);
                steps++;
            }
            check($"  each is one undo step ({steps})", steps == 5);
            check("  and undoing them all is the document it opened",
                  vm.Pages.Count == 2 && vm.PageRotation(0) == 0
                  && vm.HitTest(0, drawnCentre).Kind == PageHitKind.DrawnCheckbox);
        }
    }

    /// <summary>A status line cut down to a log line's worth, whatever its length.</summary>
    private static string Shorten(string text) =>
        text.Length <= 44 ? text : text[..44] + "\u2026";

    /// <summary>The first form field of a document's first page, with its bounds — for a hit test.</summary>
    private static PdfFormField? FirstFieldOf(string path)
    {
        using var engine = new PdfiumEngine();
        using var document = engine.Open(path);
        using var page = document.GetPage(0);
        return page.GetFormFields().FirstOrDefault();
    }

    /// <summary>
    /// A one-page form with a single flat widget named "person" — the name
    /// <see cref="ParentFieldsPdf"/>'s parent field carries. Importing that document into this
    /// one is the clash a rename cannot reach, because a hierarchical widget has no name of its
    /// own to rename, and is therefore refused whole with MEGAPDF_ERR_FIELDS on any PDFium.
    /// </summary>
    private static byte[] FlatPersonFieldPdf()
    {
        var pdf = new System.Text.StringBuilder("%PDF-1.4\n");
        var offsets = new List<int>();
        void Add(string body)
        {
            offsets.Add(pdf.Length);
            pdf.Append(CultureInfo.InvariantCulture, $"{offsets.Count} 0 obj\n{body}\nendobj\n");
        }

        Add("<< /Type /Catalog /Pages 2 0 R /AcroForm << /Fields [5 0 R] /DA (/Helv 0 Tf 0 g) "
            + "/DR << /Font << /Helv 4 0 R >> >> >> >>");
        Add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
        Add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Resources << /Font << /F1 4 0 R >> >> "
            + "/Annots [5 0 R] >>");
        Add("<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>");
        Add("<< /Type /Annot /Subtype /Widget /FT /Tx /T (person) /V (Grace) /DA (/Helv 12 Tf 0 g) "
            + "/Rect [100 600 300 620] /F 4 /P 3 0 R >>");

        var xref = pdf.Length;
        pdf.Append(CultureInfo.InvariantCulture, $"xref\n0 {offsets.Count + 1}\n0000000000 65535 f \n");
        foreach (var offset in offsets)
            pdf.Append(CultureInfo.InvariantCulture, $"{offset:D10} 00000 n \n");
        pdf.Append(CultureInfo.InvariantCulture,
            $"trailer\n<< /Size {offsets.Count + 1} /Root 1 0 R >>\nstartxref\n{xref}\n%%EOF\n");
        return System.Text.Encoding.ASCII.GetBytes(pdf.ToString());
    }

    /// <summary>
    /// core/tests/core_tests.cpp's <c>parent_fields_pdf()</c>, and iOS's
    /// PagesFieldHierarchyTests' copy of it: a one-page form whose two text widgets ("first",
    /// "last") are kids of a parent field "person", so the top-level name lives on the parent
    /// dictionary and not on the widgets. That is the shape a PDFium page copy could not carry
    /// before patch 0033, and the one <c>MEGAPDF_ERR_FIELDS</c> exists for. Built here rather
    /// than generated into the fixtures directory, so this check needs no change to CI.
    /// </summary>
    private static byte[] ParentFieldsPdf()
    {
        var pdf = new System.Text.StringBuilder("%PDF-1.4\n");
        var offsets = new List<int>();
        void Add(string body)
        {
            offsets.Add(pdf.Length);
            pdf.Append(CultureInfo.InvariantCulture, $"{offsets.Count} 0 obj\n{body}\nendobj\n");
        }
        static string Stream(string dict, string body) =>
            $"<< {dict} /Length {body.Length} >>\nstream\n{body}\nendstream";

        Add("<< /Type /Catalog /Pages 2 0 R /AcroForm << /Fields [6 0 R] /DA (/Helv 0 Tf 0 g) "
            + "/DR << /Font << /Helv 4 0 R >> >> >> >>");
        Add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
        Add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Resources << /Font << /F1 4 0 R >> >> "
            + "/Contents 5 0 R /Annots [7 0 R 8 0 R] >>");
        Add("<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>");
        Add(Stream("", "BT /F1 14 Tf 72 720 Td (Two fields under one parent) Tj ET"));
        Add("<< /FT /Tx /T (person) /Kids [7 0 R 8 0 R] >>");
        Add("<< /Type /Annot /Subtype /Widget /Parent 6 0 R /T (first) /V (Ada) /DA (/Helv 12 Tf 0 g) "
            + "/Rect [100 600 300 620] /F 4 /P 3 0 R /AP << /N 9 0 R >> >>");
        Add("<< /Type /Annot /Subtype /Widget /Parent 6 0 R /T (last) /V (Lovelace) /DA (/Helv 12 Tf 0 g) "
            + "/Rect [100 560 300 580] /F 4 /P 3 0 R /AP << /N 10 0 R >> >>");
        Add(Stream("/Type /XObject /Subtype /Form /BBox [0 0 200 20] /Resources << /Font << /Helv 4 0 R >> >>",
                   "0.13 G 1 w 0.5 0.5 199 19 re S BT /Helv 12 Tf 0 g 2 5 Td (Ada) Tj ET"));
        Add(Stream("/Type /XObject /Subtype /Form /BBox [0 0 200 20] /Resources << /Font << /Helv 4 0 R >> >>",
                   "0.13 G 1 w 0.5 0.5 199 19 re S BT /Helv 12 Tf 0 g 2 5 Td (Lovelace) Tj ET"));

        var xref = pdf.Length;
        pdf.Append(CultureInfo.InvariantCulture, $"xref\n0 {offsets.Count + 1}\n0000000000 65535 f \n");
        foreach (var offset in offsets)
            pdf.Append(CultureInfo.InvariantCulture, $"{offset:D10} 00000 n \n");
        pdf.Append(CultureInfo.InvariantCulture,
            $"trailer\n<< /Size {offsets.Count + 1} /Root 1 0 R >>\nstartxref\n{xref}\n%%EOF\n");
        return System.Text.Encoding.ASCII.GetBytes(pdf.ToString());
    }

    /// <summary>
    /// What a launch with a file does when a crashed session is waiting (#145, #153),
    /// in a real window on the headless platform.
    ///
    /// The four rows of the #249 table, which Windows already answers: the launched file
    /// is the crashed document and it is restored, the same and discarded, a different
    /// document restored, and no crash at all. Then the macOS order on top — the Finder
    /// open arrives as an Apple Event that can land after the window has opened, which is
    /// the half of this that #153 is about.
    ///
    /// Every row asserts the same first thing: nothing was open when the offer was made.
    /// That is the ordering, and it is also what keeps the journal intact — opening the
    /// crashed document first would have begun a new session over its journal, and
    /// BeginSession truncates.
    /// </summary>
    private static void CheckLaunchAfterCrash(string dir, Action<string, bool> check)
    {
        EnsureHeadlessPlatform();

        var crashed = Path.Combine(dir, "forms.pdf");
        var other = Path.Combine(dir, "fixture.pdf");
        // The "agree" widget, in top-left page space: (100,600)-(115,615) on a 792-tall
        // page, so 177-192 from the top — the same coordinates the AcroForm check uses.
        var agree = new PdfPoint(107, 184);

        // Launched with the crashed document, and restored.
        Launch(crashed, withCrashOf: crashed, answer: Views.RecoveryWindow.Decision.Restore, late: false,
               (window, vm, openAtOffer, session) =>
        {
            check("  nothing was open when recovery was offered", openAtOffer == false);
            check($"  the journal still held its edit ({session?.EntryCount} entries)", session?.EntryCount == 1);
            check("  the crashed document is open", SamePath(vm!.DocumentPath, crashed));
            check("  with the recovered tick back on the page",
                  vm!.HitTest(0, agree).Field is { IsChecked: true });
            check("  and unsaved, so the tick is not on disk yet", vm!.IsDirty);
            // Opening it a second time would have asked to save the edits just recovered,
            // or replaced them with the file from disk.
            check("  it was not opened a second time", window.OpenedFromSystemCount == 0);
        });

        // Launched with the crashed document, and discarded.
        Launch(crashed, withCrashOf: crashed, answer: Views.RecoveryWindow.Decision.Discard, late: false,
               (window, vm, openAtOffer, _) =>
        {
            check("  nothing was open when recovery was offered", openAtOffer == false);
            check("  the launched document is open", SamePath(vm!.DocumentPath, crashed));
            check("  clean: the discarded edit is not on the page",
                  vm!.HitTest(0, agree).Field is { IsChecked: false });
            check("  and it was opened once, after the offer", window.OpenedFromSystemCount == 1);
        });

        // Launched with a different document, and the crashed one restored. Both survive
        // AS TWO TABS (#348): nothing is being replaced any more, so — unlike before
        // tabs, when the launch asked Save/Don't Save/Cancel about the recovered
        // document before dropping it for the launched one (D5) — nothing is asked at
        // all. The window ends up with both tabs open, the launched one (opened last,
        // after the restore) active.
        Launch(other, withCrashOf: crashed, answer: Views.RecoveryWindow.Decision.Restore, late: false,
               (window, vm, openAtOffer, _) =>
        {
            check("  nothing was open when recovery was offered", openAtOffer == false);
            check("  the launched document ends up active", SamePath(vm?.DocumentPath, other));
            check("  the recovered document is open too, as its own tab, not asked about",
                  window.Shell is { } shell2 && shell2.Documents.Count == 2
                  && shell2.Documents.Any(d => SamePath(d.DocumentPath, crashed))
                  && window.UnsavedChangesAsked == 0);
        });

        // Decide later: the journal is left alone and the launched file still opens.
        Launch(crashed, withCrashOf: crashed, answer: Views.RecoveryWindow.Decision.Later, late: false,
               (window, vm, openAtOffer, _) =>
        {
            check("  nothing was open when 'Decide later' was offered", openAtOffer == false);
            check("  the launched document is open", SamePath(vm!.DocumentPath, crashed));
            check("  and it was opened once, after the offer", window.OpenedFromSystemCount == 1);
        });

        // No crash: the launched file opens exactly as it always did, with no offer and
        // no wait — which is every launch but the rare one.
        Launch(other, withCrashOf: null, answer: Views.RecoveryWindow.Decision.Later, late: false,
               (window, vm, openAtOffer, _) =>
        {
            check("  no crash: nothing was offered", openAtOffer is null);
            check("  and the launched document is open", SamePath(vm!.DocumentPath, other));
        });

        // A capture run: a journal an earlier run of the rig left behind is not the
        // person's work, and there is nobody to answer a modal (#153).
        Launch(other, withCrashOf: crashed, answer: Views.RecoveryWindow.Decision.Restore, late: false,
               (window, vm, openAtOffer, _) =>
        {
            check("  a capture run is not offered recovery", openAtOffer is null);
            check("  and the document it was launched with opens", SamePath(vm!.DocumentPath, other));
        }, capture: true);

        // The macOS order (#153): the document is handed over *after* the window has
        // opened, as a cold-launch Apple Event is. Without the wait the offer would go up
        // first and the document would open behind it, which is the bug rather than a fix.
        var elapsed = System.Diagnostics.Stopwatch.StartNew();
        Launch(crashed, withCrashOf: crashed, answer: Views.RecoveryWindow.Decision.Restore, late: true,
               (window, vm, openAtOffer, session) =>
        {
            elapsed.Stop();
            check("  handed over late: nothing was open when recovery was offered", openAtOffer == false);
            check($"  the journal still held its edit ({session?.EntryCount} entries)", session?.EntryCount == 1);
            check("  the crashed document is open with its recovered tick",
                  SamePath(vm!.DocumentPath, crashed) && vm!.HitTest(0, agree).Field is { IsChecked: true });
            check("  it was not opened a second time", window.OpenedFromSystemCount == 0);
            // The wait ends when the document arrives, not when the clock runs out. The
            // grace below is five seconds and the hand-over is at about a tenth of one.
            check($"  and the wait ended on arrival, not on the clock ({elapsed.ElapsedMilliseconds} ms)",
                  elapsed.Elapsed < LateHandOverGrace);
        });
    }

    /// <summary>The grace the late-hand-over row runs with: long enough that ending early is visible.</summary>
    private static readonly TimeSpan LateHandOverGrace = TimeSpan.FromSeconds(5);

    /// <summary>
    /// One launch: a crashed journal on disk if asked for, a window, a document handed
    /// over, and the two dialogs answered instead of shown — a headless run has no
    /// message loop and would hang on a modal rather than answer it.
    /// </summary>
    private static void Launch(string launched, string? withCrashOf, Views.RecoveryWindow.Decision answer,
                               bool late,
                               Action<Views.MainWindow, DocumentViewModel?, bool?, Core.Recovery.RecoverableSession?> assert,
                               bool capture = false)
    {
        // Each Launch() call is its own simulated process launch: the recovery offer's
        // "once per process" guard (#348) is a static, so it has to be told a new one
        // is starting, or every scenario after the first that found a crashed session
        // would silently skip its own offer.
        Views.MainWindow.ResetRecoveryOfferForTest();

        // Its own state directory, wiped afterwards: these runs write recovery journals
        // and recents, and none of that belongs in the real per-user files.
        var state = Path.Combine(Path.GetTempPath(), $"megapdf-selftest-launch-{Guid.NewGuid():N}");
        Directory.CreateDirectory(state);
        try
        {
            if (withCrashOf is { } document)
            {
                using var journal = new Core.Recovery.RecoveryJournal(Path.Combine(state, "Recovery"));
                journal.BeginSession(document);
                journal.Record(new Core.Recovery.CheckToggleEntry(0, "agree"));
                // Disposed without EndSession: the journal stays behind, as after a kill.
            }

            // #348: DataContext is the shell now, not a single document — window.Active is
            // read after the launch settles, wherever it lands (the restored tab, the
            // launched one, or null if neither opened).
            using var shell = new ShellViewModel(state);
            var window = new Views.MainWindow { DataContext = shell, Width = 1280, Height = 800 };

            // Read at the moment of the offer, not after the run: whether a document was
            // open *then* is the thing under test. Null when nothing was ever offered.
            bool? openAtOffer = null;
            Core.Recovery.RecoverableSession? offered = null;
            window.AnswerRecoveryForTest = session =>
            {
                openAtOffer = shell.HasDocuments;
                offered = session;
                return answer;
            };
            window.AnswerUnsavedChangesForTest = () => Views.UnsavedChangesWindow.Decision.DontSave;
            window.SkipRecoveryOffer = capture;

            Views.MainWindow.WaitsForHandedOverDocument = late;
            Views.MainWindow.HandedOverDocumentGrace = LateHandOverGrace;
            try
            {
                if (!late)
                    window.OpenFromSystem(launched);
                window.Show();
                if (late)
                {
                    // As macOS delivers a cold launch's Apple Event: after the window.
                    PumpFor(TimeSpan.FromMilliseconds(100));
                    window.OpenFromSystem(launched);
                }
                PumpUntil(() => window.LaunchSequence.IsCompleted, TimeSpan.FromSeconds(30));
                assert(window, window.Active, openAtOffer, offered);
            }
            finally
            {
                Views.MainWindow.WaitsForHandedOverDocument = OperatingSystem.IsMacOS();
                Views.MainWindow.HandedOverDocumentGrace = TimeSpan.FromMilliseconds(750);
                window.SkipCloseConfirmation();
                window.Close();
            }
        }
        finally
        {
            try { Directory.Delete(state, recursive: true); } catch (IOException) { }
        }
    }

    private static bool SamePath(string? actual, string expected) =>
        actual is not null && Core.Recovery.LaunchedDocument.SameFile(actual, expected);

    /// <summary>How much of an area of a page is drawn near black in a picture of the whole page.</summary>
    private static double DarkShare(global::Avalonia.Media.Imaging.WriteableBitmap? picture, PageViewModel page, PdfRect area)
    {
        if (picture is null)
            return -1;
        using var frame = picture.Lock();
        var sx = frame.Size.Width / page.PointWidth;
        var sy = frame.Size.Height / page.PointHeight;
        int dark = 0, all = 0;
        for (var y = (int)Math.Ceiling(area.Y * sy); y < (int)((area.Y + area.Height) * sy); y++)
            for (var x = (int)Math.Ceiling(area.X * sx); x < (int)((area.X + area.Width) * sx); x++)
            {
                var pixel = System.Runtime.InteropServices.Marshal.ReadInt32(frame.Address, y * frame.RowBytes + x * 4);
                all++;
                if ((pixel & 0xFF) < 64 && ((pixel >> 8) & 0xFF) < 64 && ((pixel >> 16) & 0xFF) < 64)
                    dark++;
            }
        return all == 0 ? -1 : (double)dark / all;
    }

    /// <summary>Runs the dispatcher until the condition holds, or gives up. Real time passes: the view model's work is on a thread pool.</summary>
    private static void PumpUntil(Func<bool> done, TimeSpan timeout)
    {
        var deadline = DateTime.UtcNow + timeout;
        while (!done() && DateTime.UtcNow < deadline)
        {
            global::Avalonia.Threading.Dispatcher.UIThread.RunJobs();
            Thread.Sleep(5);
        }
        global::Avalonia.Threading.Dispatcher.UIThread.RunJobs();
    }

    private static void PumpFor(TimeSpan span)
    {
        var deadline = DateTime.UtcNow + span;
        PumpUntil(() => DateTime.UtcNow >= deadline, span + TimeSpan.FromSeconds(1));
    }

    /// <summary>
    /// The app menu's first item, the window it opens, and the notices that window
    /// leads to (#176). Driven through the menu item and the button rather than by
    /// constructing the windows, because "the first thing App Review sees" is the
    /// menu item, and a window nothing opens is no fix.
    /// </summary>
    private static void CheckAboutWindow(string dir, string state, Action<string, bool> check)
    {
        EnsureHeadlessPlatform();

        using var shell = new ShellViewModel(state);
        var vm = shell.CreateDocument();
        vm.Open(Path.Combine(dir, "fixture.pdf"));
        shell.AddTab(vm);
        var window = new Views.MainWindow { DataContext = shell, Width = 1280, Height = 800 };
        window.Show();
        MenuProbe.Pump();

        // 1. The app menu. Avalonia builds its own — "About Avalonia", opening a panel
        //    about the framework — only when the Application carries none of its own.
        var application = global::Avalonia.Application.Current!;
        var appMenu = global::Avalonia.Controls.NativeMenu.GetMenu(application);
        var first = appMenu?.Items.OfType<global::Avalonia.Controls.NativeMenuItem>().FirstOrDefault();
        check($"the app menu's first item is About MegaPDF (\"{first?.Header}\")",
              first?.Header == Strings.AboutMegaPDF);
        // Since #191 the whole app menu is ours, because Avalonia's own Services, Hide,
        // Hide Others, Show All and Quit carry English titles compiled into the
        // framework and could not be translated from outside. Each one is checked by
        // the string it should show, so a French run would have caught the bug this
        // replaced: none of these headers is an English literal here.
        var appMenuHeaders = appMenu?.Items
            .OfType<global::Avalonia.Controls.NativeMenuItem>()
            .Select(i => i.Header)
            .ToList() ?? [];
        var appName = application.Name ?? "MegaPDF";
        foreach (var wanted in new[]
                 {
                     Strings.AboutMegaPDF, Strings.MenuHideApp(appName),
                     Strings.MenuHideOthers, Strings.MenuShowAll, Strings.MenuQuitApp(appName),
                 })
            check($"the app menu carries {wanted}", appMenuHeaders.Contains(wanted));
        // Services is the system's own, and the marker Avalonia uses to ask for it is
        // registered when the macOS platform initialises — which the headless platform
        // these checks run on never does. So the rule here is the one that holds
        // either way: the item is present with a submenu for macOS to fill, or it is
        // absent. Never present and empty, which would open on nothing. That it really
        // does appear is checked on a Mac, through the menu bar's accessibility tree.
        var services = appMenu?.Items.OfType<global::Avalonia.Controls.NativeMenuItem>()
            .FirstOrDefault(i => i.Header == Strings.MenuServices);
        check(services is null
                  ? "no Services item, this platform having no system to fill one"
                  : "Services is there, with a submenu for macOS to fill",
              services is null || services.Menu is not null);
        // Hide Others is ⌥⌘H on a Mac. Avalonia's own item had ⌥⌘Q, which macOS uses
        // for Quit and Keep Windows (#191).
        var hideOthers = appMenu?.Items.OfType<global::Avalonia.Controls.NativeMenuItem>()
            .FirstOrDefault(i => i.Header == Strings.MenuHideOthers);
        check($"and Hide Others is on {hideOthers?.Gesture}",
              hideOthers?.Gesture is { Key: Key.H } g
              && g.KeyModifiers == (KeyModifiers.Meta | KeyModifiers.Alt));

        // 2. Choosing it opens the About window.
        (first as global::Avalonia.Controls.INativeMenuItemExporterEventsImplBridge)?.RaiseClicked();
        MenuProbe.Pump();
        var about = App.CurrentAbout;
        check("choosing it opens About MegaPDF", about is { IsVisible: true });
        if (about is null)
        {
            window.Close();
            MenuProbe.Pump();
            return;
        }

        // 3. What it says. The version comes from the bundle's Info.plist when there is
        //    one, so this compares against the same source rather than a literal.
        var texts = about.GetLogicalDescendants()
            .OfType<global::Avalonia.Controls.TextBlock>()
            .Select(t => t.Text ?? "")
            .ToList();
        check($"it shows the app's name, not the framework's ({string.Join(" / ", texts.Take(2))})",
              texts.Contains("MegaPDF"));
        check($"it shows the version ({AppInfo.VersionLabel})",
              texts.Contains(AppInfo.VersionLabel) && AppInfo.VersionLabel.Any(char.IsDigit));
        check("it shows the copyright", texts.Contains(Strings.Copyright));
        check("it shows the credit the other three platforms carry", texts.Contains(Strings.SpecialThanks));
        check($"it links to the support page ({AppInfo.SupportUrl})",
              about.SupportLink.NavigateUri?.ToString() == AppInfo.SupportUrl
              && about.SupportLink.Content as string == Strings.SupportLink);
        check($"it labels the source link \"{Strings.SourceCodeLink}\"", about.ProjectLink.Content as string == Strings.SourceCodeLink);
        check($"it links to the source ({AppInfo.ProjectUrl})",
              about.ProjectLink.NavigateUri?.ToString() == AppInfo.ProjectUrl);
        check($"and its notices button is labelled \"{Strings.ThirdPartyNoticesEllipsis}\"",
              about.NoticesButton.Content as string == Strings.ThirdPartyNoticesEllipsis);

        // 4. The button opens the notices, and they are the ones that shipped.
        about.NoticesButton.RaiseEvent(new global::Avalonia.Interactivity.RoutedEventArgs(
            global::Avalonia.Controls.Button.ClickEvent));
        MenuProbe.Pump();
        var notices = App.CurrentNotices;
        check("the notices button opens the notices window", notices is { IsVisible: true });
        if (notices is not null)
        {
            // Loaded synchronously: the headless pump does not run the Task the window
            // starts in its constructor to completion in any bounded number of frames.
            notices.LoadNow();
            MenuProbe.Pump();
            var text = notices.Notices ?? "";
            check($"which has the notices in it ({text.Length:N0} characters)", text.Length > 10_000);
            check($"laid out as {notices.Paragraphs.ItemCount:N0} paragraphs rather than one text layout",
                  notices.Paragraphs.ItemCount > 100 && notices.Paragraphs.IsVisible);
            foreach (var required in new[] { "PDFium", "Avalonia", "SkiaSharp", "HarfBuzzSharp", "Apache License" })
                check($"  naming {required}", text.Contains(required, StringComparison.Ordinal));

            // The whole point of #176: the text on screen is the file in the bundle.
            if (AppInfo.BundledNoticesPath is { } bundled)
            {
                check($"the text is the bundle's own {Path.GetFileName(bundled)}",
                      text == File.ReadAllText(bundled));
                check("  and the copy embedded in the app agrees with it",
                      AppInfo.EmbeddedNoticesText() == text);
            }
            else
            {
                check("not running from a .app, so the embedded copy is what is shown",
                      text == AppInfo.EmbeddedNoticesText());
            }
            notices.Close();
            MenuProbe.Pump();
        }
        about.Close();
        MenuProbe.Pump();

        // 5. The menu bar routes the issue also asked for: ⌘W, and the two menus every
        //    Mac app has.
        var close = window.MenuBarItem("Close");
        check($"File > {close?.Header} is in the menu bar, on {close?.Gesture}",
              close is { Gesture: not null } && close.Gesture.Key == Key.W);
        var headers = global::Avalonia.Controls.NativeMenu.GetMenu(window)?.Items
            .OfType<global::Avalonia.Controls.NativeMenuItem>().Select(i => i.Header).ToList() ?? [];
        check($"the menu bar is {string.Join(" / ", headers)}",
              headers.Contains(Strings.MenuWindow) && headers.Contains(Strings.MenuHelp));
        check("and Help reaches the notices without going through About",
              window.MenuBarItem("Notices") is not null);

        window.Close();
        MenuProbe.Pump();
    }

    /// <summary>
    /// The Linux route to About and the third-party notices (#571): through the real
    /// More menu, by a real click, exactly as a person on X11 or Wayland has to reach
    /// it — unlike <see cref="CheckAboutWindow"/>, which raises the application menu
    /// item's click handler directly and so proves nothing about whether anything on
    /// screen can reach it.
    /// </summary>
    private static void CheckLinuxAboutRoute(string dir, string state, Action<string, bool> check)
    {
        EnsureHeadlessPlatform();

        using var shell = new ShellViewModel(state);
        var vm = shell.CreateDocument();
        vm.Open(Path.Combine(dir, "fixture.pdf"));
        shell.AddTab(vm);
        var window = new Views.MainWindow { DataContext = shell, Width = 1280, Height = 800 };
        window.Show();
        MenuProbe.Pump();

        // 1. More — the same place Options already lives — carries About MegaPDF.
        var more = MenuProbe.Open(window, window.MoreButton);
        check($"More carries About MegaPDF ({more.Detail})", more.Headers.Contains(Strings.AboutMegaPDF));

        // 2. A real click on the presented entry opens the real window — not a direct
        //    call to App.ShowAbout(), which would pass whether or not the menu built it.
        more.Click(Strings.AboutMegaPDF);
        var about = App.CurrentAbout;
        check("clicking it opens About MegaPDF", about is { IsVisible: true });
        if (about is null)
        {
            window.Close();
            MenuProbe.Pump();
            return;
        }

        // 3. What it shows is the running build's own version, not a stale literal —
        //    the first fact the support page (#418) asks a person to report.
        var texts = about.GetLogicalDescendants().OfType<global::Avalonia.Controls.TextBlock>()
            .Select(t => t.Text ?? "").ToList();
        check($"it shows the real version ({AppInfo.VersionLabel})",
              texts.Contains(AppInfo.VersionLabel) && AppInfo.VersionLabel.Any(char.IsDigit));

        // 4. From there, the third-party notices are one click away and are not an
        //    empty pane — a compliance obligation, not a convenience (#571).
        about.NoticesButton.RaiseEvent(new global::Avalonia.Interactivity.RoutedEventArgs(
            global::Avalonia.Controls.Button.ClickEvent));
        MenuProbe.Pump();
        var notices = App.CurrentNotices;
        check("its notices button opens the notices window", notices is { IsVisible: true });
        if (notices is not null)
        {
            // Loaded synchronously, as CheckAboutWindow's own notices check does: the
            // headless pump does not run the window's loading Task to completion in any
            // bounded number of frames.
            notices.LoadNow();
            MenuProbe.Pump();
            var text = notices.Notices ?? "";
            check($"which holds real licence text, not an empty pane ({text.Length:N0} characters)",
                  text.Length > 10_000);
            check($"  naming the libraries this build actually ships",
                  new[] { "PDFium", "Avalonia", "SkiaSharp", "HarfBuzzSharp" }
                      .All(name => text.Contains(name, StringComparison.Ordinal)));
            notices.Close();
            MenuProbe.Pump();
        }

        about.Close();
        MenuProbe.Pump();
        window.Close();
        MenuProbe.Pump();
    }

    /// <summary>
    /// Opens More and the zoom menu by clicking them, at a width where commands overflow
    /// and one where they do not, and checks what was presented rather than what was
    /// filled in: a menu can hold its items and still show none of them.
    /// </summary>
    private static bool _headlessStarted;

    /// <summary>
    /// The headless platform, set up once. Avalonia allows one setup per process, and
    /// more than one check now wants a real window (#144, #176).
    /// </summary>
    /// <summary>
    /// Ctrl+W and Ctrl+Q on Linux (#158), driven in a real window on the headless
    /// platform.
    ///
    /// What has to be proved is not that a key runs a command — it is that both keys
    /// go through the same question the window's close button asks, because the
    /// 2026-09-18 RC pass found them going through nothing at all (#146). So the
    /// changed document is driven as well as the clean one, and Cancel is checked for
    /// what it leaves behind rather than for having been offered.
    ///
    /// Quit stops at <c>MainWindow.RequestQuit</c> here: this platform is set up with
    /// <c>SetupWithoutStarting</c>, so there is no application lifetime to call
    /// <c>TryShutdown</c> on. That the raised ShutdownRequested then puts the question
    /// is App.axaml.cs's, and is what the Xvfb rig in docs/qa drives end to end.
    /// </summary>
    private static void CheckLinuxCloseAndQuit(string dir, string state, Action<string, bool> check)
    {
        EnsureHeadlessPlatform();

        var fixture = Path.Combine(dir, "fixture.pdf");
        // The drawn checkbox the first check in this file clicks: one click, one changed
        // document, and no dialog in the way of getting there.
        var tick = new PdfPoint(78, 186);

        // A window per scenario: closing one disposes its view model (MainWindow.OnClosed),
        // so none of them can be reused afterwards.
        (DocumentViewModel Vm, Views.MainWindow Window) Open()
        {
            // One tab (#348): Ctrl+W closes the window itself, exactly as it always
            // did — the plan's decision that closing the *last* tab closes the window
            // (Safari/Preview/GNOME convention) makes every existing row below still
            // mean what it always meant.
            var shell = new ShellViewModel(state);
            var vm = shell.CreateDocument();
            vm.Open(fixture);
            shell.AddTab(vm);
            var window = new Views.MainWindow { DataContext = shell, Width = 1280, Height = 800 };
            window.Show();
            MenuProbe.Pump();
            return (vm, window);
        }

        static void Press(Views.MainWindow window, Key key, PhysicalKey physical, string text)
        {
            HeadlessWindowExtensions.KeyPress(window, key, RawInputModifiers.Control, physical, text);
            // The key-down is allowed to close the window, and Ctrl+W on a clean
            // document does exactly that. The platform window goes with it, so there is
            // nothing left to deliver the release to — which is the pass, not a fault.
            if (window.IsVisible)
                HeadlessWindowExtensions.KeyRelease(window, key, RawInputModifiers.Control, physical, text);
            MenuProbe.Pump();
        }

        // 1. The bindings are on the window at all — the RC pass's finding was that
        //    Close existed only as a NativeMenuItem gesture nothing on X11 hosts.
        {
            var (vm, window) = Open();
            var bound = window.KeyBindings
                .Select(b => b.Gesture)
                .Where(g => g is not null && g.KeyModifiers == KeyModifiers.Control)
                .Select(g => g!.Key)
                .ToHashSet();
            check($"Ctrl+W and Ctrl+Q are window key bindings ({window.KeyBindings.Count} bindings in all)",
                  bound.Contains(Key.W) && bound.Contains(Key.Q));
            // Deliberate: minimizing is the window manager's on GNOME and KDE, not the
            // application's, so the Mac's ⌘M is not mirrored here.
            check("  and Ctrl+M is not, because minimizing is the desktop's on GNOME and KDE",
                  !bound.Contains(Key.M));
            window.SkipCloseConfirmation();
            window.Close();
            MenuProbe.Pump();
            vm.Dispose();
        }

        // 2. A clean document: Ctrl+W closes the window and asks nothing.
        {
            var (vm, window) = Open();
            check("a clean document: nothing is changed before Ctrl+W", vm.IsDocumentOpen && !vm.IsDirty);
            Press(window, Key.W, PhysicalKey.W, "w");
            PumpUntil(() => !window.IsVisible, TimeSpan.FromSeconds(5));
            check($"  Ctrl+W closes the window, asking nothing ({window.UnsavedChangesAsked} question(s) put)",
                  !window.IsVisible && window.UnsavedChangesAsked == 0);
            vm.Dispose();
        }

        // 3. A changed document: Ctrl+W asks, and Cancel keeps the document.
        {
            var (vm, window) = Open();
            vm.HandlePageClick(0, tick);
            // #548: with a window attached the click's own edit runs off the UI thread
            // (#145), the same as every other click-then-assert pair in this file (see
            // e.g. the reading-mode checks' PumpUntil(() => vm.IsDirty && !vm.Busy.IsBusy,
            // ...)) — a bare MenuProbe.Pump() here asserted on IsDirty before that work
            // had necessarily finished, which is what a loaded machine occasionally
            // caught: nothing wrong with the click, just a check that had not waited for
            // it. This is not the busy-indicator's own 0.5 s/0.3 s timing (#515 gave that
            // an injectable clock, but freezing it here changed nothing, because it was
            // never the deadline in the way) — it is the edit itself, still in flight.
            PumpUntil(() => vm.IsDirty && !vm.Busy.IsBusy, TimeSpan.FromSeconds(5));
            check("a changed document: the tick made it dirty", vm.IsDirty);

            window.AnswerUnsavedChangesForTest = () => Views.UnsavedChangesWindow.Decision.Cancel;
            Press(window, Key.W, PhysicalKey.W, "w");
            PumpUntil(() => window.UnsavedChangesAsked > 0, TimeSpan.FromSeconds(5));
            MenuProbe.Pump();
            check($"  Ctrl+W puts the unsaved-changes question ({window.UnsavedChangesAsked} time(s))",
                  window.UnsavedChangesAsked == 1);
            check("  and Cancel keeps the window, the document and the change",
                  window.IsVisible && vm.IsDocumentOpen && vm.IsDirty);

            // The same window, answered the other way: Don't Save lets the close through.
            window.AnswerUnsavedChangesForTest = () => Views.UnsavedChangesWindow.Decision.DontSave;
            Press(window, Key.W, PhysicalKey.W, "w");
            PumpUntil(() => !window.IsVisible, TimeSpan.FromSeconds(5));
            check($"  asked again on the next Ctrl+W ({window.UnsavedChangesAsked} in all), Don't Save closes it",
                  window.UnsavedChangesAsked == 2 && !window.IsVisible);
            vm.Dispose();
        }

        // 4. Ctrl+Q reaches the application's own quit, on both a clean and a changed
        //    document — and asks for it rather than closing the window behind its back,
        //    which is what makes App's ShutdownRequested handler the one place the
        //    question is put.
        foreach (var dirty in new[] { false, true })
        {
            var (vm, window) = Open();
            if (dirty)
            {
                vm.HandlePageClick(0, tick);
                // #548: same wait as scenario 3 above — the click's edit runs off the UI
                // thread with a window attached, and NeedsConfirmationBeforeClose below
                // reads vm.IsDirty, so this has to be settled first.
                PumpUntil(() => vm.IsDirty && !vm.Busy.IsBusy, TimeSpan.FromSeconds(5));
            }
            var asked = 0;
            window.QuitForTest = () => asked++;
            Press(window, Key.Q, PhysicalKey.Q, "q");
            PumpUntil(() => asked > 0, TimeSpan.FromSeconds(5));
            check($"Ctrl+Q with {(dirty ? "a changed" : "a clean")} document asks the application to quit ({asked})",
                  asked == 1);
            check("  the window is still the app's to close, not closed under it",
                  window.IsVisible);
            // The condition App's ShutdownRequested handler branches on, which is what
            // decides whether the quit stops to ask.
            check($"  and it would {(dirty ? "" : "not ")}stop to ask first",
                  window.NeedsConfirmationBeforeClose == dirty);
            window.SkipCloseConfirmation();
            window.Close();
            MenuProbe.Pump();
            vm.Dispose();
        }
    }

    /// <summary>
    /// #633, the question before a save or a password change takes away the undo history,
    /// in a real window on the headless platform. A password change clears the history
    /// whether or not Flatten when saving is on, because it writes the file and reopens it;
    /// a save clears it only with that setting on, and asks once per open document so Ctrl+S
    /// is not a dialog every time. Cancel leaves everything as it was.
    ///
    /// A headless window has no <c>IStorageFile</c>, so a Save stops at <c>NowhereToSave</c>
    /// and the Password command at its <c>OpenedFile</c> check. Both questions are put before
    /// those checks, which is what makes them testable here; that the flatten clears the
    /// history is proved elsewhere in this file (the "Flatten on save bakes it in" check).
    /// </summary>
    private static void CheckUndoLossQuestion(string dir, string state, Action<string, bool> check)
    {
        EnsureHeadlessPlatform();

        // A copy, so nothing in dir is touched whatever a check does to it.
        var copy = Path.Combine(Path.GetTempPath(), $"megapdf-selftest-undoloss-{Guid.NewGuid():N}.pdf");
        File.Copy(Path.Combine(dir, "fixture.pdf"), copy, overwrite: true);
        // The drawn checkbox the other checks in this file click: one click, one undoable edit.
        var tick = new PdfPoint(78, 186);

        (ShellViewModel Shell, DocumentViewModel Vm, Views.MainWindow Window) Open(string path)
        {
            var shell = new ShellViewModel(state);
            var vm = shell.CreateDocument();
            vm.Open(path);
            shell.AddTab(vm);
            var window = new Views.MainWindow { DataContext = shell, Width = 1280, Height = 800 };
            window.SkipRecoveryOffer = true;
            window.Show();
            MenuProbe.Pump();
            return (shell, vm, window);
        }

        void Edit(DocumentViewModel vm)
        {
            vm.HandlePageClick(0, tick);
            PumpUntil(() => vm.IsDirty && !vm.Busy.IsBusy, TimeSpan.FromSeconds(5));
        }

        void Done(ShellViewModel shell, Views.MainWindow window)
        {
            window.SkipCloseConfirmation();
            window.Close();
            MenuProbe.Pump();
            shell.Dispose();
        }

        try
        {
            // 1. An edit, with Flatten when saving on: there is history to lose.
            {
                var (shell, vm, window) = Open(copy);
                var flattenAtStart = vm.FlattenOnSave;
                try
                {
                    vm.FlattenOnSave = true;
                    Edit(vm);
                    check("there is something to undo, and the document is changed", vm.CanUndo && vm.IsDirty);

                    // 2. Save puts the question, and Cancel stops there.
                    UndoLossReason? asked = null;
                    window.AnswerUndoLossForTest = r => { asked = r; return false; };
                    vm.SaveCommand.Execute(null);
                    PumpUntil(() => window.UndoLossAsked > 0, TimeSpan.FromSeconds(5));
                    MenuProbe.Pump();
                    check($"Save with flatten on and an edit puts the question ({window.UndoLossAsked} time(s))",
                          window.UndoLossAsked == 1);
                    check("  for the flatten reason", asked == UndoLossReason.Flatten);
                    check("  Cancel keeps the undo history and the unsaved change", vm.CanUndo && vm.IsDirty);
                    check("  and stops at the question, not after it", vm.Status != Strings.NowhereToSave);

                    // 3. The real window's words, and its buttons.
                    var flatten = new Views.ConfirmUndoLossWindow();
                    flatten.SetReason(UndoLossReason.Flatten);
                    check("the window's title is the undo-history title",
                          flatten.PromptText.Text == Strings.UndoLossTitle && flatten.Title == Strings.UndoLossTitle);
                    check("  its body, for a save, is the flatten wording", flatten.BodyText.Text == Strings.UndoLossFlattenBody);
                    check("  its action reads Save", Equals(flatten.ContinueButton.Content, Strings.Save));
                    check("  the action is the default button, not Cancel", flatten.ContinueButton.IsDefault && !flatten.CancelButton.IsDefault);
                    check("  Cancel is the Escape button", flatten.CancelButton.IsCancel);
                    check("  Save comes with Cancel only: there is no Don't-ask-again tick",
                          !global::Avalonia.LogicalTree.LogicalExtensions.GetLogicalDescendants(flatten).OfType<global::Avalonia.Controls.CheckBox>().Any());
                    // #683: the export's question, one page and several.
                    var one = new Views.ReadScansWindow(1);
                    var many = new Views.ReadScansWindow(12);
                    check("the read-scans window has its own words for one page", one.BodyText.Text == Strings.ReadScansBodyOne);
                    check("  and counts several", many.BodyText.Text == Strings.ReadScansBodyMany(12));
                    check("  reading is the default button, and Cancel is the Escape button",
                          many.ReadButton.IsDefault && !many.WithoutReadingButton.IsDefault && many.CancelButton.IsCancel);
                    check("  closing it without a choice exports nothing", many.Answer == ReadScansAnswer.Cancel);
                    var password = new Views.ConfirmUndoLossWindow();
                    password.SetReason(UndoLossReason.PasswordChange);
                    check("  its body, for a password, is the password wording", password.BodyText.Text == Strings.UndoLossPasswordBody);
                    check("  its action reads Continue", Equals(password.ContinueButton.Content, Strings.Continue));
                    // #602: nothing here may read as the document being encrypted, or as a
                    // signature (the word the app also uses for the picture someone places).
                    var everything = $"{Strings.UndoLossTitle} {Strings.UndoLossFlattenBody} {Strings.UndoLossPasswordBody} {Strings.Save} {Strings.Continue}";
                    var forbidden = new[] { "encrypt", "signed", "digital" };
                    var found = forbidden.Where(w => everything.Contains(w, StringComparison.OrdinalIgnoreCase)).ToList();
                    check($"  and nothing in it can be read as encryption or a digital signature ({(found.Count == 0 ? "no such word" : string.Join(", ", found))})",
                          found.Count == 0);

                    // 4. Save, answered Save: asked, remembered for this document.
                    window.AnswerUndoLossForTest = _ => true;
                    vm.SaveCommand.Execute(null);
                    PumpUntil(() => window.UndoLossAsked > 1, TimeSpan.FromSeconds(5));
                    MenuProbe.Pump();
                    check($"answering Save: the question was put again ({window.UndoLossAsked} in all)", window.UndoLossAsked == 2);
                    check("  and is remembered for this document", vm.UndoLossAcknowledged);

                    // 5. Once per open document.
                    Edit(vm);
                    vm.SaveCommand.Execute(null);
                    MenuProbe.Pump();
                    PumpFor(TimeSpan.FromMilliseconds(300));
                    check($"the next Save, after a fresh edit, does not ask ({window.UndoLossAsked} in all)", window.UndoLossAsked == 2);

                    // 6. Flatten off never asks.
                    vm.FlattenOnSave = false;
                    Edit(vm);
                    vm.SaveCommand.Execute(null);
                    MenuProbe.Pump();
                    PumpFor(TimeSpan.FromMilliseconds(300));
                    check($"with flatten off, Save does not ask ({window.UndoLossAsked} in all)", window.UndoLossAsked == 2);

                    // 7. The Password command asks flatten or no flatten, and Cancel opens no dialog.
                    Edit(vm);
                    asked = null;
                    window.AnswerUndoLossForTest = r => { asked = r; return false; };
                    var changing = window.ChangeSecurityAsync();
                    PumpUntil(() => changing.IsCompleted, TimeSpan.FromSeconds(5));
                    MenuProbe.Pump();
                    check($"the Password command asks, with flatten off ({window.UndoLossAsked} in all)", window.UndoLossAsked == 3);
                    check("  for the password reason", asked == UndoLossReason.PasswordChange);
                    check("  Cancel opens no password window", window.OwnedWindows.Count == 0);
                    check("  and keeps the undo history", vm.CanUndo);

                    // 8. A reopen resets the once-per-document rule.
                    vm.Open(copy);
                    check("a reopened document has not been asked about", !vm.UndoLossAcknowledged);
                }
                finally
                {
                    vm.FlattenOnSave = flattenAtStart;
                    Done(shell, window);
                }
            }

            // 9. Closing does not ask a second question: the history goes with the document.
            {
                var (shell, vm, window) = Open(copy);
                var flattenAtStart = vm.FlattenOnSave;
                try
                {
                    vm.FlattenOnSave = true;
                    Edit(vm);
                    window.AnswerUndoLossForTest = _ => true;
                    window.AnswerUnsavedChangesForTest = () => Views.UnsavedChangesWindow.Decision.Save;
                    // The route window close, Ctrl+W/Cmd+W and Quit all share, so this holds on
                    // both desktops without a keyboard shortcut that differs between them. A
                    // headless Save then stops at NowhereToSave, so closing is refused: false.
                    var closing = window.ConfirmCloseForQuitAsync();
                    PumpUntil(() => closing.IsCompleted, TimeSpan.FromSeconds(5));
                    MenuProbe.Pump();
                    check($"closing a changed document asks Save changes ({window.UnsavedChangesAsked} time(s))", window.UnsavedChangesAsked == 1);
                    check($"  and answering Save does not put the undo question as well ({window.UndoLossAsked} asked)", window.UndoLossAsked == 0);
                }
                finally
                {
                    vm.FlattenOnSave = flattenAtStart;
                    Done(shell, window);
                }
            }
        }
        finally
        {
            try { File.Delete(copy); } catch { /* best-effort scratch cleanup */ }
        }
    }

    private static void EnsureHeadlessPlatform()
    {
        if (_headlessStarted)
            return;
        AppBuilder.Configure<App>()
            .UseSkia()
            .UseHeadless(new global::Avalonia.Headless.AvaloniaHeadlessPlatformOptions { UseHeadlessDrawing = false })
            .SetupWithoutStarting();
        _headlessStarted = true;
    }

    /// <summary>
    /// The two screens that used to lay out past the frame at the window's declared
    /// minimum (#237): the find bar and the empty state, at 480×360, in all three
    /// languages — English lost the least and French the most, because "Précédent" and
    /// "Suivant" are wider than "Previous" and "Next".
    ///
    /// Measured in a real window on the headless platform, because the defect was
    /// invisible to every view-model check in this file: the commands all worked, and
    /// Done was simply painted where nobody could click it.
    /// </summary>
    private static void CheckMinimumWindow(string dir, string state, Action<string, bool> check)
    {
        EnsureHeadlessPlatform();

        var ui = CultureInfo.CurrentUICulture;
        var formats = CultureInfo.CurrentCulture;
        // The minimum the window declares, which is the size this is all about
        // (MainWindow.axaml:10). Read from the window rather than written out again,
        // so raising the minimum one day does not leave a check quietly asserting the
        // old one.
        try
        {
            foreach (var tag in new[] { "en", "fr-CA", "fr-FR", "es-MX", "es-ES" })
            {
                var culture = CultureInfo.GetCultureInfo(tag);
                CultureInfo.DefaultThreadCurrentUICulture = culture;
                CultureInfo.DefaultThreadCurrentCulture = culture;
                CultureInfo.CurrentUICulture = culture;
                CultureInfo.CurrentCulture = culture;

                using var shell = new ShellViewModel(state);
                var vm = shell.CreateDocument();
                var window = new Views.MainWindow { DataContext = shell };
                window.Width = window.MinWidth;
                window.Height = window.MinHeight;
                window.Show();
                Pump();

                // --- The empty state, with recents to show ---
                //
                // The list used to run on under the status line and off the bottom
                // edge, and its scrollbar track with it. `vm` is not a tab yet (#348):
                // the empty state is Shell.HasDocuments == false, which an added-but-
                // unopened tab would break.
                foreach (var name in new[] { "fixture.pdf", "demo.pdf", "stamped.pdf" })
                {
                    var path = Path.Combine(dir, name);
                    if (File.Exists(path))
                        shell.RememberRecent(path, null);
                }
                Pump();
                check($"[{tag}] at {window.Width:F0}×{window.Height:F0} the empty state shows its recents ({shell.Recents.Count})",
                      shell.ShowEmptyState && shell.HasRecents && window.RecentList.IsVisible);

                // Both ends of the block, in the window's own coordinates. Not the
                // empty-state container's own bounds: those are the rectangle it was
                // given, which is inside the viewport whatever the children do — the
                // whole defect was children drawn outside it.
                var toolbarBottom = Bottom(window.ToolbarHost, window);
                var statusTop = Top(window.StatusBarHost, window);
                var titleTop = Top(window.EmptyStateTitle, window);
                check($"  starting below the toolbar (title from {titleTop:F0} DIP, toolbar ends at {toolbarBottom:F0})",
                      titleTop >= toolbarBottom - 0.5);
                var listBottom = Bottom(window.RecentList, window);
                check($"  and the recents list ending above the status line, scrollbar track and all "
                      + $"(list to {listBottom:F0} DIP, status line from {statusTop:F0})",
                      listBottom <= statusTop + 0.5);
                check($"  and the list still scrolls rather than being cut to nothing ({window.RecentList.Bounds.Height:F0} DIP tall)",
                      window.RecentList.Bounds.Height > 0);

                // --- The find bar ---
                //
                // Done used to be off the right edge in every language, which left no
                // way at all to close find without the keyboard.
                // The demo agreement in the running language, so the counter reads a
                // count rather than "Not found" — the two are different widths and the
                // row has to hold either.
                var demo = new[] { tag == "fr-FR" ? "demo-fr-FR.pdf" : tag == "fr-CA" ? "demo-fr.pdf" : tag == "es-ES" ? "demo-es-ES.pdf" : tag == "es-MX" ? "demo-es.pdf" : "demo.pdf", "fixture.pdf" }
                    .Select(name => Path.Combine(dir, name)).First(File.Exists);
                vm.Open(demo);
                shell.AddTab(vm);
                Pump();
                // Opened the way --screenshot-state find opens it: the view model's flag
                // and the real box, because the box is what the typing path fills.
                vm.IsFindOpen = true;
                window.FindBox.Text = DemoContent.SearchTerm;
                vm.Search(DemoContent.SearchTerm);
                Pump();
                check($"[{tag}] at {window.Width:F0} DIP the find bar fits ({window.DescribeFindBar()})",
                      window.FindBarRightEdge(window.CloseFindButton)
                          <= window.FindBarHost.Bounds.Width - window.FindBarHost.Padding.Right + 0.5);
                check("  with Previous and Next still there, as chevrons",
                      window.FindPreviousButton.IsVisible && window.FindNextButton.IsVisible
                      && window.FindPreviousGlyph.IsVisible && window.FindNextGlyph.IsVisible);
                check("  and their words still read out, though they are not showing",
                      AutomationProperties.GetName(window.FindPreviousButton) == Strings.Previous
                      && AutomationProperties.GetName(window.FindNextButton) == Strings.Next);
                check("  and hovering one says which it is",
                      ToolTip.GetTip(window.FindPreviousButton) as string == Strings.Previous
                      && ToolTip.GetTip(window.FindNextButton) as string == Strings.Next);
                check($"  and the counter is not cut mid-word (\"{vm.MatchSummary}\")",
                      double.IsInfinity(window.FindMatchSummary.MaxWidth)
                      || window.FindMatchSummary.MaxWidth >= window.FindMatchSummary.DesiredSize.Width);

                // Wide again, and the words come back: the narrow step is a step, not a
                // one-way door.
                window.Width = 1280;
                Pump();
                check("  the words come back when the window is widened again",
                      window.FindPreviousLabel.IsVisible && window.FindNextLabel.IsVisible
                      && ToolTip.GetTip(window.FindPreviousButton) is null);

                window.Close();
                Pump();
            }
        }
        finally
        {
            CultureInfo.DefaultThreadCurrentUICulture = ui;
            CultureInfo.DefaultThreadCurrentCulture = formats;
            CultureInfo.CurrentUICulture = ui;
            CultureInfo.CurrentCulture = formats;
        }

        static double Top(Control control, Visual root) =>
            control.TranslatePoint(new Point(0, 0), root)?.Y ?? double.NaN;

        static double Bottom(Control control, Visual root) =>
            control.TranslatePoint(new Point(0, control.Bounds.Height), root)?.Y ?? double.NaN;

        static void Pump() => MenuProbe.Pump();
    }

    private static void CheckToolbarMenus(string dir, string state, Action<string, bool> check)
    {
        EnsureHeadlessPlatform();

        using var shell = new ShellViewModel(state);
        var vm = shell.CreateDocument();
        vm.Open(Path.Combine(dir, "fixture.pdf"));
        shell.AddTab(vm);
        var window = new Views.MainWindow { DataContext = shell, Width = 1280, Height = 800 };
        window.Show();
        Pump();

        // 480 is the window's minimum, where commands are sure to have overflowed into More.
        foreach (var width in new[] { 1280.0, 480.0 })
        {
            window.Width = width;
            Pump();

            var more = MenuProbe.Open(window, window.MoreButton);
            check($"at {width} DIP, clicking More opens a menu ({window.DescribeToolbar()})", more.IsOpen);
            check($"  which presents its entries ({more.Detail})",
                  more.Headers.Contains(Strings.SaveAs) && more.Headers.Contains(Strings.Print)
                  && more.Headers.Contains(Strings.Options));
            check($"  at a size that shows them ({more.Size.Width:F0}x{more.Size.Height:F0} DIP)",
                  more.Size.Width >= 100 && more.Size.Height >= 5 * 20);
            if (width < 1000)
                check("  led by the commands that overflowed", more.Headers.Contains(Strings.Redo));
            more.Close();
        }

        // The zoom control is on the row at full width.
        window.Width = 1280;
        Pump();
        vm.SetZoomCommand.Execute(2.0);
        Pump();
        var zoom = MenuProbe.Open(window, window.ZoomMenuButton);
        check("clicking the zoom level opens its menu", zoom.IsOpen);
        check($"  which presents the fits and the presets (presented {zoom.Headers.Count})",
              zoom.Headers.Contains(Strings.ActualSize) && zoom.Headers.Contains(Strings.FitPage)
              && zoom.Headers.Contains(Strings.ZoomPercent(100)));
        check($"  at a size that shows them ({zoom.Size.Width:F0}x{zoom.Size.Height:F0} DIP)",
              zoom.Size.Height >= 8 * 20);
        zoom.Click(Strings.ActualSize);
        check("  and choosing Actual size from it applies", Math.Abs(vm.Zoom - 1.0) < 0.001);

        // The same menu opened a second time still shows its entries.
        var again = MenuProbe.Open(window, window.ZoomMenuButton);
        check("opened again, it still presents its entries", again.Headers.Contains(Strings.FitWidth));
        again.Close();

        // Zoom in from the keyboard: Cmd+= as the menu shows it, and Cmd+Shift+=, which is
        // Cmd++ to anyone reading the key cap. Ctrl on Windows and Linux.
        var command = OperatingSystem.IsMacOS() ? RawInputModifiers.Meta : RawInputModifiers.Control;
        foreach (var (keys, modifiers) in new[] { ("Cmd+=", command), ("Cmd+Shift+=", command | RawInputModifiers.Shift) })
        {
            vm.SetZoomCommand.Execute(1.0);
            Pump();
            global::Avalonia.Headless.HeadlessWindowExtensions.KeyPress(window, global::Avalonia.Input.Key.OemPlus, modifiers,
                global::Avalonia.Input.PhysicalKey.Equal, modifiers.HasFlag(RawInputModifiers.Shift) ? "+" : "=");
            global::Avalonia.Headless.HeadlessWindowExtensions.KeyRelease(window, global::Avalonia.Input.Key.OemPlus, modifiers,
                global::Avalonia.Input.PhysicalKey.Equal, modifiers.HasFlag(RawInputModifiers.Shift) ? "+" : "=");
            Pump();
            check($"{keys} zooms in (100% -> {vm.Zoom * 100:F0}%)", vm.Zoom > 1.001);
        }

        // Cmd+S with nothing changed does nothing (#144). The window's key binding used to
        // run Save regardless of whether it could, and rewrote the file while Save sat
        // greyed out. This window has no file to write to, so a save would say so.
        global::Avalonia.Headless.HeadlessWindowExtensions.KeyPress(window, Key.S, command, PhysicalKey.S, "s");
        global::Avalonia.Headless.HeadlessWindowExtensions.KeyRelease(window, Key.S, command, PhysicalKey.S, "s");
        Pump();
        check($"Cmd+S with nothing changed does not save (status: {vm.Status})",
              !vm.IsDirty && vm.Status != Strings.NowhereToSave);

        // Space on the page must not also press the toolbar button that still has keyboard
        // focus (#144). Tab moves the page's focus ring, not keyboard focus, so a toolbar
        // button used from the keyboard keeps it. Seen once on a real Mac, after moving
        // through the More menu with the arrow keys: Space opened the line editor and the
        // More menu together. Not reproduced on a fresh launch, nor here; kept as a guard.
        vm.ClearPageFocus();
        window.MoreButton.Focus();
        Pump();
        global::Avalonia.Headless.HeadlessWindowExtensions.KeyPress(window, Key.Tab, RawInputModifiers.None, PhysicalKey.Tab, null);
        global::Avalonia.Headless.HeadlessWindowExtensions.KeyRelease(window, Key.Tab, RawInputModifiers.None, PhysicalKey.Tab, null);
        Pump();
        var spaceRegion = vm.PageFocus?.Kind;
        global::Avalonia.Headless.HeadlessWindowExtensions.KeyPress(window, Key.Space, RawInputModifiers.None, PhysicalKey.Space, " ");
        global::Avalonia.Headless.HeadlessWindowExtensions.KeyRelease(window, Key.Space, RawInputModifiers.None, PhysicalKey.Space, " ");
        Pump();
        check($"Space on a page region ({spaceRegion}) does not also press the focused More button",
              spaceRegion is not null && window.ToolbarMenuOf(window.MoreButton) is not { IsOpen: true });
        window.ToolbarMenuOf(window.MoreButton)?.Hide();
        global::Avalonia.Headless.HeadlessWindowExtensions.KeyPress(window, Key.Escape, RawInputModifiers.None, PhysicalKey.Escape, null);
        global::Avalonia.Headless.HeadlessWindowExtensions.KeyRelease(window, Key.Escape, RawInputModifiers.None, PhysicalKey.Escape, null);
        Pump();
        // #169: keyboard focus left on a toolbar button must not stay live behind work on the
        // page. A focused button disabled by the busy state must not hand focus to Undo, and
        // a click on the page takes focus off the toolbar, so a later Space or Enter can't
        // press Undo, Open or anything else behind the user's back.
        // Two waits, because this check kept failing on its own setup on GitHub's macOS
        // runners and never on the house Mac (#176, found while adding the About checks
        // below). Neither weakens what it asserts.
        //
        // The Space above opened the in-place line editor and the Escape that closes it is
        // applied on the dispatcher, not there and then; the editor's TextBox was still
        // holding the focus this check is about to set. And Sign is disabled while the view
        // model is busy — the zoom changes earlier can leave a page still rasterising — so
        // Focus() on it would quietly do nothing and leave focus nowhere at all.
        // Pump *and* sleep: Pump only runs the dispatcher's queue, and the work that
        // keeps the view model busy here — a page rasterising after the zoom changes
        // above — runs on a thread pool thread, so spinning the queue alone never
        // reaches it. A tenth of a second is plenty on the house Mac; two seconds is
        // the ceiling for a loaded runner.
        for (var i = 0; i < 400 && (window.FocusManager?.GetFocusedElement() is global::Avalonia.Controls.TextBox
                                    || !vm.IsIdle); i++)
        {
            Pump();
            Thread.Sleep(5);
        }
        vm.ClearPageFocus();
        window.SignButton.Focus();
        Pump();
        check($"Sign can take keyboard focus to begin with (enabled={window.SignButton.IsEnabled}, "
              + $"visible={window.SignButton.IsVisible}, CanSign={vm.CanSign}, idle={vm.IsIdle})",
              window.FocusManager?.GetFocusedElement() == window.SignButton);
        var focusedBefore = window.FocusManager?.GetFocusedElement() as global::Avalonia.Controls.Control;
        using (vm.Busy.Begin(Strings.BusyApplying))
            Pump();
        Pump();
        var focusedAfter = window.FocusManager?.GetFocusedElement() as global::Avalonia.Controls.Control;
        static string Describe(global::Avalonia.Controls.Control? c) =>
            c is null ? "none" : string.IsNullOrEmpty(c.Name) ? c.GetType().Name : c.Name;
        // The invariant is where focus ends up, and it holds whether or not this platform
        // let the test put focus on the button first (headless arm64 does not).
        check($"focus (on {Describe(focusedBefore)}) does not move to a toolbar button while busy (now {Describe(focusedAfter)})",
              !window.IsToolbarControl(focusedAfter));

        window.OpenButton.Focus();
        Pump();
        // Just inside the page's top-left corner: on the paper, clear of anything to click.
        if (window.PageList.ContainerFromIndex(0) is global::Avalonia.Controls.Control firstPage
            && global::Avalonia.VisualTree.VisualExtensions.GetVisualDescendants(firstPage)
                   .OfType<global::Avalonia.Controls.Border>().FirstOrDefault(b => b.Name == "PageSurface") is { } surface
            && surface.TranslatePoint(new Point(6, 6), window) is { } pageCorner)
        {
            global::Avalonia.Headless.HeadlessWindowExtensions.MouseDown(window, pageCorner, global::Avalonia.Input.MouseButton.Left);
            global::Avalonia.Headless.HeadlessWindowExtensions.MouseUp(window, pageCorner, global::Avalonia.Input.MouseButton.Left);
            Pump();
            var afterClick = window.FocusManager?.GetFocusedElement() as global::Avalonia.Controls.Control;
            check($"a click on the page takes keyboard focus off Open (now {afterClick?.Name ?? afterClick?.GetType().Name ?? "none"})",
                  !window.IsToolbarControl(afterClick));
        }
        else
        {
            check("the first page is realised for the click check", false);
        }

        while (vm.CanUndo)
            vm.UndoCommand.Execute(null);
        vm.ClearPageFocus();
        Pump();

        // Accessibility (#144): what VoiceOver is handed for the pickers, the two mode
        // toggles and the page's scroll bars.
        check("each face in the font picker is named by its label, not the record",
              vm.TextFontChoices.All(f => f.ToString() == f.Label));
        // Redact is here because it was not, and that is how it shipped announcing
        // nothing about being armed (#173).
        foreach (var toggle in new global::Avalonia.Controls.Button[]
                 { window.AddTextButton, window.WhiteoutButton, window.RedactButton })
        {
            var peer = global::Avalonia.Automation.Peers.ControlAutomationPeer.CreatePeerForElement(toggle);
            check($"{peer.GetName()} is exposed as a checkbox ({peer.GetAutomationControlType()})",
                  peer.GetAutomationControlType() == global::Avalonia.Automation.Peers.AutomationControlType.CheckBox);
        }

        vm.SetZoomCommand.Execute(1.0);
        Pump();
        var scrollButtons = global::Avalonia.VisualTree.VisualExtensions.GetVisualDescendants(window.PageScroller)
            .OfType<global::Avalonia.Controls.RepeatButton>().ToList();
        // Named rather than hidden: the Mac lists every child whatever its AccessibilityView.
        var scrollNames = scrollButtons
            .Select(b => global::Avalonia.Automation.Peers.ControlAutomationPeer.CreatePeerForElement(b).GetName())
            .ToList();
        check($"the page's scroll bar buttons are named for what they do ({string.Join(", ", scrollNames.Distinct())})",
              scrollButtons.Count > 0 && scrollNames.All(n =>
                  !string.IsNullOrWhiteSpace(n) && !n.StartsWith("Avalonia.", StringComparison.Ordinal)));

        vm.ToggleAddTextCommand.Execute(null);
        Pump();
        foreach (var picker in new global::Avalonia.Controls.ComboBox[] { window.FontBox, window.SizeBox })
        {
            var children = global::Avalonia.Automation.Peers.ControlAutomationPeer.CreatePeerForElement(picker).GetChildren();
            var described = children.Select(c =>
                $"{c.GetType().Name} for {(c as global::Avalonia.Automation.Peers.ControlAutomationPeer)?.Owner.GetType().Name}"
                + $"#{(c as global::Avalonia.Automation.Peers.ControlAutomationPeer)?.Owner.Name}"
                + $"/{c.GetAutomationControlType()}/'{c.GetName()}'").ToList();
            var pickerName = global::Avalonia.Automation.AutomationProperties.GetName(picker);
            check($"{pickerName}'s accessible children are all named ({string.Join("; ", described)})",
                  children.All(c => !string.IsNullOrWhiteSpace(c.GetName())));
        }
        // Hiding the Popup element from the peer must not stop the list opening.
        window.FontBox.IsDropDownOpen = true;
        Pump();
        check($"the font picker still opens its list of {window.FontBox.ItemCount} faces",
              window.FontBox.ContainerFromIndex(0) is { IsEffectivelyVisible: true, Bounds.Height: > 0 });
        window.FontBox.IsDropDownOpen = false;
        Pump();
        vm.ToggleAddTextCommand.Execute(null);
        Pump();

        // Tools > Text font and Text size follow the pickers' context (#144). On the Mac an
        // item with a submenu is enabled whatever it is told, so out of context the
        // submenu has to come off for the item to grey out.
        foreach (var inContext in new[] { false, true })
        {
            if (inContext)
                vm.ToggleAddTextCommand.Execute(null);
            Pump();
            foreach (var id in new[] { "FontBox", "SizeBox" })
            {
                var item = window.MenuBarItem(id);
                check(inContext
                          ? $"Tools > {item?.Header} is on, with its choices, while adding text"
                          : $"Tools > {item?.Header} is off, with no submenu to open, outside Add text",
                      inContext
                          ? item is { IsEnabled: true, Menu.Items.Count: > 0 }
                          : item is { IsEnabled: false, Menu: null });
            }
        }
        vm.ToggleAddTextCommand.Execute(null);
        Pump();

        window.Close();
        Pump();

        static void Pump() => MenuProbe.Pump();
    }

    /// <summary>
    /// Zoom anchoring (#528): every entry point used to grow the page from
    /// PageScroller's own origin, so the thing you were looking at slid out from
    /// under whatever asked for the zoom. Each check below reads the content point
    /// under an anchor before the zoom, computes independently (not by calling
    /// <see cref="Views.ZoomAnchor.Reanchor"/> — that would only prove the
    /// production code agrees with itself) where that point should land given the
    /// ratio the view model actually committed to, and asserts the offset landed
    /// there rather than at wherever an unfixed zoom would have left it.
    ///
    /// Not provable headless: a real trackpad's pinch. Avalonia.Native's bridge
    /// from NSMagnificationGestureRecognizer to PointerTouchPadGestureMagnifyEvent
    /// (see MainWindow.Zoom.cs's remark on WireZoom) only exists in the macOS
    /// native backend, which nothing here runs. The pinch check below proves only
    /// the shared arithmetic (see its own remark on why it stops there rather
    /// than raising the event) — the gesture reaching MainWindow.Zoom.cs's
    /// handler at all, on real hardware, needs a real Mac.
    /// </summary>
    private static void CheckZoomAnchor(string dir, string state, Action<string, bool> check)
    {
        EnsureHeadlessPlatform();

        using var shell = new ShellViewModel(state);
        var vm = shell.CreateDocument();
        vm.Open(Path.Combine(dir, "fixture.pdf"));
        shell.AddTab(vm);
        // Narrower than the page at the zooms below, on purpose: fit-to-window
        // starts with nothing to correct, so every check here first zooms past
        // 100% and moves off (0,0) — the corner an unfixed zoom already sits at,
        // and so the one place a check could not tell "anchored" from "never
        // moved".
        var window = new Views.MainWindow { DataContext = shell, Width = 900, Height = 700 };
        window.Show();
        Pump();

        // Layout rounding leaves a fraction of a DIP of slack; a real drift from
        // the corner-anchoring bug is tens to hundreds of DIP, not this.
        const double Epsilon = 1.0;

        // --- Menu and keyboard: anchored on the viewport's centre ---
        //
        // vm.ZoomInCommand.Execute(null) is exactly what the menu bar
        // (MainWindow.MenuBar.cs) and the toolbar's zoom-in button run.
        vm.SetZoomCommand.Execute(2.0);
        Pump();
        window.PageScroller.Offset = new Vector(37, 210);
        Pump();

        var viewport = window.PageScroller.Viewport;
        var centre = new Point(viewport.Width / 2, viewport.Height / 2);
        var centreBeforeOffset = window.PageScroller.Offset;
        var centreBeforeZoom = vm.Zoom;
        var contentAtCentreBefore = new Point(centreBeforeOffset.X + centre.X, centreBeforeOffset.Y + centre.Y);

        vm.ZoomInCommand.Execute(null);
        Pump();

        var centreRatio = vm.Zoom / centreBeforeZoom;
        var expectedAtCentre = new Point(contentAtCentreBefore.X * centreRatio, contentAtCentreBefore.Y * centreRatio);
        var actualAtCentre = new Point(window.PageScroller.Offset.X + centre.X, window.PageScroller.Offset.Y + centre.Y);
        check($"menu/keyboard zoom in ({centreBeforeZoom:F2}x -> {vm.Zoom:F2}x) keeps the viewport centre's "
              + $"content under it (expected {expectedAtCentre}, got {actualAtCentre})",
              Math.Abs(actualAtCentre.X - expectedAtCentre.X) < Epsilon && Math.Abs(actualAtCentre.Y - expectedAtCentre.Y) < Epsilon);

        // --- The clamp: correct by the ratio actually committed, not the ratio asked for ---
        //
        // At the top stop, ZoomIn clamps to the same value: the ratio actually
        // applied is 1, so the offset must not move at all. Correcting by
        // whatever ratio the click nominally asked for instead would drift the
        // page while the zoom itself visibly sits still at 4.00x.
        vm.SetZoomCommand.Execute(4.0);
        Pump();
        window.PageScroller.Offset = new Vector(15, 90);
        Pump();
        var clampedOffset = window.PageScroller.Offset;
        vm.ZoomInCommand.Execute(null);
        Pump();
        check($"zooming in at the top stop ({vm.Zoom:F2}x, unchanged) does not move the offset "
              + $"(was {clampedOffset}, now {window.PageScroller.Offset})",
              vm.Zoom == 4.0 && window.PageScroller.Offset == clampedOffset);

        // --- Ctrl+wheel: the Linux (and Windows) idiom, anchored on the pointer ---
        vm.SetZoomCommand.Execute(2.0);
        Pump();
        window.PageScroller.Offset = new Vector(20, 150);
        Pump();

        var wheelAnchor = new Point(60, 40);
        var wheelAnchorInWindow = window.PageScroller.TranslatePoint(wheelAnchor, window)
                                  ?? throw new InvalidOperationException("PageScroller is not in the window");
        var wheelBeforeOffset = window.PageScroller.Offset;
        var wheelBeforeZoom = vm.Zoom;
        var contentUnderWheelBefore = new Point(wheelBeforeOffset.X + wheelAnchor.X, wheelBeforeOffset.Y + wheelAnchor.Y);

        HeadlessWindowExtensions.MouseWheel(window, wheelAnchorInWindow, new Vector(0, 1), RawInputModifiers.Control);
        Pump();

        check($"Ctrl+wheel zooms ({wheelBeforeZoom:F2}x -> {vm.Zoom:F2}x)", vm.Zoom > wheelBeforeZoom);
        var wheelRatio = vm.Zoom / wheelBeforeZoom;
        var expectedUnderWheel = new Point(contentUnderWheelBefore.X * wheelRatio, contentUnderWheelBefore.Y * wheelRatio);
        var actualUnderWheel = new Point(window.PageScroller.Offset.X + wheelAnchor.X, window.PageScroller.Offset.Y + wheelAnchor.Y);
        check($"  anchored on the pointer, not the corner (expected {expectedUnderWheel}, got {actualUnderWheel})",
              Math.Abs(actualUnderWheel.X - expectedUnderWheel.X) < Epsilon && Math.Abs(actualUnderWheel.Y - expectedUnderWheel.Y) < Epsilon);

        // A plain wheel notch, no Ctrl, must still scroll: the gesture must not
        // steal every notch just because it now knows what Ctrl+wheel means.
        var plainBeforeZoom = vm.Zoom;
        var plainBeforeOffset = window.PageScroller.Offset;
        HeadlessWindowExtensions.MouseWheel(window, wheelAnchorInWindow, new Vector(0, 1), RawInputModifiers.None);
        Pump();
        check("a plain wheel notch (no Ctrl) scrolls instead of zooming",
              vm.Zoom == plainBeforeZoom && window.PageScroller.Offset != plainBeforeOffset);

        // --- Trackpad pinch: the arithmetic only ---
        //
        // A first version of this check also raised a hand-built
        // PointerTouchPadGestureMagnifyEvent (a real Pointer object constructed
        // here, not one anything's input pipeline actually owns) straight at
        // PageScroller with RaiseEvent, to drive OnPageScrollerMagnify end to end.
        // It passed every assertion, on Linux and on both macOS bundle builds —
        // and then the very next check (CheckTabs, which does nothing this check
        // touches) segfaulted the process on both osx-arm64 and osx-x64, every
        // time, never on Linux. A fabricated Pointer bypasses whatever real
        // pointer/capture bookkeeping Avalonia's Skia/native layers keep, and
        // this is the likely reason. Reverted to just the arithmetic:
        // OnPageScrollerMagnify is two lines (read Delta.X as a factor, call
        // ApplyAnchoredZoom with the pointer position), and ApplyAnchoredZoom
        // itself is already driven end to end, safely, by the Ctrl+wheel check
        // above through HeadlessWindowExtensions.MouseWheel — a real pointer the
        // headless platform owns rather than one this test invents.
        var pureReanchor = Views.ZoomAnchor.Reanchor(new Vector(100, 200), 1.0, 0.5, new Point(50, 50));
        check($"ZoomAnchor.Reanchor at 0.5x from (100,200) around (50,50) is (25,75) (got {pureReanchor})",
              Math.Abs(pureReanchor.X - 25) < 0.0001 && Math.Abs(pureReanchor.Y - 75) < 0.0001);
        var pureReanchorAtClamp = Views.ZoomAnchor.Reanchor(new Vector(100, 200), 4.0, 4.0, new Point(50, 50));
        check($"ZoomAnchor.Reanchor with no ratio change (a clamp) leaves the offset alone (got {pureReanchorAtClamp})",
              pureReanchorAtClamp == new Vector(100, 200));

        // Closed with whatever this check's zoom steps left in flight, deliberately.
        // There was a PumpUntil here waiting for every render to settle first, added
        // when this check segfaulted on macOS three times out of three while passing
        // on Linux. That was this check compensating for #536 — a document that could
        // close while PDFium was still drawing through one of its pages — and leaving
        // it in would mean these five zoom steps could never catch that again. The
        // rule now lives where it belongs, in the engine: PdfiumDocument.Dispose waits
        // for every page handle it handed out. CheckCloseDuringRender proves it.
        window.Close();
        Pump();

        static void Pump() => MenuProbe.Pump();
    }

    /// <summary>
    /// Closing while a render is outstanding (#536): the render lifetime rule.
    ///
    /// A raster is produced on a thread pool thread from a page handle opened there
    /// (<see cref="ViewModels.PageViewModel"/>'s StartRender, and the Windows app's
    /// RenderPage). Nothing used to make a close wait for it, so megapdf_close could
    /// free that page handle — and the document under it — while PDFium was still
    /// drawing through it. The failure was a segfault, not an exception: the whole
    /// window went, and every other tab with it.
    ///
    /// Two checks, because the defect and the way a person reaches it are different
    /// things:
    ///
    /// * The rule itself, at the engine layer, with the ordering forced rather than
    ///   raced: a background thread takes a page handle, says so, and only then
    ///   renders. Unfixed, Dispose runs straight through to megapdf_close in the gap
    ///   and the render reads a freed page — a segfault here, reliably, on every
    ///   platform, not only where the timing happens to be unkind.
    /// * The shape a user meets: zoom a few times, which asks every realised page to
    ///   re-render, then close the tab with those renders still in flight. This is
    ///   the check the two PumpUntil waits in CheckZoomAnchor and CheckReadingMode
    ///   used to paper over; they have been taken out, so this check and those two
    ///   are all exposed to it again.
    /// </summary>
    private static void CheckCloseDuringRender(string dir, string state, Action<string, bool> check)
    {
        // --- 1: the rule, with the ordering forced ---
        {
            using var engine = new PdfiumEngine();
            var document = engine.Open(Path.Combine(dir, "fixture.pdf"));
            using var holdsPage = new ManualResetEventSlim(false);
            var rendered = 0;
            Exception? renderError = null;

            var render = Task.Run(() =>
            {
                try
                {
                    using var page = document.GetPage(0);
                    holdsPage.Set();
                    // The Dispose below is already on its way. Unfixed, it runs to
                    // completion inside this sleep: megapdf_close frees the page this
                    // thread is holding, and the Render on the next line reads it
                    // after free. A sleep rather than a race, so the red is the same
                    // red every time and on every platform.
                    Thread.Sleep(250);
                    // Big enough to be real work (about 12 megapixels, inside the #93
                    // clamp), so the raster is also genuinely in progress for a while.
                    page.Render((int)(page.Width * 5), (int)(page.Height * 5));
                    Volatile.Write(ref rendered, 1);
                }
                catch (Exception ex)
                {
                    renderError = ex;
                }
            });

            holdsPage.Wait(TimeSpan.FromSeconds(20));
            var waited = System.Diagnostics.Stopwatch.StartNew();
            document.Dispose();
            waited.Stop();
            var finishedFirst = Volatile.Read(ref rendered) == 1;
            render.GetAwaiter().GetResult();

            check($"closing a document waits for a render holding one of its page handles "
                  + $"(waited {waited.ElapsedMilliseconds} ms)", finishedFirst);
            check($"and the render itself came back cleanly ({renderError?.GetType().Name ?? "no error"})",
                  renderError is null);
        }

        // --- 2: the shape a person reaches it by — zoom, then close ---
        EnsureHeadlessPlatform();

        using (var shell = new ShellViewModel(state))
        {
            var vm = shell.CreateDocument();
            vm.Open(Path.Combine(dir, "fixture.pdf"));
            shell.AddTab(vm);
            var window = new Views.MainWindow { DataContext = shell, Width = 900, Height = 700 };
            window.SkipRecoveryOffer = true;
            window.Show();
            MenuProbe.Pump();
            // Realised and settled first, so what follows is re-rendering rather than
            // the first raster: the state a user is in when they reach for the zoom.
            PumpUntil(() => vm.Pages.Count > 0 && vm.Pages.Any(p => p.IsRealised), TimeSpan.FromSeconds(20));
            PumpUntil(() => vm.Pages.All(p => !p.IsRenderPending), TimeSpan.FromSeconds(20));
            check("a page is on screen before the zoom", vm.Pages.Any(p => p.IsRealised));

            // Each step asks every realised page to re-render, and nothing is pumped
            // between them: by the last one there are rasters queued and running on
            // the thread pool that nothing has collected.
            foreach (var zoom in new[] { 2.0, 3.0, 4.0, 2.5, 3.5 })
                vm.SetZoomCommand.Execute(zoom);

            var outstanding = vm.Pages.Count(p => p.IsRenderPending);
            check($"zooming leaves renders outstanding ({outstanding} of {vm.Pages.Count} pages)", outstanding > 0);

            // No settling: the close lands on top of them. Getting past this line at
            // all is the check — unfixed, the process does not.
            window.SkipCloseConfirmation();
            window.Close();
            MenuProbe.Pump();
            shell.Dispose();
        }

        check("closing a tab with renders outstanding leaves the process standing", true);
    }

    /// <summary>
    /// Two documents open as tabs in one window (#348 phase 1): opening a second does
    /// not replace the first, each tab's state (zoom, at least — the state actually
    /// scoped per DocumentViewModel) is independent, opening an already-open path
    /// activates its tab instead of duplicating it, Show Next/Previous Tab wraps, and
    /// closing a tab leaves the others exactly as they were.
    /// </summary>
    private static void CheckTabs(string dir, string state, Action<string, bool> check)
    {
        EnsureHeadlessPlatform();

        var fixtureA = Path.Combine(dir, "fixture.pdf");
        var fixtureB = Path.Combine(dir, "forms.pdf");

        using var shell = new ShellViewModel(state);
        var window = new Views.MainWindow { DataContext = shell, Width = 1280, Height = 800 };
        window.SkipRecoveryOffer = true;
        window.Show();
        Pump();

        // Waited out on IsDocumentOpen, not just Documents.Count: the tab is added
        // (Count already right) before its document's own off-UI-thread load finishes
        // — see the comment on the same fix in CheckSingleInstanceRouting. Checking
        // only Count here gave PumpUntil nothing to actually wait for and raced the
        // "and it is active and open" check below against that load on macOS CI.
        window.OpenFromSystem(fixtureA);
        PumpUntil(() => shell.Documents.Count == 1 && shell.Documents.All(d => d.IsDocumentOpen),
                  TimeSpan.FromSeconds(5));
        check("opening a document creates one tab", shell.Documents.Count == 1);
        var tabA = shell.Active;
        check("  and it is active and open", ReferenceEquals(shell.Active, tabA) && tabA is { IsDocumentOpen: true });

        window.OpenFromSystem(fixtureB);
        PumpUntil(() => shell.Documents.Count == 2 && shell.Documents.All(d => d.IsDocumentOpen),
                  TimeSpan.FromSeconds(5));
        check("opening a second document adds a second tab, not replacing the first",
              shell.Documents.Count == 2);
        var tabB = shell.Active;
        check("  the new tab is active", !ReferenceEquals(tabB, tabA) && tabB is { IsDocumentOpen: true });
        check("  the first tab is still open, untouched",
              tabA is { IsDocumentOpen: true } && SamePath(tabA.DocumentPath, fixtureA));

        // Independent per-tab state: zooming tab B must not move tab A.
        tabB!.SetZoomCommand.Execute(2.0);
        Pump();
        check($"zoom is independent per tab (A={tabA!.Zoom * 100:F0}%, B={tabB.Zoom * 100:F0}%)",
              Math.Abs(tabB.Zoom - 2.0) < 0.001 && Math.Abs(tabA.Zoom - 1.0) < 0.001);

        // Opening a path already open activates its tab (#348 plan §1) instead of
        // opening a duplicate — the decision that sidesteps two tabs on one file.
        window.OpenFromSystem(fixtureA);
        PumpUntil(() => ReferenceEquals(shell.Active, tabA), TimeSpan.FromSeconds(5));
        check("opening a path already open activates its tab instead of duplicating it",
              shell.Documents.Count == 2 && ReferenceEquals(shell.Active, tabA));

        // Switching tabs directly (what the tab strip's SelectedItem binding does).
        shell.ActivateTab(tabB);
        Pump();
        check("ActivateTab switches Active", ReferenceEquals(shell.Active, tabB));

        // Show Next/Previous Tab (#348: Ctrl+Tab/Ctrl+Shift+Tab on Linux, ⌃Tab/⌃⇧Tab on
        // the Mac's real menu bar) — both wrap with exactly two tabs.
        shell.ActivateNextTab();
        Pump();
        check("Show Next Tab wraps from the last tab back to the first", ReferenceEquals(shell.Active, tabA));
        shell.ActivatePreviousTab();
        Pump();
        check("Show Previous Tab wraps from the first tab to the last", ReferenceEquals(shell.Active, tabB));

        // Closing one tab leaves the other's state untouched.
        _ = window.CloseTabAsync(tabA);
        PumpUntil(() => shell.Documents.Count == 1, TimeSpan.FromSeconds(5));
        check("closing a tab removes only that tab",
              shell.Documents.Count == 1 && ReferenceEquals(shell.Documents[0], tabB));
        check("  the remaining tab's state is untouched", Math.Abs(tabB.Zoom - 2.0) < 0.001);

        // Closing the last tab closes the window (Safari/Preview/GNOME convention, #348 plan §1).
        _ = window.CloseActiveTabOrWindowAsync();
        PumpUntil(() => !window.IsVisible, TimeSpan.FromSeconds(5));
        check("closing the last tab closes the window", !window.IsVisible);

        static void Pump() => MenuProbe.Pump();
    }

    /// <summary>
    /// Reading mode, end to end (#505 tier 1, #511 tier 2), in a real window on the
    /// headless platform.
    ///
    /// Why a window and not the view model: every rule worth breaking here is the
    /// window's. Whether the toolbar is *out of the tab order* rather than merely
    /// invisible, whether Escape steps back one level and which one, whether the pill
    /// stops fading when a screen reader is on — a view-model check can see none of
    /// those, and each of them is how a screen-reader user would meet the feature.
    ///
    /// The engine half (#509's tint flags) is checked against real pixels rather than
    /// against the flag being passed: "the caller ORs a bit" is not evidence that a
    /// sepia page is sepia.
    /// </summary>
    private static void CheckReadingMode(string dir, Action<string, bool> check)
    {
        EnsureHeadlessPlatform();

        var fixture = Path.Combine(dir, "fixture.pdf");
        // The drawn checkbox the first check in this file clicks: the one click that is
        // known to change the document, so "editing is off" is provable rather than
        // asserted against a click that would have done nothing anyway.
        var tick = new PdfPoint(78, 186);

        // Its own state directory: this check writes the two new settings, and a later
        // check inheriting OpenInReadingMode=true would open its window into reading
        // mode and fail for reasons that have nothing to do with it.
        var readingState = Path.Combine(Path.GetTempPath(), $"megapdf-selftest-reading-{Guid.NewGuid():N}");

        static void Pump() => MenuProbe.Pump();

        try
        {
            // ---- 1. Entering and leaving -----------------------------------------
            {
                var (shell, vm, window) = OpenReadingWindow(readingState, fixture);

                vm.SetZoomCommand.Execute(1.5);
                vm.CurrentPage = 1;
                // The Pages sidebar is chrome too (#174), so it is turned on here: "the chrome
                // is all there" before and "every host is hidden" after both then include it,
                // which is what makes the strip's leaving the tab order an assertion.
                vm.TogglePageStripCommand.Execute(null);
                Pump();
                var zoom = vm.Zoom;
                var offset = window.PageScroller.Offset;
                var page = vm.CurrentPage;

                check("before: the chrome is all there",
                      // Six since #174: the Pages sidebar is chrome too, and it was turned on
                      // above so that its hiding below is an assertion rather than a tautology.
                      window.ReadingChromeForTest.Count == 6
                      && window.ToolbarHost.IsVisible && window.StatusBarHost.IsVisible
                      && window.PageStripHost.IsVisible
                      && !window.IsReadingMode);

                var readingPosted = new List<string>();
                window.NativeAnnouncer = text => readingPosted.Add(text);
                window.ToggleReadingMode();
                Pump();

                check($"⇧⌘R/Ctrl+H turns reading mode on ({window.DescribeReadingMode()})", window.IsReadingMode);
                foreach (var host in window.ReadingChromeForTest)
                {
                    check($"  {host.Name} is hidden", !host.IsVisible);
                    // The rule the whole feature rests on: gone, not dimmed. An
                    // opacity-0 or transparent-overlay "hide" would pass the line
                    // above and trap a screen reader in an invisible toolbar.
                    check($"  {host.Name} is hidden by IsVisible, not by opacity",
                          Math.Abs(host.Opacity - 1.0) < 0.001 && !host.IsEffectivelyVisible);
                }
                check("  the page host is untouched", window.PageScroller.IsVisible);
                check("  the floating pill is up", window.ReadingPill.IsVisible);
                check($"  and the change is announced (\"{window.ReadingAnnouncementText}\")",
                      window.ReadingAnnouncementText == Strings.ReadingModeOn);
                check($"  and the platform's own announcement path is handed it too (VoiceOver, #778) ({string.Join(" | ", readingPosted)})",
                      readingPosted.Count == 1 && readingPosted[0] == Strings.ReadingModeOn);

                // The invariant from the plan's §1: same page, same zoom, same offset.
                check($"  same zoom ({vm.Zoom:0.##}), same page ({vm.CurrentPage}), same scroll offset",
                      Math.Abs(vm.Zoom - zoom) < 0.001 && vm.CurrentPage == page
                      && window.PageScroller.Offset == offset);

                window.ToggleReadingMode();
                Pump();
                check("⇧⌘R/Ctrl+H again turns it off", !window.IsReadingMode);
                check("  every host is back",
                      window.ToolbarHost.IsVisible && window.TabStripHost.IsVisible
                      && window.BusyStripHost.IsVisible && window.StatusBarHost.IsVisible);
                check("  the pill is gone with it", !window.ReadingPill.IsVisible);
                check($"  and that is announced too (\"{window.ReadingAnnouncementText}\")",
                      window.ReadingAnnouncementText == Strings.ReadingModeOff);
                check("  and so is that",
                      readingPosted.Count == 2 && readingPosted[1] == Strings.ReadingModeOff);
                check("  still the same zoom, page and offset",
                      Math.Abs(vm.Zoom - zoom) < 0.001 && vm.CurrentPage == page
                      && window.PageScroller.Offset == offset);

                CloseReadingWindow(shell, window);
            }

            // ---- 2. The tab order, and focus ------------------------------------
            {
                var (shell, _, window) = OpenReadingWindow(readingState, fixture);

                var before = FocusableControls(window);
                check($"before: the toolbar is in the tab order ({before.Count} focusable controls)",
                      before.Contains(window.OpenButton));

                // Focus on the toolbar, so the entry path that has to move it is the
                // one being taken.
                window.OpenButton.Focus();
                Pump();
                window.EnterReadingMode();
                Pump();

                var inside = FocusableControls(window);
                var trapped = inside
                    .Where(c => window.ReadingChromeForTest.Any(host => host.IsVisualAncestorOf(c)))
                    .Select(c => c.Name ?? c.GetType().Name)
                    .ToList();
                check($"no hidden chrome is left in the tab order ({inside.Count} focusable controls)",
                      trapped.Count == 0);
                if (trapped.Count > 0)
                    Console.Error.WriteLine($"::error::still focusable: {string.Join(", ", trapped)}");
                check("  Open is not one of them", !inside.Contains(window.OpenButton));
                check("  and the pill's Exit is, so the way out is reachable from the keyboard",
                      inside.Contains(window.ReadingExitButton));

                var focused = window.FocusManager?.GetFocusedElement() as Control;
                check($"focus followed the chrome it was on into the pill ({focused?.Name})",
                      focused is not null && window.ReadingPill.IsVisualAncestorOf(focused));

                window.ExitReadingMode();
                Pump();
                focused = window.FocusManager?.GetFocusedElement() as Control;
                check($"leaving puts focus back on the toolbar ({focused?.Name})",
                      ReferenceEquals(focused, window.OpenButton));

                CloseReadingWindow(shell, window);
            }

            // ---- 3. Escape steps back exactly one level --------------------------
            //
            // The plan calls this out as the risk (§7): get the order wrong and a
            // person who meant "give me the toolbar back" loses a tool state instead.
            {
                var (shell, vm, window) = OpenReadingWindow(readingState, fixture);

                window.EnterReadingMode();
                window.ToggleFullScreen();
                window.OpenFind();
                Pump();
                check("set up: reading mode, full screen and the find bar, all on",
                      window.IsReadingMode && window.IsFullScreen && vm.IsFindOpen);

                Escape(window);
                check("Escape 1 closes the find bar, and nothing else",
                      !vm.IsFindOpen && window.IsFullScreen && window.IsReadingMode);

                Escape(window);
                check("Escape 2 leaves full screen, and stays in reading mode",
                      !window.IsFullScreen && window.IsReadingMode);

                Escape(window);
                check("Escape 3 leaves reading mode",
                      !window.IsReadingMode && window.ToolbarHost.IsVisible);

                // Whatever Escape did before, it still does: an armed tool is cancelled
                // by it, which is the state the wrong order would have eaten at step 1.
                vm.ToggleWhiteoutCommand.Execute(null);
                Pump();
                check("and outside reading mode Escape still cancels an armed tool",
                      vm.IsWhiteoutMode);
                Escape(window);
                check("  — Escape 4 disarms it, as it always did", !vm.IsWhiteoutMode);

                // The other half of the same rule: entering disarms, and leaving does
                // not re-arm.
                vm.ToggleWhiteoutCommand.Execute(null);
                Pump();
                window.EnterReadingMode();
                Pump();
                check("entering reading mode disarms an armed tool", !vm.IsWhiteoutMode);
                window.ExitReadingMode();
                Pump();
                check("  and leaving does not put it back", !vm.IsWhiteoutMode);

                CloseReadingWindow(shell, window);
            }

            // ---- 4. Editing is off -----------------------------------------------
            {
                var (shell, vm, window) = OpenReadingWindow(readingState, fixture);

                check("the click about to be made would change the document",
                      vm.HitTest(0, tick).Kind == PageHitKind.DrawnCheckbox && !vm.IsDirty);

                window.EnterReadingMode();
                Pump();
                vm.HandlePageClick(0, tick);
                // Long enough that a change on its way would have arrived: with a window
                // attached the view model runs its work off the UI thread (#145), so
                // "nothing happened" has to be given the same chance to be wrong as
                // "something happened" is given below.
                PumpFor(TimeSpan.FromMilliseconds(500));
                check("a click on the page in reading mode does nothing at all",
                      !vm.IsDirty && !vm.CanUndo);

                window.ExitReadingMode();
                Pump();
                vm.HandlePageClick(0, tick);
                PumpUntil(() => vm.IsDirty && !vm.Busy.IsBusy, TimeSpan.FromSeconds(20));
                check("  and the same click works again once the mode is off",
                      vm.IsDirty && vm.CanUndo);
                // Undo is live throughout — it acts on the document, not on the page,
                // and the plan keeps it live inside the mode for that reason.
                vm.UndoCommand.Execute(null);
                PumpUntil(() => !vm.Busy.IsBusy && vm.HitTest(0, tick).Kind == PageHitKind.DrawnCheckbox,
                          TimeSpan.FromSeconds(20));
                check("  undo was never disabled by the mode, and takes the mark off again",
                      vm.HitTest(0, tick).Kind == PageHitKind.DrawnCheckbox);

                CloseReadingWindow(shell, window);
            }

            // ---- 5. The pill, and the screen-reader rule -------------------------
            {
                var (shell, _, window) = OpenReadingWindow(readingState, fixture);
                Platform.ScreenReader.ForgetForTest();
                try
                {
                    // (a) With a reader on, the pill must never fade — "move the mouse
                    //     to get it back" is not an instruction VoiceOver can follow.
                    Platform.ScreenReader.OverrideForTest = () => true;
                    window.EnterReadingMode();
                    Pump();
                    check("with a screen reader running, the pill is up", window.ReadingPill.IsVisible);
                    check("  and no idle countdown was ever started",
                          !window.ReadingPillIsCountingDown);
                    // The countdown forced anyway, which is the only way to prove the
                    // guard is in the tick and not just in whether the timer was
                    // started: a later change that restarts the timer from somewhere
                    // else must still not be able to take the pill away.
                    window.FadeReadingPillNowForTest();
                    Pump();
                    check("  and forcing the idle tick still leaves it up — it never fades",
                          window.ReadingPill.IsVisible);

                    // (b) With no reader and no focus in it, it goes.
                    Platform.ScreenReader.OverrideForTest = () => false;
                    window.FocusManager?.ClearFocus();
                    window.ShowReadingPill();
                    Pump();
                    check("with no screen reader, the pill is up and counting down",
                          window.ReadingPill.IsVisible && window.ReadingPillIsCountingDown);
                    window.FadeReadingPillNowForTest();
                    Pump();
                    check("  and the idle tick fades it", !window.ReadingPill.IsVisible);

                    // (c) Movement over the page brings it back.
                    window.ShowReadingPill();
                    Pump();
                    check("movement brings it back", window.ReadingPill.IsVisible);

                    // (d) Keyboard focus holds it, reader or no reader.
                    window.ReadingExitButton.Focus();
                    Pump();
                    check("keyboard focus in the pill stops the countdown",
                          !window.ReadingPillIsCountingDown);
                    window.FadeReadingPillNowForTest();
                    Pump();
                    check("  and holds it open through an idle tick",
                          window.ReadingPill.IsVisible);
                }
                finally
                {
                    Platform.ScreenReader.OverrideForTest = null;
                    Platform.ScreenReader.ForgetForTest();
                }

                CloseReadingWindow(shell, window);
            }

            // ---- 6. The View menu -------------------------------------------------
            {
                var (shell, _, window) = OpenReadingWindow(readingState, fixture);

                var reading = window.MenuBarItem("ReadingMode");
                var fullScreen = window.MenuBarItem("FullScreen");
                var wantedReading = OperatingSystem.IsMacOS() ? Key.R : Key.H;
                check($"View ▸ {reading?.Header} is in the menu bar, on {reading?.Gesture}",
                      reading is { Gesture: not null } && reading.Gesture.Key == wantedReading);
                check($"  named with the decided name (\"{Strings.ReadingMode}\")",
                      reading?.Header == Strings.ReadingMode);
                check($"View ▸ {fullScreen?.Header} is too, on {fullScreen?.Gesture}",
                      fullScreen is { Gesture: not null }
                      && fullScreen.Gesture.Key == (OperatingSystem.IsMacOS() ? Key.F : Key.F11));
                check("  and full screen is offered only inside reading mode",
                      fullScreen?.IsEnabled == false);

                window.EnterReadingMode();
                Pump();
                check("inside the mode the item is ticked", reading?.IsChecked == true);
                check("  and full screen is now offered", fullScreen?.IsEnabled == true);
                window.ToggleFullScreen();
                Pump();
                check($"  its title flips to \"{fullScreen?.Header}\"",
                      fullScreen?.Header == Strings.ExitFullScreen);
                window.ToggleFullScreen();
                Pump();
                check($"  and back to \"{fullScreen?.Header}\"",
                      fullScreen?.Header == Strings.EnterFullScreen);

                if (OperatingSystem.IsLinux())
                {
                    // On Linux the window's own bindings are the only route: no menu
                    // bar hosts these gestures (the #158 reasoning, applied again).
                    var bound = window.KeyBindings.Select(b => b.Gesture).Where(g => g is not null).ToList();
                    check($"Ctrl+H is a window key binding ({window.KeyBindings.Count} bindings in all)",
                          bound.Any(g => g!.Key == Key.H && g.KeyModifiers == KeyModifiers.Control));
                    check("  and F11 is too", bound.Any(g => g!.Key == Key.F11));
                }

                window.ExitReadingMode();
                CloseReadingWindow(shell, window);
            }

            // ---- 7. Page colours: the engine (#509 consumed, not just passed) -----
            {
                using var engine = new PdfiumEngine();
                using var document = engine.Open(fixture);
                using var page = document.GetPage(0);

                var normal = page.Render(200, 260, PageTint.Normal).Bgra;
                var sepia = page.Render(200, 260, PageTint.Sepia).Bgra;
                var night = page.Render(200, 260, PageTint.Night).Bgra;

                // A pixel the document leaves white: the page's own paper, which is what
                // a tint is most visible on and what the core documents exact values for.
                var white = -1;
                for (var i = 0; i + 3 < normal.Length; i += 4)
                {
                    if (normal[i] == 0xFF && normal[i + 1] == 0xFF && normal[i + 2] == 0xFF)
                    {
                        white = i;
                        break;
                    }
                }
                check("the page has white paper to tint", white >= 0);
                if (white >= 0)
                {
                    check($"sepia turns it into the core's paper white "
                          + $"(#{sepia[white + 2]:X2}{sepia[white + 1]:X2}{sepia[white]:X2})",
                          sepia[white] == 0xD8 && sepia[white + 1] == 0xEC && sepia[white + 2] == 0xF4);
                    check($"night turns it dark "
                          + $"(#{night[white + 2]:X2}{night[white + 1]:X2}{night[white]:X2})",
                          night[white] <= 0x40 && night[white + 1] <= 0x40 && night[white + 2] <= 0x40);
                }
                check("and Normal is the page as the document draws it",
                      !normal.SequenceEqual(sepia) && !normal.SequenceEqual(night));
            }

            // ---- 8. Page colours: the app, the cache and the settings file --------
            {
                var (shell, vm, window) = OpenReadingWindow(readingState, fixture);

                check("page colours start at Normal", shell.PageTint == PageTint.Normal
                      && vm.Tint == PageTint.Normal && vm.Pages[0].Tint == PageTint.Normal);

                // Realise one page and leave the rest alone, which is what a viewport
                // does — then the tint change can be seen to reach the visible window
                // and only it.
                var first = vm.Pages[0];
                first.EnsureRendered(1.0);
                PumpUntil(() => first.IsRealised, TimeSpan.FromSeconds(20));
                check("a page is realised, so there is a raster to invalidate", first.IsRealised);
                var before = first.Image;
                var offScreen = vm.Pages.Count > 1 ? vm.Pages[1] : null;
                check("  and a page further down is not realised", offScreen is null || !offScreen.IsRealised);

                shell.SelectedPageColour = shell.PageColourChoices.Single(c => c.Tint == PageTint.Night);
                Pump();
                check("choosing Night reaches every tab and every page",
                      shell.PageTint == PageTint.Night && vm.Tint == PageTint.Night
                      && vm.Pages.All(p => p.Tint == PageTint.Night));
                PumpUntil(() => !ReferenceEquals(first.Image, before), TimeSpan.FromSeconds(20));
                check("  the render cache is keyed on the tint: the visible page re-rendered",
                      !ReferenceEquals(first.Image, before));
                check("  and a page nobody is looking at did not",
                      offScreen is null || !offScreen.IsRealised);

                // The chrome around the page follows the page (#511): the engine tints
                // the paper, the Brand tokens tint the gutter and the pill.
                check("  the gutter and the pill retint to match",
                      ReferenceEquals(window.PageScroller.Background, Brand.Brush("BrandReadingGutterNight"))
                      && ReferenceEquals(window.ReadingPill.Background, Brand.Brush("BrandReadingSurfaceNight")));

                shell.PageTint = PageTint.Normal;
                Pump();
                check("  and Normal hands the gutter back to the theme instead of pinning a colour",
                      window.PageScroller.Background is not null
                      && !ReferenceEquals(window.PageScroller.Background, Brand.Brush("BrandReadingGutterNight")));
                shell.PageTint = PageTint.Night;
                Pump();

                shell.OpenInReadingMode = true;
                Pump();

                // Both settings are in the same settings.json the WinUI app reads (#510).
                var onDisk = new AppSettings(Path.Combine(readingState, "settings.json"));
                check($"Page colours persists to the shared settings.json (\"{onDisk.PageColours}\")",
                      onDisk.PageColours == "Night" && onDisk.PageTint == PageTint.Night);
                check("Open documents in reading mode persists beside it",
                      onDisk.OpenInReadingMode);

                CloseReadingWindow(shell, window);
            }

            // ---- 9. Open documents in reading mode --------------------------------
            {
                // The setting was written by the block above; a window opened now has
                // to honour it, which is the whole of #168's decision 2.
                var (shell, vm, window) = OpenReadingWindow(readingState, fixture);
                PumpUntil(() => window.IsReadingMode, TimeSpan.FromSeconds(5));
                check("with the setting on, a document opens straight into reading mode",
                      window.IsReadingMode && !window.ToolbarHost.IsVisible);
                check("  and the page is drawn in the chosen colours from the first render",
                      vm.Tint == PageTint.Night);

                // Nothing to put back: these settings live in this check's own state
                // directory, which the finally below deletes.
                CloseReadingWindow(shell, window);
            }

            // ---- 10. Tabs (#348): reading mode is the window's, not a document's ----
            {
                var (shell, first, window) = OpenReadingWindow(readingState, fixture);
                var second = shell.CreateDocument();
                second.Open(Path.Combine(dir, "demo.pdf"));
                shell.AddTab(second);
                Pump();

                window.EnterReadingMode();
                Pump();
                check("with two tabs open, the pill names the file",
                      window.ReadingFileName.IsVisible
                      && window.ReadingFileName.Text == second.DocumentName);

                shell.ActivatePreviousTab();
                Pump();
                check("switching tab inside reading mode keeps the mode",
                      window.IsReadingMode && !window.ToolbarHost.IsVisible
                      && ReferenceEquals(shell.Active, first));
                check("  and the pill follows the tab",
                      window.ReadingFileName.Text == first.DocumentName);
                check("  and the tab that was already open is in the mode too",
                      first.IsReadingMode && second.IsReadingMode);

                window.ExitReadingMode();
                Pump();
                check("leaving puts the chrome back for both tabs",
                      window.ToolbarHost.IsVisible && window.TabStripHost.IsVisible
                      && !first.IsReadingMode && !second.IsReadingMode);

                CloseReadingWindow(shell, window);
            }
        }
        finally
        {
            try
            {
                if (Directory.Exists(readingState))
                    Directory.Delete(readingState, recursive: true);
            }
            catch (IOException)
            {
            }
        }

        // --- helpers ---

        static (ShellViewModel Shell, DocumentViewModel Vm, Views.MainWindow Window) OpenReadingWindow(
            string state, string fixture)
        {
            var shell = new ShellViewModel(state);
            var vm = shell.CreateDocument();
            vm.Open(fixture);
            shell.AddTab(vm);
            var window = new Views.MainWindow { DataContext = shell, Width = 1280, Height = 800 };
            window.SkipRecoveryOffer = true;
            window.Show();
            MenuProbe.Pump();
            return (shell, vm, window);
        }

        static void CloseReadingWindow(ShellViewModel shell, Views.MainWindow window)
        {
            // Closed without settling the renders this check started. There was a
            // PumpUntil here for exactly that, disclosed as a workaround when reading
            // mode's own checks segfaulted on it (#533): a raster is produced on the
            // thread pool from a page handle opened there, and nothing made the close
            // wait for it. #536 moved that rule into the engine, so closing here is
            // once again a real exercise of it rather than a way around it.
            window.SkipCloseConfirmation();
            window.Close();
            MenuProbe.Pump();
            shell.Dispose();
        }

        static void Escape(Views.MainWindow window)
        {
            HeadlessWindowExtensions.KeyPress(window, Key.Escape, RawInputModifiers.None,
                                              PhysicalKey.Escape, "");
            if (window.IsVisible)
                HeadlessWindowExtensions.KeyRelease(window, Key.Escape, RawInputModifiers.None,
                                                    PhysicalKey.Escape, "");
            MenuProbe.Pump();
        }

        // What Tab can reach: a control that is focusable, enabled, and actually on
        // screen. Avalonia's own traversal skips anything that is not effectively
        // visible, so this is the tab order as the keyboard sees it — which is the
        // distinction between "hidden" and "invisible but still in the way".
        static List<Control> FocusableControls(Views.MainWindow window) =>
            window.GetVisualDescendants()
                  .OfType<Control>()
                  .Where(c => c.Focusable && c.IsEnabled && c.IsEffectivelyVisible)
                  .ToList();
    }

    /// <summary>
    /// What a screen reader hears from the status line (#727): what was handed to the platform's own
    /// announcement path, the only one VoiceOver listens to. A result is said once; a tab switch and
    /// an item that takes the focus say nothing. Real speech is by hand, on a Mac.
    /// </summary>
    private static void CheckStatusIsSpoken(string dir, string state, Action<string, bool> check)
    {
        EnsureHeadlessPlatform();

        var path = Path.Combine(state, $"status-{Guid.NewGuid():N}.pdf");
        Directory.CreateDirectory(state);
        File.Copy(Path.Combine(dir, "fixture.pdf"), path);
        try
        {
            using var shell = new ShellViewModel(state);
            var window = new Views.MainWindow { DataContext = shell, Width = 1280, Height = 800 };
            window.SkipRecoveryOffer = true;
            var spoken = new List<string>();
            window.NativeAnnouncer = text => spoken.Add(text);
            window.Show();
            MenuProbe.Pump();

            var first = shell.CreateDocument();
            first.Open(path);
            shell.AddTab(first);
            var second = shell.CreateDocument();
            second.Open(Path.Combine(dir, "fixture.pdf"));
            shell.AddTab(second);
            MenuProbe.Pump();

            var label = window.StatusLabel;
            check("the status line is a live region",
                  global::Avalonia.Automation.AutomationProperties.GetLiveSetting(label)
                  == global::Avalonia.Automation.AutomationLiveSetting.Polite);

            second.Status = "a status of the second tab's own";
            MenuProbe.Pump();
            check($"a status is handed over once ({string.Join(" | ", spoken)})",
                  spoken.Count(s => s == second.Status) == 1);
            check("  and the tooltip is the whole of it (#816)",
                  global::Avalonia.Controls.ToolTip.GetTip(label) as string == second.Status);

            spoken.Clear();
            shell.Active = first;
            MenuProbe.Pump();
            check($"switching tabs says nothing ({string.Join(" | ", spoken)})", spoken.Count == 0);
            second.Status = "written while another tab is in front";
            check("  nor does a tab that is not in front", spoken.Count == 0);

            first.MoveFocus(forward: true);
            MenuProbe.Pump();
            check($"an item taking the focus is in the line ({label.Text})", first.PageFocus is not null && label.Text == first.Status);
            check($"  and is not said over the item itself ({string.Join(" | ", spoken)})", spoken.Count == 0);

            for (var i = 0; i < 40 && first.PageFocus?.Kind != PageHitKind.DrawnCheckbox; i++)
                first.MoveFocus(forward: true);
            first.ActivateFocus();
            PumpUntil(() => first.IsDirty && first.IsIdle, TimeSpan.FromSeconds(10));
            spoken.Clear();
            // The save itself, not the command: a headless window has no file to give the command.
            var saving = first.SaveToPathAsync(path);
            PumpUntil(() => saving.IsCompleted && first.IsIdle, TimeSpan.FromSeconds(10));
            check($"Save is said, once ({string.Join(" | ", spoken)})",
                  !first.IsDirty && spoken.Count == 1 && spoken[0] == Strings.SavedFile(first.DocumentName!));

            first.ToggleAddTextCommand.Execute(null);
            first.ToggleAddTextCommand.Execute(null);
            MenuProbe.Pump();
            check($"putting a tool away is not a result ({string.Join(" | ", spoken)})",
                  first.Status == Strings.Ready && !spoken.Contains(Strings.Ready));

            _ = window.CloseTabAsync(first);
            _ = window.CloseTabAsync(second);
            PumpUntil(() => shell.Documents.Count == 0, TimeSpan.FromSeconds(5));
            window.Close();
            MenuProbe.Pump();
        }
        finally
        {
            File.Delete(path);
        }
    }

    /// <summary>
    /// The window with no tab (#412): what a launch with nothing, and File ▸ New Window,
    /// show. After #348 the toolbar's Open, the zoom box and the status line bound
    /// through <c>Active.*</c> with a FallbackValue, so with no tab Open was disabled,
    /// the zoom box blank and the status line empty — 2.0 had Open enabled, "100 %" and
    /// "Open a PDF to get started.". Checked on the real controls in a real window, not
    /// only on the view model, because the bug was in the bindings: the view model was
    /// right the whole time.
    /// </summary>
    private static void CheckEmptyWindow(string dir, string state, Action<string, bool> check)
    {
        EnsureHeadlessPlatform();

        using var shell = new ShellViewModel(state);
        var window = new Views.MainWindow { DataContext = shell, Width = 1280, Height = 800 };
        window.SkipRecoveryOffer = true;
        window.Show();
        Pump();

        check("with no tab, the toolbar's Open is enabled", window.OpenButton.IsEnabled);
        check($"  the status line says how to get started ({window.StatusLabel.Text})",
              window.StatusLabel.Text == Strings.OpenToGetStarted);
        check($"  and the zoom box reads 100 % ({window.ZoomLabel.Text})",
              window.ZoomLabel.Text == Strings.ZoomPercent(100));
        check("  (the zoom menu itself waits for a document)", !window.ZoomMenuButton.IsEnabled);

        // With a tab, all three follow it — and keep following it as it changes.
        var vm = shell.CreateDocument();
        vm.Open(Path.Combine(dir, "fixture.pdf"));
        shell.AddTab(vm);
        Pump();
        check("with a tab, Open is still enabled", window.OpenButton.IsEnabled);
        check($"  the status line is the tab's ({window.StatusLabel.Text})",
              window.StatusLabel.Text == vm.Status && vm.Status != Strings.OpenToGetStarted);
        vm.SetZoomCommand.Execute(1.5);
        Pump();
        check($"  and the zoom box follows the tab's zoom ({window.ZoomLabel.Text})",
              window.ZoomLabel.Text == Strings.ZoomPercent(150));
        vm.Status = "a status of the tab's own";
        Pump();
        check("  as the status line follows the tab's status", window.StatusLabel.Text == vm.Status);

        // Closing the last tab puts the empty window's answers back. Through the window's
        // own close path, as the tab strip's ✕ does, so the window forgets the tab too.
        _ = window.CloseTabAsync(vm);
        PumpUntil(() => shell.Documents.Count == 0, TimeSpan.FromSeconds(5));
        check("with the tab closed, Open is enabled again", window.OpenButton.IsEnabled);
        check($"  and the status line is the hint again ({window.StatusLabel.Text})",
              window.StatusLabel.Text == Strings.OpenToGetStarted
              && window.ZoomLabel.Text == Strings.ZoomPercent(100));

        window.Close();
        Pump();

        static void Pump() => MenuProbe.Pump();
    }

    /// <summary>
    /// Quitting with more than one window open (#145 D1, #348 plan §5.6): App.axaml.cs's
    /// ShutdownRequested asks every window in turn, and a Cancel on a later window must not
    /// leave an earlier, already-confirmed window stuck that way forever — see
    /// <see cref="App.ConfirmAllWindowsForQuitAsync"/>'s own doc for the bug this proves is
    /// fixed. Called directly rather than through ShutdownRequested/RequestQuit: those need a
    /// real <c>IClassicDesktopStyleApplicationLifetime</c>, which a headless self-test run
    /// (<c>SetupWithoutStarting</c>) never has — the same reason <see cref="Views.MainWindow.QuitForTest"/>
    /// exists — but the method under test takes only the window list, so it is exercised for
    /// real either way.
    /// </summary>
    private static void CheckMultiWindowQuitConfirmation(string dir, string state, Action<string, bool> check)
    {
        EnsureHeadlessPlatform();

        // The same fixture and tick point in both windows — each window is its own
        // ShellViewModel/DocumentViewModel, so there is no tab-dedup concern to keep them
        // apart the way two tabs in one window would need distinct files for.
        var fixture = Path.Combine(dir, "fixture.pdf");
        var tick = new PdfPoint(78, 186);

        var shellA = new ShellViewModel(state);
        var vmA = shellA.CreateDocument();
        vmA.Open(fixture);
        shellA.AddTab(vmA);
        var windowA = new Views.MainWindow { DataContext = shellA, Width = 1280, Height = 800 };
        windowA.Show();

        var shellB = new ShellViewModel(state);
        var vmB = shellB.CreateDocument();
        vmB.Open(fixture);
        shellB.AddTab(vmB);
        var windowB = new Views.MainWindow { DataContext = shellB, Width = 1280, Height = 800 };
        windowB.Show();
        MenuProbe.Pump();

        try
        {
            vmA.HandlePageClick(0, tick);
            vmB.HandlePageClick(0, tick);
            MenuProbe.Pump();
            check("both windows start with a dirty tab", vmA.IsDirty && vmB.IsDirty);

            // Window A answers cleanly (Don't Save); window B answers Cancel — the quit must
            // abort without ever touching window B, the same "ask everyone before closing
            // anyone" rule a single window's own tabs already get.
            windowA.AnswerUnsavedChangesForTest = () => Views.UnsavedChangesWindow.Decision.DontSave;
            windowB.AnswerUnsavedChangesForTest = () => Views.UnsavedChangesWindow.Decision.Cancel;

            // Pumped, not GetResult() (#412): ConfirmUnsavedChangesAsync starts with
            // `await vm.Busy.WhenIdleAsync()`, and the click above has just started
            // background work on a wired (RunsInBackground) document. When that work is
            // still running at the await, the continuation is posted to the dispatcher —
            // which a GetResult() on the UI thread is blocking, so the self-test hung
            // (seen on the macOS screenshots runner; every other thread idle, the main
            // thread in a Monitor wait). Whether the work is done by then is a race that
            // the preceding check's own render work made a loser.
            var confirmed = AwaitPumped(App.ConfirmAllWindowsForQuitAsync([windowA, windowB]));
            check("a Cancel on the second window stops the quit", confirmed is false);
            // Don't Save answers the question rather than clearing it — nothing was written,
            // so the in-memory document is still "dirty" in the ordinary sense — so what proves
            // window A was actually asked and answered is the count, not IsDirty.
            check("  window A's tab was asked and answered (Don't Save)", windowA.UnsavedChangesAsked == 1);
            check("  window B's tab was asked too, and its Cancel left it untouched: still dirty",
                  windowB.UnsavedChangesAsked == 1 && vmB.IsDirty);
            check("  both windows are still open", windowA.IsVisible && windowB.IsVisible);

            // The regression this proves fixed (#145 D1): window A's confirmation from the
            // aborted pass above must not outlive it. An edit made afterwards has to be asked
            // about on its own, independent Close or Quit — not silently let through because
            // an earlier, unrelated pass once said yes for this window.
            vmA.HandlePageClick(0, tick);
            MenuProbe.Pump();
            check("window A is dirty again, from an edit made after the aborted quit", vmA.IsDirty);
            check("  and it is asked about again rather than staying pre-confirmed from that aborted quit",
                  windowA.NeedsConfirmationBeforeClose);

            // With both windows now able to answer cleanly, the same call goes all the way
            // through — proving the fix did not just suppress the stale "yes" but replaced it
            // with a fresh, correct one.
            windowB.AnswerUnsavedChangesForTest = () => Views.UnsavedChangesWindow.Decision.DontSave;
            var confirmedAgain = AwaitPumped(App.ConfirmAllWindowsForQuitAsync([windowA, windowB]));
            check("with both windows now answering cleanly, the quit is confirmed", confirmedAgain is true);
        }
        finally
        {
            windowA.SkipCloseConfirmation();
            windowA.Close();
            windowB.SkipCloseConfirmation();
            windowB.Close();
            MenuProbe.Pump();
        }

        // The task's answer, with the dispatcher running while it is awaited; null if it
        // has not answered in ten seconds, which fails the check instead of hanging the run.
        static bool? AwaitPumped(Task<bool> task)
        {
            PumpUntil(() => task.IsCompleted, TimeSpan.FromSeconds(10));
            return task.IsCompletedSuccessfully ? task.Result : null;
        }
    }

    /// <summary>
    /// Several files, handed over at once with nothing awaited in between (#348 phase
    /// 2 Part A) — what a multi-select Finder "Open"/"Open With" delivers through one
    /// <c>Activated</c> call once the launch sequence has already settled, and what a
    /// burst from the Linux single-instance socket looks like from the window's side.
    ///
    /// Before this phase, each file's open ran through a single shared "pending file"
    /// slot before the storage handle was adopted onto its tab: a second file's
    /// assignment silently overwrote the first's before the first tab's open had even
    /// finished, so the first tab ended up with no file at all for Save to write
    /// through — not the wrong file, no file. <see cref="Views.MainWindow.HasFileHandleForTest"/>
    /// is what <see cref="CheckTabs"/> could not see: it drives the toolbar's Save
    /// state, not the file underneath it, so this is the only check that would have
    /// caught the regression.
    /// </summary>
    private static void CheckMultiFileOpen(string dir, string state, Action<string, bool> check)
    {
        EnsureHeadlessPlatform();

        var fixtureA = Path.Combine(dir, "fixture.pdf");
        var fixtureB = Path.Combine(dir, "forms.pdf");

        using var shell = new ShellViewModel(state);
        var window = new Views.MainWindow { DataContext = shell, Width = 1280, Height = 800 };
        window.SkipRecoveryOffer = true;
        window.Show();
        PumpUntil(() => window.LaunchSequence.IsCompleted, TimeSpan.FromSeconds(5));

        // Fired back to back, nothing awaited or pumped in between — the same shape a
        // foreach over Activated's Files produces once _launchSettled is already true,
        // where each file's open runs as its own un-awaited task (OpenWhenReady).
        window.OpenFromSystem(fixtureA);
        window.OpenFromSystem(fixtureB);
        PumpUntil(() => shell.Documents.Count == 2 && shell.Documents.All(d => d.IsDocumentOpen),
                  TimeSpan.FromSeconds(5));

        check("both files opened, as two tabs",
              shell.Documents.Count == 2 && shell.Documents.All(d => d.IsDocumentOpen));

        var tabA = shell.Documents.FirstOrDefault(d => SamePath(d.DocumentPath, fixtureA));
        var tabB = shell.Documents.FirstOrDefault(d => SamePath(d.DocumentPath, fixtureB));
        check("  each tab has the document it was opened with", tabA is not null && tabB is not null);

        if (tabA is not null && tabB is not null)
        {
            check("the first file handed over still has its own file handle for Save (#348 phase 2)",
                  window.HasFileHandleForTest(tabA));
            check("  and so does the second", window.HasFileHandleForTest(tabB));
        }

        window.SkipCloseConfirmation();
        window.Close();
    }

    /// <summary>
    /// The window title on every route a document takes into a tab (#399): the
    /// command line (queued before the window opens, opened by the launch sequence),
    /// an OS open once the launch has settled, a tab click, an edit's dirty bullet,
    /// and closing — first the active tab, then the last one. The single-instance
    /// hand-over route is asserted in <see cref="CheckSingleInstanceRouting"/>, which
    /// already drives it. Read off <c>window.Title</c>, the bound property, not the
    /// view model: the binding is part of what is being checked.
    /// </summary>
    private static void CheckWindowTitle(string dir, string state, Action<string, bool> check)
    {
        EnsureHeadlessPlatform();

        var fixtureA = Path.Combine(dir, "fixture.pdf");
        var fixtureB = Path.Combine(dir, "forms.pdf");
        var titleA = Strings.WindowTitleFormat("fixture.pdf");
        var titleB = Strings.WindowTitleFormat("forms.pdf");

        using var shell = new ShellViewModel(state);
        var window = new Views.MainWindow { DataContext = shell, Width = 1280, Height = 800 };
        window.SkipRecoveryOffer = true;

        // The command-line route: queued before the window opens, the way
        // App.RouteExternalPaths does it, and opened by the launch sequence.
        window.OpenFromSystem(fixtureA);
        window.Show();
        PumpUntil(() => window.Title == titleA, TimeSpan.FromSeconds(5));
        check("a document opened from the command line puts its name in the title", window.Title == titleA);

        // An OS open (Finder, a drop, a second launch) once the launch has settled.
        window.OpenFromSystem(fixtureB);
        PumpUntil(() => window.Title == titleB, TimeSpan.FromSeconds(5));
        check("a document the OS hands over once the window is up puts its name in the title", window.Title == titleB);

        var tabA = shell.Documents.First(d => SamePath(d.DocumentPath, fixtureA));
        var tabB = shell.Documents.First(d => SamePath(d.DocumentPath, fixtureB));

        shell.ActivateTab(tabA);
        PumpUntil(() => window.Title == titleA, TimeSpan.FromSeconds(2));
        check("clicking another tab switches the title to it", window.Title == titleA);

        // The dirty bullet — the same forwarding, for the other half of the title.
        tabA.TextFont = MegaPDF.Core.Engine.StandardTextBoxFonts.Sans;
        tabA.TextSize = 12;
        tabA.AddTextBox(0, new PdfPoint(100, 300), "title check");
        PumpUntil(() => tabA.IsDirty && !tabA.Busy.IsBusy, TimeSpan.FromSeconds(5));
        var dirtyA = Strings.WindowTitleFormat("• fixture.pdf");
        PumpUntil(() => window.Title == dirtyA, TimeSpan.FromSeconds(2));
        check("an edit puts the dirty bullet in the title without a tab switch", window.Title == dirtyA);
        check("  and the inactive tab's name is not what changed", tabB.WindowTitle == titleB);

        // Closing: the active tab, then the last.
        shell.CloseTab(tabA);
        PumpUntil(() => window.Title == titleB, TimeSpan.FromSeconds(2));
        check("closing the active tab moves the title to the tab that takes its place", window.Title == titleB);
        shell.CloseTab(tabB);
        PumpUntil(() => window.Title == "MegaPDF", TimeSpan.FromSeconds(2));
        check("closing the last tab leaves the app's own name", window.Title == "MegaPDF");

        window.SkipCloseConfirmation();
        window.Close();
    }

    /// <summary>
    /// One file, delivered twice, each time while its first open is still loading
    /// (#398) — the shape a directly-launched macOS binary produces, where AppKit hands
    /// the argv files over a second time as open-file events on top of the app's own
    /// command-line routing. Three arrivals are driven, because each reaches the
    /// dedupe through a different door:
    ///
    /// * queued before the window opens (the command-line copy, App.RouteExternalPaths)
    ///   and again the moment the launch sequence has started loading it (AppKit's
    ///   copy, once _launchSettled is already true) — the exact race from the issue;
    /// * both copies queued before the window opens (the launch-sequence loop's own
    ///   IsOpen check, against a tab it added itself a moment earlier);
    /// * back to back once settled, nothing awaited between (a second instance or a
    ///   Finder re-open of a file whose tab is mid-load).
    ///
    /// The tab that wins is the one already opening the file; the second arrival
    /// activates it rather than opening a twin. Waited out on IsDocumentOpen, then a
    /// short quiet period, so a duplicate that only lands once the first load has
    /// finished is still seen.
    /// </summary>
    private static void CheckDuplicateHandover(string dir, string state, Action<string, bool> check)
    {
        EnsureHeadlessPlatform();

        var fixtureA = Path.Combine(dir, "fixture.pdf");
        var fixtureB = Path.Combine(dir, "forms.pdf");
        var fixtureC = Path.Combine(dir, "stamped.pdf");

        using var shell = new ShellViewModel(state);
        var window = new Views.MainWindow { DataContext = shell, Width = 1280, Height = 800 };
        window.SkipRecoveryOffer = true;

        // 1. The command-line copy waits in the window's pending list until the
        //    window opens; the launch sequence then starts loading it, synchronously
        //    as far as its first real await — so when Show returns, the load is in
        //    flight and _launchSettled is true. AppKit's copy lands right then.
        window.OpenFromSystem(fixtureA);
        window.Show();
        check("the launched file's open is in flight the moment the window is up",
              shell.Documents.Count == 1 && !shell.Documents[0].IsDocumentOpen);
        window.OpenFromSystem(fixtureA);
        PumpUntil(() => shell.Documents.Count >= 1 && shell.Documents.All(d => d.IsDocumentOpen), TimeSpan.FromSeconds(5));
        PumpFor(TimeSpan.FromMilliseconds(300));
        check("a second hand-over of the same file, landing mid-load, opens no second tab",
              shell.Documents.Count == 1 && SamePath(shell.Documents[0].DocumentPath, fixtureA));

        // 2. Back to back once settled, nothing pumped between: the second arrival
        //    finds a tab whose OpeningPath is the file, not its DocumentPath.
        window.OpenFromSystem(fixtureB);
        window.OpenFromSystem(fixtureB);
        PumpUntil(() => shell.Documents.Count >= 2 && shell.Documents.All(d => d.IsDocumentOpen), TimeSpan.FromSeconds(5));
        PumpFor(TimeSpan.FromMilliseconds(300));
        check("two back-to-back hand-overs of one file, once settled, make one tab",
              shell.Documents.Count == 2 && shell.Documents.Count(d => SamePath(d.DocumentPath, fixtureB)) == 1);
        check("  and it is the active tab", SamePath(shell.Active?.DocumentPath, fixtureB));

        // 3. A third, fully open by the time it is handed over again: activates, as
        //    before this fix — the case that never broke, kept so it never does.
        window.OpenFromSystem(fixtureC);
        PumpUntil(() => shell.Documents.Count >= 3 && shell.Documents.All(d => d.IsDocumentOpen), TimeSpan.FromSeconds(5));
        shell.ActivateTab(shell.Documents.First(d => SamePath(d.DocumentPath, fixtureA)));
        window.OpenFromSystem(fixtureC);
        PumpUntil(() => SamePath(shell.Active?.DocumentPath, fixtureC), TimeSpan.FromSeconds(5));
        check("a file already fully open activates its tab, as before",
              shell.Documents.Count == 3 && SamePath(shell.Active?.DocumentPath, fixtureC));

        window.SkipCloseConfirmation();
        window.Close();

        // 4. Both copies queued before the window opens — the launch-sequence loop's
        //    own IsOpen check, run against a tab the loop itself added an iteration
        //    earlier and whose load it awaited: one tab.
        using var shell2 = new ShellViewModel(state);
        var window2 = new Views.MainWindow { DataContext = shell2, Width = 1280, Height = 800 };
        window2.SkipRecoveryOffer = true;
        window2.OpenFromSystem(fixtureA);
        window2.OpenFromSystem(fixtureA);
        window2.Show();
        PumpUntil(() => window2.LaunchSequence.IsCompleted && shell2.Documents.All(d => d.IsDocumentOpen), TimeSpan.FromSeconds(5));
        PumpFor(TimeSpan.FromMilliseconds(300));
        check("two copies of one file queued before the window opens make one tab",
              shell2.Documents.Count == 1 && SamePath(shell2.Documents[0].DocumentPath, fixtureA));
        window2.SkipCloseConfirmation();
        window2.Close();
    }

    /// <summary>
    /// The routing half of the Linux single-instance socket (#348 phase 2 Part B),
    /// exercised the way App.axaml.cs wires it up, without a real second process or a
    /// real socket: this self-test runs on every platform the app ships on, most of
    /// which are not Linux. The socket's own mechanics — bind, listen, accept, the
    /// newline protocol, unlinking a stale file — are exercised for real, on Linux, by
    /// <c>tools/linux/check-single-instance.sh</c>, which does launch a second process.
    /// </summary>
    private static void CheckSingleInstanceRouting(string dir, string state, Action<string, bool> check)
    {
        EnsureHeadlessPlatform();

        var fixtureA = Path.Combine(dir, "fixture.pdf");
        var fixtureB = Path.Combine(dir, "forms.pdf");

        using var shell = new ShellViewModel(state);
        var window = new Views.MainWindow { DataContext = shell, Width = 1280, Height = 800 };
        window.SkipRecoveryOffer = true;
        window.Show();
        PumpUntil(() => window.LaunchSequence.IsCompleted, TimeSpan.FromSeconds(5));

        Platform.SingleInstance.ResetForTest();
        try
        {
            // A connection that arrives before App.axaml.cs has wired RoutePaths up —
            // the narrow window right at process startup — is buffered rather than
            // dropped: delivered here with nothing listening yet, and with the
            // dispatcher not yet marked running either.
            Platform.SingleInstance.DeliverForTest([fixtureA]);
            PumpFor(TimeSpan.FromMilliseconds(100));
            check("a path delivered before RoutePaths is wired up does not open (still buffered)",
                  shell.Documents.Count == 0);

            // Wiring RoutePaths up — what App.axaml.cs does once the window exists —
            // is the exact callback it registers: the empty-message case activates
            // the window, everything else goes through App.RouteExternalPaths. Still
            // buffered even now: MarkDispatcherRunning has not been called yet, the
            // same real gap between "RoutePaths is set" and "the posted
            // MarkDispatcherRunning job has actually run" App.axaml.cs has (#348
            // phase 2 — a background thread's Dispatcher.UIThread.Post before the
            // dispatcher's main loop was confirmed running crashed the process for
            // real; see SingleInstance.MarkDispatcherRunning's own doc).
            Platform.SingleInstance.RoutePaths = paths =>
            {
                if (paths.Count == 0)
                    window.Activate();
                else
                    App.RouteExternalPaths(window, paths);
            };
            PumpFor(TimeSpan.FromMilliseconds(100));
            check("still buffered with RoutePaths set but the dispatcher not yet confirmed running",
                  shell.Documents.Count == 0);

            // What the UI-thread-posted job in App.axaml.cs running for the first
            // time proves: the dispatcher loop is genuinely pumping. Only past this
            // point does Deliver ever call Dispatcher.UIThread.Post for real.
            //
            // MarkDispatcherRunning's own flush (SingleInstance.FlushIfReady) calls
            // RoutePaths synchronously, on this thread, rather than through
            // Dispatcher.UIThread.Post the way a real incoming connection's Deliver
            // does once the dispatcher is confirmed running — correctly: App.axaml.cs
            // only ever calls MarkDispatcherRunning from inside its own UI-thread
            // Post, so the flush is already running on the UI thread and a second
            // hop through Post would buy nothing. That means the tab this call opens
            // is added to shell.Documents (ShellViewModel.AddTab, synchronously, before
            // DocumentViewModel.OpenAsync's real off-UI-thread load) before this very
            // call to MarkDispatcherRunning even returns — so waiting on Documents.Count
            // alone is not waiting at all: it is already true, PumpUntil's loop body
            // never runs once, and the single RunJobs() call left after the loop has
            // had no wall-clock time in which the background load could finish and post
            // DocumentPath back. That race is real, but it is the test's own — the
            // routing this section exists to check already happened correctly by the
            // time Count reached 1; the document's path just has not caught up yet,
            // exactly as it would not for a real person a few milliseconds after a
            // second launch redirects in. Waiting on the same condition the check below
            // asserts (path included, not just count) gives PumpUntil something to
            // actually poll for, the way every other buffered-open check in this file
            // already does.
            Platform.SingleInstance.MarkDispatcherRunning();
            PumpUntil(() => shell.Documents.Count == 1
                            && SamePath(shell.Documents.FirstOrDefault()?.DocumentPath, fixtureA),
                      TimeSpan.FromSeconds(5));
            check("the buffered path is delivered the moment the dispatcher is confirmed running",
                  shell.Documents.Count == 1 && SamePath(shell.Documents[0].DocumentPath, fixtureA));
            // The title follows a hand-over too (#399): the tab was added, and made
            // active, before its name was known.
            var titleA = Strings.WindowTitleFormat("fixture.pdf");
            PumpUntil(() => window.Title == titleA, TimeSpan.FromSeconds(2));
            check("  and the window title names it", window.Title == titleA);

            // A second "connection" with a different file, now that routing is live:
            // its own tab, not a replacement of the first — the same rule the Linux
            // socket, Finder and the command line all share. Waited out the same way as
            // above and for the same reason: DeliverForTest's Post lands the new tab in
            // shell.Documents before its own document load has necessarily finished.
            Platform.SingleInstance.DeliverForTest([fixtureB]);
            PumpUntil(() => shell.Documents.Count == 2
                            && shell.Documents.Any(d => SamePath(d.DocumentPath, fixtureA))
                            && shell.Documents.Any(d => SamePath(d.DocumentPath, fixtureB)),
                      TimeSpan.FromSeconds(5));
            check("a path delivered once routing is live opens as its own tab, not replacing the first",
                  shell.Documents.Count == 2
                  && shell.Documents.Any(d => SamePath(d.DocumentPath, fixtureA))
                  && shell.Documents.Any(d => SamePath(d.DocumentPath, fixtureB)));

            // A path already open activates its tab instead of duplicating it — the
            // same find-or-activate rule OpenFromSystem enforces, now reached through
            // the socket's own delivery path.
            shell.ActivateTab(shell.Documents.First(d => SamePath(d.DocumentPath, fixtureA)));
            var countBeforeReopen = shell.Documents.Count;
            Platform.SingleInstance.DeliverForTest([fixtureB]);
            PumpUntil(() => SamePath(shell.Active?.DocumentPath, fixtureB), TimeSpan.FromSeconds(5));
            check("a path already open activates its tab instead of duplicating it",
                  shell.Documents.Count == countBeforeReopen && SamePath(shell.Active?.DocumentPath, fixtureB));
            var titleB = Strings.WindowTitleFormat("forms.pdf");
            PumpUntil(() => window.Title == titleB, TimeSpan.FromSeconds(2));
            check("  and the window title follows the activated tab", window.Title == titleB);

            // A bare relaunch with no file (`megapdf` a second time, nothing selected):
            // bring the window to front, open nothing new.
            var countBeforeEmpty = shell.Documents.Count;
            Platform.SingleInstance.DeliverForTest([]);
            PumpFor(TimeSpan.FromMilliseconds(100));
            check("an empty message (a bare relaunch with no file) opens nothing new",
                  shell.Documents.Count == countBeforeEmpty);
        }
        finally
        {
            Platform.SingleInstance.ResetForTest();
            window.SkipCloseConfirmation();
            window.Close();
        }
    }

    /// <summary>
    /// The real thing, in a real process (#398, #399): this same binary launched with
    /// two fixture paths on its command line and <c>--open-check</c>, which makes it
    /// take the person's route for those paths (<c>App.RouteExternalPaths</c>), wait
    /// for the opens to settle, print its tabs and window title, and exit. Read back
    /// here from its stdout.
    ///
    /// Only a separate process can show the macOS bug: AppKit delivers a
    /// directly-launched binary's argv files a second time, as open-file events, and
    /// the find-or-activate dedupe used to lose the race against its own still-loading
    /// first open of the same file — "Alpha, Alpha, Bravo". Nothing about that is
    /// reachable from the headless platform the rest of this file runs on.
    ///
    /// Needs a display: Linux without one (a bare CI shell) says so and moves on
    /// rather than failing; CI wraps the self-test in xvfb-run so it does run there.
    /// </summary>
    private static void CheckLaunchWithArguments(string dir, Action<string, bool> check)
    {
        if (OperatingSystem.IsLinux()
            && string.IsNullOrEmpty(Environment.GetEnvironmentVariable("DISPLAY"))
            && string.IsNullOrEmpty(Environment.GetEnvironmentVariable("WAYLAND_DISPLAY")))
        {
            Console.WriteLine("  skipped: no display for a real window (set DISPLAY, or run under xvfb-run)");
            return;
        }

        var fixtureA = Path.GetFullPath(Path.Combine(dir, "fixture.pdf"));
        var fixtureB = Path.GetFullPath(Path.Combine(dir, "forms.pdf"));

        // The apphost this self-test is running in — the bundle's binary on macOS,
        // the published apphost on Linux, MegaPDF.exe on Windows. `dotnet run` runs
        // the apphost too, but a plain `dotnet MegaPDF.dll` does not, and then the
        // child has to be started the same way.
        var host = Environment.ProcessPath ?? throw new InvalidOperationException("no process path to relaunch");
        var start = new System.Diagnostics.ProcessStartInfo
        {
            FileName = host,
            RedirectStandardOutput = true,
            RedirectStandardError = true,
            UseShellExecute = false,
        };
        if (Path.GetFileNameWithoutExtension(host).Equals("dotnet", StringComparison.OrdinalIgnoreCase))
        {
            var assembly = typeof(Program).Assembly.Location;
            if (string.IsNullOrEmpty(assembly))
                throw new InvalidOperationException("running under dotnet with no assembly path to relaunch");
            start.ArgumentList.Add(assembly);
        }
        start.ArgumentList.Add("--open-check");
        // English whatever the machine speaks, for the same reason this self-test
        // forces it on itself: the title below is compared against Strings.* here.
        start.ArgumentList.Add("--language");
        start.ArgumentList.Add("en-US");
        start.ArgumentList.Add(fixtureA);
        start.ArgumentList.Add(fixtureB);

        using var child = System.Diagnostics.Process.Start(start)
                          ?? throw new InvalidOperationException("the child process did not start");
        var stdout = child.StandardOutput.ReadToEndAsync();
        var stderr = child.StandardError.ReadToEndAsync();
        if (!child.WaitForExit((int)TimeSpan.FromSeconds(60).TotalMilliseconds))
        {
            try { child.Kill(entireProcessTree: true); } catch (Exception) { }
            check("the launched process reported back within a minute", false);
            return;
        }
        var report = stdout.GetAwaiter().GetResult();
        var errors = stderr.GetAwaiter().GetResult();

        // The child's own lines, indented under this block so a failure reads in place.
        foreach (var line in report.Split('\n', StringSplitOptions.RemoveEmptyEntries))
            Console.WriteLine($"    {line.TrimEnd()}");
        foreach (var line in errors.Split('\n', StringSplitOptions.RemoveEmptyEntries))
            Console.WriteLine($"    stderr: {line.TrimEnd()}");

        var tabsLine = report.Split('\n').Select(l => l.Trim())
            .FirstOrDefault(l => l.StartsWith("open-check: ", StringComparison.Ordinal) && l.Contains(" tab(s): ", StringComparison.Ordinal));
        var titleLine = report.Split('\n').Select(l => l.Trim())
            .FirstOrDefault(l => l.StartsWith("open-check: window title: ", StringComparison.Ordinal));
        var tabs = tabsLine?["open-check: ".Length..].Split(" tab(s): ", 2) is [var count, var names] && int.TryParse(count, out var n)
            ? (Count: n, Names: names.Split(", ").ToList())
            : (Count: -1, Names: []);
        var title = titleLine?["open-check: window title: ".Length..];

        check("the launched process reported back", tabsLine is not null && titleLine is not null);
        check("launching the binary with two files opens two tabs, one each (#398)",
              tabs.Count == 2 && tabs.Names.Count(x => x == "fixture.pdf") == 1 && tabs.Names.Count(x => x == "forms.pdf") == 1);
        check("and its window title names the last file (#399)",
              title == Strings.WindowTitleFormat("forms.pdf"));
        check($"and it passed its own checks (exit {child.ExitCode})", child.ExitCode == 0);
    }

    /// <summary>
    /// #923: after a redaction the window went on showing the words it had just removed, until
    /// something else redrew the page. Checked on the pixels, of the page and of its thumbnail.
    /// </summary>
    private static void CheckRedactionRedraw(string dir, string state, Action<string, bool> check)
    {
        EnsureHeadlessPlatform();
        using var vm = new DocumentViewModel(state);
        vm.Open(Path.Combine(dir, "text-partial-run.pdf"));
        var page = vm.Pages[0];
        var area = new PdfRect(120, 74, 150, 24);
        double OnPage() => DarkShare(page.Image, page, area);
        double OnThumbnail() => DarkShare(page.Thumbnail, page, area);

        page.EnsureRendered(1.0);
        page.EnsureThumbnail();
        PumpUntil(() => page is { IsRealised: true, IsRenderPending: false, Thumbnail: not null }, TimeSpan.FromSeconds(20));
        check($"the page and its thumbnail are drawn, the words not blacked out ({OnPage():P0} and {OnThumbnail():P0} dark)",
              OnPage() is >= 0 and < 0.5 && OnThumbnail() is >= 0 and < 0.5);

        vm.AddRedactionMark(0, area);
        var applying = vm.ApplyRedactionsAsync();
        PumpUntil(() => applying.IsCompleted, TimeSpan.FromSeconds(20));
        check("the redaction applies", applying.IsCompletedSuccessfully && applying.Result);
        PumpUntil(() => page is { IsRenderPending: false, Thumbnail: not null }, TimeSpan.FromSeconds(20));
        // 0.7, not 1: the box follows the glyphs, whose size depends on the system's stand-in font.
        check($"  the page on screen shows the black box ({OnPage():P0} dark)", OnPage() > 0.7);
        check($"  and so does its thumbnail ({OnThumbnail():P0} dark)", OnThumbnail() > 0.7);
    }

    /// <summary>
    /// The shared-control deviation from the #348 plan (§2b/§4): one pages-area/find-bar/
    /// in-place-editor control set driven by whichever tab is <c>Active</c>, instead of a
    /// persistent <c>DocumentView</c> per tab. That is exactly the shape the plan warns
    /// costs "transient per-document view state" — an in-progress inline edit, a mid-drag
    /// rubber band, a selected mark being dragged, an unsettled find debounce — because
    /// none of it has anywhere of its own to live once the active tab changes under it.
    ///
    /// Each check below starts a gesture that spans more than one input event, switches
    /// the active tab before it resolves, and asserts the gesture is cancelled against
    /// the document it actually belongs to — never silently committed, and never leaked
    /// into whichever tab happens to be active by the time it would have resolved.
    /// </summary>
    /// <summary>
    /// #709 and #712 in a real MainWindow, headless, with real pointer and key events: a click opens the
    /// first field of formflow.pdf, text is typed, Tab commits and opens the next form field (stepping
    /// over the printed labels), Shift+Enter breaks a line in the multi-line field, Tab reaches a checkbox
    /// and Space ticks it, Tab crosses to page two, and Tab off the last field leaves the form. The
    /// values are read back from the saved file. Before the fix the editor claimed no Tab at all.
    /// </summary>
    /// <summary>
    /// Selecting a document's text and copying it (#710), in a real MainWindow driven by real
    /// headless pointer and key input over the core's two-column fixture selection.pdf and the
    /// no-copy owner-only.pdf (both copied into the fixtures folder by tools/gen_test_fixtures.py).
    ///
    /// A drag across the columns selects in reading order and copies with LF line ends; a click
    /// that does not travel still opens the editor; Shift+Right and Escape act on the selection;
    /// a double-click selects a word and takes back the editor its first click opened; a drag
    /// runs across a page break; Select All takes the whole document; an armed tool keeps its
    /// drag; an edit to the page drops the selection on it; reading mode selects too; and a
    /// document that asked not to be copied from selects, but greys Copy and says why.
    ///
    /// The double-click is real input too: headless MouseDown raises a click count of two for a second
    /// press soon after the first (measured, #774/#775), so the pair goes through the tunnelling handler a
    /// person's does, on a word and on an added text box.
    /// </summary>
    private static void CheckTextSelection(string dir, string state, Action<string, bool> check)
    {
        EnsureHeadlessPlatform();
        static void Pump() => MenuProbe.Pump();
        static void PumpUntilRendered(Func<bool> done, TimeSpan timeout)
        {
            var deadline = DateTime.UtcNow + timeout;
            while (!done() && DateTime.UtcNow < deadline)
            {
                Pump();
                Thread.Sleep(5);
            }
        }
        static T Wait<T>(Task<T> task)
        {
            PumpUntilRendered(() => task.IsCompleted, TimeSpan.FromSeconds(10));
            return task.IsCompleted ? task.GetAwaiter().GetResult() : default!;
        }

        var source = Path.Combine(dir, "selection.pdf");
        var noCopySource = Path.Combine(dir, "owner-only.pdf");
        if (!File.Exists(source) || !File.Exists(noCopySource))
        {
            check("selection.pdf and owner-only.pdf are beside fixture.pdf (tools/gen_test_fixtures.py copies them)", false);
            return;
        }

        using var shell = new ShellViewModel(state);
        var window = new Views.MainWindow { DataContext = shell, Width = 1280, Height = 900 };
        window.SkipRecoveryOffer = true;
        window.Show();
        Pump();
        var scratch = Path.Combine(Path.GetTempPath(), $"megapdf-selftest-selection-{Guid.NewGuid():N}");
        Directory.CreateDirectory(scratch);
        var work = Path.Combine(scratch, "selection.pdf");
        var noCopy = Path.Combine(scratch, "owner-only.pdf");
        File.Copy(source, work);
        File.Copy(noCopySource, noCopy);
        try
        {
            window.OpenFromSystem(work);
            PumpUntil(() => shell.Documents.Count == 1 && shell.Documents.All(d => d.IsDocumentOpen), TimeSpan.FromSeconds(5));
            var vm = shell.Active!;
            // Half size, so the foot of page 1 and the head of page 2 are both on screen for the
            // drag across the break.
            vm.SetZoomCommand.Execute(0.5);
            PumpUntil(() => vm.IsIdle, TimeSpan.FromSeconds(5));
            Pump();
            if (vm.SelectableText is not { } cache)
            {
                check("the open document has its text for selecting", false);
                return;
            }
            PumpUntilRendered(() => cache.Peek(0) is not null && vm.Pages[0].Regions.Count > 0, TimeSpan.FromSeconds(5));
            check("page 1's text was read ahead as the page came on screen", cache.Peek(0) is not null);

            var page = cache.Get(0);
            var lines = page.GetRects(0, page.Length);
            check("the fixture's first page has its title and ten column lines", lines.Count == 11);
            if (lines.Count != 11)
                return;
            static PdfPoint Mid(PdfRect r) => new(r.X + r.Width / 2, r.Y + r.Height / 2);
            Point At(int pageIndex, PdfPoint p) => window.WindowPointForTest(pageIndex, p) ?? throw new InvalidOperationException($"page {pageIndex + 1} is not on screen");
            void Drag(int fromPage, PdfPoint from, int toPage, PdfPoint to, RawInputModifiers mods = RawInputModifiers.None)
            {
                var a = At(fromPage, from);
                var b = At(toPage, to);
                HeadlessWindowExtensions.MouseDown(window, a, MouseButton.Left, mods);
                Pump();
                for (var i = 1; i <= 10; i++)
                {
                    HeadlessWindowExtensions.MouseMove(window, new Point(a.X + (b.X - a.X) * i / 10, a.Y + (b.Y - a.Y) * i / 10), mods);
                    Pump();
                }
                HeadlessWindowExtensions.MouseUp(window, b, MouseButton.Left, mods);
                Pump();
                PumpUntil(() => vm.IsIdle, TimeSpan.FromSeconds(5));
            }
            void Click(int pageIndex, PdfPoint p)
            {
                var a = At(pageIndex, p);
                HeadlessWindowExtensions.MouseDown(window, a, MouseButton.Left);
                HeadlessWindowExtensions.MouseUp(window, a, MouseButton.Left);
                Pump();
            }
            void Press(Key key, PhysicalKey physical, RawInputModifiers mods = RawInputModifiers.None)
            {
                HeadlessWindowExtensions.KeyPress(window, key, mods, physical, null);
                HeadlessWindowExtensions.KeyRelease(window, key, mods, physical, null);
                Pump();
            }
            string? Copied()
            {
                if (!Wait(window.CopySelectedTextAsync()))
                    return null;
                return window.Clipboard is { } clipboard ? Wait(clipboard.GetTextAsync()) : null;
            }
            static string Shown(string? s) => s is null ? "(none)" : s.Replace("\r", "\\r").Replace("\n", "\\n");
            // A DispatcherTimer fires only inside the dispatcher's main loop, which the headless
            // pump (RunJobs) never enters: run the loop itself for the time given, the way the
            // app's own run does, so the 30 ms and 300 ms timers of #710 get their ticks.
            void RunLoopFor(TimeSpan span)
            {
                using var stop = new CancellationTokenSource(span);
                global::Avalonia.Threading.Dispatcher.UIThread.MainLoop(stop.Token);
                Pump();
            }
            // What a screen reader was told when the selection settled (#710): read off the UI
            // thread, so the live region is looked at once the read has finished.
            string Announced()
            {
                PumpUntilRendered(() => window.TextAnnouncementForTest.IsCompleted, TimeSpan.FromSeconds(10));
                Pump();
                return window.AnnouncementForTest;
            }

            // What Announce hands the platform's own announcement path (#778). On the Mac that path is
            // AppKit's announcement request, the only thing VoiceOver speaks; here it is recorded
            // instead of posted, so this headless check sees the words that would be spoken. Real
            // speech is proved separately, with VoiceOver's caption panel.
            var posted = new List<string>();
            window.NativeAnnouncer = text => posted.Add(text);

            // --- the Mac's own selected-text colour is the fill (#710) ---
            var fill = window.TextSelectionFillForTest;
            Console.WriteLine($"  the selection fill: {fill?.ToString() ?? "(none)"} (alpha {fill?.A})");
            check("the selection has a fill, translucent", fill is { A: > 80 and < 120 });
            if (OperatingSystem.IsMacOS())
            {
                var system = Platform.MacApplication.SelectedTextBackgroundColor();
                Console.WriteLine($"  NSColor.selectedTextBackgroundColor in sRGB: {system?.ToString() ?? "(none)"}");
                check("on the Mac, AppKit gave the selected-text colour", system is not null);
                check("  and it is the fill, at the usual alpha",
                      system is { } sys && fill is { } f && f.R == sys.R && f.G == sys.G && f.B == sys.B);
                // The one thing the recorder above cannot see: that AppKit's three constants resolve by
                // name and the post goes through (#778). Whether VoiceOver then says it is the caption run's.
                check("on the Mac, AppKit accepts an announcement request, and an empty one is declined",
                      Platform.MacApplication.PostAnnouncement("MegaPDF self-test") && !Platform.MacApplication.PostAnnouncement(""));
            }

            // --- a drag across the two columns ---
            var from = new PdfPoint(lines[2].X + 0.5, Mid(lines[2]).Y);   // the start of "Left two bravo and more"
            var to = new PdfPoint(lines[7].Right + 30, Mid(lines[7]).Y);  // past the end of "Right two hotel"
            Drag(0, from, 0, to);
            check("a press on a line that travels selects text", vm.HasTextSelection);
            check("  and opens no editor", !window.HasOpenInlineEditor);
            check("  it is drawn: one highlight per line selected", vm.Pages[0].TextSelectionRects.Count == 6);
            check("  the Edit menu's Copy is on", vm.CanCopySelection);
            check("  and so is the context menu's, with no reason shown", window.TextMenuStateForTest() == (true, false));
            const string FirstEighty = "Left two bravo and more Left three charlie Left four delta Left five echo Right\u2026";
            check("the release announces the selection: \"Selected: \" and its first 80 characters",
                  Announced() == Strings.TextSelectionAnnounced(FirstEighty));
            Console.WriteLine($"  announced: {window.AnnouncementForTest}");
            check("  and the platform's own announcement path is handed the same words (VoiceOver, #778)",
                  posted.Count == 1 && posted[0] == Strings.TextSelectionAnnounced(FirstEighty));
            var copied = Copied();
            check("  and the copy announces \"Copied\"", window.AnnouncementForTest == Strings.TextCopiedAnnounced);
            check("  to the platform's own path too, after the selection and nothing else",
                  posted.Count == 2 && posted[1] == Strings.TextCopiedAnnounced);
            Console.WriteLine($"  clipboard: {Shown(copied)}");
            check("the clipboard runs down the left column and then the right, with LF line ends",
                  copied == "Left two bravo and more\nLeft three charlie\nLeft four delta\nLeft five echo\nRight one golf\nRight two hotel");

            // --- keys ---
            Press(Key.Right, PhysicalKey.ArrowRight, RawInputModifiers.Shift);
            check("Shift+Right says nothing yet: the keys are debounced", window.AnnouncementForTest == Strings.TextCopiedAnnounced);
            RunLoopFor(TimeSpan.FromMilliseconds(600));
            check("  then, 300 ms after the last key, it announces the selection",
                  Announced() == Strings.TextSelectionAnnounced(FirstEighty));
            var stepped = Copied();
            check("Shift+Right takes the next character, over the line end",
                  stepped == "Left two bravo and more\nLeft three charlie\nLeft four delta\nLeft five echo\nRight one golf\nRight two hotel\nR");
            Press(Key.Escape, PhysicalKey.Escape);
            check("Escape lets go of the selection", !vm.HasTextSelection && vm.Pages[0].TextSelectionRects.Count == 0);

            // --- a click that does not travel is a click: the editor opens, as before ---
            Click(0, Mid(lines[3]));
            PumpUntilRendered(() => window.HasOpenInlineEditor, TimeSpan.FromSeconds(5));
            check("a plain click on a line still opens the editor on it", window.HasOpenInlineEditor);
            check("  and selects nothing", !vm.HasTextSelection);
            Press(Key.Escape, PhysicalKey.Escape);
            PumpUntilRendered(() => !window.HasOpenInlineEditor, TimeSpan.FromSeconds(3));
            check("  Escape closes it, nothing changed", !window.HasOpenInlineEditor && !vm.IsDirty);

            // --- a double-click selects a word and takes back its first click's editor ---
            // Real input: headless MouseDown raises a click count of two for a second press that follows the
            // first soon enough, so the pair goes through the tunnelling handler a person's does.
            void SecondPress(int pageIndex, PdfPoint p)
            {
                var a = At(pageIndex, p);
                HeadlessWindowExtensions.MouseDown(window, a, MouseButton.Left);
                HeadlessWindowExtensions.MouseUp(window, a, MouseButton.Left);
                Pump();
            }
            var charlie = new PdfPoint(lines[3].Right - 2, Mid(lines[3]).Y);
            // The second press is a double-click only within the platform's double-click time of the first, so a
            // first click whose editor took longer than that to open on a loaded machine is tried again.
            var opened = false;
            for (var attempt = 1; attempt <= 3 && !opened; attempt++)
            {
                var firstClickAt = Environment.TickCount64;
                Click(0, charlie);
                PumpUntilRendered(() => window.HasOpenInlineEditor, TimeSpan.FromSeconds(3));
                var took = Environment.TickCount64 - firstClickAt;
                Console.WriteLine($"  the first click's editor opened in {took} ms (attempt {attempt}, double-click time 500 ms)");
                opened = window.HasOpenInlineEditor && took < 350;
                if (!opened && window.HasOpenInlineEditor)
                {
                    Press(Key.Escape, PhysicalKey.Escape);
                    PumpUntilRendered(() => !window.HasOpenInlineEditor, TimeSpan.FromSeconds(3));
                }
            }
            check("the first click of a pair opens the line editor", window.HasOpenInlineEditor);
            SecondPress(0, charlie);
            check("a double-click on a word selects it", vm.HasTextSelection);
            check("  and announces the word", Announced() == Strings.TextSelectionAnnounced("charlie"));
            check("  to the platform's own path too", posted.LastOrDefault() == Strings.TextSelectionAnnounced("charlie"));
            check("  and the editor its first click opened is gone, nothing changed", !window.HasOpenInlineEditor && !vm.IsDirty);
            check("  the clipboard gets the word", Copied() == "charlie");
            Press(Key.Escape, PhysicalKey.Escape);
            // The pair arriving before the first click's check has opened its editor: the open is called off.
            {
                var at = At(0, charlie);
                HeadlessWindowExtensions.MouseDown(window, at, MouseButton.Left);
                HeadlessWindowExtensions.MouseUp(window, at, MouseButton.Left);
                HeadlessWindowExtensions.MouseDown(window, at, MouseButton.Left);
                HeadlessWindowExtensions.MouseUp(window, at, MouseButton.Left);
                Pump();
                PumpFor(TimeSpan.FromMilliseconds(300));
                check("a double-click quicker than the first click's editor also selects the word, and none opens behind it",
                      vm.HasTextSelection && !window.HasOpenInlineEditor && Copied() == "charlie");
            }
            Press(Key.Escape, PhysicalKey.Escape);

            // --- a double-click on an added text box edits it, selected or not (#775) ---
            // The first click selects the box, which puts chrome over it: the pair's two taps have different
            // targets, and Avalonia raises no DoubleTapped for it.
            vm.AddTextBox(0, new PdfPoint(200, 600), "box");
            PumpUntil(() => vm.IsIdle, TimeSpan.FromSeconds(5));
            PumpUntilRendered(() => vm.Pages[0].Regions.Any(r => r.Kind == PageHitKind.TextBox), TimeSpan.FromSeconds(5));
            var boxBounds = vm.Pages[0].Regions.FirstOrDefault(r => r.Kind == PageHitKind.TextBox).Bounds;
            check("a text box is added", boxBounds.Width > 0);
            var boxMid = Mid(boxBounds);
            vm.ClearSelection();
            Pump();
            Click(0, boxMid);
            check("a first click on the unselected box selects it, and opens no editor",
                  vm.Selection is { Kind: DocumentViewModel.SelectionKind.TextBox } && !window.HasOpenInlineEditor);
            SecondPress(0, boxMid);
            PumpUntilRendered(() => window.HasOpenInlineEditor, TimeSpan.FromSeconds(3));
            check("  the second click of the pair opens the box's editor", window.HasOpenInlineEditor);
            check("  with the box's own text in it", window.InlineEditorTextForTest == "box");
            check("  and no text selected on the page", !vm.HasTextSelection);
            Press(Key.Escape, PhysicalKey.Escape);
            PumpUntilRendered(() => !window.HasOpenInlineEditor, TimeSpan.FromSeconds(3));
            check("  Escape closes it, the box unchanged", !window.HasOpenInlineEditor && vm.Pages[0].Regions.Count(r => r.Kind == PageHitKind.TextBox) == 1);
            vm.ClearSelection();
            while (vm.CanUndo)
                vm.UndoCommand.Execute(null);
            PumpUntil(() => vm.IsIdle, TimeSpan.FromSeconds(5));
            PumpUntilRendered(() => vm.Pages[0].Regions.All(r => r.Kind != PageHitKind.TextBox), TimeSpan.FromSeconds(5));
            check("  the box added for this is taken away again", vm.Pages[0].Regions.All(r => r.Kind != PageHitKind.TextBox));

            // --- across the page break, and the whole document ---
            PumpUntilRendered(() => window.WindowPointForTest(1, new PdfPoint(72, 72)) is not null && cache.Peek(1) is not null, TimeSpan.FromSeconds(5));
            var second = cache.Get(1);
            var the = second.GetRects(0, 3)[0];
            Drag(0, new PdfPoint(lines[10].X + 0.2, Mid(lines[10]).Y), 1, new PdfPoint(the.Right + 0.3, Mid(the).Y));
            var crossed = Copied();
            Console.WriteLine($"  clipboard: {Shown(crossed)}");
            check("a drag from the foot of page 1 onto page 2 copies across the break as one line break",
                  crossed is not null && crossed.StartsWith("Right five kilo\nThe", StringComparison.Ordinal));
            check("  and both pages show their share", vm.Pages[0].TextSelectionRects.Count == 1 && vm.Pages[1].TextSelectionRects.Count >= 1);

            window.SelectAllCommand();
            check("Select All announces the first 80 characters of the document",
                  Announced() == Strings.TextSelectionAnnounced(
                      "Selection Columns Left one alpha Left two bravo and more Left three charlie Left\u2026"));
            check("  to the platform's own path too",
                  posted.LastOrDefault() == Strings.TextSelectionAnnounced(
                      "Selection Columns Left one alpha Left two bravo and more Left three charlie Left\u2026"));
            var all = Copied() ?? "";
            check("Select All copies the whole document, ligatures expanded and line-end hyphens kept",
                  all.StartsWith("Selection Columns\nLeft one alpha\n", StringComparison.Ordinal)
                  && all.Contains("Right five kilo\nThe final flow test\nWe test hyphen-\nation here.", StringComparison.Ordinal)
                  && all.EndsWith("known word.", StringComparison.Ordinal));

            // --- a drag held still past the bottom edge goes on scrolling and selecting (#710) ---
            // The pointer sends nothing while it is still, so only a timer can do it. The moves that
            // brought it there scrolled once each; the baseline is taken after the last of them, and
            // what the pages do over the next 500 ms with NO further input is the timer's.
            Press(Key.Escape, PhysicalKey.Escape);
            window.ScrollPagesToTopForTest();
            Pump();
            check($"the pages can scroll (room: {window.PagesScrollRoomForTest:0} DIP)", window.PagesScrollRoomForTest > 100);
            var holdFrom = At(0, from);
            var holdTo = new Point(holdFrom.X, window.PagesViewportBottomForTest + 40);
            HeadlessWindowExtensions.MouseDown(window, holdFrom, MouseButton.Left);
            Pump();
            for (var i = 1; i <= 10; i++)
            {
                HeadlessWindowExtensions.MouseMove(window, new Point(holdFrom.X, holdFrom.Y + (holdTo.Y - holdFrom.Y) * i / 10));
                Pump();
            }
            check("a drag taken 40 DIP below the pages is a selection", vm.HasTextSelection);
            Pump();
            var heldBaseline = window.PagesScrollOffsetForTest;
            RunLoopFor(TimeSpan.FromMilliseconds(500));
            var heldAfter = window.PagesScrollOffsetForTest;
            Console.WriteLine($"  held still for 500 ms: offset {heldBaseline:0} -> {heldAfter:0} of {window.PagesScrollRoomForTest:0} DIP; the selection ends on page {(vm.TextSelection.Focus?.PageIndex ?? -1) + 1}");
            check("  held still for 500 ms, the pages kept scrolling", heldAfter > heldBaseline + 20);
            check("  and the selection's end moved onto page 2", vm.TextSelection.Focus?.PageIndex == 1);
            HeadlessWindowExtensions.MouseUp(window, holdTo, MouseButton.Left);
            Pump();
            check("  the release lets go, and the timer with it", !window.HasTextPressForTest && !window.IsTextAutoScrollRunningForTest);
            var stoppedAt = window.PagesScrollOffsetForTest;
            PumpFor(TimeSpan.FromMilliseconds(200));
            check("  and the pages stay where they stopped, the selection kept", window.PagesScrollOffsetForTest == stoppedAt && vm.HasTextSelection);
            Press(Key.Escape, PhysicalKey.Escape);
            window.ScrollPagesToTopForTest();
            Pump();

            // --- an armed tool keeps its drag, and the edit it makes drops the selection on its page ---
            vm.ToggleWhiteoutCommand.Execute(null);
            Pump();
            var a = At(0, new PdfPoint(400, 600));
            HeadlessWindowExtensions.MouseDown(window, a, MouseButton.Left);
            Pump();
            check("with Cover armed, a press is the tool's band, not a selection", window.HasBandInProgress && !window.HasTextPressForTest);
            HeadlessWindowExtensions.MouseMove(window, new Point(a.X + 30, a.Y + 20));
            Pump();
            HeadlessWindowExtensions.MouseUp(window, new Point(a.X + 30, a.Y + 20), MouseButton.Left);
            Pump();
            PumpUntil(() => vm.IsIdle, TimeSpan.FromSeconds(5));
            check("  and its release covered, as before", vm.IsDirty);
            PumpUntilRendered(() => !vm.HasTextSelection, TimeSpan.FromSeconds(3));
            check("an edit to the page let go of the selection on it", !vm.HasTextSelection);
            while (vm.CanUndo)
                vm.UndoCommand.Execute(null);
            PumpUntil(() => vm.IsIdle, TimeSpan.FromSeconds(5));
            if (vm.IsWhiteoutMode)
                vm.ToggleWhiteoutCommand.Execute(null);
            Pump();

            // --- reading mode: selecting is reading ---
            window.ToggleReadingMode();
            Pump();
            PumpUntilRendered(() => window.WindowPointForTest(0, from) is not null, TimeSpan.FromSeconds(3));
            Drag(0, from, 0, to);
            check("in reading mode a drag still selects", vm.HasTextSelection);
            Click(0, Mid(lines[3]));
            PumpFor(TimeSpan.FromMilliseconds(200));
            check("  and a click there opens no editor, and lets go", !window.HasOpenInlineEditor && !vm.HasTextSelection);
            window.ToggleReadingMode();
            Pump();

            // --- a document that asked not to be copied from ---
            window.OpenFromSystem(noCopy);
            PumpUntil(() => shell.Documents.Count == 2 && shell.Active is { IsDocumentOpen: true } next && !ReferenceEquals(next, vm), TimeSpan.FromSeconds(5));
            var restricted = shell.Active!;
            restricted.SetZoomCommand.Execute(1.0);
            PumpUntil(() => restricted.IsIdle, TimeSpan.FromSeconds(5));
            PumpUntilRendered(() => restricted.SelectableText?.Peek(0) is not null && window.WindowPointForTest(0, new PdfPoint(72, 72)) is not null,
                              TimeSpan.FromSeconds(5));
            if (restricted.SelectableText is not { } restrictedText)
            {
                check("the no-copy document has its text for selecting", false);
                return;
            }
            var firstLine = restrictedText.Get(0).GetRects(0, restrictedText.Get(0).Length).First();
            restricted.Status = "";
            var before = window.Clipboard is { } cb ? Wait(cb.GetTextAsync()) : null;
            Drag(0, new PdfPoint(firstLine.X + 0.2, Mid(firstLine).Y), 0, new PdfPoint(firstLine.Right, Mid(firstLine).Y));
            check("the no-copy document's text still selects", restricted.HasTextSelection);
            check("  and the status line says why Copy is off", restricted.Status == Strings.CopyWithheld);
            check("  the Edit menu's Copy is greyed", !restricted.CanCopySelection);
            check("  the context menu's Copy is greyed, and says why", window.TextMenuStateForTest() == (false, true));
            check("  Copy copies nothing", !Wait(window.CopySelectedTextAsync()));
            check("  and the clipboard is as it was",
                  (window.Clipboard is { } after ? Wait(after.GetTextAsync()) : null) == before);
        }
        finally
        {
            window.Close();
            Pump();
            try { Directory.Delete(scratch, recursive: true); } catch { /* best-effort scratch cleanup */ }
        }
    }

    private static void CheckFormFlow(string dir, string state, Action<string, bool> check)
    {
        EnsureHeadlessPlatform();
        static void Pump() => MenuProbe.Pump();
        var source = Path.Combine(dir, "formflow.pdf");
        if (!File.Exists(source))
        {
            check("formflow.pdf is beside fixture.pdf", false);
            return;
        }

        using var shell = new ShellViewModel(state);
        var window = new Views.MainWindow { DataContext = shell, Width = 1280, Height = 900 };
        window.SkipRecoveryOffer = true;
        window.Show();
        Pump();
        var scratch = Path.Combine(Path.GetTempPath(), $"megapdf-selftest-formflow-{Guid.NewGuid():N}.pdf");
        File.Copy(source, scratch, overwrite: true);
        try
        {
            window.OpenFromSystem(scratch);
            PumpUntil(() => shell.Documents.Count == 1 && shell.Documents.All(d => d.IsDocumentOpen), TimeSpan.FromSeconds(5));
            var vm = shell.Active!;
            vm.SetZoomCommand.Execute(1.0);
            PumpUntil(() => vm.IsIdle, TimeSpan.FromSeconds(5));
            Pump();

            void Press(Key key, RawInputModifiers mods = RawInputModifiers.None, string? text = null)
            {
                var physical = key switch { Key.Tab => PhysicalKey.Tab, Key.Space => PhysicalKey.Space, Key.Enter => PhysicalKey.Enter, _ => PhysicalKey.Escape };
                global::Avalonia.Headless.HeadlessWindowExtensions.KeyPress(window, key, mods, physical, text);
                global::Avalonia.Headless.HeadlessWindowExtensions.KeyRelease(window, key, mods, physical, text);
                Pump();
                PumpUntil(() => vm.IsIdle, TimeSpan.FromSeconds(5));
                Pump();
            }
            void Type(string text)
            {
                global::Avalonia.Headless.HeadlessWindowExtensions.KeyTextInput(window, text);
                Pump();
            }
            string Open() => window.InlineEditorFieldForTest?.Name ?? "(none)";
            // Layout and the realising of a scrolled-to page run on the render tick, which only Pump
            // forces; PumpUntil alone would wait on a page that is never laid out.
            static void PumpUntilRendered(Func<bool> done, TimeSpan timeout)
            {
                var deadline = DateTime.UtcNow + timeout;
                while (!done() && DateTime.UtcNow < deadline)
                {
                    Pump();
                    Thread.Sleep(5);
                }
            }
            // A Tab commits, then steps once the commit has landed (the edit applies off the UI thread),
            // so what it leads to is waited for, never read on the very next line.
            bool Await(Func<bool> condition)
            {
                PumpUntilRendered(condition, TimeSpan.FromSeconds(5));
                return condition();
            }
            bool WaitForEditor(string name)
            {
                PumpUntilRendered(() => window.HasOpenInlineEditor && Open() == name, TimeSpan.FromSeconds(5));
                return window.HasOpenInlineEditor && Open() == name;
            }

            // A real pointer click on the first field: (250, 82) in page space.
            var dip = global::MegaPDF.Avalonia.Rendering.PageBitmap.PointsToPixels * vm.Zoom;
            Point? ClickPoint(double x, double y) =>
                window.PageList.ContainerFromIndex(0) is global::Avalonia.Controls.Control first
                && global::Avalonia.VisualTree.VisualExtensions.GetVisualDescendants(first)
                       .OfType<global::Avalonia.Controls.Border>().FirstOrDefault(b => b.Name == "PageSurface") is { } surface
                    ? surface.TranslatePoint(new Point(x * dip, y * dip), window)
                    : null;
            if (ClickPoint(250, 82) is not { } at)
            {
                check("the first page is realised for the click", false);
                return;
            }
            global::Avalonia.Headless.HeadlessWindowExtensions.MouseDown(window, at, MouseButton.Left);
            global::Avalonia.Headless.HeadlessWindowExtensions.MouseUp(window, at, MouseButton.Left);
            Pump();
            check("clicking the first field opens its editor", WaitForEditor("first"));
            check("a single-line field takes no line break", window.InlineEditorForTest is { AcceptsReturn: false });
            Type("Ada");
            check("typing lands in the editor", window.InlineEditorForTest?.Text == "Ada");

            // Shift+Enter in a single-line field must not put a break in it: it commits (as Enter does).
            // Checked last, on its own field, so the flow below is undisturbed; see "second" below.

            Press(global::Avalonia.Input.Key.Tab);
            check("Tab opened the next form field, stepping over the printed label 'Last name:'", WaitForEditor("last"));
            check("  and the first value was committed", vm.HitTest(0, new PdfPoint(250, 82)).Field is { Value: "Ada" });
            check("  with its text selected, so typing replaces it",
                  window.InlineEditorForTest is { } e1 && e1.SelectionStart != e1.SelectionEnd || window.InlineEditorForTest?.Text == "");

            Press(global::Avalonia.Input.Key.Tab, RawInputModifiers.Shift);
            check("Shift+Tab goes back to the field before, text selected",
                  WaitForEditor("first") && window.InlineEditorForTest is { Text: "Ada" } e2 && e2.SelectionEnd - e2.SelectionStart == 3);
            Press(global::Avalonia.Input.Key.Tab);
            check("Tab again is on the second field", WaitForEditor("last"));
            Type("Lovelace");

            Press(global::Avalonia.Input.Key.Tab);
            check("Tab opened the multi-line field", WaitForEditor("notes"));
            check("  which takes line breaks", window.InlineEditorForTest is { AcceptsReturn: true });
            check("  and whose editor is as tall as the 80 pt widget, not one line",
                  window.InlineEditorForTest is { } e3 && e3.Height >= 80 * dip - 0.5);
            check("  at an ordinary type size, not 70 % of the box", window.InlineEditorForTest is { } e4 && e4.FontSize <= 16 * dip);
            Type("line one");
            Press(global::Avalonia.Input.Key.Enter, RawInputModifiers.Shift);
            check("Shift+Enter inserts a break and keeps the editor open",
                  window.HasOpenInlineEditor && window.InlineEditorForTest?.Text == "line one\n");
            Type("line two");

            Press(global::Avalonia.Input.Key.Tab);
            check("Tab onto the checkbox closes the editor and gives the box focus",
                  Await(() => !window.HasOpenInlineEditor && vm.PageFocus is { Kind: PageHitKind.FormCheckbox }));
            check("  the box is not ticked yet", vm.HitTest(0, new PdfPoint(157.5, 284.5)).Field is { IsChecked: false });
            Press(global::Avalonia.Input.Key.Space, text: " ");
            check("Space ticks it", Await(() => vm.HitTest(0, new PdfPoint(157.5, 284.5)).Field is { IsChecked: true }));
            check("  and focus is still on it", vm.PageFocus is { Kind: PageHitKind.FormCheckbox });

            Press(global::Avalonia.Input.Key.Tab);
            check("Tab from the checkbox crosses to the second page's field", WaitForEditor("second"));
            Type("Page two");
            // Enter commits a single-line field and does not move on; Shift+Enter is the same in one.
            Press(global::Avalonia.Input.Key.Enter, RawInputModifiers.Shift);
            check("Shift+Enter in a single-line field commits it rather than breaking the line",
                  Await(() => !window.HasOpenInlineEditor && vm.HitTest(1, new PdfPoint(250, 82)).Field is { Value: "Page two" }));

            // Past the last field, Tab leaves the form: reopen the last field by keyboard, then Tab.
            vm.HandlePageClick(1, new PdfPoint(250, 82));
            check("the last field opens again", WaitForEditor("second"));
            Press(global::Avalonia.Input.Key.Tab);
            check("Tab past the last field leaves the form, without wrapping",
                  Await(() => !window.HasOpenInlineEditor && vm.PageFocus is null && vm.IsIdle));
            Thread.Sleep(200); // the step that found nothing is async too: let it finish before looking again
            Pump();
            check("  and does not wrap round to the first field", !window.HasOpenInlineEditor);

            vm.HandlePageClick(0, new PdfPoint(250, 82));
            WaitForEditor("first");
            window.InlineEditorForTest!.Text = "NOT KEPT";
            Press(global::Avalonia.Input.Key.Escape);
            check("Escape cancels the open field",
                  Await(() => !window.HasOpenInlineEditor) && vm.HitTest(0, new PdfPoint(250, 82)).Field is { Value: "Ada" });

            PumpUntilRendered(() => vm.IsIdle, TimeSpan.FromSeconds(5));
            var saved = Path.Combine(Path.GetTempPath(), $"megapdf-selftest-formflow-saved-{Guid.NewGuid():N}.pdf");
            try
            {
                using (var file = File.Create(saved))
                    vm.SaveTo(file);
                using var engine = new PdfiumEngine();
                using var reopened = engine.Open(saved);
                PdfFormField? Field(int page, string name)
                {
                    using var p = reopened.GetPage(page);
                    return p.GetFormFields().FirstOrDefault(f => f.Name == name);
                }
                check("saved: first = Ada", Field(0, "first") is { Value: "Ada" });
                check("saved: last = Lovelace", Field(0, "last") is { Value: "Lovelace" });
                var notes = Field(0, "notes")?.Value ?? "";
                Console.WriteLine("  notes /V code units: " + string.Join(" ", notes.Select(c => ((int)c).ToString("X2"))));
                check("saved: notes keeps both lines and the break between them",
                      notes.StartsWith("line one", StringComparison.Ordinal) && notes.EndsWith("line two", StringComparison.Ordinal)
                      && notes.IndexOfAny(['\r', '\n']) > 0);
                check("saved: the checkbox is ticked", Field(0, "agree") is { IsChecked: true });
                check("saved: second = Page two", Field(1, "second") is { Value: "Page two" });
            }
            finally
            {
                if (File.Exists(saved)) File.Delete(saved);
            }
        }
        finally
        {
            window.Close();
            if (File.Exists(scratch)) File.Delete(scratch);
        }
    }

    private static void CheckTabTransitionSafety(string dir, string state, Action<string, bool> check)
    {
        EnsureHeadlessPlatform();

        var fixtureA = Path.Combine(dir, "fixture.pdf");
        var fixtureB = Path.Combine(dir, "forms.pdf");

        using var shell = new ShellViewModel(state);
        var window = new Views.MainWindow { DataContext = shell, Width = 1280, Height = 800 };
        window.SkipRecoveryOffer = true;
        window.Show();
        Pump();

        // Waited out on IsDocumentOpen, not just Documents.Count (see the same fix and
        // comment in CheckTabs/CheckSingleInstanceRouting): the gestures below call
        // AddTextBox/AddWhiteout on tabA, which silently no-op while its document is
        // still mid-load (DocumentViewModel._document is null until Adopt runs), so a
        // race here would not fail here — it would fail confusingly, further down,
        // wherever the first gesture's own wait times out.
        window.OpenFromSystem(fixtureA);
        PumpUntil(() => shell.Documents.Count == 1 && shell.Documents.All(d => d.IsDocumentOpen),
                  TimeSpan.FromSeconds(5));
        var tabA = shell.Active!;

        window.OpenFromSystem(fixtureB);
        PumpUntil(() => shell.Documents.Count == 2 && shell.Documents.All(d => d.IsDocumentOpen),
                  TimeSpan.FromSeconds(5));
        var tabB = shell.Active!;

        shell.ActivateTab(tabA);
        Pump();

        // --- 1: an added text box's in-place editor, open and being typed into ---
        //
        // Editing an EXISTING box (double-click, ShowTextBoxEditor) rather than typing a
        // brand new one: that path is the one that sets IsEditingTextBox, which is the
        // flag #348 got wrong — cleared against whatever tab was Active when the editor
        // closed, rather than the tab the editor actually belonged to.
        // AddTextBox (like every edit, once a window has set RunsInBackground) applies off
        // the UI thread and returns before it is done (#145) — waited out here rather than
        // a single Pump(), or the click right after it races the box's own placement and
        // finds Busy.IsBusy still true, which HandlePageClick answers by doing nothing.
        tabA.TextFont = MegaPDF.Core.Engine.StandardTextBoxFonts.Sans;
        tabA.TextSize = 12;
        tabA.AddTextBox(0, new PdfPoint(100, 300), "before switch");
        PumpUntil(() => !tabA.Busy.IsBusy && tabA.BoxesOn(0).Any(b => b.Text.Contains("before switch", StringComparison.Ordinal)),
                  TimeSpan.FromSeconds(5));
        var box = tabA.BoxesOn(0).FirstOrDefault(b => b.Text.Contains("before switch", StringComparison.Ordinal));
        check("a text box is placed, to edit in place", box is not null);
        if (box is not null)
        {
            tabA.HandlePageClick(0, new PdfPoint(box.Bounds.X + (box.Bounds.Width / 2), box.Bounds.Y + (box.Bounds.Height / 2)));
            PumpUntil(() => tabA.Selection is { Kind: DocumentViewModel.SelectionKind.TextBox }, TimeSpan.FromSeconds(5));
            window.BeginEditingSelectedTextBoxForTest();
            Pump();
            check("double-clicking the selected box opens the shared in-place editor", window.HasOpenInlineEditor);
            check("  and marks the tab as having a box under edit", tabA.IsEditingTextBox);

            // Switch away mid-edit — no Enter, no click-away, nothing that would commit it.
            shell.ActivateTab(tabB);
            Pump();

            check("switching tabs mid-edit closes the shared editor", !window.HasOpenInlineEditor);
            check("  the tab the edit belonged to has its IsEditingTextBox cleared (#348 — this used to be "
                  + "set on whichever tab was Active when the editor closed, i.e. the tab just switched TO, "
                  + "leaving the tab actually being edited stuck with it true forever)",
                  !tabA.IsEditingTextBox);
            check("  the tab switched to is untouched by the dismissal", !tabB.IsEditingTextBox);
            check("  the box's text is unchanged — the edit was cancelled, not silently committed",
                  tabA.BoxesOn(0).Any(b => b.Text == "before switch"));
            check("  and nothing leaked onto the tab switched to",
                  !tabB.BoxesOn(0).Any(b => b.Text.Contains("before switch", StringComparison.Ordinal)));

            // The concrete symptom of the stuck flag: back on the tab, the size picker
            // would silently stop restyling the selected box forever (RestyleSelectedTextBox
            // declines while IsEditingTextBox reads true).
            shell.ActivateTab(tabA);
            Pump();
            tabA.HandlePageClick(0, new PdfPoint(box.Bounds.X + (box.Bounds.Width / 2), box.Bounds.Y + (box.Bounds.Height / 2)));
            PumpUntil(() => tabA.Selection is { Kind: DocumentViewModel.SelectionKind.TextBox }, TimeSpan.FromSeconds(5));
            tabA.TextSize = 20;
            PumpUntil(() => !tabA.Busy.IsBusy, TimeSpan.FromSeconds(5));
            var restyled = tabA.BoxesOn(0).FirstOrDefault(b => b.Text == "before switch");
            check("  back on that tab, the size picker still restyles the box (IsEditingTextBox is not stuck true)",
                  restyled is not null && Math.Abs(restyled.FontSize - 20) < 0.5);
            tabA.ClearSelection();
            Pump();
        }

        // --- 2: a whiteout/redaction rubber-band drag in progress ---
        shell.ActivateTab(tabA);
        Pump();
        tabA.ToggleRedactCommand.Execute(null);
        Pump();
        check("arming Redact puts the tab in Redact mode", tabA.Mode == DocumentViewModel.PageMode.Redact);

        if (window.PageList.ContainerFromIndex(0) is Control firstPage
            && global::Avalonia.VisualTree.VisualExtensions.GetVisualDescendants(firstPage)
                   .OfType<Border>().FirstOrDefault(b => b.Name == "PageSurface") is { } surface
            && surface.TranslatePoint(new Point(20, 20), window) is { } dragStart
            && surface.TranslatePoint(new Point(90, 70), window) is { } dragEnd)
        {
            var countABefore = tabA.RedactionMarkCount;
            var countBBefore = tabB.RedactionMarkCount;

            HeadlessWindowExtensions.MouseDown(window, dragStart, MouseButton.Left);
            Pump();
            check("pressing on the page under Redact starts a band drag", window.HasBandInProgress);

            HeadlessWindowExtensions.MouseMove(window, dragEnd);
            Pump();

            // Switched before mouse-up — a keyboard shortcut (Ctrl+Tab) or a click on
            // another tab both do this without ever delivering a PointerReleased for
            // the drag that is still in progress.
            shell.ActivateTab(tabB);
            Pump();
            check("switching tabs mid-drag cancels the band rather than leaving it live",
                  !window.HasBandInProgress);

            // Release lands wherever the pointer physically is now — on/over whatever
            // tab B's page happens to show. If the band had survived the switch, this is
            // the release that would have painted tab A's drag onto tab B's document.
            HeadlessWindowExtensions.MouseUp(window, dragEnd, MouseButton.Left);
            PumpFor(TimeSpan.FromMilliseconds(200));

            check("no mark is added to the tab the drag started on",
                  tabA.RedactionMarkCount == countABefore);
            check("  and none leaks onto the tab the drag ended on",
                  tabB.RedactionMarkCount == countBBefore);
        }
        else
        {
            check("the first page is realised for the band-drag check", false);
        }

        shell.ActivateTab(tabA);
        Pump();
        if (tabA.Mode == DocumentViewModel.PageMode.Redact)
            tabA.ToggleRedactCommand.Execute(null);
        Pump();

        // --- 3: a selected signature/mark's chrome being dragged ---
        //
        // Unlike the band, this one's teardown (RemoveChrome, called from
        // OnActiveDocumentChanged since before #348's tab work) already resets
        // `_dragging` as well as the chrome itself — checked here to confirm that
        // holds now that a switch can happen mid-drag, not assumed from reading it.
        tabA.AddTextBox(0, new PdfPoint(150, 400), "drag me");
        PumpUntil(() => !tabA.Busy.IsBusy && tabA.BoxesOn(0).Any(b => b.Text == "drag me"), TimeSpan.FromSeconds(5));
        var dragBox = tabA.BoxesOn(0).FirstOrDefault(b => b.Text == "drag me");
        check("a second box is placed, to drag its chrome", dragBox is not null);
        if (dragBox is not null)
        {
            tabA.HandlePageClick(0, new PdfPoint(dragBox.Bounds.X + (dragBox.Bounds.Width / 2), dragBox.Bounds.Y + (dragBox.Bounds.Height / 2)));
            PumpUntil(() => tabA.Selection is { Kind: DocumentViewModel.SelectionKind.TextBox }, TimeSpan.FromSeconds(5));
            Pump();
            check("selecting the box raises its chrome", window.HasChromeForTest);

            window.BeginChromeDragForTest();
            Pump();
            check("dragging the chrome's body starts a chrome drag", window.IsDraggingChromeForTest);

            shell.ActivateTab(tabB);
            Pump();
            check("switching tabs mid-drag ends the chrome drag", !window.IsDraggingChromeForTest);
            check("  and takes the chrome down with it", !window.HasChromeForTest);
            check("  the box being dragged is at its original position — nothing was committed",
                  tabA.BoxesOn(0).FirstOrDefault(b => b.Text == "drag me") is { } settled
                  && Math.Abs(settled.Bounds.X - dragBox.Bounds.X) < 0.01
                  && Math.Abs(settled.Bounds.Y - dragBox.Bounds.Y) < 0.01);

            shell.ActivateTab(tabA);
            Pump();
            tabA.ClearSelection();
            Pump();
        }

        // --- 3b: pointer-capture symmetry with CancelBand (#348, Fable's PR #351 review
        // point 5) ---
        //
        // RemoveChrome used to leave a dragging pointer's capture in place on a tab switch —
        // harmless only because Avalonia already drops capture on an ordinary pointer-up,
        // which a tab switch never delivers, unlike CancelBand's explicit _bandPointer
        // release above. Driven through a REAL pointer press on the chrome body
        // (Name="SelectionChromeBody"), not BeginChromeDragForTest: that helper sets
        // _dragging directly and never goes through BeginDrag, so it never captures a
        // pointer at all and cannot exercise this (noted in the commit that added it).
        if (dragBox is not null)
        {
            tabA.HandlePageClick(0, new PdfPoint(dragBox.Bounds.X + (dragBox.Bounds.Width / 2), dragBox.Bounds.Y + (dragBox.Bounds.Height / 2)));
            PumpUntil(() => tabA.Selection is { Kind: DocumentViewModel.SelectionKind.TextBox }, TimeSpan.FromSeconds(5));
            Pump();

            if (global::Avalonia.VisualTree.VisualExtensions.GetVisualDescendants(window)
                    .OfType<Border>().FirstOrDefault(b => b.Name == "SelectionChromeBody") is { } chromeBody
                && chromeBody.TranslatePoint(new Point(chromeBody.Bounds.Width / 2, chromeBody.Bounds.Height / 2), window) is { } chromeCentre)
            {
                HeadlessWindowExtensions.MouseDown(window, chromeCentre, MouseButton.Left);
                Pump();
                check("a real pointer press on the chrome body starts a drag and captures the pointer",
                      window.IsDraggingChromeForTest && window.IsChromePointerCapturedForTest);

                shell.ActivateTab(tabB);
                Pump();
                check("switching tabs mid-drag releases the pointer capture too, the same way CancelBand releases the band's",
                      !window.IsChromePointerCapturedForTest);

                // The release lands wherever the pointer physically is now — over tab B's
                // page, same as the band check above. If capture had survived the switch,
                // this MouseUp would still be routed to the torn-down chrome.
                HeadlessWindowExtensions.MouseUp(window, chromeCentre, MouseButton.Left);
                PumpFor(TimeSpan.FromMilliseconds(50));
                check("  and the release did not resurrect the chrome or reselect anything on tab B",
                      !window.HasChromeForTest && tabB.Selection is null);

                shell.ActivateTab(tabA);
                Pump();
                tabA.ClearSelection();
                Pump();
            }
            else
            {
                check("the chrome body is found in the visual tree for the pointer-capture check", false);
            }
        }

        // --- 4: a live Selection/PageFocus surviving a full switch away and back ---
        //
        // Not a mid-gesture race like the others above — this is the "half a rule" gap
        // Fable's PR #351 review found (point 1): OnActiveDocumentChanged tore down the
        // shared CHROME on every switch (RemoveChrome/RemoveFocusRing), but never cleared
        // the VM's own Selection/PageFocus, which are deliberately per-tab and so survive a
        // switch by design. Select something on tab A, switch away and back, and — before
        // the fix — Selection was still set with no chrome on screen to show it, so
        // OnKeyDown's Delete/Backspace handling (which reads Active.Selection directly,
        // not the chrome) could still act on something the user could no longer see.
        shell.ActivateTab(tabA);
        Pump();
        tabA.AddTextBox(0, new PdfPoint(200, 350), "select me");
        PumpUntil(() => !tabA.Busy.IsBusy && tabA.BoxesOn(0).Any(b => b.Text == "select me"), TimeSpan.FromSeconds(5));
        var staleBox = tabA.BoxesOn(0).FirstOrDefault(b => b.Text == "select me");
        check("a third box is placed, to check what a full switch-and-back does to its selection", staleBox is not null);
        if (staleBox is not null)
        {
            tabA.HandlePageClick(0, new PdfPoint(staleBox.Bounds.X + (staleBox.Bounds.Width / 2), staleBox.Bounds.Y + (staleBox.Bounds.Height / 2)));
            PumpUntil(() => tabA.Selection is { Kind: DocumentViewModel.SelectionKind.TextBox }, TimeSpan.FromSeconds(5));
            Pump();
            check("the box is selected, with its chrome up", tabA.Selection is not null && window.HasChromeForTest);

            // Away, with nothing left mid-gesture — a plain switch, not a drag or an edit.
            shell.ActivateTab(tabB);
            Pump();
            check("switching away tears down the chrome", !window.HasChromeForTest);

            // And back — a full round trip, the thing users actually do.
            shell.ActivateTab(tabA);
            Pump();
            check("switching back finds nothing selected — cancelled on the way out, not resurrected",
                  tabA.Selection is null);
            check("  and no chrome is shown for a selection that no longer exists",
                  !window.HasChromeForTest);

            var marksBefore = tabA.RedactionMarkCount;
            var boxesBefore = tabA.BoxesOn(0).Count;
            HeadlessWindowExtensions.KeyPress(window, Key.Delete, RawInputModifiers.None, PhysicalKey.Delete, null);
            HeadlessWindowExtensions.KeyRelease(window, Key.Delete, RawInputModifiers.None, PhysicalKey.Delete, null);
            Pump();
            check("  Delete is a no-op: the box the user can no longer see is not silently removed",
                  tabA.BoxesOn(0).Count == boxesBefore && tabA.RedactionMarkCount == marksBefore
                  && tabA.BoxesOn(0).Any(b => b.Text == "select me"));

            tabA.ClearSelection();
            Pump();
        }

        // --- 4b: a real pointer click on the tab strip (the testing critique) ---
        //
        // Every switch above goes through shell.ActivateTab() — never a real pointer
        // click on a TabStripItem, which moves focus before SelectedItem's binding
        // updates Active. An open in-place editor's LostFocus handler (ShowInlineEditor)
        // then COMMITS it, a different outcome from CancelTransientViewState's
        // DismissInlineEditor, which DISCARDS it — DismissInlineEditor nulls
        // _inlineEditor before removing the control, so the very LostFocus its own
        // removal raises finds the guard already false and does not commit. The two
        // are indistinguishable from the outside unless something was actually typed,
        // which is why InlineEditorTextForTest exists: without it, both paths leave
        // the box reading its original text and this check would pass by accident
        // either way. The headless platform's MouseDown/MouseUp do reach a real
        // TabStripItem and do drive TabStrip's own selection handling, so this is not
        // a case the harness can't simulate — it is exercised here for real.
        shell.ActivateTab(tabA);
        Pump();
        tabA.AddTextBox(0, new PdfPoint(250, 250), "before click");
        PumpUntil(() => !tabA.Busy.IsBusy && tabA.BoxesOn(0).Any(b => b.Text == "before click"), TimeSpan.FromSeconds(5));
        var clickBox = tabA.BoxesOn(0).FirstOrDefault(b => b.Text == "before click");
        check("a fourth box is placed, to edit and commit via a real tab-strip click", clickBox is not null);
        if (clickBox is not null)
        {
            tabA.HandlePageClick(0, new PdfPoint(clickBox.Bounds.X + (clickBox.Bounds.Width / 2), clickBox.Bounds.Y + (clickBox.Bounds.Height / 2)));
            PumpUntil(() => tabA.Selection is { Kind: DocumentViewModel.SelectionKind.TextBox }, TimeSpan.FromSeconds(5));
            window.BeginEditingSelectedTextBoxForTest();
            Pump();
            check("the shared in-place editor is open, with the box's original text", window.HasOpenInlineEditor);

            // As if typed: a real KeyPress into the TextBox would work identically, but
            // this is simpler and exercises the same LostFocus/DismissInlineEditor fork.
            window.InlineEditorTextForTest = "edited by real click";
            Pump();

            var tabBIndex = shell.Documents.IndexOf(tabB);
            if (window.DocumentTabStrip.ContainerFromIndex(tabBIndex) is Control tabBItem
                && tabBItem.TranslatePoint(new Point(tabBItem.Bounds.Width / 2, tabBItem.Bounds.Height / 2), window) is { } centre)
            {
                HeadlessWindowExtensions.MouseDown(window, centre, MouseButton.Left);
                HeadlessWindowExtensions.MouseUp(window, centre, MouseButton.Left);
                Pump();

                check("a real click on another tab's strip item switches Active to it",
                      ReferenceEquals(shell.Active, tabB));
                check("  and commits the open editor via LostFocus rather than discarding the edit "
                      + "(DismissInlineEditor, the programmatic-switch path, would have left the box's "
                      + "original text)",
                      !window.HasOpenInlineEditor
                      && tabA.BoxesOn(0).Any(b => b.Text == "edited by real click")
                      && !tabA.BoxesOn(0).Any(b => b.Text == "before click"));
            }
            else
            {
                check("tab B's TabStripItem is found in the visual tree for a real click", false);
            }

            shell.ActivateTab(tabA);
            Pump();
            tabA.ClearSelection();
            Pump();
        }

        // --- 5: an active find search with an unsettled debounce timer ---
        //
        // The find box is one shared TextBox across every tab (it is not bound to
        // Active.SearchTerm — MainWindow.axaml has no Text="{Binding ...}" on it at
        // all), so nothing before #348's own OnActiveDocumentChanged fix resynced it
        // on a switch, and nothing stopped a debounce armed by one tab's typing from
        // searching whatever tab was Active 250ms later.
        shell.ActivateTab(tabA);
        Pump();
        tabA.IsFindOpen = true;
        Pump();
        check("tab B has not searched for anything yet", tabB.SearchTerm == "");

        window.FindBox.Text = "castle";   // as if typed — TextChanged starts the 250ms debounce
        Pump();

        // Switched before the debounce fires.
        shell.ActivateTab(tabB);
        Pump();
        PumpFor(TimeSpan.FromMilliseconds(400));   // past the 250ms the debounce would have fired at

        check("switching tabs mid-debounce does not run tab A's search against tab B",
              tabB.SearchTerm == "");
        check("  the find box shows tab B's own (empty) term, not tab A's stale typing",
              window.FindBox.Text == "");

        shell.ActivateTab(tabA);
        Pump();
        PumpFor(TimeSpan.FromMilliseconds(400));
        check("  tab A's own abandoned debounce did not fire late either (stopped, not deferred)",
              tabA.SearchTerm == "");

        tabA.CloseFind();
        Pump();

        // --- 6: scroll position across a full tab switch and back (#348 plan §4) ---
        //
        // Not in the plan's list of view-only gestures — this is the "should fix" the
        // plan's own §4 table asks for and the first pass omitted entirely (Fable's PR
        // #351 review point 3). One shared PageScroller across every tab means switching
        // away and back used to leave whatever offset the OUTGOING tab happened to have,
        // clamped to the incoming tab's extent — not the incoming tab's own remembered
        // position, which is what "tabs keep your place" means. Zoomed in first so tab A's
        // page is taller than the viewport: at 100% two Letter pages might already fit
        // within it, and an offset of zero would pass this check by accident.
        shell.ActivateTab(tabA);
        Pump();
        tabA.SetZoomCommand.Execute(3.0);
        PumpUntil(() => window.PageScroller.Extent.Height > window.PageScroller.Viewport.Height + 100,
                  TimeSpan.FromSeconds(5));
        check("tab A is zoomed in enough for its page to scroll",
              window.PageScroller.Extent.Height > window.PageScroller.Viewport.Height);

        var target = new Vector(0, Math.Min(300, window.PageScroller.Extent.Height - window.PageScroller.Viewport.Height));
        window.PageScroller.Offset = target;
        Pump();
        check("tab A is scrolled down, to give the round trip below something to lose",
              window.PageScroller.Offset.Y > 0);

        // Away — tab B has its own (different) scroll state, at the origin.
        shell.ActivateTab(tabB);
        Pump();
        check("switching away shows tab B's own scroll position, not tab A's",
              Math.Abs(window.PageScroller.Offset.Y) < 1.0);

        // And back — a full round trip, the thing users mean by "tabs keep my place".
        shell.ActivateTab(tabA);
        PumpUntil(() => Math.Abs(window.PageScroller.Offset.Y - target.Y) < 1.0, TimeSpan.FromSeconds(5));
        check("switching back restores tab A's own scroll position, not wherever tab B left off",
              Math.Abs(window.PageScroller.Offset.Y - target.Y) < 1.0);

        tabA.SetZoomCommand.Execute(1.0);
        Pump();

        static void Pump() => MenuProbe.Pump();
    }

    /// <summary>
    /// Answering the password prompt regardless of which tab is active when it is needed
    /// (#348, Fable's PR #351 review point 2). `DocumentViewModel.OpenAsync`'s catch filter
    /// used to read `PasswordRequested` — a field this window subscribes to only for the
    /// ACTIVE tab (`OnActiveDocumentChanged`) — after the `await` that loads the document.
    /// Switching tabs while an encrypted file was still loading unsubscribed that handler
    /// before the filter ran, so the filter missed the password case entirely, fell through
    /// to the generic catch, and `OpenIntoNewTabAsync` then saw neither `IsDocumentOpen` nor
    /// `PendingPasswordPath` set and silently closed the tab — no prompt, no document, no
    /// error the user could see. Exercised end to end, through the real window and the real
    /// async race, using `AnswerPasswordForTest` in place of the modal `PasswordWindow`
    /// dialog headless self-test has no substitution point for.
    /// </summary>
    private static void CheckPasswordPromptAcrossTabSwitch(string dir, string state, Action<string, bool> check)
    {
        EnsureHeadlessPlatform();

        var fixtureA = Path.Combine(dir, "fixture.pdf");
        var encrypted = Path.Combine(dir, "encrypted.pdf");

        using var shell = new ShellViewModel(state);
        var window = new Views.MainWindow { DataContext = shell, Width = 1280, Height = 800 };
        window.SkipRecoveryOffer = true;

        var askedFor = new List<string>();
        window.AnswerPasswordForTest = async fileName =>
        {
            askedFor.Add(fileName);
            // A real PasswordWindow's ShowDialog never resolves synchronously — it waits on
            // an actual person. Answering instantly here (a plain Task.FromResult) let
            // RetryWithPasswordAsync's fire-and-forget continuation run fully re-entrantly —
            // inside OpenAsync's OWN still-open `using (Busy.Begin(...))` scope — a timing no
            // real dialog can ever produce, and a different (pre-existing, dialog-timing-only)
            // gap from the one #348 is about. A short real delay keeps this test on the one
            // race Fable's review actually found.
            await Task.Delay(20);
            return "u123";   // tools/gen_test_fixtures.py's gen_encrypted()
        };

        window.Show();
        Pump();

        window.OpenFromSystem(fixtureA);
        PumpUntil(() => shell.Documents.Count == 1, TimeSpan.FromSeconds(5));
        var tabA = shell.Active!;

        // Switched away at the narrowest possible point: after OpenAsync has captured its
        // PasswordRequested snapshot (the fix) but before LoadDocument's background
        // Task.Run has thrown — timed off Busy.IsBusy turning true, which OpenAsync sets
        // (via `using (Busy.Begin(...))`) strictly AFTER the snapshot line and strictly
        // BEFORE `await OffUiThread(() => LoadDocument(...))` — rather than off a poll or
        // a timer, which could just as easily land before the snapshot (proving nothing)
        // or after the exception is already caught (also proving nothing). Both
        // shell.PropertyChanged (Active) and Busy.PropertyChanged (IsBusy) fire
        // synchronously, so this whole handshake runs re-entrantly, nested inside
        // OpenIntoNewTabAsync's own `await document.OpenAsync(path)` call, before that
        // call ever truly suspends — no timing race to get unlucky on.
        DocumentViewModel? loadingTab = null;
        void WatchForTheNewTabsBusyState(object? _, System.ComponentModel.PropertyChangedEventArgs e)
        {
            if (e.PropertyName != nameof(ShellViewModel.Active) || loadingTab is not null)
                return;
            if (shell.Active is { } active && !ReferenceEquals(active, tabA))
            {
                loadingTab = active;
                loadingTab.Busy.PropertyChanged += SwitchAwayOnceLoadingStarts;
            }
        }
        void SwitchAwayOnceLoadingStarts(object? _, System.ComponentModel.PropertyChangedEventArgs e)
        {
            if (loadingTab is not { } lt || !lt.Busy.IsBusy)
                return;
            lt.Busy.PropertyChanged -= SwitchAwayOnceLoadingStarts;
            shell.ActivateTab(tabA);
        }
        shell.PropertyChanged += WatchForTheNewTabsBusyState;
        try
        {
            window.OpenFromSystem(encrypted);
            PumpUntil(() => loadingTab is not null, TimeSpan.FromSeconds(5));
        }
        finally
        {
            shell.PropertyChanged -= WatchForTheNewTabsBusyState;
        }
        check("a new tab for the encrypted document is added, and switched away from the moment it starts loading",
              loadingTab is not null && !ReferenceEquals(loadingTab, tabA));
        check("  and the window's Active tab is back on the one the user is actually looking at",
              ReferenceEquals(shell.Active, tabA));

        PumpUntil(() => askedFor.Count > 0 || (loadingTab is not null && loadingTab.IsDocumentOpen),
                  TimeSpan.FromSeconds(5));
        check("the password prompt is not lost: it is still asked even though its tab lost focus before it could even finish loading",
              askedFor.Count == 1 && askedFor[0] == "encrypted.pdf");

        PumpUntil(() => loadingTab is { IsDocumentOpen: true }, TimeSpan.FromSeconds(5));
        check("  and the tab is not silently closed — it opens once the (correct) password answers",
              loadingTab is { IsDocumentOpen: true } && shell.Documents.Contains(loadingTab));
        check("  the other tab was left alone throughout", tabA.IsDocumentOpen && SamePath(tabA.DocumentPath, fixtureA));

        static void Pump() => MenuProbe.Pump();
    }

    /// <summary>
    /// Move Tab to New Window, and a drag off the strip, on Linux's in-window shape (#711).
    ///
    /// What "moved" has to mean, each asserted rather than assumed: the same
    /// <see cref="DocumentViewModel"/> object in the new window, so the unsaved edit, the undo
    /// history, the zoom and the open find bar are its own and not copies; the file handle
    /// Save writes through, and the scroll position, carried across by the window (they are
    /// the window's bookkeeping, not the document's); both windows realising and rasterising
    /// their own document's pages afterwards; and the window left behind closing once its
    /// last tab has gone.
    ///
    /// Then the routing #711 adds once there are two windows: a document open in one window
    /// is brought forward there rather than opened again in the other, and a new one goes to
    /// the window used last.
    /// </summary>
    private static void CheckMoveTabToNewWindow(string dir, string state, Action<string, bool> check)
    {
        EnsureHeadlessPlatform();

        var fixtureA = Path.Combine(dir, "fixture.pdf");
        var fixtureB = Path.Combine(dir, "forms.pdf");
        var fixtureC = Path.Combine(dir, "stamped.pdf");
        var fixtureD = Path.Combine(dir, "demo.pdf");
        var tick = new PdfPoint(78, 186);
        var made = new List<Views.MainWindow>();

        using var shell = new ShellViewModel(state);
        var window = new Views.MainWindow { DataContext = shell, Width = 1280, Height = 800 };
        window.SkipRecoveryOffer = true;
        window.Show();
        made.Add(window);
        PumpUntil(() => window.LaunchSequence.IsCompleted, TimeSpan.FromSeconds(5));

        try
        {
            window.OpenFromSystem(fixtureA);
            window.OpenFromSystem(fixtureB);
            PumpUntil(() => shell.Documents.Count == 2 && shell.Documents.All(d => d.IsDocumentOpen), TimeSpan.FromSeconds(10));
            var tabA = shell.Documents.FirstOrDefault(d => SamePath(d.DocumentPath, fixtureA));
            var tabB = shell.Documents.FirstOrDefault(d => SamePath(d.DocumentPath, fixtureB));
            check("two tabs open in one window", tabA is not null && tabB is not null);
            if (tabA is null || tabB is null)
                return;

            check("Move Tab to New Window is offered with two tabs", shell.CanMoveTabToNewWindow);
            check("  and each tab has it on its own context menu (what Shift+F10 opens)",
                  window.TabContextMenuForTest(shell.Documents.IndexOf(tabA)) is { } menu
                  && menu.Items.OfType<MenuItem>().Any(i => Equals(i.Header, Strings.MoveTabToNewWindow)));

            // The keyboard itself (#773): the check above only proves the menu exists. Avalonia
            // opens it for the Menu key alone, so Shift+F10 on a focused tab is ours, and on
            // Linux only (the Mac's tabs are AppKit's, its convention is Ctrl+click).
            if (OperatingSystem.IsLinux())
            {
                static void Chord(Views.MainWindow w, Key key, RawInputModifiers mods, PhysicalKey physical)
                {
                    HeadlessWindowExtensions.KeyPress(w, key, mods, physical, null);
                    HeadlessWindowExtensions.KeyRelease(w, key, mods, physical, null);
                    MenuProbe.Pump();
                }

                var tabItem = window.DocumentTabStrip.ContainerFromIndex(shell.Documents.IndexOf(tabA)) as Control;
                var tabMenu = tabItem?.ContextMenu;
                tabItem?.Focus();
                MenuProbe.Pump();
                check("a tab can hold keyboard focus", tabItem is not null && tabItem.IsFocused);
                Chord(window, Key.F10, RawInputModifiers.Shift, PhysicalKey.F10);
                check("Shift+F10 on the focused tab opens its context menu", tabMenu is { IsOpen: true });
                tabMenu?.Close();
                MenuProbe.Pump();
                Chord(window, Key.Apps, RawInputModifiers.None, PhysicalKey.ContextMenu);
                check("  and the Menu key still does", tabMenu is { IsOpen: true });
                tabMenu?.Close();
                MenuProbe.Pump();
                Chord(window, Key.F10, RawInputModifiers.None, PhysicalKey.F10);
                check("  F10 alone on the tab does not", tabMenu is not { IsOpen: true });
                tabMenu?.Close();
                MenuProbe.Pump();
                // A real control that is not a tab (a toolbar button): the page area is not
                // focusable, so focusing it would leave the focus on the tab.
                window.GetVisualDescendants().OfType<Button>()
                    .FirstOrDefault(b => b.Focusable && b.IsEffectivelyVisible && b.IsEffectivelyEnabled
                                         && !window.DocumentTabStrip.IsVisualAncestorOf(b))?.Focus();
                MenuProbe.Pump();
                check("  focus is on a control outside the strip",
                      TopLevel.GetTopLevel(window)?.FocusManager?.GetFocusedElement() is Visual focused
                      && !window.DocumentTabStrip.IsVisualAncestorOf(focused));
                Chord(window, Key.F10, RawInputModifiers.Shift, PhysicalKey.F10);
                check("  Shift+F10 with the focus off the tabs opens no tab menu", tabMenu is not { IsOpen: true });
                tabMenu?.Close();
                MenuProbe.Pump();
            }

            // The state that has to survive: an unsaved edit with its undo step, a zoom, a
            // scroll position and an open find bar.
            shell.ActivateTab(tabA);
            MenuProbe.Pump();
            tabA.HandlePageClick(0, tick);
            PumpUntil(() => tabA.IsDirty && tabA.IsIdle, TimeSpan.FromSeconds(5));
            tabA.SetZoomCommand.Execute(2.0);
            MenuProbe.Pump();
            window.PageScroller.Offset = new Vector(0, 300);
            MenuProbe.Pump();
            var scrolled = window.PageScroller.Offset;
            tabA.IsFindOpen = true;
            MenuProbe.Pump();
            check($"tab A is edited, zoomed and scrolled before the move (offset {scrolled.Y:F0})",
                  tabA.IsDirty && tabA.CanUndo && Math.Abs(tabA.Zoom - 2.0) < 0.001 && scrolled.Y > 0);
            check("  and it has its own file handle for Save", window.HasFileHandleForTest(tabA));

            var moved = window.MoveTabToNewWindow(tabA);
            if (moved is not null)
                made.Add(moved);
            PumpUntil(() => moved is { IsVisible: true } && moved.Active is not null, TimeSpan.FromSeconds(5));
            check("Move Tab to New Window opens a new window", moved is { IsVisible: true } && !ReferenceEquals(moved, window));
            if (moved is null)
                return;
            check("  holding the same document object, active there", ReferenceEquals(moved.Active, tabA)
                  && moved.Shell is { Documents.Count: 1 });
            check("  and gone from the window it left, which keeps tab B", !shell.Documents.Contains(tabA)
                  && shell.Documents.Count == 1 && ReferenceEquals(shell.Active, tabB) && window.IsVisible);
            check("the unsaved edit and its undo step came with it", tabA.IsDirty && tabA.CanUndo && tabA.IsDocumentOpen);
            check($"  so did the zoom ({tabA.Zoom * 100:F0}%) and the open find bar",
                  Math.Abs(tabA.Zoom - 2.0) < 0.001 && tabA.IsFindOpen);
            check("  and the file handle Save writes through, which the old window let go of",
                  moved.HasFileHandleForTest(tabA) && !window.HasFileHandleForTest(tabA));
            PumpUntil(() => Math.Abs(moved.PageScroller.Offset.Y - scrolled.Y) < 1, TimeSpan.FromSeconds(5));
            check($"  and the scroll position ({moved.PageScroller.Offset.Y:F0} of {scrolled.Y:F0})",
                  Math.Abs(moved.PageScroller.Offset.Y - scrolled.Y) < 1);
            check("the new window is the most recently active", ReferenceEquals(Views.MainWindow.MostRecentlyActive, moved));
            check("  and its shell shares the first one's settings (one app, two windows)",
                  ReferenceEquals(moved.Shell!.Settings, shell.Settings));

            // Both windows draw: each realises its own document's pages and rasterises them.
            PumpUntil(() => Drawn(moved, tabA) && Drawn(window, tabB), TimeSpan.FromSeconds(10));
            check("the new window draws its document's pages", Drawn(moved, tabA));
            check("  and the old window draws the tab it kept", Drawn(window, tabB));

            tabA.UndoCommand.Execute(null);
            PumpUntil(() => !tabA.CanUndo && tabA.IsIdle, TimeSpan.FromSeconds(5));
            check("undo in the new window undoes the edit made in the old one", !tabA.CanUndo);
            tabA.RedoCommand.Execute(null);
            PumpUntil(() => tabA.IsDirty && tabA.IsIdle, TimeSpan.FromSeconds(5));

            // Two windows: an open of a document already open in the other brings that one
            // forward; a new one goes to the window used last.
            window.OpenFromSystem(fixtureA);
            PumpUntil(() => ReferenceEquals(Views.MainWindow.MostRecentlyActive, moved), TimeSpan.FromSeconds(5));
            check("opening, from the old window, the document now in the new one brings the new one forward",
                  shell.Documents.Count == 1 && moved.Shell!.Documents.Count == 1 && ReferenceEquals(moved.Active, tabA));
            window.Activate();
            MenuProbe.Pump();
            App.RouteExternalPaths(Views.MainWindow.MostRecentlyActive ?? window, [fixtureC]);
            PumpUntil(() => shell.Documents.Count == 2 && shell.Documents.All(d => d.IsDocumentOpen), TimeSpan.FromSeconds(10));
            check("an external open of a new document goes to the window used last",
                  shell.Documents.Any(d => SamePath(d.DocumentPath, fixtureC)) && moved.Shell!.Documents.Count == 1);
            moved.Activate();
            MenuProbe.Pump();
            App.RouteExternalPaths(Views.MainWindow.MostRecentlyActive ?? moved, [fixtureD]);
            PumpUntil(() => moved.Shell!.Documents.Count == 2 && moved.Shell.Documents.All(d => d.IsDocumentOpen), TimeSpan.FromSeconds(10));
            check("  and to the other once that one is used",
                  moved.Shell!.Documents.Any(d => SamePath(d.DocumentPath, fixtureD)) && shell.Documents.Count == 2);

            // A drag off the strip: press on tab D, carry it well clear, let go.
            var tabD = moved.Shell.Documents.First(d => SamePath(d.DocumentPath, fixtureD));
            var before = Views.MainWindow.OpenWindows.Count;
            if (TabCentre(moved, tabD) is { } centre)
            {
                // Back over the strip before letting go: nothing happens.
                HeadlessWindowExtensions.MouseDown(moved, centre, MouseButton.Left);
                HeadlessWindowExtensions.MouseMove(moved, new Point(centre.X, centre.Y + 200));
                HeadlessWindowExtensions.MouseMove(moved, centre);
                HeadlessWindowExtensions.MouseUp(moved, centre, MouseButton.Left);
                MenuProbe.Pump();
                check("a drag carried back onto the strip before letting go moves nothing",
                      Views.MainWindow.OpenWindows.Count == before && moved.Shell.Documents.Contains(tabD));

                var away = new Point(centre.X + 60, centre.Y + 200);
                HeadlessWindowExtensions.MouseDown(moved, centre, MouseButton.Left);
                HeadlessWindowExtensions.MouseMove(moved, new Point(centre.X, centre.Y + 20));
                HeadlessWindowExtensions.MouseMove(moved, away);
                HeadlessWindowExtensions.MouseUp(moved, away, MouseButton.Left);
                PumpUntil(() => Views.MainWindow.OpenWindows.Count == before + 1, TimeSpan.FromSeconds(5));
                var dropped = Views.MainWindow.OpenWindows.FirstOrDefault(w => ReferenceEquals(w.Active, tabD));
                if (dropped is not null && !made.Contains(dropped))
                    made.Add(dropped);
                check("dragging a tab well clear of the strip and letting go moves it to a window of its own",
                      dropped is not null && !ReferenceEquals(dropped, moved) && !moved.Shell.Documents.Contains(tabD)
                      && ReferenceEquals(moved.Active, tabA));
            }
            else
            {
                check("tab D's strip item is found for a real drag", false);
            }

            // The window left behind closes with its last tab.
            var tabC = shell.Documents.First(d => SamePath(d.DocumentPath, fixtureC));
            if (window.MoveTabToNewWindow(tabB) is { } third)
                made.Add(third);
            MenuProbe.Pump();
            check("with one tab left, Move Tab to New Window is no longer offered", !shell.CanMoveTabToNewWindow);
            var last = window.MoveTabToNewWindow(tabC);
            if (last is not null)
                made.Add(last);
            PumpUntil(() => !window.IsVisible, TimeSpan.FromSeconds(5));
            check("moving the last tab out closes the window it left",
                  !window.IsVisible && !Views.MainWindow.OpenWindows.Contains(window));
            check("  without closing the document it moved", last is { IsVisible: true } && ReferenceEquals(last.Active, tabC)
                  && tabC.IsDocumentOpen);
        }
        finally
        {
            foreach (var w in made)
            {
                w.SkipCloseConfirmation();
                w.Close();
            }
            MenuProbe.Pump();
        }

        // Its pages are realised in this window's page list and have a raster.
        static bool Drawn(Views.MainWindow w, DocumentViewModel document)
        {
            var pages = w.PageList.GetRealizedContainers().Select(c => c.DataContext).OfType<PageViewModel>().ToList();
            return pages.Count > 0 && pages.All(p => document.Pages.Contains(p)) && pages.Any(p => p.Image is not null);
        }

        static Point? TabCentre(Views.MainWindow w, DocumentViewModel document) =>
            w.DocumentTabStrip.ContainerFromIndex(w.Shell!.Documents.IndexOf(document)) is Control item
                ? item.TranslatePoint(new Point(item.Bounds.Width / 2, item.Bounds.Height / 2), w)
                : null;
    }

    /// <summary>
    /// The Mac's shell shape (#711): one document per window, headless. AppKit merging the
    /// windows into tabs needs a real Mac and is <c>--window-tabs-check</c>'s; everything
    /// MegaPDF decides for itself is here, so it runs in every desktop's CI: where a second
    /// document goes, that the strip never shows and the in-window tab commands stand aside,
    /// that a document already open is brought forward rather than opened again, that each
    /// window asks about its own unsaved changes, that quitting asks across all of them, and
    /// that two crashed documents come back as two windows.
    /// </summary>
    private static void CheckOneDocumentPerWindow(string dir, string state, Action<string, bool> check)
    {
        EnsureHeadlessPlatform();

        var fixtureA = Path.Combine(dir, "fixture.pdf");
        var fixtureB = Path.Combine(dir, "forms.pdf");
        var tick = new PdfPoint(78, 186);
        var made = new List<Views.MainWindow>();

        var shell = new ShellViewModel(state, oneDocumentPerWindow: true);
        var window = new Views.MainWindow { DataContext = shell, Width = 1280, Height = 800 };
        window.SkipRecoveryOffer = true;
        window.Show();
        made.Add(window);
        PumpUntil(() => window.LaunchSequence.IsCompleted, TimeSpan.FromSeconds(5));

        Views.MainWindow? Holding(string path) =>
            Views.MainWindow.OpenWindows.FirstOrDefault(w => ReferenceEquals(w.Shell?.Settings, shell.Settings)
                                                             && w.Shell!.Documents.Any(d => SamePath(d.DocumentPath, path)));

        try
        {
            window.OpenFromSystem(fixtureA);
            PumpUntil(() => shell.Documents.Count == 1 && shell.Documents[0].IsDocumentOpen, TimeSpan.FromSeconds(10));
            check("the first document opens into the empty window", shell.Documents.Count == 1 && Holding(fixtureA) == window);
            check("  with no in-window tab strip", !shell.ShowsTabStrip && !window.DocumentTabStrip.IsVisible);
            check("  and Move Tab to New Window does not apply (AppKit's own does it)",
                  !shell.CanMoveTabToNewWindow && window.MoveTabToNewWindow(shell.Documents[0]) is null);
            check("the menu bar leaves Show Next/Previous Tab to AppKit",
                  window.MenuBarItem("ShowNextTab") is null && window.MenuBarItem("ShowPreviousTab") is null);
            check($"  and ⌘W reads Close, not Close Tab, on a window with no tabs beside it (\"{window.MenuBarItem("Close")?.Header}\")",
                  window.MenuBarItem("Close")?.Header == Strings.Close);

            window.OpenFromSystem(fixtureB);
            PumpUntil(() => Holding(fixtureB) is { Active.IsDocumentOpen: true }, TimeSpan.FromSeconds(10));
            var second = Holding(fixtureB);
            if (second is not null)
                made.Add(second);
            check("a second document opens into a window of its own, not a second tab",
                  second is not null && !ReferenceEquals(second, window) && shell.Documents.Count == 1
                  && second.Shell is { Documents.Count: 1, OneDocumentPerWindow: true });
            if (second is null)
                return;
            check("  which is the most recently active, sharing the first one's settings",
                  ReferenceEquals(Views.MainWindow.MostRecentlyActive, second)
                  && ReferenceEquals(second.Shell!.Settings, shell.Settings));

            // A document already open is brought forward wherever it is asked for from.
            second.OpenFromSystem(fixtureA);
            PumpUntil(() => ReferenceEquals(Views.MainWindow.MostRecentlyActive, window), TimeSpan.FromSeconds(5));
            check("opening a document already open brings its window forward and opens nothing",
                  ReferenceEquals(Views.MainWindow.MostRecentlyActive, window)
                  && Views.MainWindow.OpenWindows.Count(w => ReferenceEquals(w.Shell?.Settings, shell.Settings)) == 2);

            // Each window asks about its own document.
            var docA = shell.Documents[0];
            var docB = second.Shell!.Documents[0];
            docA.HandlePageClick(0, tick);
            PumpUntil(() => docA.IsDirty && docA.IsIdle, TimeSpan.FromSeconds(5));
            window.AnswerUnsavedChangesForTest = () => Views.UnsavedChangesWindow.Decision.Cancel;
            window.Close();
            PumpUntil(() => window.UnsavedChangesAsked == 1, TimeSpan.FromSeconds(5));
            MenuProbe.Pump();
            check("closing a window with unsaved changes asks about its document, and Cancel keeps it",
                  window.UnsavedChangesAsked == 1 && window.IsVisible && docA.IsDirty);
            check("  without asking the other window anything", second.UnsavedChangesAsked == 0 && second.IsVisible);

            // Quit asks every window; a Don't Save on the dirty one lets it through.
            window.AnswerUnsavedChangesForTest = () => Views.UnsavedChangesWindow.Decision.DontSave;
            var quit = App.ConfirmAllWindowsForQuitAsync([window, second]);
            PumpUntil(() => quit.IsCompleted, TimeSpan.FromSeconds(10));
            check("quitting asks across every window, and goes ahead once each has answered",
                  quit.IsCompletedSuccessfully && quit.Result && window.UnsavedChangesAsked == 2);
            window.UndoCloseConfirmation();
            second.UndoCloseConfirmation();

            // ⌘W on a one-document window closes the window.
            _ = second.CloseActiveTabOrWindowAsync();
            PumpUntil(() => !second.IsVisible, TimeSpan.FromSeconds(5));
            check("⌘W closes the window, which is the tab", !second.IsVisible && !docB.IsDocumentOpen);
        }
        finally
        {
            foreach (var w in made)
            {
                w.SkipCloseConfirmation();
                w.Close();
            }
            MenuProbe.Pump();
            shell.Dispose();
        }

        // Crash recovery: two crashed documents come back as two windows.
        Views.MainWindow.ResetRecoveryOfferForTest();
        var crashState = Path.Combine(Path.GetTempPath(), $"megapdf-selftest-onedoc-{Guid.NewGuid():N}");
        Directory.CreateDirectory(crashState);
        var restored = new List<Views.MainWindow>();
        try
        {
            var crashedA = Path.Combine(crashState, "first.pdf");
            var crashedB = Path.Combine(crashState, "second.pdf");
            File.Copy(fixtureB, crashedA);
            File.Copy(fixtureB, crashedB);
            foreach (var crashed in new[] { crashedA, crashedB })
            {
                using var journal = new Core.Recovery.RecoveryJournal(Path.Combine(crashState, "Recovery"));
                journal.BeginSession(crashed);
                journal.Record(new Core.Recovery.CheckToggleEntry(0, "agree"));
            }

            using var crashShell = new ShellViewModel(crashState, oneDocumentPerWindow: true);
            var first = new Views.MainWindow { DataContext = crashShell, Width = 1280, Height = 800 };
            first.AnswerRecoveryForTest = _ => Views.RecoveryWindow.Decision.Restore;
            restored.Add(first);
            first.Show();
            PumpUntil(() => first.LaunchSequence.IsCompleted, TimeSpan.FromSeconds(30));
            PumpUntil(() => Views.MainWindow.OpenWindows.Count(w => ReferenceEquals(w.Shell?.Settings, crashShell.Settings)
                                                                     && w.Active is { IsDocumentOpen: true }) == 2,
                      TimeSpan.FromSeconds(10));
            var windows = Views.MainWindow.OpenWindows.Where(w => ReferenceEquals(w.Shell?.Settings, crashShell.Settings)).ToList();
            restored.AddRange(windows.Where(w => !restored.Contains(w)));
            check($"two crashed documents restore into two windows, one each ({windows.Count} window(s))",
                  windows.Count == 2 && windows.All(w => w.Shell is { Documents.Count: 1 })
                  && windows.Any(w => SamePath(w.Active?.DocumentPath, crashedA))
                  && windows.Any(w => SamePath(w.Active?.DocumentPath, crashedB)));
            check("  each with its recovered edit, unsaved", windows.All(w => w.Active is { IsDirty: true }));
        }
        finally
        {
            foreach (var w in restored)
            {
                w.SkipCloseConfirmation();
                w.Close();
            }
            MenuProbe.Pump();
            try { Directory.Delete(crashState, recursive: true); } catch (IOException) { }
        }
    }

    /// <summary>
    /// What a toolbar button's menu actually put on screen when it was clicked: whether
    /// it is open, the headers of the entries that were laid out with a real size, and
    /// the size of the popup showing them. Read from the presented controls, not from
    /// the flyout's item list, which is exactly what was full while the screen was empty.
    /// </summary>
    private sealed class MenuProbe
    {
        private readonly Views.MainWindow _window;
        private readonly global::Avalonia.Controls.Button _owner;
        private readonly List<(string Header, global::Avalonia.Controls.MenuItem Item)> _entries;

        public bool IsOpen { get; }
        public IReadOnlyList<string> Headers => _entries.Select(e => e.Header).ToList();
        public Size Size { get; }

        private MenuProbe(Views.MainWindow window, global::Avalonia.Controls.Button owner, bool isOpen,
                          List<(string, global::Avalonia.Controls.MenuItem)> entries, Size size, string detail)
        {
            _window = window;
            _owner = owner;
            IsOpen = isOpen;
            _entries = entries;
            Size = size;
            Detail = detail;
        }

        internal static void Pump()
        {
            global::Avalonia.Threading.Dispatcher.UIThread.RunJobs();
            global::Avalonia.Headless.AvaloniaHeadlessPlatform.ForceRenderTimerTick();
            global::Avalonia.Threading.Dispatcher.UIThread.RunJobs();
        }

        /// <summary>Clicks the button's centre, as a pointer would, and reads what opened.</summary>
        internal static MenuProbe Open(Views.MainWindow window, global::Avalonia.Controls.Button button)
        {
            var centre = button.TranslatePoint(new Point(button.Bounds.Width / 2, button.Bounds.Height / 2), window)
                         ?? throw new InvalidOperationException($"{button.Name} is not in the window");
            global::Avalonia.Headless.HeadlessWindowExtensions.MouseDown(window, centre, global::Avalonia.Input.MouseButton.Left);
            global::Avalonia.Headless.HeadlessWindowExtensions.MouseUp(window, centre, global::Avalonia.Input.MouseButton.Left);
            Pump();

            if (window.ToolbarMenuOf(button) is not { IsOpen: true } flyout)
                return new MenuProbe(window, button, false, [], default,
                    $"not open: clicked {centre.X:F0},{centre.Y:F0} in a {window.ClientSize.Width:F0}x{window.ClientSize.Height:F0} window, "
                    + $"{button.Name} visible={button.IsEffectivelyVisible} bounds={button.Bounds}, "
                    + $"menu {(window.ToolbarMenuOf(button) is null ? "never built" : "built but closed")}");

            // The presenter is found through whatever the menu holds, in the visual tree:
            // an entry that was never presented has no visual ancestor at all.
            var presenter = flyout.Items.OfType<global::Avalonia.Controls.MenuItem>()
                .Select(i => global::Avalonia.VisualTree.VisualExtensions.FindAncestorOfType<global::Avalonia.Controls.MenuFlyoutPresenter>(i))
                .FirstOrDefault(p => p is not null);
            if (presenter is null)
                return new MenuProbe(window, button, true, [], default, $"{flyout.Items.Count} item(s) held, none presented");

            var entries = global::Avalonia.VisualTree.VisualExtensions.GetVisualDescendants(presenter)
                .OfType<global::Avalonia.Controls.MenuItem>()
                .Where(i => i.IsEffectivelyVisible && i.Bounds.Height > 0)
                .Select(i => (i.Header?.ToString() ?? "", i))
                .ToList();
            // The presenter's own size: the headless platform draws popups inside the
            // window, so the root is the window and its size says nothing about the menu.
            var root = global::Avalonia.VisualTree.VisualExtensions.GetVisualRoot(presenter) as global::Avalonia.Controls.TopLevel;
            return new MenuProbe(window, button, true, entries, presenter.Bounds.Size,
                                 $"{flyout.Items.Count} held, {entries.Count} presented in {root?.GetType().Name ?? "no root"}");
        }

        /// <summary>What the probe saw, for the check's line when it fails.</summary>
        public string Detail { get; }

        /// <summary>Clicks the presented entry with this header, in the popup it is shown in.</summary>
        internal void Click(string header)
        {
            var (_, item) = _entries.FirstOrDefault(e => e.Header == header);
            if (item is null || global::Avalonia.VisualTree.VisualExtensions.GetVisualRoot(item) is not global::Avalonia.Controls.TopLevel root)
                throw new InvalidOperationException($"no presented entry \"{header}\"");
            var centre = item.TranslatePoint(new Point(item.Bounds.Width / 2, item.Bounds.Height / 2), root)!.Value;
            global::Avalonia.Headless.HeadlessWindowExtensions.MouseDown(root, centre, global::Avalonia.Input.MouseButton.Left);
            global::Avalonia.Headless.HeadlessWindowExtensions.MouseUp(root, centre, global::Avalonia.Input.MouseButton.Left);
            Pump();
        }

        /// <summary>
        /// Closes the menu the button opened. It must really close: a menu left open
        /// light-dismisses on the next click anywhere, which swallows that click.
        /// </summary>
        internal void Close()
        {
            _window.ToolbarMenuOf(_owner)?.Hide();
            Pump();
        }
    }
}
