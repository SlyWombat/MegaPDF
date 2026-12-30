# Working on MegaPDF

Read this before starting. It is the operational knowledge that is not derivable from the
code, written down because it was being re-explained in every agent brief and relearned by
hitting it anyway.

## The project

A PDF reader and editor on five platforms over one shared C++ core.

| area | path | notes |
|---|---|---|
| core | `core/` | C++ over PDFium, the single source of behaviour |
| shared .NET | `src/MegaPDF.Core/` | P/Invoke layer, used by both desktop apps |
| Windows | `src/MegaPDF.App/` | WinUI 3 |
| Mac + Linux | `src/MegaPDF.Avalonia/` | **one binary for both** — a change here lands on two platforms |
| iOS | `ios/` | SwiftUI |
| Android | `android/` | Compose |

We build our own PDFium with a patch series (`MEGAPDF_PDFIUM_PATCHES` gates them at compile
time). Do not assume upstream PDFium behaviour.

**Keep PDFium current: a standing rule (Dave, 2026-12-15, #875).** Our PDFium must be the
branch of a Chrome milestone that Google still serves on Stable or Extended Stable, built from
that branch's newest commit. Only those branches get security fixes. A `bblanchon/pdfium-binaries`
tag such as `chromium/7934` looks like one but is a weekly snapshot of upstream main and never
gets any; we sat on one from July to December 2026 without noticing.

- **Exception (Dave, 2026-12-27, #884):** a branch we are already on may be ahead of Stable while
  its Chrome milestone is in `beta` or `stable_cut`. Google can move Stable back, as it did from
  M160 to M159 in December 2026. This does not allow moving to a beta branch on purpose, and we
  still build from the branch's newest commit.
- **When to check:** at the start of any work in `core/` or `tools/pdfium/`, and at every release.
  `tools/release-readiness.sh` section 9c does the check.
- **When to update:** if the check flags us, file the update as its own issue and put it in the
  next release.

**Platform-native conventions are a rule, not a preference.** Same goal on every platform, each
in its own idiom. Never transplant a Windows pattern onto a Mac or a phone. A desktop checkbox
and an Android bottom sheet can be the same feature done right twice.

## Machines

**You are on `gpd-worker`** (Ubuntu, the GPD laptop booted from a USB SSD since 2026-11-14,
when GPD-DAVE's internal SSD began failing). It has no Windows and no `powershell.exe`. The
checkout is still `/mnt/d/Projects/MegaPDF`, but that is a plain Linux path now, not `D:`.

**Windows work goes to `davebook-5`** (Dave, 2026-11-15): WinUI builds, the Windows self-test,
anything that needs `MegaPDF.exe`. Older notes, issues and memories that say GPD-DAVE, `D:`,
`C:\Users\Sly` or "you are already on it" describe the machine that is gone.

| machine | reach | use | disk |
|---|---|---|---|
| **gpd-worker** | you are on it | coordination, `gh`, website work, Linux tooling | `/`, 439G |
| **davebook-5** | `ssh davebook-5` (lands in WSL) | WinUI builds, Windows self-test | `C:\megapdf-qa` |
| **kdocker3** | `ssh kdocker3` | general builds, corpus batteries | `/home/claude`, 832G |
| **kdocker2** | `ssh kdocker2` | Android (`mingc/android-build-box`, SDK, **no emulator**) | **`/data/megapdf-work` — root is only 119G and Docker lives on it** |
| **Mac mini** | `ssh mac-mini` as `claude` | iOS/macOS builds and simulators | `~` |
| **dave-1** | ask the IT session first | the win-arm64 check at each release, unpackaged only (#844) | — |

On kdocker2 put `GRADLE_USER_HOME` on `/data` too, or you fill the root volume. `/data` is
Dave's; only touch `/data/megapdf-work`.

**davebook-5 is Dave's own laptop, logged in as him.** `ssh davebook-5` gives WSL (user
`claude`, with `gh` and `git`); Windows is reached through interop, and every Windows process
runs as Dave's account, so **GUI windows open on his desktop** and
**`%LOCALAPPDATA%\MegaPDF` there is his real data** — never touch it (#717 below is what keeps
automation launches out of it; check it with a before/after hash).

- **Run Windows code** as a `.ps1` in `C:\megapdf-qa`, via
  `/mnt/c/Windows/System32/WindowsPowerShell/v1.0/powershell.exe -NoProfile -ExecutionPolicy Bypass -File C:\megapdf-qa\<name>.ps1`.
  `powershell.exe` is not on PATH over ssh, and inline `-Command` mangles quoting. Windows
  PowerShell **5.1 only**, no pwsh: after `Start-Process -PassThru` read `$p.Handle` once or
  `ExitCode` comes back empty; with `-File` an array parameter arrives as one string; native
  stderr under `ErrorActionPreference Stop` throws.
- **Toolchain:** per-user .NET 8 SDK at `%LOCALAPPDATA%\Microsoft\dotnet` (put it first on PATH,
  set `DOTNET_ROOT`); VS Build Tools 2026 (`...\Microsoft Visual Studio\18\BuildTools`, MSVC
  14.51, SDK 10.0.26100), whose CMake `tools/build-core.ps1` finds through vswhere (#855);
  Python 3.9 at `C:\Python39`; `git.exe` and `gh.exe` (from WSL, `git.exe` is
  `/mnt/c/Program Files/Git/cmd/git.exe`: it is not on the WSL PATH).
- **Workspace** is `C:\megapdf-qa` (clone, fixtures, `build.ps1`, `rebuild.ps1`,
  `selftest.ps1 -Only a,b`). There is no `D:`. `C:\temp` holds Dave's own scripts: stay out.
  Measured: core 26 s, app 69 s, all self-test states about 8 min.
- **Never run WSL `git` on the Windows clone.** It sees every file as modified (CRLF), and a
  checkout rewrites them all with LF, which forces a full core rebuild. Use `git.exe`, or
  re-clone (about 2 min); copy files over as CRLF.
- **Take the GUI lock** around any `--screenshot-state` run: create `C:\megapdf-qa\gui.lock`
  with noclobber, remove it after (`C:\megapdf-qa\gui.sh <states>` does both), so two agents
  don't fight over focus and the clipboard on Dave's screen.
- **Run GUI states only while the session is unlocked.** Dave works on it remotely and it is
  usually locked: `LogonUI` is running and a `LockScreenBackstopFrame` covers the screen, so
  captures come back black and injected input goes nowhere. A locked run gave a `select-copy`
  red that passes unlocked (#847). Check `WindowFromPoint` at the screen
  centre first, never try to unlock it, and ask Dave to unlock it when a GUI state matters.

**An automation launch never touches `%LOCALAPPDATA%\MegaPDF`, and a QA script never removes a
Store-signed package (#717).** Every `--screenshot`/`--screenshot-state`/`--engine-check`/
`--self-test`/… launch keeps its settings, recents, signatures and recovery journal in a fresh
folder under `%TEMP%` (or wherever `MEGAPDF_USER_DATA` points), deleted at exit, and fails if the
real folder changed. A launch with no automation argument is a person's launch: give it
`MEGAPDF_USER_DATA` first. QA scripts start with `Start-QaUserDataWatch` and install and remove
packages only through `tools/windows-qa/qa-safety.ps1`; never pipe `Get-AppxPackage` into
`Remove-AppxPackage`, which deletes a Store install's data with it.

**Leave every machine as you found it.** No leftover processes, no toggled settings, no open
windows, no scratch. This is explicit and repeated.

**Use our own machines first.** Prove a build or test on the matching machine above (Mac mini for
iOS and macOS, kdocker2 for Android, davebook-5 for Windows, the Pixel for Android devices). When a
GitHub-hosted job queues, is refused or goes red, reproduce it locally rather than re-running it
and waiting. A hosted run is the merge gate, not the proof. Dave has had to say this three times.

**On davebook-5, stop when input you did not make appears.** Dave works on it over Chrome Remote
Desktop. Close your app, release `gui.lock` and wait for him to say it is free.

**The Pixel 4 XL is a development phone, but its `/sdcard/Download` holds personal files.** Never
list it or capture the document picker; push test files under unique names and delete them by name.

## Worktrees — the shared checkout is not yours

Several agents and the coordinator use `/mnt/d/Projects/MegaPDF` simultaneously. Editing it
blocks `main` from updating, which blocks merges, and has nearly destroyed an agent's
uncommitted work.

    git -C /mnt/d/Projects/MegaPDF worktree add .claude/worktrees/<name> -b wip/<issue>-<slug> origin/main

Read the shared tree freely; write only in your worktree. **Your Edit/Write tools do not work
over SSH**, so for remote builds author in the local worktree and sync up to a remote clone.
That constraint is why the shared tree keeps getting dirtied — it is the nearest local surface.

If you must recover a dirty shared tree: `git stash push -u -m "<tag>" -- <narrow path>` naming
only your files, then apply and drop **by SHA**. Never a bare `pop` — the stash stack is shared
and a pop can take someone else's work.

**Scratch** goes in the session scratchpad, or `C:\megapdf-qa` on davebook-5. Use unique filenames;
two agents both writing `commit-msg.txt` once meant one picked up the other's message.

## Never end your turn waiting on a job

A background command, a `Monitor`, or a CI run **will not wake you**. You stop and stall until
someone nudges you. This has happened six times. Poll in the foreground instead, inside the same
turn:

    loop on `gh pr checks <n>` with a sleep between polls until the checks settle

Standing by for a *message* is fine and does reach you. Waiting on a *job* does not.

## CI

**`tests/matrix/coverage.toml` is enforced.** Every test file must be cited by a cell or CI
fails with `unmapped`. `docs/qa/test-matrix.md` is generated from it and goes stale. Always:

    python3 tools/qa/check-matrix.py --check

**The Windows self-test blocks merges:** `MegaPDF.exe --screenshot <png> --screenshot-state
<state> <pdf>`. Add a state when you add UI. Run it locally — a state that has never run
locally reds `main` for everyone.

**Four ways a PR gets no CI at all while looking mergeable.** `gh pr checks` printing "no checks
reported" is a red flag, never a pass:

1. **Stacked base** — workflows trigger on `pull_request: branches: [main]` only. Check
   `gh pr view <n> --json baseRefName` before trusting any check state.
2. **Unmergeable branch** — GitHub cannot build the merge commit, so no run is created.
3. **`workflow_dispatch` runs** — they pass, they look green, they gate nothing.
4. **A force-push after a rebase** sometimes fires nothing. Remedy: an empty nudge commit.

Retargeting with `gh pr edit --base main` fires `pull_request: edited`, which the default
triggers ignore, so **no CI starts**. Closing and reopening the PR fires `reopened`, which works.

Verify a merge honestly: a run whose `event` is `pull_request` **and** whose `head_sha` matches
the PR's current `headRefOid`.

**Long iOS `build` is usually the GitHub macOS queue** (one run waited 25m56s), not a hang. Our
Mac mini can take that job and has — two real runs on 2026-10-05, picked up twelve seconds after
dispatch — but **`MAC_SELF_HOSTED=on` is not the whole switch.** The runner is registered
`--ephemeral`: it takes exactly one job, removes its own registration and exits. So **zero
registered runners is the normal idle state**, and turning the variable on with nothing listening
queues the job against labels nobody is holding — it sits for 24 hours and *then* fails. Register
first (`tools/mac-runner-configure.sh`, credential on stdin, run from a machine that has `gh`;
there is deliberately no `gh` on the Mac), then flip the variable, one job at a time. The compute
is a dead heat, so all of this buys is the queue. State on 2026-10-16: variable `off`, nothing
registered, last job 2026-10-05. The standing-runner and launchd questions are #614.

## Localisation

Five locales: `en`, `fr-CA`, `fr-FR`, `es-419`, `es-ES`.

- **fr-CA and es-419 are hand-written. fr-FR and es-ES are derived** by
  `tools/gen_strings.py fr-fr es-es`. Edit the hand-written source and regenerate; **never
  hand-edit a derived catalogue.** Where the files live differs by platform on purpose (desktops:
  the neutral `es` is Latin American; phones: `es-419` is, and the neutral `es` is Spain).
  `docs/localisation.md` has the table.
- `docs/localisation-glossary.md` (French) and `docs/localisation-glossary-es.md` (Spanish) are
  binding. **Glossary merge conflicts are always resolved by keeping BOTH sides' rows**, in either
  file — picking one side has lost real content.
- Mark every new French string `FR-REVIEW #<issue>` and every new Spanish string
  `ES-REVIEW #<issue>`, in that platform's own idiom: an XML comment on Android, the `comment`
  field on iOS (**never** `stringUnit.state`, which parity tests read). On iOS both live in the
  key's one `comment` field; remove only your own sentence. Unmarked strings are invisible to the
  review that gates releases.
- France needs a non-breaking space before `; ? !`. **Spanish needs none, before anything,** and
  opens questions and exclamations with `¿ ¡`. Verify both **by code point** — U+00A0 and a plain
  space are visually identical, which is how a bug survived a full audit.

**The signature vocabulary rule, which has caused repeated rework.** Follow Adobe:

- **electronic signature** — what the user draws, types or photographs and places on a page.
  Not cryptographic, not verifiable, not legally binding. Never imply otherwise.
- **digital signature** / **digital ID** — the certificate-backed kind. We do not implement it;
  we only detect and warn about one already in a document.
- Never "encrypted" for either. In French never « chiffrement » in this context — two
  independent authors reached for « celle du chiffrement » and both were wrong. In Spanish the
  words are **firma electrónica**, **firma digital** and **ID digital**, and never *cifrado*,
  *cifrar* or *encriptado* for either kind.

## Testing

Corpus batteries in `tools/stress/`: structure, markdown, pages, redaction. Gates are
F1 ≥ 0.998, order τ ≥ 0.9, zero crashes, zero hangs, zero out-of-contract refusals. Runs are
recorded in `TESTING.md` — add yours rather than replacing.

Five corpora: `~/pdf-test` (private), `~/pdf-public`, `~/pdf-test-ca`, `~/pdf-test-un`, and
`~/pdf-test-vendor` (28 third-party CNC manuals, internal test use only, never committed). Staged
documents are read-only by convention. Exclusions are recorded in
`EXCLUDED-FROM-THIS-CORPUS.tsv` with a stated reason, and every battery prints them by name.

**When a decision turns on a duration, measure the duration.** This has gone wrong twice in one
week, expensively. A test fixture was sized for a write "assumed to take real wall time" and
measured 373 ms, so the test asserted a Stop button for work already finished. A toolbar flicker
was designed around as visible and measures 7 ms against a 16.7 ms frame. Both traded a real
property away for a cost that did not exist.

The sibling error: **checking that an API is used nearby in the same style is not the same as
checking that a specific argument combination is a real overload.**

## Issues and commits

- Milestones are **Dave's alone**. Never create one, never move an issue between them. Deferred
  work is filed **unmilestoned**. The one exception: close a release milestone yourself once the
  release is live everywhere and every issue in it is closed (Dave, 2026-10-25).
- **A request to file an issue is not a request to implement it.** Research and measure to make
  the issue accurate; do not branch, build or open a PR unless asked.
- **Record each of Dave's decisions as a timestamped comment on every issue it affects**, with his
  reasons and what it supersedes. The chat is not the record.
- A label that does not exist makes `gh issue create` fail. Run `gh label list` first.
- **The repo is kept always ready to release** (Dave, 2026-10-21). `tools/release-readiness.sh` lists what
  stands between it and the next `docs/RELEASING.md` run; merge or delete your branch and worktree,
  and fix whatever it flags that you caused. `--machines` and `--stores` are opt-in.
- Write closing comments for someone reading in six months who will not open the PR: what was
  verified, where, and what remains elsewhere.
- **A secrets hook blocks some shell text** on words like `credentials`, `process` and `history`,
  and blocks any command whose *output* could carry a secret — `ps aux`, `env`, `docker inspect`.
  These are false positives on prose, not errors to fight: write bodies to a file with the Write
  tool and pass `--body-file`. To inspect processes use `ps -eo pid,etime,comm` or `pgrep`
  without `-a`. Never pass a secret in argv.

End commit messages with the attribution lines the session gives you, and PR descriptions with
the generated-with footer.

## Report honestly

The thing most valued here is an accurate account. Say what you verified and how, say what you
did not, and say when the issue's own theory was wrong — it usually is. Of the diagnoses made in
one recent day, the stated theory was wrong in nearly every case, and what settled each one was
measuring something rather than reasoning about it. A refusal to close an issue, with evidence,
is worth more than three closures where one was a stretch.
