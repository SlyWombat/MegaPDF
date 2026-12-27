# Windows Store screenshots — capture harness

**No machine today (#853, 2026-12-27).** This rig was built for GPD-DAVE's 2560×1600 screen, and that machine
is gone. davebook-5's 1620×1080 panel cannot hold the 2500×1550 window. 2.6 reuses the Windows Store
screenshots; the first release that changes a screen in the listing needs a machine decided first
(dave-1's screen can hold it, with Dave's yes and a scale change that is put back).

Drives the installed MegaPDF package from WSL (via `powershell.exe`) with UI
Automation and synthetic input, and captures the eight screenshots the Microsoft
Store listing uses. The iOS and Android equivalents run in CI
(`.github/workflows/ios-screenshots.yml`, `android/scripts/capture-screenshots.sh`);
this one needs a real Windows desktop, so it runs locally.

Output goes to `artifacts/store/screenshots/` (gitignored — these are upload
assets, not repo content). Override with `$env:MEGAPDF_SHOTDIR`.

## Driving a build that is not installed

Set `MEGAPDF_EXE` to an unpackaged `MegaPDF.exe` (the Release build under
`src\MegaPDF.App\bin\...\win-x64`) and `Start-App` launches that instead of the
Store package; `MEGAPDF_ARGS` adds launch arguments, and the first argument may
be a PDF path, which is how to open a document without the file picker: the
unpackaged build's `FileOpenPicker` never appears (no package identity), so
`Send-Path` finds nothing and `Shot-Shrink.ps1` cannot run against it. For the
Shrink shot use the installed package, driven by coordinates and keyboard:
UI Automation cannot see the packaged app's buttons from a WSL-launched
PowerShell, but `Click-InShot`, `^o` and the pickers work (2026-09-13).

## Run order

`Shoot-Set.ps1 -Lang <en-US|fr-CA|fr-FR|es-419|es-ES> -Dir <en|fr-CA|fr-FR|es-419|es-ES>`
runs the whole sequence for one language: it refuses unless the installed package is the version
to be shot, and afterwards it moves the probe and in-between frames into `work/`,
so the language folder holds only the eight listing images `tools/capture-gate`
reads (`gate.py --store microsoft artifacts/store/screenshots`).

**The seven slots, re-cut for 2.2 (#613):** reading, text, sign, pages, search,
redact, home. Dave settled the order — *"Redaction and whiteout are minor features
that move to the back, signing, editing and reading are common features"* — and
reading replaced the old front slot rather than joining it. On Windows that retired
`checkbox`, `shrink` and `add-text` as well, which the approved list did not say,
because it was drawn up against the Mac set; see `docs/microsoft-store-listing.md`
§ Screenshots. The retired three are still shot, into `work/`.

It runs in three phases, each a fresh launch, and `-Step` runs one at a time while
coordinates are being read off the probes:

- **`agreement`** — slots 2 (text), 3 (sign) and 6 (redact), on the one-page
  agreement, in the order the story happens on it.
- **`terms`** — slots 4 (pages), 5 (search) and 1 (reading), on `rental-terms.pdf`.
  Reading is last because it is the one state that takes the whole window.
- **`home`** — slot 8, a fresh launch with no document and a posed recents list.

    # 0. the display at 150 %, in its OWN powershell process
    .\Set-Scale.ps1 150

    # 1. staging documents, per language (regenerate before EVERY re-shoot — see below)
    python3 tools/screenshots-windows/gen_store_docs.py <repo>\artifacts\store\screenshots\fr-CA --lang fr-CA

    # 2. the whole set
    .\Shoot-Set.ps1 -Lang fr-CA -Dir fr-CA -TileX1 82 -TileY1 527 -TileX2 223 -TileY2 527

    # ... and put the scale back
    .\Set-Scale.ps1 200

`Shoot-Set.ps1` sets the machine's state itself: `Set-Language.ps1` writes the
language, the theme, page colours **Normal**, "open in reading mode" **off** and the
first-run default-app card **dismissed** (a freshly installed package otherwise puts
that card over the page in the first shot of every run, including reading mode,
where it is the only chrome left and lands in the middle of the picture);
`Reset-SignatureLibrary.ps1` replaces the signature library with the one MegaWoman
entry; and `Shot-Home.ps1` poses `recent.json`. Each sets the machine's own version
aside and `-Restore` puts it back.

### The three documents

`blank-agreement.pdf` and `scanned-agreement.pdf` are as they were.
**`rental-terms.pdf` is new (#613):** twelve pages of the same company's terms,
because three of the eight slots cannot be shot on a one-page form — reading mode's
floating bar reads "1 / 1", the Pages pane shows a single tile instead of the grid
Windows draws, and Find highlights one hit.

All three are copied to a staging folder under **display names in the set's own
language** before anything is shot (`D:\Documents\Rentals` in English,
`D:\Documents\Locations` in French, `D:\Documentos\Arrendamientos` in es-419 and
`D:\Documentos\Alquileres` in es-ES: the Spanish drive folder is *Documentos*, because
the recents list prints the whole path and "Documents" is an English word on a Spanish
capture). The names are also short enough for the tab: a dirty tab (`● name.pdf`) clips a
name longer than about 28 characters, which is why English's agreement is `Rental
Agreement.pdf` and es-419's terms are `Condiciones generales.pdf` (2.4 set). Three places put a file name on camera — the
title bar, the tab, and reading mode's floating bar — and the 2.0 and 2.1 sets
shipped "blank-agreement.pdf" on their French images. The folder is on camera too,
in the home slot's recents list, which is why it is a drive and two plain folders
and never a user profile or OneDrive.

### Reading mode is the hard one

`Shot-Reading.ps1`, and the reasoning is in its header. Four decisions: windowed
and never F11 (full screen takes the title bar, which is the only thing left
carrying the app's name, and changes the frame); the bar shown rather than faded;
page colours left normal; and a page in the middle of a long document, so the bar
has a position worth showing.

It **asserts it arrived**, because the failure mode is silent: a Ctrl+H that did not
land leaves an ordinary viewer shot under the reading slot's file name, and no gate
can tell you an image is of the wrong screen.

**Shoot at 100%, not at a fit.** "Fit page then one zoom in" landed on 109% in every
shot, and a listing image with a number like that in the toolbar reads like an
accident. At 100% on this frame the whole page fits anyway, signature line included,
so nothing has to be scrolled into view (#146, 2026-09-17).

**Shot 5 before shot 4.** Shrink opens the scan, which replaces the agreement in the
window, so Add text has to happen while the agreement is still open. `Shot-AddText.ps1`
commits its edit after the shot; leaving the editor open swallows the Ctrl+S that
Shrink starts with, and Shrink then walks into "Save changes?" with its toolbar
disabled behind the dialog.

**Type the accents from code points, not from this file.** Text piped from WSL through
`powershell.exe -Command` arrives in the OEM code page: `Hélène` becomes mojibake in
the document. Build the string in the driver script (`"Nom : H$([char]0xE9)l$([char]0xE8)ne..."`)
or put it in a `.ps1` saved with a BOM.

**The signature library is part of the frame.** `Reset-SignatureLibrary.ps1` replaces it
with one entry — the repo's own `tools/assets/megawoman-sig.png`, named "MegaWoman" —
and sets the machine's own library aside (`-Restore` puts it back). Seeding through the
UI instead leaves whatever was already there in the flyout and names the row after the
file it was imported from; both were in the 2026-09-17 dry run.

**The copy Shrink saves is named by the app, not by the harness.** Leave `-Out` off and
`Shot-Shrink.ps1` reads `SmallerFileName` out of the language's own `.resw`, so the
French shots say "scanned-agreement - réduit.pdf". Typing an English `-Out` is how
"- smaller.pdf" ended up in both French sets.

`Test-FullBreakpoint.ps1` captures toolbar strips right at the full-label
breakpoint with a document open and edited, so `Save ●` is showing — the widest
the bar ever gets, and the one state where clipping could survive the fix.
Verified 2026-08-13 at 1489 / 1494 / 1509 effective px: clean at all three.
Since #91 the breakpoint is measured from the labels rather than fixed at 1500
(re-measured 2026-10-24, see "Toolbar width, with and without the pickers" below: the 1430 / 1610
that stood here were from before the one-row toolbar of #144 and are no longer true),
so pass `-Widths` straddling the right value for the language being shot.

`Add-SignatureToLibrary.ps1` imports `tools/assets/megawoman-sig.jpg` through the app's
own "From photo" flow — how the fixture PNG was made, not how a capture run should set
the library up (use `Reset-SignatureLibrary.ps1`). `Test-ToolbarWidths.ps1` captures
toolbar strips across a list of widths. `Shot-Now.ps1` grabs the current state.

**The coordinates above are for a 2500x1550 window on a 2560x1600 display at 150%
scale**, re-read 2026-09-26 for the 2.1.1 tab strip (#348): the strip sits between the
toolbar and the page, so the page top is at 213 rather than 153 and every page coordinate
is 60 px lower than the 2.0/2.1.0 set's; the signature flyout hangs off the toolbar and its
row did not move. Before that (GPD-DAVE, re-read 2026-09-17 against the one-row toolbar of #144 at 100%
zoom; the 2026-09-09 set was for the two-row bar and clicks the wrong things now). The set
before that was a 3060x2000 window on a 3240x2160 display at 200%.

**Set the display scale, not just the resolution.** `ApplyToolbarLayout` switches
on *effective* pixels, so a 2500 px window at 200% is 1250 effective and drops the
toolbar labels; at 150% it is 1667 and keeps them. Getting this wrong produces
shots that look fine until you notice the toolbar is icon-only. `Set-Scale.ps1 150`
switches the primary display without a sign-out (`Set-Scale.ps1` alone prints the
current value; put it back to 200 afterwards). Run it in its **own** PowerShell
process, then start the capture scripts in a fresh one: a process that changes
the scale keeps measuring windows at the old DPI, and every width comes out wrong. They are read off the previous screenshot, not computed: `Click-InShot`
maps image coordinates to screen because the shot *is* the DWM frame rect. On any
other frame, take a shot first and re-read them.

## Shot 5 — Add text, with the pickers (#43)

Written 2026-09-09; `Shot-AddText.ps1`. It shows the inline editor open on the
Date line with the size box and font box above it — the state `ShowInlineEditor`
produces when handed a non-null `style`, which happens only for MegaPDF's own
text boxes.

Run it after `Place-Signature.ps1`, so the signature is already on its line and
the date reads as the next thing you would fill in.

**Do not click the size box open before shooting**, which an earlier version of
this file advised. Clicking it commits the inline edit, dismisses both pickers,
and can leave an access-key tooltip painted over the page. Both boxes are legible
closed, which is all the caption promises.

The editor's top-left lands ON the click, so aim about 60 px above the rule you
want the text to sit on, at that rule's left end.

It cannot be done from CI: unlike iOS and Android, whose screenshots come from the
Actions workflows, this harness drives a real installed package on a real desktop.

## Why this frame

2500x1550 at 150% is 1667 effective px, above the toolbar's Full breakpoint
(measured from the labels — 1060 in English and 1187 in French without the pickers,
1260 and 1387 with them, 2026-10-24; see `ApplyToolbarLayout` in `MainWindow.Toolbar.cs`), so the toolbar shows icon + label. Shoot narrower and the listing's screenshots show a different
toolbar than its description. Narrower than ~980 the zoom cluster folds into the
View flyout.

## Regenerate staging documents before every re-shoot

`blank-agreement.pdf` carries a deliberate "Whitfeld" typo that shot 1 fixes on
camera, and empty checkboxes shots 2-3 fill in. Shot 4 **saves the open document**
on its way past Shrink's "save first" guard, so a second pass without regenerating
starts with the typo already corrected and the boxes already ticked.

`scanned-agreement.pdf` is the same page rendered as one 400 DPI JPEG (~3 MB) so
Shrink has real work to do — the repo corpus PDFs contain no images at all, and
Shrink reports "Nothing to shrink" on them. It spells the name correctly; the typo
belongs only to shot 1's story.

## Landmines, each one paid for

- **A cursor warp is not a pointer move.** `SetCursorPos` puts the cursor somewhere;
  it does not reliably raise WinUI's `PointerMoved`, and reading mode's floating bar
  is raised by exactly that event. Measured 2026-10-01 on the 2.2 build: after the
  bar had faded, three `SetCursorPos` warps into the page area left it faded, and
  twelve injected `MOUSEEVENTF_MOVE` steps brought it straight back. `lib.ps1` has
  `Waggle` for this; anything that needs the app to *notice* the pointer has to
  waggle it, not teleport it.
- **The reading bar's buttons go `Collapsed` when it fades**, two seconds after the
  last pointer move. A UIA check for `ReadingExitButton` run after a two-second wait
  therefore finds nothing and reports that reading mode did not engage while the
  window is plainly in it. Raise the bar first, then look.
- **Invoking a reading-bar button through UIA leaves keyboard focus on it**, and
  WinUI paints that button's tooltip above the bar. The first dry run of the reading
  slot put the words "Next page" in the middle of the listing image, with a focus box
  round the page control beside it. Click the gutter to drop focus and wait for the
  tooltip before the shot.
- **A step that leaves a pane open contaminates the next one.** The first dry run's
  `Shot-Pages.ps1` probe path returned without pressing F4 again, and the find shot
  came back with the Pages pane in it.

- **The desktop must be unlocked.** `CopyFromScreen` on a locked session returns
  pure black. `Shot` prints a mean pixel value — near 0 means you captured nothing.
- **Never use ALT to take foreground.** It puts WinUI into access-key mode and
  stamps "O"/"S" badges on the toolbar buttons. `Front` clicks the title bar
  instead; `Clear-Badges` sends ESC if a stray ALT already armed them.
- **Capture the DWM extended frame bounds** (`DwmGetWindowAttribute`, attribute 9),
  not `GetWindowRect` — the latter includes the invisible shadow margin and bleeds
  the desktop into the edges of the frame.
- **The file picker is invisible to UI Automation.** The packaged `FileOpenPicker`
  does not appear under `RootElement` as `#32770`, so `Send-Path` finds it by
  window title through `EnumWindows`, takes foreground with a title-bar click, then
  types the path. Typing without that click sends the path to whatever window
  actually had focus.
- **Buttons are found by `AutomationId`, never by name** (#91). The UIA Name is
  localised — "Shrink for email" is "Réduire pour courriel" under the French
  setting — so `Click-Btn` takes the ids set in `MainWindow.xaml`: `OpenButton`,
  `SaveButton`, `SaveAsButton`, `ShrinkButton`, `PrintButton`, `UndoButton`,
  `RedoButton`, `SignaturesButton`, `WhiteoutButton`, `AddTextButton`,
  `FindButton`, `ZoomInButton`, `ZoomOutButton`, `ZoomMenuButton`, `SecurityButton`,
  `SettingsButton`, and in the signature flyout `AddSignatureFromImageButton`,
  `TypeSignatureButton`, `DrawSignatureButton`. `BtnByName` still exists for
  anything else.
- **The toolbar is one row since #144.** `FitPageButton`, `FitWidthButton` and
  `ViewMenuButton` are gone. Zoom is `ZoomOutButton`, the `ZoomMenuButton` level
  drop-down and `ZoomInButton`; the drop-down's menu holds `ActualSizeItem`,
  `FitWidthItem` and `FitPageItem`, which `Click-Zoom` opens and invokes (it still
  accepts the old `FitPageButton` name). Save as, Password (`SecurityButton`),
  Print, Shrink, Find and Settings live in the CommandBar's **More** overflow
  (`MoreButton`), and narrow windows push low-priority primary commands there too:
  `Click-Btn` opens More itself when a button is not on the row.
- **Flyout contents are not in the main window's UIA tree** (separate popup HWND),
  so flyout items are clicked by coordinate, not found by name.
- **Flyout button names end in a real ellipsis (U+2026)** and PowerShell 5.1 reads
  `.ps1` as ANSI, so match by prefix (`BtnLike`) rather than embedding the char.
- **Shrink refuses a dirty document** ("Save first"), and its before/after dialog
  only appears after the save-picker round trip.
- **The app restores its remembered window size** a moment after launch, so size
  the window *after* that settles, and again after opening a document.
- **Mouse wheel deltas are unsigned**: scrolling down is `[uint32]4294967176`.

## French screenshots (#91)

Shot 2026-09-10 for fr-CA and fr-FR; the sets live in
`artifacts/store/screenshots/fr-CA/` and `fr-FR/`. The installed package has no
command line, so the language comes from the Language setting: before launching,
set `"Language": "fr-CA"` (or `"fr-FR"`) in `%LOCALAPPDATA%\MegaPDF\settings.json`,
and set it back to `""` afterwards. Everything else is the same run — the
scripts find buttons by `AutomationId`, and `Send-Path` knows the French picker
titles. The two French documents are not the same page (#310, Dave 2026-09-26):
`--lang fr-CA` is the Quebec text (*fin de semaine*, *ramassage*, pi, lb, $) and
`--lang fr-FR` France's own (*week-end*, *enlèvement*, m, kg, €), on the same
layout — every coordinate below holds for both. The recipe that produced both
sets, with the coordinates read off the French probe frame (the layout is the
English one, translated):

    python3 tools/screenshots-windows/gen_store_docs.py artifacts/store/screenshots/fr-CA --lang fr-CA
    $env:MEGAPDF_SHOTDIR = "<repo>\artifacts\store\screenshots\fr-CA"
    .\Setup-Frame.ps1 -W 2500 -T 1550 -Pdf "<shotdir>\blank-agreement.pdf" -Fit FitPageItem -ZoomIn 1 -Name probe-frame
    .\Shot-TextEdit.ps1 -X 887 -Y 563 -Text 'Nom : Hélène Bélanger'     # fr-FR: 'Nom : Céline Lefèvre'
    .\Shot-Checkboxes.ps1 -X 741 -Y1 750 -Y2 807
    .\Open-SignatureFlyout.ps1                      # MegaWoman is the second row
    .\Arm-Signature.ps1 -X 1440 -Y 292 -Notches 7
    .\Place-Signature.ps1 -X 960 -Y 1105            # the click is the signature's centre
    .\Shot-AddText.ps1 -X 1420 -Y 1090 -Text '18 mars 2026'   # press Esc first if the signature is still selected
    .\Shot-Shrink.ps1 -Pdf "<shotdir>\scanned-agreement.pdf" -Out "<shotdir>\scanned-agreement - reduit.pdf"

**The French customer is French, with accents (#146).** English is Jane
Whitfield with the "Whitfeld" typo, the name every other store's English set
poses (it was "Dana" on Windows alone until the 2.0 set). `gen_store_docs.py --lang fr-CA` writes
"Nom : Hélène Belanger" and `--lang fr-FR` "Nom : Céline Lefevre", and the on-camera
fix is the missing accent ("Bélanger", "Lefèvre"), which also shows accented
editing. The coordinates above were read off the 2026-09-10 frame; re-read them
before the 2.0 re-shoot. **Type the accents from a PowerShell prompt, or build the
string from char codes** (`"Nom : H" + [char]0xE9 + "l" + [char]0xE8 + "ne B" + [char]0xE9 + "langer"`):
text piped to `powershell.exe -Command -` from WSL arrives in the OEM code page and
types as "H├⌐l├¿ne" (seen 2026-09-17). The inline editor underlines "Bélanger" with a
spelling squiggle while it is open; commit with Enter before a shot that must not
show it.

Two more landmines paid for on that run: **arrow keys with nothing selected
scroll the page**, so nudge only while the signature shows its handles; and
**a click on the page while the signature is selected only deselects it** — the
Add-text click after `Place-Signature` needs an Esc in between, or it does
nothing and the placement banner stays up. Park the pointer *off the window*
(`SetCursorPos(2556, 900)` on this display) before a shot; parking inside the
window could leave a "Ctrl+F" accelerator tip painted over the page. That tip was
the app's bug, not the harness's: the window's shortcuts gave their host grid a
tooltip (#226, fixed in 2.0). Parking off the window is still the habit, because
it keeps any hover state out of the frame.

## Spanish screenshots (#724)

The same run again for `es-419` (Latin American Spanish) and `es-ES` (Spain), after the
French sets. Not shot yet: the rigs were extended first so the run starts from `main`.
The sets go in `artifacts/store/screenshots/es-419/` and `es-ES/`; `tools/capture-gate`
reads those folder names (and the Store listing languages are `es-mx` and `es-es`).

    # 0. the display at 150 %, in its OWN powershell process (as for every language)
    .\Set-Scale.ps1 150
    # 1. fresh staging documents for the language
    python3 tools/screenshots-windows/gen_store_docs.py artifacts/store/screenshots/es-419 --lang es-419
    python3 tools/screenshots-windows/gen_store_docs.py artifacts/store/screenshots/es-ES  --lang es-ES
    # 2. the set; the coordinates are the French ones until a probe shows otherwise
    .\Shoot-Set.ps1 -Lang es-419 -Dir es-419 -TileX1 82 -TileY1 527 -TileX2 223 -TileY2 527
    .\Shoot-Set.ps1 -Lang es-ES  -Dir es-ES  -TileX1 82 -TileY1 527 -TileX2 223 -TileY2 527
    # 3. the scale back, and the language setting back to "" if it was changed by hand
    .\Set-Scale.ps1 200

- **The language is the tag.** `Set-Language.ps1 -Lang es-419|es-ES` writes
  `"Language": "es-419"` or `"es-ES"` (the two values `AppLanguage.Choices` holds), with no
  BOM, exactly as it does for French. Never switch the machine's own display language.
- **Packaged build only.** The unpackaged dev build leaves the `x:Uid` labels (the Settings
  flyout, the empty state) in Windows' language whatever `--language` says (`AppLanguage.cs`),
  so a Spanish set shot from it would have English chrome. (The toolbar's own labels are set
  from code and do follow `--language`, so its `toolbar:` figure is usable from a dev build.) The package is the one the Store carries
  (`Shoot-Set.ps1 -Version` refuses any other). Installing it is the step that has needed
  Dave at the console in the past (the certificate trust, UAC); see `tools/Store-Submission.md`
  and `tools/windows-qa/qa-safety.ps1` before touching packages, and never remove a
  Store-signed one.
- **The catalogue folders.** `Shot-Redact.ps1` and `Shot-Shrink.ps1` read the language's own
  `.resw` for the redacted and smaller-copy file names (`-censurado`, `- reducido`). For
  es-419 that is `Strings\es` (the neutral folder is Latin American on the desktops), for
  es-ES `Strings\es-ES`; the scripts map it, so pass `-Lang es-419`.
- **The documents.** `gen_store_docs.py --lang es-419|es-ES` writes the same rental agreement,
  scan and twelve-page terms on the same layout: every y coordinate and the signature line
  are the English frame's. The customer is *Sofía Ramirez* / *Lucía Fernandez* and the
  on-camera fix puts the accent back (`Nombre: Sofía Ramírez`, `Nombre: Lucía Fernández`,
  typed from code points by `Shoot-Set.ps1`). Spain's page uses *alquiler*, *recogida*,
  metric lines and euros; Latin America's *arrendamiento*, *recolección* and `$`. The find term is *equipo* in both (no accent, on 11 of the 12 pages).
- **Width check before shooting (the toolbar).** The Store frame, 2500 px at 150 %, is 1667
  effective px. **Measured 2026-10-23 on the packaged 2.3.0.0 build** (`"Language"` set, a
  document open with a box ticked so Save wears its dot, one window width per shot,
  `ShotStrip`): es-419 and es-ES both keep icon + label on every command with nothing in
  More down to a 1720 px window (1147 effective px), and drop to icons only at 1700 px (1133
  effective px). So the Spanish breakpoint is about 1140 effective px, 520 below the Store
  frame; the widest Spanish label set (es-ES `Añadir texto`) is 12 px narrower than es-419's
  `Agregar texto`. The font/size pickers (shown only while an added text box is edited or
  selected) were measured on 2026-10-24: see the next section. The 02-text shots show the
  bar labelled with them absent.

### Toolbar width, with and without the pickers (#802, 2026-10-24)

The app's own measure (`labelled needs N effective px`, the `toolbar:` line a `--screenshot
--screenshot-state more|textbox --language <tag> --window 3200x950` run prints, with Save's dot
counted; `more` has no pickers, `textbox` has them) against the window width at which the
packaged 2.3.0.0 build, at 150 %, was seen to keep its labels (`Test-PickerBreakpoint.ps1`, one
`ShotStrip` per width, each strip read). The window figure is the window's pixel width over 1.5, so
it runs 14 to 20 above the app's figure (the window's frame and shadow margin).

| language | no pickers (app) | with pickers (app) | packaged, pickers shown: icons-only at, labelled at (window px, effective) |
|---|---|---|---|
| en | 1060 | 1260 | 1914 (1276), 1922 (1281) |
| fr-CA, fr-FR | 1187 | 1387 | 2104 (1403), 2116 (1411) (fr-CA only was swept) |
| es-419 | 1130 | 1330 | 2014 (1343), 2020 (1347) |
| es-ES | 1122 | 1322 | 2004 (1336), 2008 (1339) |

The pickers cost 200 effective px in every language. The Store frame (1667) clears the widest
of these (French with pickers, 1387) by 280, and the widest Spanish (1330) by 337. Below the
breakpoint the bar goes icons-only (every label drops together; nothing is clipped) and then
into "..." as before. The 2.3 numbers that stood in this file (1430 en, 1475 or 1610 fr) were
stale from before #144's one-row toolbar.

## Privacy — this is not optional

Screenshots must contain no real user data:

- The **empty state lists the user's own recent documents by filename.** Since #613
  it *is* a listing slot, and the only thing that makes it safe is
  `Shot-Home.ps1`, which sets the machine's own `recent.json` aside and writes a
  posed one holding nothing but the run's own staging documents. Mac and iOS have an
  app-side fixture for this (`--screenshot-state home` fills the list from
  `DemoContent.Recents`); Windows has none, so that script is the privacy control.
  Nothing else shoots the empty state: width testing uses `ShotStrip`. Width testing uses `ShotStrip`, which crops to
  the toolbar and never photographs the page area at all.
- The **signature library holds the user's real signature.** Place the
  `megawoman-sig` demo instead, and don't put the library flyout on camera.
- The **file picker shows the user's folder tree.** Never call `Shot` with one open.
- Delete every intermediate frame that catches any of the above; ship only the eight.

What a session leaves behind, all under `%LOCALAPPDATA%\MegaPDF\`: `recent.json`
(write `[]` to clear), `Signatures\` (including anything added for the shoot), and
`Recovery\` (crash-recovery journals of unsaved edits).

**That folder is the person's (#717).** Every script here (through `lib.ps1`, and
`Shoot-Set.ps1`, `Set-Language.ps1` and `Reset-SignatureLibrary.ps1` directly) starts
`tools/windows-qa/qa-safety.ps1`'s watch: `%LOCALAPPDATA%\MegaPDF` and the package's data
folder are copied to `D:\megapdf-qa\backup-<timestamp>\` first and compared when
PowerShell exits, with every difference printed in red and the backup kept. The posed
files are set aside and put back with `-Restore`; until they are, the watch says so.
`Shoot-Set.ps1`'s reset deletes only the journals its own kills wrote, never one from
before the run: a journal is someone's unsaved work. Driving an unpackaged build
(`MEGAPDF_EXE`), set `MEGAPDF_USER_DATA` to a scratch folder as well, and the posing
scripts write there instead of the real folder.
