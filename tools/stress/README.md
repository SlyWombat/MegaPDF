# Corpus stress harness

Drives `MegaPDF.Core` the way the apps do over every PDF under a directory:
open, size pass, render every page at the viewport scale plus the interaction
regions, whole-document search for a list of terms, zoom extremes, save and
reopen, shrink-candidate decode. One worker process per slot, so a native crash
or hang inside PDFium costs one file, not the run. Written for #92; the first
run's numbers and the issues it produced are recorded there.

    MegaPDF.Stress run --root <dir> --out <private-dir> [--workers 4] [--scale 1.5]
        [--extra-root <dir>[,<dir>]] [--tmp <dir>]
    python3 tools/stress/report.py <run-dir> [<run-dir>] --md report.md
    python3 tools/stress/reference_check.py <run-dir> <corpus-root>

## Large files

A run drives each document from a copy on local disk, so `open_ms` measures parsing
rather than the network. That copy is streamed and the document is opened from its
file (`megapdf_open_file`, #147/#148), read on demand, exactly as the apps open one:
nothing here holds a document's bytes, so a file above the ~2 GB ceiling of a .NET
array is an ordinary file to the harness and the memory figures are the engine's
rather than the harness's own (#157).

`--extra-root` adds the generated large set (`tools/gen_large_fixtures.py`) to a run
alongside the corpus — `--extra-root ~/megapdf-large` on Linux and the Mac,
`--extra-root D:\megapdf-large` on Windows. Those files are listed after the corpus
and by absolute path, so `--limit` trims the corpus without trimming them away.

`--tmp` says where the local copy goes. It is the size of the document, so point it
at a real disk for a run with large files in it: the default on Linux is `/tmp`,
which on several distributions is a tmpfs sized at half of RAM, and parking 2.5 GB
there is 2.5 GB of memory (#193).

The scroll and zoom phases fit every render through `RenderLimits`, exactly as both
viewers do (#93), and the report names the pages that came back capped. Asking the
engine for the natural size of a 19,200 px poster is a request it refuses and no app
ever makes, and that refusal used to come back as a scroll failure on the three widest
fixtures in every run (#209) — the pages most worth exercising were the ones never
rendered. The refusal itself has its own test in `PdfiumEngineTests`.

The report's memory section gives `ws_peak_doc`, the peak working set sampled over
one document. The worker-process figures beside it (`ws_peak`) never fall, so after
one large file they describe that file for the rest of the run; the per-document one
is what compares with an app opening the same document.

`--phases` also accepts `edit` (not in the default set, because it changes the
document): it retypes the first text line of page 1 through the tiered body-text
edit, saves, reopens and checks the new text reads back (#112). The report counts
edits tried, edits that needed a substituted font, edits the engine declined
because PDFium would have disturbed the page's layout (#118; counted as skipped,
not failed), and failures.

`--phases edits` (#127) runs an edit battery instead of one retype: up to nine lines
sampled from the first, middle and last pages, each edited from a fresh copy of the
document through the app's own `LineEditOperation` / `DeleteLineOperation`. The kinds
rotate: the same text, longer, one word, digits and a date, accented, CJK (which must
be refused) and deleting the line. Each item records the guard's verdict, the outcome,
whether the edit reads back after save and reopen, and how far any other line on the
page moved. Kinds, positions and numbers only; no document text.

Protected documents (#131) are their own outcome, never a failure: `encrypted` when a
password is needed, `unsupported-security` when the document uses a security handler
PDFium cannot open. To exercise protected documents instead of only counting them,
point `MEGAPDF_STRESS_UNLOCK_LIST` at a private file with one line per document: its
path relative to `--root`, a tab, then its password. Workers inherit the variable from
`run`; a document opened that way records `"unlocked": true` and goes through every
phase. Nothing from the list is logged or reported. The side-by-side table counts
protected, unlocked and unsupported documents.

One-file diagnostics: `find`, `open-bench`, `inspect`, `flags-bench`.

`dump-text --files a.pdf,b.pdf` prints every page's text runs and visual lines in
the format `core/tests/core_tests.cpp` compares against
(`core/tests/expected/text_runs.txt`). That file is the desktop engine's answer
captured before #106 moved the contract into the shared core; regenerate it only
when the contract is meant to change, from the generated fixtures plus the
micro:bit schematic, on Windows (the fixtures use non-embedded fonts, so glyph
boxes and family names are the Windows substitutes').

Everything written to `--out` contains file names and stays private (the corpus is
the owner's own documents). The report prints indices and numbers only.

## Page tools battery (#174, #567)

`pages-battery.sh <megapdf-cli> <corpus> <out-dir> [--limit N] [--jobs N]` drives the
shipped `megapdf-cli pages` command over every document, one process per operation:
rotate every page, delete page 1, move the last page to the front, extract the first and
last pages, append a blank page sized like the last one, and two imports -- every page of
the document into a fresh copy of itself, and every page of a second document (the one
standing half the corpus's length further along the same sorted listing, wrapping around --
one pairing per document, not a full pairwise sweep). Each output is checked by `qpdf
--check` and for the page count expected, then deleted. The gate is 0 crashes, 0 hangs, 0
qpdf failures, 0 page-count mismatches and no refusal but the two contract 10 documents (a
restricted document, and a copy of pages whose form fields sit in a `/Parent` hierarchy --
reachable from extract on an older PDFium, and from import's own field-name collision check
on this one; see the script's own header comment). The log keys each document by a hash of
its path; the summary is counts and timings only, plus, for the cross-document import, the
other document's own page count (a number, never its path).

Every call has 300 s (`TIMEOUT`); a qpdf call on a large file has 3 s per MB when that is more
(`QPDF_SEC_PER_MB`, #868). A timeout fails the run, except on the first check of the input, which is
counted on its own and never taken for damage.

## The shared engine core

Since #38 the desktop engine forwards contracts to `core/` (ADR-003), so a run
exercises the shared core on 4,337 real documents through the `IPdfEngine`
adapter with no changes here. As more contracts migrate (#105–#112) the same run
covers them; a before/after comparison is `report.py <old-run> <new-run>`, whose
side-by-side section lists any document whose outcome, page count or hit count
changed.
