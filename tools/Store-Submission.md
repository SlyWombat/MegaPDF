# MegaPDF — Microsoft Store submission runbook

> **Order of operations:** this file is the Windows depth — the package, WACK and the
> submission API. What comes before it (the version bump, CI, the corpus batteries,
> real-machine verification, screenshots, copy) and what comes after (read-backs, the
> milestone) is [`docs/RELEASING.md`](../docs/RELEASING.md), which links here at the
> right step.

Distribution plan of record: **Microsoft Store** (SDD §5). The Store re-signs the
package with a Microsoft-trusted certificate on ingestion, so the self-signed dev
cert problems (error `0x800B010A`, "Publisher: Unknown", the `.cer`/Setup.exe trust
step) all disappear, and the Store handles updates.

## Status
- **1.7.0.0 LIVE 2026-09-10** — x64 + ARM64, en-US + en-CA. Submitted, certified,
  and published the same day; the listing at
  https://apps.microsoft.com/detail/9PF4TRRH4M76 went public at 18:55 UTC and
  megapdf.ca links to it. Next release: bump the version, rebuild
  both architectures, new submission. **Its ARM64 package can't open a document**
  (#288: x64 `pdfium.dll` inside), so 2.0 is the first working ARM64 release.
- Partner Center developer account: **active as of 2026-07-22.**
- When creating the new app, product type = **"MSIX or PWA app"** (not EXE/MSI —
  Store re-signing, Store-managed updates, and package flights are MSIX-only).
- Name reserved 2026-07-22: **"Mega PDF"** (with a space — "MegaPDF" was taken).
  The product itself is **MegaPDF** everywhere (Dave, 2026-09-18): title bar, About and
  listing copy. Only the reserved name keeps the space, so `Package.appxmanifest`'s two
  `DisplayName`s (and its tile `ShortName`) stay "Mega PDF" — Partner Center checks
  them against the reservation. Start and Settings → Apps show that name until the
  reservation changes.
  Manifest display names (`Properties/DisplayName`, `VisualElements DisplayName`,
  tile `ShortName`) updated to match; submission validation requires the package
  display name to match a reserved name.
- Store identity written into `Package.appxmanifest` 2026-07-22 (replaces the VS
  "Associate App with the Store" wizard step):
  - Identity Name `ElectricRV.MegaPDF`, Publisher `CN=AF0F2AB7-88E9-4EB3-A296-189E990F689E`
    (verified against PFN hash), PublisherDisplayName `Electric RV`.
  - Package Family Name `ElectricRV.MegaPDF_fba94j4nmgb9y`; Store ID `9PF4TRRH4M76`
    (listing link: https://apps.microsoft.com/detail/9PF4TRRH4M76).
  - Package SID `S-1-15-2-889272221-470063173-54854299-340821108-960714459-1437483129-3433287587`
    (not needed for submission; kept for future use, e.g. loopback exemption).
- Builds now also work on the Sly machine: per-user Windows .NET SDK in
  `%LOCALAPPDATA%\Microsoft\dotnet` (no full VS needed; symbols package skipped —
  `mspdbcmf.exe` ships with VS only). Store-mode `dotnet build` produces an
  unsigned `.msix`, and `makeappx.exe` produces the `.msixbundle`/`.msixupload` if
  ever needed — the whole chain is headless (verified 2026-09-09). Partner Center
  accepts the plain `.msix` for a single-architecture submission.
- Everything below marked "code — done" is already in the repo. Steps marked
  "needs account" or "needs reserved identity" are blocked until login.

## Already done in the repo (code)
- **No self-updater.** The GitHub-polling updater and the sideload installer
  (`Build-Installer.ps1`, `Install-MegaPDF.ps1`, `Setup.cs`, `release.yml`) were
  retired 2026-09-11, the day after the Store listing went live. Updates are the
  Store's job; nothing in the app checks for them.
- **Store packaging mode validated to build.** A Release build with
  `-p:WindowsPackageType=MSIX -p:AppxPackageSigningEnabled=false
  -p:UapAppxPackageBuildMode=StoreUpload -p:SelfContained=true
  -p:WindowsAppSDKSelfContained=true` compiles cleanly, and with
  `-p:GenerateAppxPackageOnBuild=true` emits the `.msix` itself. The Store identity
  is already written into `Package.appxmanifest`, so the VS "Associate App with the
  Store" step is not needed either. See "Build the upload package" below.

## One-time account + identity steps (needs account)
1. Register Partner Center — **Company** account recommended (real publisher name +
   business identity; requires business verification, has lead time). Individual is
   cheaper/faster if you decide against Company.
2. **Reserve the app name "MegaPDF."** Partner Center then assigns the
   Store **Identity Name**, **Publisher** (`CN=<GUID>`), and **Publisher Display Name**.
3. **Associate the project with the Store:** in Visual Studio, right-click
   `MegaPDF.App` → Publish → **Associate App with the Store** → sign in → pick the
   reserved name. This rewrites `Package.appxmanifest` `<Identity>` and
   `<PublisherDisplayName>` to the Store-assigned values.
   - ⚠️ This changes the **package identity** (family name + publisher hash). It is a
     *different app* from the current self-signed test build: existing testers must
     **uninstall the old MegaPDF once** and install the Store version. Auto-update does
     not cross the identity boundary.

## Build the upload package (needs reserved identity)

**No Visual Studio required.** Verified end to end on GPD-DAVE 2026-09-09 with only the
per-user .NET SDK and the Windows SDK. The earlier note that the `.msixupload` bundle was
"wizard-dependent" was wrong: `AppxBundle=Always` alone does not emit a bundle, but
`makeappx.exe bundle` produces one directly, and a `.msixupload` is just a zip around the
`.msixbundle`.

For a single-architecture (x64) submission the plain `.msix` is enough — Partner Center
accepts it and the bundle adds nothing. Build a bundle only if you ship more than one
architecture.

### 1. Build the Store package

Produces an unsigned `.msix` (~40s), which is what the Store wants — it re-signs on
ingestion:

```
dotnet build src/MegaPDF.App/MegaPDF.App.csproj \
  -c Release -p:Platform=x64 -p:RuntimeIdentifier=win-x64 \
  -p:WindowsPackageType=MSIX -p:AppxPackageSigningEnabled=false \
  -p:UapAppxPackageBuildMode=StoreUpload \
  -p:SelfContained=true -p:WindowsAppSDKSelfContained=true \
  -p:GenerateAppxPackageOnBuild=true
```

⚠️ **Reinstalling the same version is a no-op.** `Add-AppxPackage` on a package whose
version matches the installed one does nothing and reports success — `-ForceUpdateFromAnyVersion`
does not change that. A whole afternoon of RC testing can then run against the previous build
(2026-09-17, #146): remove the package first, or bump the version.

```
. D:\Projects\MegaPDF\tools\windows-qa\qa-safety.ps1
$watch = Start-QaUserDataWatch 'rc install'      # copies the person's MegaPDF data aside first
Install-QaTestPackage <package>.msix             # removes only a test build it installed itself
# ... the RC pass ...
Remove-QaTestPackage; Stop-QaUserDataWatch $watch
```

⚠️ **Never `Get-AppxPackage ElectricRV.MegaPDF | Remove-AppxPackage` (#717).** Removing a
package deletes its data folder under `%LOCALAPPDATA%\Packages\`, and the Store install and every
test build share the one identity (the test certificate's subject is the Store publisher), so the
one folder. If the installed package is the Store's (`SignatureKind` `Store`), it is the person's
own MegaPDF, and that pipe deletes their settings, recents and signatures with it.
`Remove-QaTestPackage` refuses a Store package, and refuses any package `Install-QaTestPackage` did
not record installing.

⚠️ **Build the package from a clean output, never on top of an unpackaged build.** An
unpackaged Release build (`WindowsPackageType=None`, what the dev loop and the capture
harness run) writes `resources.pri` with the resource map named `MegaPDF`. A package built
straight after it into the same `bin\x64\Release`/`obj\x64\Release` keeps that file, and
the Store needs the map named after the package, `ElectricRV.MegaPDF`. WACK reports it as the
optional "App resources" FAIL ("The resources.pri file must contain a resource map with a
name that matches the package name"). Worse, a package like that may not resolve its `x:Uid`
strings, so the French chrome can fall back to English. Found 2026-09-17 (#166). Delete
`src/MegaPDF.App/bin/x64/Release` and `src/MegaPDF.App/obj/x64/Release` first, then check:
`makepri.exe dump /if resources.pri /of out.xml` (with `resources.pri` taken from the `.msix`)
must show `<ResourceMap name="ElectricRV.MegaPDF"`.

⚠️ If it fails with **MSB3231 "Unable to remove directory … Access to the path …
`Add-AppDevPackage.resources\cs-CZ` is denied"**, OneDrive is holding a lock on the
previous `AppPackages` output (this repo lives under OneDrive). Delete the
`AppPackages` directory and build again — it is pure build output, nothing is lost.
The trap is not the failure: the **stale package stays on disk afterwards**, so a
`Build FAILED` that scrolls past leaves a file that still looks like the artifact
to upload. Check the manifest of what you are shipping, not that the file exists.

Output: `src/MegaPDF.App/bin/x64/Release/net8.0-windows10.0.19041.0/win-x64/AppPackages/MegaPDF.App_<ver>_x64_Test/MegaPDF.App_<ver>_x64.msix`.
The `_Test` folder name is cosmetic — the package inside carries the Store identity.

**ARM64:** the same command with `-p:Platform=ARM64 -p:RuntimeIdentifier=win-arm64`. It
lands under `bin/ARM64/.../win-arm64/AppPackages/`. Upload **both** packages to the same
submission, with the same identity and version but a different `ProcessorArchitecture`,
and the Store serves each device the right one, so ARM64 machines run native code instead
of x64 emulation.

⚠️ **Every binary must be its package's architecture (#288).** From 1.7.0.0 to the first
2.0 RC the ARM64 package carried an x64 `pdfium.dll` (and, in 2.0, an x64
`megapdf_core.dll`), which its ARM64 process can't load, so no document opened on an ARM64
PC. Fixed 2026-09-19: `libs/pdfium/win-arm64` is the same patched series built for ARM64,
and `MegaPDF.Core.csproj` picks natives by architecture. Check every package before
uploading it:

```
python3 tools/check-native-arch.py x64   <x64 package>.msix
python3 tools/check-native-arch.py arm64 <arm64 package>.msix
```

Each must end `N binaries, 0 not <arch>`. CI's `build-and-test` runs the same check on both
packages on every commit.

**Where the ARM64 package comes from.** Building it needs the MSVC ARM64 tools for
`megapdf_core.dll` (`tools/build-core.ps1 -Arch arm64`; the Build Tools component "MSVC
v143 - VS 2022 C++ ARM64/ARM64EC build tools"). Neither GPD-DAVE nor davebook-5 has been checked for them, and adding them
needs an elevated Visual Studio Installer. So the upload package is the one CI builds:
the `MegaPDF-store-packages` artifact of the `CI` run on the commit being shipped. That run
builds from a clean checkout with the command above, which also rules out #166, and its
log prints the SHA-256 of each package. Download it with
`gh run download <run> -n MegaPDF-store-packages`, then run the identity, resource-map
and architecture checks below on the file you'll upload.

**Both packages from one commit, and from the same recipe (#306).** 2.0 shipped an x64
package built locally from `23c4f0c` and an ARM64 package built in CI from `0bb52f7`.
Users saw the same app, but the two carried different bundled .NET runtimes
(`mscordaccore` 8.0.2926 against 8.0.3026). Don't do that again. The same CI job builds
**both** architectures from one clean checkout with the command above, so for the next
release **take both `.msix` files from the one `MegaPDF-store-packages` artifact of the
`CI` run on the commit being shipped.** Record that SHA and run number in `SHA256SUMS`.
WACK then runs on a test-signed copy of that same x64 file, not on a local rebuild. A
local build is for trying things, never for upload.

**What proves it runs.** WACK can't test an ARM64 package on x64 hardware (appcert runs
against the host architecture). The one real ARM64 PC is Dave's dave-1 (Windows build
28000), where Dave ran 2.5's check himself (#844); it is his machine, never a QA target
for Store packages. CI's `Windows ARM64` job
runs on a GitHub `windows-11-arm` machine instead. There, natively on ARM64, it runs the
engine core's tests, the .NET engine tests, and the app itself:
`MegaPDF.exe --engine-check <report> --term <word> <doc.pdf>` opens, renders, searches, adds
a text box, redacts, saves and reads the saved file back from the same executable and
beside the same DLLs, with no window. Store certification also tests both packages
server-side.

Note: the build rewrites `MaxVersionTested` from `TargetFramework`, so shipped
packages carry **10.0.19041.0** even though `Package.appxmanifest` says
`10.0.26100.0`. Harmless — it records what was tested and does not gate
installation — but the manifest is not what ships.

### 2. Bundle it (optional, multi-arch only)

Put the `.msix` alone in a directory whose path has no spaces (`C:\temp\…` — makeappx
chokes on the OneDrive path), then:

```
makeappx.exe bundle /d C:\temp\<dir> /bv <ver> /p C:\temp\MegaPDF.App_<ver>_x64.msixbundle /o
```

`makeappx.exe` lives in `C:\Program Files (x86)\Windows Kits\10\bin\10.0.26100.0\x64\`.
Pass `/bv` explicitly or the bundle version defaults to `0.0.0.0` and the Store rejects it.
A `.msixupload` is then just a zip containing that `.msixbundle` (plus the `.appxsym`
symbols file when one exists).

### 3. Verify before submitting

Read the identity out of the built package rather than trusting the filename:

```
python3 -c "import zipfile,re;m=zipfile.ZipFile('<pkg>.msix').read('AppxManifest.xml').decode();print(re.findall(r'<Identity[^>]*>',m))"
```

Expect `Name="ElectricRV.MegaPDF"`, `Publisher="CN=AF0F2AB7-88E9-4EB3-A296-189E990F689E"`,
the version you intended, and no `AppxSignature.p7x` entry in the zip.

### What VS would add, and why it does not matter

`mspdbcmf.exe` ships only with full VS, so the **symbols** (`.appxsym`) package is not
generated and the build warns about it. Symbols are optional for submission — they only
improve crash-report readability in Partner Center. Not a reason to install VS.

## Certification prep
- Run the **Windows App Certification Kit (WACK)** against the built package; fix
  anything it flags before submitting.
- **Done 2026-09-09 for 1.7.0.0: overall PASS**, 22 tests passed, the same 2
  optional FAILs as before (report: `artifacts/store/wack-report.xml`, run against
  a dev-signed copy of the Store package; the 2026-07-22 1.5.0.0 report is kept
  beside it as `wack-report-1.5.0.0-2026-07-22.xml`).
- ⚠️ **`appcert` refuses to overwrite an existing report** — it prints "Please
  specify a unique report file name", exits `-1` without running a single test,
  and does so *after* the runner has trusted the cert and enabled sideloading, so
  a stale report costs a whole elevated round-trip. `wack-run.ps1` now deletes the
  previous report first.
- The two *optional* FAILs are known Windows App SDK / self-contained .NET noise,
  not app code:
  - "General metadata correctness": `Microsoft.UI.Xaml.winmd` references WebView2
    types not present in the package (we don't use WebView2).
  - "Blocked executables": CreateProcess/ShellExecute references in `coreclr.dll`,
    `Microsoft.WindowsAppRuntime.dll`, `System.Diagnostics.Process.dll`, etc., plus
    string false-positives ("cmd", "Reg") in framework DLLs. `runFullTrust` apps may
    launch processes; informational only.
- **Raising WACK from WSL: through a scheduled task, and only with Dave at the console.**
  Windows cancels an unanswered UAC prompt after about **2 minutes**, and a prompt raised from a
  shell that then exits can go with it. So the launcher is a *non-elevated* scheduled task,
  registered without admin rights, whose only action raises the prompt:
  `powershell.exe -NoProfile -WindowStyle Hidden -Command "Start-Process powershell.exe -Verb RunAs -ArgumentList '-NoProfile -ExecutionPolicy Bypass -Command & C:\temp\rc20\wack-run.ps1'"`
  (a copy of `tools/windows-qa/wack-run.ps1` in a path with no spaces; `wack-register.ps1` and
  `wack-launch.ps1` now do all of this). Register it with
  `Register-ScheduledTask -TaskName 'MegaPDF WACK'`, `-LogonType Interactive -RunLevel Limited`,
  and start it with `Start-ScheduledTask -TaskName 'MegaPDF WACK'` only when someone will
  click Yes. The report lands at `artifacts/store/wack-report.xml`, and `wack-done.marker`
  is written when it finishes. Rename the previous report first, because the runner deletes it.
  Delete the task afterwards.
- WACK runs on **davebook-5** (#853; `docs/RELEASING.md` §2.6 has the commands and the switches
  that let it replace the Store install there). The signing certificate is the one in
  CurrentUser\My whose subject is the manifest's Publisher, `CN=AF0F2AB7-…`; `wack-cert.ps1`
  makes it once per machine. (GPD-DAVE's had thumbprint `606D40BA…`; it went with that machine.)
- To re-run WACK headlessly: sign a copy (`wack-prep.ps1`), then run
  `tools/windows-qa/wack-run.ps1` elevated (it temporarily trusts the cert + enables
  sideloading, runs appcert, reverts both). It used to live untracked in `artifacts/store/` and
  began by removing whatever MegaPDF package was installed; since #717 it backs up the person's
  data first, stops if the installed package is the Store's, and removes only a test build the
  QA tooling installed (`qa-safety.ps1`).
- `runFullTrust` (the only declared capability) is allowed for packaged desktop apps;
  expect to briefly justify it during submission — standard for WinUI 3 desktop apps.

## Submitting through the API (2.0 onward)

From 2.0 the submission is made headlessly with `tools/msstore_submit.py`, through
the Microsoft Store submission API. It needs no browser and no Partner Center
session.

**Identity.** The Microsoft Entra application **"MegaPDF submission"** (tenant
drscapital.com, role **Manager (Windows)**) was added by Dave on 2026-09-19 under
Partner Center → ⚙ Account settings → User management → Microsoft Entra
applications. Its reply URL, https://megapdf.ca, is required by the form
and never used. **Its key expires 2028-09-19**: add a new key on the same page
before then and update the credentials file.

**Credentials** live in a `KEY=VALUE` file, `megapdf-msstore.env` in the `.secrets`
folder of the WSL home, mode 0600, or wherever `MSSTORE_ENV_FILE` points. It holds
`MSSTORE_TENANT_ID`, `MSSTORE_CLIENT_ID`, `MSSTORE_CLIENT_SECRET` and
`MSSTORE_SELLER_ID`. The tool reads the file itself, so no value ever goes on a
command line. It never prints the secret, the token or the upload (SAS) URL.

**Steps**, from the repo root:

```
tools/msstore.sh build      # payload.json + upload.zip, no network
tools/msstore.sh signin     # prints only "token OK"
tools/msstore.sh status     # the app, its published and pending submissions
tools/msstore.sh plan       # the published submission, before and after; creates nothing
tools/msstore.sh submit     # create, fill, upload, commit, poll
tools/msstore.sh status     # read it back
```

`tools/msstore.sh` just runs `msstore_submit.py` from wherever you are. Use it and the
`signin` command (not its alias `token-test`) from a Claude Code session. The session's
secrets hook blocks any Bash command that names the credentials file, its folder or the
word `token-test`. This wrapper keeps those out of the command line, so no scratch
script is needed.

**`build` reads everything from the repo:**
- The listing copy for `en-us`, `en-ca`, `fr-ca` and `fr-fr`, from
  *Copy by language* in `docs/microsoft-store-listing.md`, which
  `gen_listing_copy.py` generates.
- What's new, from `docs/release-notes/<ver>/microsoft-store.md`.
- The six screenshots per language, with their captions, from
  `artifacts/store/screenshots/<lang>/`.
- The Store logo, `dist/store-assets/store-logo-300.png`, sent once in the zip and
  listed by all four languages as an `Icon` image — the API's name for the 1:1
  300×300 logo (`StoreLogoSquare` is the 1080×1080 box art). It refuses to build
  without the file, or with one that isn't a 300×300 PNG. `dist/` is gitignored;
  `docs/microsoft-store-listing.md` § *Store logo* says how the file is made (#305).
- Both packages, from `artifacts/store/rc-<ver>/`. It refuses a package whose
  sha256 isn't the one in that folder's `SHA256SUMS`.

It also checks every field against Partner Center's limits:
- the description, 10,000;
- What's new, 1,500;
- up to 20 features of 200;
- 7 search terms of 30, with at most 21 words in total;
- captions, 200.

It stops rather than send anything over a limit.

**`submit` then:**
- clones the last published submission;
- marks every earlier package, screenshot and `Icon` logo for deletion, and adds
  the new ones — so a re-run replaces the logo rather than adding a second one.
  Images of any other type in a listing are left as Partner Center has them;
- sets **publish mode Immediate**, so the release goes live as soon as it
  passes certification (Dave, 2026-09-19);
- uploads the zip;
- commits, and polls until certification starts.

It leaves pricing, age rating and properties exactly as they were. It also
refuses to run while another submission is pending.

The listing title stays **"Mega PDF"**, the reserved name.

## Listing content (needs account)
- Description, screenshots, category, **age rating** (IARC questionnaire).
- **Privacy policy URL** — required. Data is local-only and telemetry is off by
  default (SDD §5), but the Store still wants a hosted policy page.
  - Use **https://megapdf.ca/privacy/** on the submission's
    Properties page. Source: `website/megapdf/privacy/index.html`, deployed with
    `website/deploy.py --privacy`. It is the same URL both mobile store listings
    reference.
  - **What is live today** is the 8 August 2026 policy, covering Windows,
    Android and iOS in one document. **What is staged** is a 2.0 revision
    (effective 18 September 2026) that adds macOS and Linux, says what
    redaction and document protection do with your data, and replaces "no
    network access at all" with what actually happens when you print. It goes
    up with the 2.0 site deploy — `website/README.md` § Launch runbook — so
    a 2.0 submission should cite it only once that deploy has happened.
  - **Superseded:** the original 2026-07-22 policy, `docs/privacy.html` hosted
    via GitHub Pages (`main` `/docs`) at
    https://slywombat.github.io/MegaPDF/privacy.html, is Windows-only and still
    served. Do not cite it in a submission.

## Languages (added 2026-09-10, #91)

The manifest now declares `en-us`, `en-ca`, **`fr-ca` and `fr-fr`**, and the
package carries `Strings/en-US`, `Strings/fr-CA` and `Strings/fr-FR` in its PRI.
The next submission after 1.7.0.0 therefore needs:

1. Both architectures rebuilt (the PRI is built with the package).
2. A **French (Canada)** and a **French (France)** listing in Partner Center,
   filled from `docs/microsoft-store-listing.md` § Français (Canada) (France:
   the same copy with the glossary's France substitutions) — description, nine
   features, search terms, captions. Each starts as *Incomplete* and blocks
   submission until it is filled, exactly like en-CA did.
3. The five English screenshots reused under the French listing until a French
   set exists (`tools/screenshots-windows/README.md` § French screenshots).

To add another language later: `Strings/<tag>/Resources.resw`, one more
`<Resource Language="…" />`, one more listing. `docs/localisation.md` has the
per-platform steps.

## Testers during rollout
- Use a **package flight** (Partner Center) or a **hidden listing** ("available but
  not discoverable," install via direct link) to give current testers
  **Microsoft-signed** installs before going public — this retires the sideload
  zip/Setup.exe/cert flow.

## Version rules
- Keep the 4-part version with **revision = 0** (`x.y.z.0`) — already the convention.
- Each submission's version must be higher than the last.

## After launch — done
- Sideload flow retired 2026-09-11 (installer scripts, Setup.exe, release workflow,
  in-app updater, its settings toggle and strings). Testers still on the old
  self-signed identity uninstall once and install from the Store. For a local
  test install of a Store-mode build, `Add-AppxPackage` the unsigned `.msix`
  with Developer Mode on, or use a package flight.
