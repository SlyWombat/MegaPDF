# MegaPDF — Software Design Document

| | |
|---|---|
| **Document version** | 1.2 |
| **Date** | 2026-08-12 |
| **Status** | Open questions resolved (Appendix B); ready for planning |
| **Product** | MegaPDF — a lightweight PDF editor for Windows 11 |

---

## 1. Executive Summary & Product Vision

### 1.1 The problem

Administrative professionals handle PDFs all day: forms to fill, boxes to check, documents to sign and send back. The dominant tool for this work, Adobe Acrobat, is engineered for print professionals and legal departments — it front-loads hundreds of features the typical office user never touches, hides the four operations they perform daily behind ribbons and panels, and carries a subscription price and install footprint to match.

The result is a familiar office scene: a two-minute task ("check these three boxes, sign, save") turns into ten minutes of hunting through menus, or worse, a print-sign-scan cycle.

### 1.2 The product

**MegaPDF** is a native Windows 11 desktop application that does four things exceptionally well and deliberately nothing else:

1. **Edit text** — click any text in the document and type, like editing a Word file.
2. **Check boxes** — click an empty square and it becomes a checked box.
3. **Apply signatures** — keep a small personal library of signature images; drag one onto the page.
4. **Save** — Save overwrites, Save As creates a copy. No export wizards, no "flatten" dialogs.

MegaPDF is **free and open source** (Apache-2.0). There is no monetization: no subscription, no upsell, no account. This is both a product stance (the persona's core frustration with Acrobat is being sold to) and a technical constraint — every dependency must be license-compatible with a permissive open-source release (§4.3).

### 1.3 Product principles

These principles override feature requests. Every design decision in this document traces back to one of them.

- **P1 — Zero learning curve.** A first-time user must complete a fill-check-sign-save task with no training, no tutorial, and no documentation. If a feature needs explaining, the design is wrong.
- **P2 — The document is the interface.** Users interact with the page itself (click text, click boxes, drop signatures), not with tool palettes that change what a click means.
- **P3 — Never lose work, never surprise.** Every destructive or irreversible action is either undoable or explicitly confirmed. Save behaves exactly like Save in every other Windows application.
- **P4 — Small and fast.** Sub-2-second cold start on mid-range hardware, installer under 60 MB, idle memory under 200 MB for typical documents.
- **P5 — It looks like Windows 11.** Fluent Design throughout — Mica material, rounded corners, Segoe UI Variable, system light/dark theme. The app should feel like it shipped with the OS.

### 1.4 Explicit non-goals (v1)

Stating what MegaPDF will *not* do is as important as what it will. Out of scope for v1:

- PDF creation from scratch, ~~page assembly/reordering, merging/splitting~~ *(scope amendment, 2026-09-27 — page tools are in scope; see §3.10 and #174)*
- OCR of scanned documents
- **Digital signatures** — the cryptographic kind, made with a **digital ID** (a certificate and private key). MegaPDF places an **electronic signature**: an image of a name, which is what the target user means by "signing". The feature keeps that friendly naming, and the two senses are kept apart in every string: see `docs/localisation-glossary.md`, "Signatures: two different things" (#602). MegaPDF does detect a document's existing digital signature and warns before a save invalidates it (§3.4, #481) — detecting one is not signing one, and that warning is the only place the words *digital signature* belong.
- ~~Redaction~~, commenting/review workflows, form *authoring* *(scope amendment, 2026-09-17 — redaction is in scope for 2.0 and implemented on every platform; see §3.8 and #173. It was a non-goal because MegaPDF only ever covered content, and a cover mistaken for a removal is worse than no feature at all; §3.8 exists because the engine can now really remove it.)*
- Cloud storage integration beyond what the Windows file picker already provides (OneDrive etc. work transparently through the file system)
- macOS/Linux desktop versions
- ~~mobile versions~~ *(scope amendment, 2026-08-08 — mobile is now in scope with a reduced feature set; see §6)*
- A reading mode that edits, exports, prints, or reformats the document beyond looking at it *(scope amendment, 2026-09-29 — reading mode (chrome-free view and page-colour/zoom preferences) is in scope and shipped on all four platforms as F10; see §3.11 and #168. It adds no editing surface of its own: reflow, the one tier that would touch how the document's text is laid out, remains unshipped.)*

---

## 2. User Persona & UI/UX Philosophy

### 2.1 Primary persona: "Pat, the office administrator"

| Attribute | Detail |
|---|---|
| Role | Secretary / administrative assistant at a small-to-mid-size business |
| Age / tech comfort | 30–65; fluent in Outlook, Word, Excel; does **not** self-identify as "technical" |
| PDF tasks | Fills intake forms, checks boxes on agreements, applies the boss's (and her own) signature, fixes a typo in a date or name, saves and emails back |
| Frequency | 5–20 PDFs per day |
| Current pain | Acrobat's mode-switching ("Edit PDF" vs "Fill & Sign" vs "Comment"), accidental subscription upsells, slow launch, fear of "breaking" the document |
| Success metric | "I opened it, fixed it, saved it, and nothing weird happened." |

**Anti-persona:** graphic designers, prepress operators, legal e-discovery teams. If a design choice would please them at Pat's expense, we choose Pat.

### 2.2 UI/UX philosophy

**One window, one mode.** MegaPDF has no editing "modes." The cursor communicates capability contextually: hovering text shows a text-edit cursor, hovering a checkbox shows a pointer with a check hint, empty page areas show the default arrow. What you click determines what happens — the user never has to declare intent in advance (P2).

**Command surface: a single slim toolbar.** No ribbon, no menu bar, no dockable panels. The toolbar contains, left to right:

```
┌────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────┐
│  [Open] [Save] [Save As] [Shrink] [Print]   |   [Undo] [Redo]   |   [✒ Signatures] [Whiteout] [Add text]   |   [Find]  │
│                                                                                       [ − 100% + ]  [Page 3 of 12]  ⚙  │
└────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────┘
```

- Twelve primary controls total. Every control is labeled with **icon + text** (icons alone fail discoverability for this persona).
- `⚙` opens a minimal settings flyout (theme, default zoom, "reopen last file" toggle). Settings that most users never need do not earn toolbar space.
- The zoom and page indicators live at the right edge, matching Edge's built-in PDF viewer — a UI Pat already knows.

**Discoverability mechanics:**

- **First-run empty state:** a friendly drop zone — "Drag a PDF here, or click Open" — plus a recent-files list on subsequent launches. No feature tours or first-run wizards. The only launch chrome is the branded splash screen, shown for a few seconds while the app initializes (stakeholder decision, 2026-07-08).
- **Hover affordances:** editable text regions get a faint dotted underline on hover; checkboxes get a light accent-color glow. The document itself teaches the user what is clickable (P1, P2).
- **Plain-language everywhere.** "Save a copy…" not "Export." "Your signatures" not "Stamp library." Error messages say what happened and what to do next, never show error codes as the primary content.

**Forgiveness mechanics (P3):**

- Unlimited undo/redo within a session (`Ctrl+Z` / `Ctrl+Y`), covering text edits, checkbox toggles, and signature placement/removal.
- Unsaved-changes indicator: a dot on the Save button and in the title bar (`● contract.pdf`), matching Word/VS Code convention.
- Closing with unsaved changes prompts with the standard Windows three-button dialog: **Save / Don't Save / Cancel**.
- Autosaved session recovery: if the app or OS crashes, the next launch offers to restore unsaved changes.

**Accessibility (required, not optional):**

- Full keyboard operability: `Tab` traverses interactive PDF elements (text regions, checkboxes); `Enter`/`Space` activates; arrow keys nudge a selected signature.
- UI Automation exposure for all controls and document interaction targets (Narrator-compatible).
- Respects system text scaling, high-contrast themes, and reduced-motion settings.
- All hit targets ≥ 40×40 epx per Windows 11 guidance.

---

## 3. Core Feature Specifications

### 3.1 F1 — Simple Text Edits

**User story:** *"There's a typo in the client's name. I click the name, fix it, and save."*

#### Behavior

1. Hovering over text renders a subtle dotted underline beneath the hovered text line (150 ms fade-in, so normal reading isn't visually noisy).
2. A single click places a caret inside the text run and draws a light rounded-rectangle boundary around the editable region (the text line, extended to the paragraph block where the engine can detect it).
3. The user types. Text reflows within the region's original bounding box. Font family, size, and color are inherited from the clicked run — **no formatting UI appears.** This is deliberate (P1): Pat is fixing content, not designing documents.
4. Clicking anywhere outside the region, or pressing `Esc`, commits the edit. `Ctrl+Z` reverts it.

There is deliberately **no formatting toolbar** in v1 — not even a floating one. Inherited formatting covers the "fix a typo / change a date" job completely, and every control we add is a control Pat has to ignore.

#### The two kinds of "text" — handled invisibly

PDFs contain two very different kinds of editable text, and MegaPDF must hide the distinction:

| Case | Detection | Editing strategy |
|---|---|---|
| **AcroForm text field** (a real fillable form) | Field annotation under the click point | Activate the field's native editing; value stored in the form dictionary. This is the easy, reliable path and covers most of Pat's documents. |
| **Body text** (content-stream text) | Text run under the click point | In-place content-stream edit (below). |

For body text, the editing strategy is tiered by font availability:

1. **Fully embedded font with needed glyphs** → edit the text run directly in the content stream; re-layout the affected line(s).
2. **Subset-embedded font missing needed glyphs** → substitute the closest available system font *for the entire edited run* (never mid-word), matching metrics as closely as possible. A one-line, non-modal notification appears: *"This document's font isn't available, so a similar one was used."* — dismissible, never blocking.
3. **Non-extractable / rasterized text (scanned page)** → the click does nothing silently harmful. Instead, a small inline hint appears: *"This text is part of a scanned image and can't be edited."* v1 offers no workaround (OCR is a non-goal); honesty beats a broken feature.

#### Acceptance criteria

- Clicking a form field and typing a value works on 100% of standard AcroForm documents.
- A single-word replacement in embedded-font body text produces no visible layout shift elsewhere on the page.
- Undo restores byte-identical prior state of the affected object.
- Edit latency (click → caret visible) < 150 ms on the reference machine.

### 3.2 F2 — Checkbox Toggling

**User story:** *"The agreement has six checkboxes. I click each one; a check appears. Clicking again removes it."*

#### Behavior

A single click toggles. No tool selection, no stamp-picking dialog. Hover shows a light accent glow plus a ghost preview of the current mark style so the user knows before clicking what will happen.

#### The two kinds of "checkbox" — handled invisibly

| Case | Detection | Toggle strategy |
|---|---|---|
| **AcroForm checkbox / radio field** | Widget annotation under the click | Toggle the field value (`/Off` ↔ its "on" state); the field's own appearance stream renders the check. Radio-group semantics respected (checking one unchecks siblings). |
| **Drawn square** (a rectangle in the content stream or a ☐ glyph — extremely common in real-world forms) | Heuristic detector: small (6–24 pt) axis-aligned stroked square, or box-drawing/ballot glyph, within a tolerance of the click point | Place a vector checkmark **annotation** (stamp) sized to ~80% of the detected square, centered. Clicking the mark again removes the annotation. |

The heuristic detector for drawn squares is a differentiating feature — competitors force the user into a "stamp tool" for these. Detection runs lazily on the visible page and caches results per page.

**Miss behavior:** if the user clicks something that is neither text nor a detectable box, nothing happens — no error dialog. If the user clicks *near* a detected box (within 12 epx), the click snaps to it.

**Style:** the default mark is a clean vector **✗** in near-black. Settings offers a single "Mark style" picker with a small curated set — ✗, ✓, and regional variants (e.g., the filled square ■ used in some locales) — nothing more. One picker, one global choice applied to all toggles; offering per-click style galleries or color/weight options would violate P1.

#### Acceptance criteria

- AcroForm checkboxes toggle correctly, including radio groups and checkboxes with custom "on" state names.
- Detector achieves ≥ 95% hit rate on a curated corpus of ~200 real-world flat forms drawn from our internal document set (§5.6), with < 1% false-positive rate (measured: clicks on non-checkbox squares like table cells must not place marks — minimum-size and context heuristics apply).
- Toggle round-trip (check then uncheck then save) leaves the document byte-equivalent to the original except metadata.

### 3.3 F3 — Signature Management

**User story:** *"I keep my signature, my initials, and my boss's signature on file. I drag the right one onto the line, nudge it into place, and save."*

**What this feature is, in the industry's words (#602).** It places an
**electronic signature** — a picture of a name. It is not a **digital
signature**, which is cryptographic and needs a **digital ID**; that is a
non-goal (§1.4), and the only place MegaPDF says *digital signature* is the
warning before a save invalidates a document's own one (§3.4, #481). The
feature keeps its friendly naming in the interface — Signatures, Sign, your
signatures — and no string around it may suggest that placing one makes the
document verifiable, tamper-evident, certified, legally binding or secure.
`docs/localisation-glossary.md`, "Signatures: two different things", is the
rule in full, with both French variants.

#### The signature library

- Opened from the **✒ Signatures** toolbar button; renders as a Fluent flyout panel (not a modal dialog) anchored to the button, showing signature thumbnails in a vertical list.
- **Adding a signature**, via an "Add signature" button in the flyout, offers exactly three paths:
  1. **Type it** — the user types their name; it renders in a script-style font. (Fastest path; good enough for many workflows.)
  2. **Draw it** — freehand canvas (mouse, touch, or pen; pen pressure supported on Surface hardware). Stroke smoothing applied.
  3. **Import an image** — PNG/JPG file. MegaPDF automatically trims whitespace margins and offers one-click **"Remove white background"** (luminance threshold → alpha), because scanned signature images on white paper are the norm.
- Each library entry has a user-supplied name ("Dave", "Dave – initials", "M. Johnson"). Rename and delete via right-click context menu / `…` button.
- **Storage:** signatures are stored per-user in `%LOCALAPPDATA%\MegaPDF\Signatures\` as PNG (with alpha) plus a small JSON index. They are **never** embedded in application settings or roamed to any server — a signature is sensitive personal data, and local-only storage is both the simple and the safe choice. Library capacity: soft limit of 20 (covers the persona; prevents the library from becoming an unmanaged image dump).

#### Placing a signature

- **Drag and drop:** drag a thumbnail from the flyout onto the page. A live ghost preview follows the cursor; drop places it.
- **Click to stamp:** single-click a thumbnail → the cursor becomes the signature ghost → click on the page to place. (Two interaction idioms, one result; whichever the user tries first works — P1.)
- Once placed, the signature is a selected object with standard Windows selection chrome: four corner handles for **proportional-only** resize (no distortion possible), body drag to move, `Delete` key or an ✕ chip to remove, arrow keys to nudge 1 pt (`Shift+arrows` = 10 pt).
- Default placement size: 180 pt wide (a typical signature-line width), preserving aspect ratio.
- Internally the placed signature is a **stamp annotation** containing the image with alpha. It remains movable/deletable across sessions until the user chooses **"Flatten on save"** — an off-by-default setting; the default preserves editability, honoring P3. (Most recipients cannot tell the difference; flattening exists for workflows that demand it.)

#### Acceptance criteria

- Library CRUD (add via all three paths, rename, delete) with thumbnails rendering < 100 ms.
- Drag-and-drop and click-to-stamp both place a correctly sized, alpha-transparent signature.
- A placed signature reopened in Adobe Acrobat and Edge renders identically (annotation compatibility check).
- Background removal produces clean alpha on a standard scanned-signature test set.

### 3.4 F4 — File Management (Save / Save As)

**User story:** *"Ctrl+S. Done. Or 'Save As' when I need to keep the original."*

#### Behavior

| Action | Trigger | Result |
|---|---|---|
| **Open** | Toolbar, `Ctrl+O`, drag-drop onto window, double-click .pdf (file association), recent-files list | Loads document; restores last scroll position for recently opened files |
| **Save** | Toolbar, `Ctrl+S` | Overwrites the current file in place |
| **Save As** | Toolbar, `Ctrl+Shift+S` | Standard Windows file picker; suggested name `originalname - edited.pdf`; the newly saved file becomes the active document |

#### Engineering requirements

- **Atomic writes.** Save writes to a temp file in the same directory, fsyncs, then replaces the original via `ReplaceFile` (which preserves ACLs, alternate data streams, and creates the optional backup). A crash or full disk mid-save must never corrupt or truncate the user's original (P3).
- **Save is a full rewrite.** PDFium's incremental mode was tried and measured on the 4,337-file corpus (#97, 2026-09-13): its writer appends every loaded object rather than only changed ones, and since the viewer loads every page at open the result was a doubled file (p50 1.97×) instead of a small appendix. `FPDF_SaveAsCopy` with the default flags it is; the atomic-replace protocol applies regardless.
- **Locked/readonly handling:** if the target is read-only, locked by another process, or on unavailable media, Save transparently degrades to the Save As flow with a plain-language explanation: *"This file can't be overwritten (it may be open in another program). Save a copy instead?"*
- **OneDrive/network paths** work through normal file APIs; MegaPDF performs no special cloud sync logic. (Note: per the atomic-replace protocol, OneDrive sees a single file update — no partial-state uploads.)
- **Crash recovery:** a session journal in `%LOCALAPPDATA%\MegaPDF\Recovery\` records unsaved edit operations; on next launch after an unclean exit, the user is offered a one-click restore.
- Preserves document properties MegaPDF doesn't understand: unknown annotations, XMP metadata, attachments, and tagged-PDF structure pass through untouched on save.

#### Acceptance criteria

- Kill-process test at any point during save leaves the original file intact and readable.
- Save of a 500-page document completes < 3 s (incremental path).
- Round-trip (open → no edits → save) preserves all document content and metadata except modification date.

### 3.5 F5 — Printing *(scope amendment, added in 1.4 — 2026-07-09)*

**User story:** *"Ctrl+P, pick my printer, print. Like every other Windows app."*

Printing was originally out of scope; tester demand promoted it. The scope stays
deliberately minimal (P1):

- **Ctrl+P** or the toolbar Print button opens the **standard Windows print dialog**
  with a live preview — printer choice, copies, and page ranges come from the system
  dialog. MegaPDF adds **no print-options UI of its own.**
- Pages print at 150 DPI raster (crisp for documents; matches the email-quality bar
  used elsewhere), scaled uniformly to the paper.
- What you see is what prints: the current in-memory document, including unsaved
  edits, marks, whiteouts, and signatures.

**Acceptance:** print the persona's filled form to Microsoft Print to PDF; output
matches the on-screen document page-for-page.

### 3.6 F6 — Find in Document *(scope amendment — 2026-08-12)*

**User story:** *"The agreement is forty pages and I need the paragraph about the deposit. I type 'deposit', and it takes me to each one."*

Search was not in the SDD; it sat on the roadmap as the most-expected missing basic (#7) and was promoted by demand (issue #26). It is the first capability to land on **all three platforms at once** — Windows, iOS, and Android — and the first addition to mobile beyond the fill-check-sign scope of §6.1. Read-only by nature, it touches nothing the save path cares about.

The scope is deliberately the minimum that does the job (P1): one text field, a match counter, previous/next, and a close.

#### Behavior

1. **Opening.** Windows: the toolbar's **Find** button or `Ctrl+F` reveals a compact Edge-style find bar overlaid at the top-right of the document (both entry points do the same thing, and using either again refocuses the field and selects its contents rather than toggling the bar shut — the bar's ✕ and `Esc` close it). The button is disabled until a document is open. iOS: a magnifier button in the viewer toolbar opens a search bar. Android: a search icon in the viewer top bar swaps it for a search field.
2. **Matching is case-insensitive literal substring** — the query is passed to PDFium's `FPDFText_FindStart` with **flags `0`**, which is the only mode offered. There is no regex, no whole-word toggle, no match-case toggle, and no options UI to hide any of them behind. An empty query returns nothing; the query is otherwise not trimmed or normalized.
3. **Scope is the whole document.** The engine surface is deliberately per-page (`PdfiumPage.FindText`, `PdfPage.search`, `PdfEngine.search(_:pageIndex:term:)`), returning each match's bounding rectangles in page space; the document-wide sweep is a loop in the view-model layer, which concatenates the per-page results into one document-ordered list. A match that wraps a line, or that spans several text objects, is one match with several rects.
4. **As-you-type, with a 250 ms debounce** on every platform, so a fast typist triggers one sweep rather than one per keystroke. The sweep runs off the UI thread (Windows `Task.Run`; iOS an actor-isolated `Task`; Android the engine's dedicated PDFium dispatcher) and is cancelled by the next keystroke, by closing the search, and by opening a different document — matches never outlive the document they came from.
5. **The counter reads `N of M`** — a flat index across the document, not a page reference — and reads **`No results`** when the query matched nothing. It is blank while the query is empty. On Windows the counter is a polite UIA live region, so Narrator announces the count without interrupting typing.
6. **Previous/next cycle with wraparound**, across page boundaries and around the ends of the document, and the view follows the current match: Windows scrolls (animated) to sit the match about a third down the viewport, iOS centres the match's page, and Android scrolls to the page only when it isn't already visible. A completed search selects the first match automatically. Windows binds `Enter` / `Shift+Enter` to next/previous **while focus is inside the find bar**; iOS's return key advances to the next match; Android has no keyboard binding.
7. **Every match on a visible page is highlighted, and the current one is distinct.** Windows and iOS tint with the system accent colour — a heavier fill for the current match plus an outline the others don't get; Android distinguishes by hue instead (translucent blue for matches, translucent amber for the current one). Highlights are drawn as a non-interactive overlay above the page bitmap, so they never intercept a click meant for the text, a checkbox, or a signature beneath them.
8. **Closing clears.** Windows `Esc` or the ✕ closes the bar, empties the field, and discards matches and highlights; Android's system **Back** closes search before it closes the document; iOS has a Done button. Reopening always starts fresh — a stale count is a surprise, and surprise is a P3 violation.

#### Edge cases

- **Scanned or photographed pages have no text layer**, so they contribute no matches — silently, with no warning and no distinct empty state. This is the same honesty position as F1's non-editable scanned text: no OCR is a non-goal (§1.4), and a search that quietly finds nothing on an image is better than one that pretends.
- **Password-protected documents** are handled at open time, not here; nothing in the search path consults permission or extraction bits, so once a document is open, search behaves identically whether or not it was encrypted.
- **Results are not progressive.** The counter and highlights appear only when the whole sweep finishes; there is no cap on pages scanned or matches returned. On a very large document this is visible as a pause rather than a filling-in list.
- **A whitespace-only query is legal** and matches spaces throughout the document — a consequence of not normalizing the query, not a designed feature.
- Windows keeps the previous query's highlights and count on screen during the debounce and sweep; iOS and Android clear theirs first. The end state is identical on all three.

#### Acceptance criteria

- A lower-case query matches mixed-case text, and vice versa, on every platform (parity is verified against the shared `tests/` fixtures — §6.2).
- A match that spans two text objects on the same line is reported once, with a plausible non-degenerate rect straddling the text baseline.
- An empty query and a query with no matches both return an empty result set rather than an error.
- Next from the last match wraps to the first, and previous from the first wraps to the last, including when those matches are on different pages.
- Closing search leaves no highlight and no count behind, and a search started before opening a second document never applies its matches to that document.

---

### 3.8 F7 — Redact *(scope amendment — 2026-09-17, #173)*

**User story:** *"I have to email the lease with the tenant's number taken out. Not covered — taken out. If I white it out and they can still copy it, I have sent it."*

Whiteout covers; it has never removed anything. `megapdf_add_whiteout` appends a white
filled path over the page, and the text, images and vector content under it stay in the
file, selectable, copyable, searchable and extractable in any other reader. That is the
classic redaction failure — court filings, government releases — and until 2.0 MegaPDF
made it easy to commit. Acrobat charges for the fix (Pro only) and still leaks when
someone skips Sanitize. Free, correct redaction is a strong reason to choose MegaPDF.

Redact and Whiteout both stay, and each says plainly what it is: **Redact removes.
Whiteout covers.**

#### Behavior

1. **The Redact tool** sits beside Whiteout on the desktop toolbars. On the phones it is a
   named row in the **⋯ menu** rather than an icon on the bottom bar (#328): it is not an
   everyday tool, and an icon nobody can name is not a place a destructive command belongs.
   Drag a box, or select text — a word, a line, a range — and the selection becomes marks.
   On a phone the drag uses the loupe the whiteout drag already uses.
2. **Marks are marks.** They are translucent with an outline, so the user can still read
   what they are about to remove; they are movable, removable and undoable (behaviour 7);
   and until the document is saved nothing has been removed. **A mark is never written to
   the file** — the core owns them (§6.2 contract 5), so a document saved with marks on it
   cannot carry them. That is the Acrobat failure made structurally impossible rather than
   left to a rule someone has to remember. A mark is not a *change* either: marking, moving
   a mark and taking one off leave the document clean — no unsaved flag, no journal entry,
   no re-render — because what the user sees change is the overlay (behaviour 7).
3. **On Save or Save As** a confirmation says *"Redaction permanently removes the marked
   content. This can't be undone after saving."* The default action is **Save as a copy**,
   offering `<name>-redacted.pdf`; overwrite is the second choice.
4. **After saving**, a short summary: *"3 areas redacted: 41 characters, 1 image, 2 form
   fields removed."*
5. **What it looks like:** a solid box, black by default, where the content was — a plain
   filled path, with no mark and no annotation left behind. Nothing in the saved file
   announces that a redaction happened, because the announcement is itself a disclosure.
6. **Permissions:** redaction changes the document, so it needs **modify** (ADR-004
   decision 2).
7. **Working with a mark.** One gesture is one undo step, however many marks it made: Undo
   after a drag takes back every rectangle that drag made, and Redo puts back exactly the
   rectangles the user saw rather than re-running the selection — the selection would be
   derived from the page as it is *now*, and the rectangles are what was actually marked.
   Selecting a mark — a tap on a phone, a click on a desktop — puts the same move / resize
   / remove chrome on it that a signature gets, except that a redaction area is a rectangle
   by nature, so its corner grip moves each side on its own. The selection's **✕** removes
   it, so do Delete and Backspace, **Remove mark** is the accessibility action on the mark
   itself, and **Clear all marks** (⋯ on the phones; the toolbar's More overflow and the Tools
   menu on the desktops) takes every mark on every page as one step, offered only while there is
   something to clear. Removal and clearing are edits, so Undo puts the marks back where
   they were. Marks belong to the document that made them: closing clears them, and the
   next document opens with none (ADR-005 decision 1).
   *All four platforms as of 2.1 — ADR-005 decision 4.*

#### What "removed" means

Nothing inside a redacted area can be recovered from the saved file by any tool. Text:
every glyph whose box intersects the area leaves the content stream — not hidden, clipped,
recoloured or covered — with the hidden copies drawn under it (#136). A run only partly
covered is rewritten so the glyphs outside keep their exact positions. Images: the pixels
inside the area are overwritten in the image data and re-encoded, whatever the image was
(JPEG, Flate, JBIG2, CCITT, inline, soft-masked), and a shared image is copied first so
other pages are untouched. Vector paths and shadings inside the area are removed, and ones
crossing its edge are clipped to it. Form XObjects are recursed into, and a shared one is
copied first. Annotations and form fields reaching into the area go whole, with their
appearance streams and values. The save is a full rewrite and the orphaned objects are not
written. Metadata, outline entries, structure-tree `ActualText`/`Alt` and page labels
carrying the removed text go too, and neither the undo history nor the recovery journal
(#145) keeps the removed content after the save.

**It fails closed.** If anything intersecting an area cannot be removed safely — a Type 3
font the rewriter cannot take apart, a shared resource that cannot be copied — apply
refuses, names the page and the reason, and changes nothing. It never saves a
half-redacted file silently. ADR-005 records why that is the trade and not a limitation.

#### Acceptance criteria

- After applying and saving, the removed strings are not found by PDFium's text
  extraction, in any stream decompressed by `qpdf --qdf --decode-level=all`, in the raw
  bytes as ASCII, UTF-16 or PDF hex digits, or in `/Info`, XMP, the outline or any
  annotation (`tools/leakcheck`).
- The pixels inside a redacted area are the redaction colour; outside the area, and
  outside whatever a straddling glyph took with it, the page renders as it did.
- A partly covered run keeps every surviving glyph within 0.05 pt of where it was.
- An apply that refuses leaves the document exactly as it was, with the marks still on it.
- A document saved with unapplied marks carries no trace of them.
- A mark is recoverable: Undo after marking takes it off, Undo after a removal puts it
  back where it was, and Clear all marks is one undo step for every mark it cleared.
- Marks do not outlive the document: closing with marks on it asks nothing — a mark is not
  a change, so there is nothing to save — and the next document opens with none on it.
- Whiteout's tooltip and first-use hint say it covers and does not remove, and point at
  Redact, in en, fr-CA and fr.

---

### 3.9 F8 — Text out *(scope amendment — 2026-09-24, #142, #353)*

**User story:** *"I need the words out of this PDF, in the order a person reads them, so
another tool — a script, a search index, a diff, an LLM prompt — can use them. I don't want
a screenshot of the page, and I don't want Ctrl+A jumbling two columns into one paragraph."*

This is not Pat's story. §1.4 scopes MegaPDF to four things Pat does by hand on her own
document; F8 is read-only infrastructure for someone who already has the document and wants
its content somewhere else, the same relationship `tools/stress` has to the corpus. It does
not reopen §1.4's non-goals: **no OCR** (a scanned page still has no text layer, and F8 says
so — one `PAGE_IMAGE` block, never a guess); **no untagged-table extraction in v1** (the
cells come out as text but not as a table: with up to three column gaps the columns are read
one after the other, and only a page with more gaps than that falls back to row-by-row order;
a tagged table does give real rows, and `--format layout` keeps rows together, #882); **no image-file output**
(a figure's bounds and object index are enough to render it through the existing image
contract, but writing files is deferred). MegaPDF still does not create, assemble, merge or
split PDFs (§1.4) — F8 only reads one that is already open.

**Scanned pages in an app's export (#683).** An app may offer to read the scanned pages with the
device's own text recognition before it writes the Markdown. What was read is quoted under a note
that says so, and never enters contract 9: the block stays `PAGE_IMAGE`. The offer says how many
pages there are, and reading is its default. Declining gives the bytes the export always gave.
Stopping, or cancelling, writes nothing. A desktop with no recogniser (Linux, or Windows with no
text-recognition language) asks nothing and says the pages were not read. The desktops ask after
the file is chosen, because their pickers cannot hold a control. The phones ask before the picker
opens, in a sheet with a switch, so that everything which can be stopped or fail is done before
the destination is opened. Pages that Find has already read are not read again. Windows, the
Mac, Android and iOS all do this; Linux has no recogniser.

**Phased delivery (design: the 2026-09-24 staged-design comment on #142).** F8 is one shared
core capability — document structure inference — consumed by two things in turn: a
plain-text/Markdown writer and the standalone `megapdf-cli extract` shell that puts them on
disk (#355–#357), and later #168's reflow reading view. This amendment covers the
capability as a whole; only the first phase, **contract 9** below, lands with it. The
writers, the CLI and the tagged-PDF path (structure trees, better answers on tagged files)
follow in the issues #142 tracks, with no change to this section.

#### Behavior (contract 9: `megapdf_structure_*`)

1. **Blocks, not lines.** The core reads a page range and returns a flat, ordered list of
   blocks: headings (levels 1–6), paragraphs, list items (with nesting depth and marker),
   figures, a page-image fallback for a page with no text, furniture (running headers,
   footers, page numbers — kept only on request) and form fields (from the existing AcroForm
   contract, placed in reading order with the page's text). A block's text is canonical:
   exactly the concatenation of its spans, word spacing, hyphen-joining and duplicate-copy
   removal already done, so no consumer re-joins it differently from another.
2. **Reading order survives columns.** A page is cut recursively into regions by whitespace
   gutters (design §1.2); each region is read top to bottom, and the regions themselves in
   the same order a person's eye would take them, not top-to-bottom-then-column-two. A page
   that is really a table or a form — more cuts than a column layout should need — falls back
   to row-by-row order with a lower confidence rather than guessing wrong with confidence.
3. **Nothing is silently dropped.** A page with no characters at all is one `PAGE_IMAGE`
   block; text the heuristic cannot classify (rotated, overlapping) still becomes a trailing
   paragraph on its page, at a lower confidence, rather than vanishing. Furniture is dropped
   by default and kept on request; nothing else is ever left out by default. **A picture is
   not text, but its absence is not nothing either** (#671): the writers describe a figure
   they cannot name — `[Image: 600 × 400 px, 10.6 × 7.1 cm]` — and a textless page's note
   says whether the page carries images or is genuinely blank, because an export a caller
   cannot distinguish from a failed one is the one way this bar can be met on paper and
   missed in practice. The structured form is `megapdf_block_image()`; writing the image
   files themselves stays deferred, as §F8's non-goals below have it.
4. **Confidence is the core's answer, not a guess left to the consumer.** Every page gets a
   0–100 score a caller can act on — #168 shows its reflow view only above a threshold chosen
   from the corpus census (#354); this amendment does not fix that threshold.
5. **Heuristic first, tagged later.** This phase infers structure from `FPDF_TEXTPAGE`
   characters alone (the same source `megapdf_search_page` reads, not the page-object text
   `megapdf_text_load` reads — see design §1 item 2 for why the two differ and why the choice
   matters for text a form XObject draws). A later phase adds the tagged-PDF path with a
   trust rule, and a page falls back to heuristics whenever the tree cannot be trusted; the
   two are never merged on one page.
6. **A bold or italic marker is written only where a Markdown reader takes it for one** (#842).
   White space at the edge of a styled run goes outside its markers, or is dropped at the edge
   of a line. A run whose markers would still not be read, such as `**(a)**text`, is written
   plain, because lost emphasis is better than asterisks that are not in the document.
7. **A list marker stays with its text** (#836). A line is otherwise split at a gap wider than
   2 em, because that is a column. After a marker that stands alone (`4.`, `iii)`, `•`) the gap
   may be up to 6 em, which covers a hanging indent. A lone `-` or `*` does not count, because a
   table uses them for an empty cell. Selecting and copying text follows the same rule.
8. **Markdown shows the numbers the document has** (#841). A lettered or roman item is a paragraph
   that starts with its own marker, `iii) text`: Markdown has no lettered lists, and an added `1.`
   is not in the document. A numbered or bulleted item is indented to its parent item's text, and
   not at all without a parent, because four spaces under no list are a code block (#904).
9. **A page number is known by its counting** (#837). The first or last line of three or more pages
   in a row, going up by one, is furniture wherever it sits on the page, tagged or not. Any other
   number stays.
10. **A sentence that runs over the page end is one paragraph** (#837), when the next page starts
    with a lower-case letter. Nothing is joined across something printed between the pages: a page
    marker, or the form feed that plain text has by default.
11. **A word split at a line end is one word** (#756, #728) when its second half starts with a
    lower-case Latin letter, accented ones included: `peque-/ña` is `pequeña`. Before a capital the
    hyphen stays, because `Saint-/Étienne` has one. The test is a fixed table up to U+017F, not the
    machine's locale, so every platform gives the same text.
12. **A signature block reads as text** (#843). A column of three or more lone `)` is its border, so
    it is furniture; one that closes a `(` on its row is text and stays. Selecting and copying still
    gives the brackets, because they are on the page. A line right under a row of underscores, or
    beside the border, is a signatory's name and not a heading, and neither is the row itself.
13. **`Black` and `Heavy` faces are bold** (#878), as `Bold` is, whatever weight the file declares.
    The word has to stand on its own in the font's name: `Arial-Black` is a weight, `Blackadder` is
    not. Text under a picture of the whole page, or not drawn at all, is a scan's recognised text; its
    font is a guess, so the name does not count there.
14. **`megapdf-cli extract --format layout` shows the page as it looks** (#882). Words on one baseline
    are one line, and what follows a gap of over 1 em stands at its own column, a column being the
    page's median character width. It is for tables without tags. Newspaper columns come out mixed
    line by line, so it is never the default, and no app offers it.

#### Acceptance criteria (this phase)

- `microbit-v2-schematic.pdf` (#98) reads column by column, not row-interleaved.
- `xobject-text.pdf`'s form-XObject text is present in its block; `doubled.pdf`'s second,
  hidden copies are not.
- Every term the search parity tests assert on the #98 schematic (4/6/2 hits for "the",
  page by page) is found the same number of times in that page's extracted text.
- Golden block files are byte-exact on ubuntu, macos and windows — the fixtures this phase
  adds embed their fonts precisely so that is possible (contrast `text_runs.txt`, whose
  base-14, non-embedded fixtures only regenerate exactly on the platform that captured them).
- A cancelled load returns promptly with nothing leaked; ASan proves the second half on the
  Linux CI leg.

The plain-text content-fidelity bar (every glyph search can find comes out exactly once) and
the Markdown acceptance line are a later phase's (#355, #357); this phase has no writer to
hold to them yet. The README's mention of a command line waits for the CLI itself (#356).

### 3.10 F9 — Page tools *(scope amendment — 2026-09-27, #174; engine half, then the Mac/Linux desktops, then iPhone and iPad)*

**User story:** *"This scan came in sideways. Take out the blank page. Put the signed pages
from the other file after page 3. Save pages 2–4 as their own file."*

Rotating, deleting, reordering, combining and splitting are the most common PDF tasks after
fill and sign, and the ones Acrobat moved behind its subscription (#174). This amendment
lifts §1.4's "page assembly/reordering, merging/splitting" non-goal. Decided by Dave,
2026-09-17; the engine half ships first, the page grid and its flows on the four platforms
follow in their own issues.

#### Behavior (contract 10: `megapdf_page_*`, `megapdf_pages_*`)

| Operation | Core call | What changes in the file |
|---|---|---|
| Rotate | `megapdf_page_rotate(doc, page, quarter_turns)` | the page's `/Rotate`; no content is rewritten, so nothing the #118 guard watches can move |
| Delete | `megapdf_page_delete(doc, page, &removed)` | the page leaves the page tree and its fields leave the AcroForm (PDFium patch 0028); a full save reaches neither, so the file shrinks |
| Undo a delete | `megapdf_page_restore(doc, removed, at)` | the page comes back from a copy the core kept, content, annotations and field values included |
| Reorder | `megapdf_page_move(doc, from, to)` | the page dictionary moves as it is: fields, annotations, everything |
| Blank page | `megapdf_page_insert_blank(doc, at, w, h)` | an empty page |
| Combine | `megapdf_pages_import(doc, other, password, pages, n, at, &imported)` | the other file's pages with the fonts, images and forms they draw, a shared resource copied once; a field whose top-level name clashes is renamed `name_2` first, so two fields never merge |
| Split | `megapdf_pages_extract(doc, pages, n, out_path, cancel)` | a new file, written whole to a sibling, read back, then renamed into place (§3.4's discipline); the document is untouched |

Every page index in the ABI is 0-based. A change needs the assemble or modify permission bit
(ADR-004); an extract needs copy. Open page handles follow their pages
(`megapdf_page_index`), and a handle on a deleted page answers -1 and still renders. The
core's own per-page state — redaction marks, layout verdicts, detached objects — follows
too; the apps renumber their own index-keyed caches.

**Undo and recovery.** Each operation has an inverse in the contract, so the apps' undo
stacks and recovery journals (§3.4) record page operations as they record every other
edit: the effective stream, front to back, each entry carrying the page index as the
document was numbered when it was made. A replay in order therefore lands on the right
pages with no index rewriting. In the session, the undo of a delete puts back exactly what
was deleted, from the copy the core holds; a journal cannot carry a page, so its entry for
that undo is "import page N of the file on disk at index page" — best effort, as
`TextRestoreEntry` is.

**What PDFium cannot copy.** `FPDF_ImportPagesByIndex` leaves a widget's `/Parent` pointing
into the source document. A field in a hierarchy (a parent field dictionary carrying the
name, type or value, which is how LiveCycle and most authoring tools write forms) would
therefore arrive without its identity, so an import or extract of such a page is refused
whole with `MEGAPDF_ERR_FIELDS` and nothing changes. A widget that is its own field imports
and extracts as above. The fix is a PDFium patch that copies the chain and registers the
fields; until then the apps say so and offer nothing that would write a broken form.

**Coordinates** *(amended — #439 landed)*. A rotated page renders rotated (contract 7 goes
through PDFium's display matrix) and reports the rotated size, **and so does crop space
itself**: since #439 every rectangle the contracts report — form fields, stamps, check marks,
text runs and lines, search hits, redaction marks, page-object and structure-block bounds — is
in the rotated space the render draws, and every coordinate passed *in* is read in that same
space. There is one space and no flag to choose another, so a caller that draws a reported rect
over a render needs no rotation term of its own, which is why the desktops' half below needed
none. Content the core writes onto a rotated page is turned with it (#446).
`megapdf_page_crop_origin()` and `megapdf_page_user_unit()` still report the two *unrotated*
terms, for a caller that needs the page's own geometry.

#### The desktops' half *(#174, Mac and Linux)*

**Where pages are seen as pages: a thumbnail sidebar.** Both of these desktops already have
one answer to "show me the pages" and it is the same answer — Preview's *View ▸ Thumbnails*
(⌥⌘2) and Evince's, Papers' and Okular's side pane (F9). A strip down the left of the
document, selectable, reorderable by drag, the page number under each thumbnail. Not a
full-window page grid you enter and leave, which is Acrobat's *Organize Pages*: it takes the
document away at the moment you most want to see what you are doing to it. Beside the page,
turning page 3 turns page 3 in front of you. The strip is per tab, off by default, virtualizes
like the page list (a thumbnail is drawn only for a row the strip has realised), and counts as
chrome for reading mode — it leaves the tab order and the accessible tree, not merely the
screen.

**Keys, per platform rather than per modifier** (the rule #505 wrote down for reading mode):

| | macOS | Linux | why |
|---|---|---|---|
| Thumbnails | ⌥⌘2 | F9 | Preview's own item; the side-pane key every GTK/KDE viewer answers |
| Rotate left / right | ⌘L / ⌘R | Ctrl+← / Ctrl+→ | Preview's pair; Evince's and Okular's |
| Reorder | ⌥↑ / ⌥↓ | Alt+↑ / Alt+↓ | the "move this row" modifier on both |
| Delete | ⌫ or Delete, in the strip only | same | a bare Delete on the window would take the key from every text field |

Menu homes follow Preview, which is where a Mac user looks: **Tools** ▸ Rotate Left/Right and
Move Page Up/Down, **Edit** ▸ Insert Blank Page / Insert Pages from File… / Delete Page,
**File** ▸ Save Selected Pages As…, **View** ▸ Thumbnails. Linux reaches the same commands
through the window's own key bindings, because `MainWindow.axaml` hosts no menu bar on X11.

Reordering is Move Up / Move Down rather than the cut-and-paste #174 asked for: a page held on
a clipboard is a deleted page that can be lost by copying anything else, and a paste between
two documents is an import under another name — which Insert Pages from File… already does,
whole file at a time. One step that always has an inverse, and whose announcement says where
the page landed, is also what a screen-reader user can follow.

**The shared .NET layer** (`src/MegaPDF.Core`, used by WinUI and Avalonia alike): the
contract-10 P/Invoke bindings; `PageToolException`/`PageToolFailure`, so a refusal is typed
rather than a message to match on; `PageShift`, the renumbering primitive both apps apply to
their own index-keyed state (a page that is gone maps to *null*, never to 0);
`IPageStructureOperation` and the five reversible operations, each one undo step and one
journal entry; the six journal entries and their replay;
`DocumentCapabilities.CanAssemblePages`/`CanExtractPages`; and
`PageRegenerationWarnings.Renumber`, so the once-per-page #139 warnings follow their pages.

**The two refusals are surfaced, not hidden.** `MEGAPDF_ERR_FIELDS` becomes a sentence that
says it is the form on those pages, that nothing was changed, and that printing and saving a
copy still work — not "the change failed". The last page of a document becomes the rule it
is, with the way round it (Save Selected Pages As). Neither is a disabled button with no
explanation. The #118 layout guard is *not* in this path at all: no page operation rewrites a
content stream, so none of them can answer `MEGAPDF_ERR_LAYOUT`.

#### Android's and Windows's halves

Not written down here yet. Android's page tools shipped in #554 (a full-screen **Pages** screen
with a contextual selection bar — a phone cannot show a readable page and a thumbnail grid at
once) and Windows's in #560 (a reflowing grid of tiles in a pane docked left inside the tab, on
F4, after Edge's page pane and File Explorer's Gallery). Each merge carries its own reasoning, and
each rejected copying the others on purpose. This section should gain their two subsections the
next time either is touched.

#### The iPhone and iPad half *(#174)*

**One grid, two ways it arrives, because the two are not the same machine.** In **compact
width** (every iPhone, and an iPad in Slide Over) the pages come up as a **sheet with detents**:
at `.medium` they fill the lower half and the page being worked on is still on screen above
them, and dragged to `.large` it is the full grid. A sheet is what iOS uses for a self-contained
task over the thing you are looking at, and it is deliberately not a navigation destination —
pushing onto the stack on iOS means going deeper into the content, and rearranging the content is
not deeper into it. In **regular width** (an iPad full screen, or the wide half of a Split View)
the same grid is a **sidebar inside the viewer**, toggled from the tool strip #172 gave the iPad:
that is the one answer iPadOS already has for structure beside content — the thumbnail sidebar
Files' own Quick Look and Books show — and beside the page, turning page 3 turns page 3 in front
of you. Both are chrome for reading mode's purposes (§3.11) and leave the accessibility tree with
it, not merely the screen.

**Select is a mode**, unlike Android's grid and the desktops' strips, which select on a plain
tap because no other meaning is available there. Here there is one: this grid sits beside or over
the document, so a tap on a thumbnail **goes to that page**. Picking pages to act on is therefore
iOS's own Select mode (Photos, Files, Mail), with a contextual bar of commands under the grid —
and it earns its keep twice, because "turn these six pages" becomes one gesture and one undo
step. Every command is *also* on a tile's long-press menu, which is the surface iOS's own PDF
markup puts Rotate Left/Right, Insert and Delete on, and which a pointer on an iPad reaches by
right-click. Nothing is only in the context menu.

**Reordering has three ways in.** A long-press drag is what a finger expects and is the one that
is unusable with VoiceOver and impossible without a touchscreen, so every tile also carries *Move
Earlier* and *Move Later* as custom accessibility actions and as menu rows, and *Move to…* takes a
typed position — this platform's answer to the desktops' cut and paste (#2), and the same command
Android landed on.

**Keys.** ⌥⌘2 shows and hides the pages on an iPad keyboard: Preview's own Thumbnails key, and
what MegaPDF for Mac took above, because an iPad keyboard is a Mac keyboard and the app's own Mac
build is an iPad user's nearest neighbour. The desktops' rotate chords are deliberately not here;
they act on a selection, and the selection lives on the pane where its commands are.

**Undo.** On the sheet, in the grid's own header — the app's own Undo is on the bottom toolbar,
which the sheet is sitting over, and a rotation that cannot be taken back without first putting
the sheet away is not one undo step in any useful sense. On the iPad, not repeated: the strip
above the sidebar already carries it.

**This leg's own layer** (`ios/MegaPDF/`): `PdfEngine+Pages.swift` (the whole of contract 10, with
`PageToolRefusal`/`PageToolError` so nothing matches on an English message, and `RemovedPage`,
whose spent handle **throws** — #429/#441 were both a history naming something the engine had
replaced and quietly doing nothing); `PageShift.swift`, the renumbering primitive, where a page
that is gone maps to **nil** rather than 0; `PageOperations.swift`, the five reversible
operations, each one undo step, each reporting `shifts(reverted:)` and `changedPages`;
`EditHistory.onDropped`, so a deleted page the core is holding is freed when its operation leaves
the history for good; `DocumentCapabilities.canAssemblePages`/`canExtractPages`; and
`PageCheckCoordinator.renumber`, so the once-per-page #139 answers follow their pages.
`ViewerModel.applyPageShifts` is where all of it meets the app's own index-keyed state — the page
sizes, the rendered images, the grid's thumbnails and selection, the search hits and the settled
pages. There is **no recovery journal on iOS** (single-session documents, `EditHistory`'s own
note), so the journal entries the desktops record have no counterpart here.

**The two refusals are surfaced, not hidden**, in the same words Android uses, so four platforms
say one thing about one limit: `MEGAPDF_ERR_FIELDS` becomes a sentence naming the form on those
pages and saying nothing was changed, and the last page becomes the rule it is — said when Delete
is pressed, with *Save Pages As…* as the way round it. The first is raised as a **titled alert**
rather than a self-clearing notice, because the battery's ninth run (#567) measures it at 0.91% of
the private corpus and 15.4% of the public one: at that rate it is part of how combining documents
works rather than a corner of it. Only an import can reach it — an extract writes a new file, and
on PDFium ≥ 33 a new file has no name for a hierarchy to collide with. The #118 layout guard is not on this path
at all and `PageToolRefusal` has no case for it; `PageToolsTests` drives that rather than claiming
it, by showing the guard awake on a page it declines and then running every page operation over
that same page.

#### Acceptance criteria (this phase)

- Each operation on the generated fixtures, then a save, a reopen and a read-back: a
  rotated page reads back rotated and renders rotated; a moved page keeps its fields, values
  and rectangles; an import keeps the other file's embedded font and renders the imported
  page pixel for pixel as its source did; an extract opens through the file open and passes
  `qpdf --check` on the Linux CI leg; a deleted page's field is not in the saved file.
- A page with fields in a hierarchy is refused by import and extract, and survives a delete
  and its undo with its values.
- The corpus battery (`tools/stress/pages-battery.sh`): rotate, delete, move and extract on
  every document with 0 crashes, 0 hangs, every output passing `qpdf --check` with the page
  count expected, and no refusal but the two the contract documents.

---

### 3.11 F10 — Reading mode *(scope amendment — 2026-09-29, #168, #502)*

**User story:** *"I just want to read this. Take the toolbar away, let me turn pages, and
put me back exactly where I was when I'm done."*

**This amendment lands after the fact, not before it** — the gate §1.4 sets for every
other F-section, and that F5–F9 each went through first. Reading mode's four platform
legs (#505/#511 Mac and Linux, #504/#510 Windows, #507/#513 Android, #506/#512 iPhone and
iPad) shipped against `docs/reading-mode-plan.md`'s tiers 1 and 2 while this section was
still open. What follows describes what those four merges actually built, not the plan's
intentions where the two differ; the plan itself remains the pre-implementation record and
is not amended.

**Is.** A way of *looking at* the document already open: the page and nothing else, plus
(tier 2) a few preferences about how the page is shown. Same document handle, same tab,
same undo stack, same recovery journal. Entering it changes nothing in the document or on
disk; the unsaved-changes indicator keeps whatever state it had (the Save As Markdown
posture — §3.9 — "the PDF is untouched").

**Is not.** Not an edit, not an export, not a second document. Not a "mode" in the §2.2
sense (that rule is about what a click means on the page; reading mode turns page clicks
off entirely, the opposite of a tool palette). Not a presentation mode (no auto-advance).
Not OCR (§1.4, #175) — a scanned page is still a picture. Not page assembly (§3.10, F9);
the two are unrelated except that the desktops' page-thumbnail strip (§3.10) counts as
chrome and hides with everything else.

**The invariant: leaving reading mode returns to the page view at the same place** — same
tab, same page, same zoom, same scroll offset, no re-render. The page host is never torn
down; only the chrome around it hides.

#### What shipped (tiers 1 and 2, all four platforms)

1. **Entry, in each platform's own idiom, not a shared shortcut.** Windows: **Reading
   mode** in the zoom flyout beside Fit width/Fit page, in the "…" overflow, and **Ctrl+H**
   on the window's accelerator table; **F11** for full screen, offered only once reading
   mode is on. Mac: **View ▸ Reading Mode ⇧⌘R** (⌘H is already Hide) and **View ▸ Enter
   Full Screen ⌃⌘F**, the standard AppKit item. Linux (same Avalonia build as Mac, no
   native menu bar on X11): the equivalent commands are bound on the window itself as
   **Ctrl+H** and **F11**, matching desktop-Linux convention rather than the Mac chord.
   iPhone and iPad: **Reading mode** in the ⋯ menu beside Share and Export as Markdown; on
   iPad also a button on the tool strip (#172). Android: **Reading mode** as a
   `DropdownMenuItem` in the More menu, beside Share and Export as Markdown — no
   accelerator and no toolbar button, which is the phones' idiom, not a gap.
2. **The chrome leaves the tab and accessibility order, not merely the screen.** Every
   platform removes it rather than dims it: WinUI `Visibility.Collapsed`, Avalonia
   `IsVisible=false` (with a wrapper host where the toolbar's or busy strip's own binding
   could otherwise put it back mid-mode), SwiftUI `.toolbar(.hidden)` plus not composing
   the items at all, and Compose simply not composing the `Scaffold`'s `TopAppBar` and
   `BottomAppBar`. The find bar is the one piece of chrome allowed back over the reading
   view on every platform, and it closes back into the chrome-free view.
3. **The floating bar** is the only chrome reading mode keeps: previous/next page, the
   page number (tap or click to type one), fit width, fit page, −, +, and Exit, on all four
   platforms. **On the phones only, it also carries a magnifier that opens Find.** With the
   bottom bar not composed, there is no other route left to Find on a touch device once
   reading mode is on; the desktops keep Ctrl+F/⌘F live on the keyboard instead and their
   bars carry no Find control. The bar appears on entry and on movement/tap/keyboard focus,
   fades after ~2 s idle, and **never fades while it holds keyboard focus or while a screen
   reader is running** (`AutomationPeer`-equivalent checks per platform: UIA, VoiceOver,
   TalkBack's touch exploration, and Avalonia's own per-desktop check). Reduced motion
   swaps the fade for an instant show/hide on every platform.
4. **Editing is off.** Page taps/clicks are suppressed, not rerouted, on all four
   platforms; armed tools disarm on entry and do not re-arm on exit; undo and redo stay
   live throughout, since they act on the document, not on the page.
5. **Exiting steps back exactly one level, and the order is platform-shaped, not
   identical.** Desktops (Windows, Mac, Linux): find bar → full screen → reading mode →
   whatever Escape did before. Android: find bar → reading mode → whatever **Back** did
   before — which matters because reading mode sits ahead of the unsaved-changes prompt, so
   Back never asks about unsaved changes while it is only leaving reading mode. iPhone and
   iPad have no system Back to inherit (the viewer is the navigation stack's root), so
   reading mode provides its own edge-swipe gesture and steps back the same one level at a
   time; an iPad keyboard's Escape key does the same. Every exit restores the hidden chrome,
   restores focus, and is announced to a screen reader.
6. **Page colours: Normal / Sepia / Night**, applied at render time only, never written to
   the file, on all four platforms, through the engine's contract-7 render flags. Render
   caches are keyed on the tint as well as the page, so switching re-renders the visible
   window only.
7. **Zoom presets.** Fit width and fit page are on the floating bar on every platform;
   fit page is new work on the phones, whose zoom was width-relative only before this.
8. **Settings, app-level and not per document** (decision 2 below): *Open documents in
   reading mode* (off by default) and the page-colour choice. Desktops share one
   `AppSettings`/`settings.json` row for both fields; the phones had no settings screen
   before this and each gained a first one — iOS an `@AppStorage`-backed sheet reached
   from ⋯ and from Home, Android a `DataStore<Preferences>`-backed screen reached from the
   More menu and from Home — because the setting has to be choosable before a document is
   open.

**Not shipped: tier 3 (reflow).** No platform lays out a document's text to the screen
today; `docs/reading-mode-plan.md` §5's two-week spike with numeric exit criteria has not
run. `core/megapdf_write_text.cpp` already notes that a future reflow view and the F8 text
writer will read the same canonical block text (§3.9) when it exists — nothing about tiers
1–2 constrains that later work, and nothing here should be read as describing it.

#### Dave's three decisions (#168), recorded here rather than only on the issue

1. **Name: *Reading mode*, French *Mode lecture*.** Not "Read Mode" (Acrobat's capitalised
   proper noun) or "Reading view" (Word's) — "Reading mode" is what people say. The glossary
   entry (`docs/localisation-glossary.md`) is the one spelling every platform's catalogue
   uses; a second term is not to be introduced anywhere else in the docs or the apps.
2. **No per-document memory.** Reading mode is a *window* state (the chrome is the
   window's), not a document state — with tabs (§6.1), a per-document flag would flip the
   whole window's chrome when a different tab is selected. There is one app setting, *Open
   documents in reading mode* (off by default), plus the last state persisting for a
   window's session; there is no per-file record of whether a document was last read in
   reading mode.
3. **Night mode inverts everything, images included — deliberately.** The alternative
   (`FPDF_COLORSCHEME`) recolours text and paths and leaves images alone, but flattens every
   path to one fill colour (a diagram loses its colours) and has no form-field-aware
   variant, so it is documented here as the rejected alternative, not implemented. Every
   platform's settings copy says the trade-off in the same words: **"Night inverts the
   page, pictures included."**

#### Acceptance criteria (this phase)

- Each platform's own automated suite passes: the Escape/Back level-unwinding order
  (`tests/MegaPDF.Core.Tests/ReadingModeTests.cs`, `ReadingModeTest.kt`,
  `ReadingModeUITests.swift`), the bar never fading with a screen reader or touch
  exploration running, hidden chrome absent from the accessibility tree (not merely
  invisible), page colours and *Open documents in reading mode* round-tripping through
  each platform's settings store, and armed tools disarming on entry.
- The settings copy for Night mode reads identically, word for word, across all four
  platforms' string catalogues.
- Captures (en, fr-CA, fr-FR, light and dark) are tracked per platform in
  `docs/qa/*-screen-inventory.md`; Android's and iOS's were deliberately deferred past
  their tier-1/2 PRs and are still outstanding at the time of this amendment.

---

## 4. Technical Architecture & UI Framework

### 4.1 Technology stack summary

| Layer | Choice | Rationale |
|---|---|---|
| Language / runtime | **C# on .NET 8 (LTS)** | First-class WinUI 3 support, mature ecosystem, team productivity |
| UI framework | **WinUI 3 (Windows App SDK 1.5+)** | Mandated Fluent/Win11 look; native Mica, Fluent controls, dark mode, and accessibility for free |
| MVVM framework | **CommunityToolkit.Mvvm** | Source-generated observable properties/commands; minimal boilerplate |
| PDF engine | **PDFium (open source)** + in-house interactive editing layer (see §4.3) | $0 licensing budget and open-source release mandate; PDFium supplies rendering, form fill, annotations, and incremental save — the in-place text-edit layer is ours to build |
| Rendering surface | SDK's raster output composited via `Win2D`/`CanvasControl` (or SDK-native control if it meets perf bar) | GPU-composited, DPI-aware page rendering |
| Packaging | **MSIX** via Windows App SDK packaging project (§5) | Clean install/update/uninstall guarantees |
| Crash/telemetry | Local crash dumps + **opt-in** anonymous telemetry (AppCenter successor / self-hosted) | Privacy-respecting; persona handles sensitive documents |

### 4.2 Architectural overview

A straightforward layered MVVM architecture — this is a focused utility app, and the architecture should be no cleverer than the product:

```
┌───────────────────────────────────────────────────────────┐
│  Presentation (WinUI 3)                                   │
│  MainWindow · DocumentView (XAML + Win2D canvas)          │
│  SignatureFlyout · Dialogs · Toolbar                      │
├───────────────────────────────────────────────────────────┤
│  ViewModels (CommunityToolkit.Mvvm)                       │
│  DocumentVM · PageVM · SignatureLibraryVM · EditSessionVM │
├───────────────────────────────────────────────────────────┤
│  Application services                                     │
│  IDocumentService (open/save/atomic-write)                │
│  IEditService (text edit, checkbox toggle) + UndoStack    │
│  ISignatureLibrary (CRUD, image processing)               │
│  ICheckboxDetector (drawn-square heuristics, per-page)    │
│  IRecoveryJournal · ISettings · IRecentFiles              │
├───────────────────────────────────────────────────────────┤
│  PDF engine adapter (single seam)                         │
│  IPdfEngine — wraps the engine behind our own interface:  │
│  load, render page, hit-test, text runs, form fields,     │
│  annotations, incremental save                            │
├───────────────────────────────────────────────────────────┤
│  PDFium (native, via a thin P/Invoke wrapper we own)      │
│  + in-house text-edit layer built on its page-object API  │
└───────────────────────────────────────────────────────────┘
```

Key decisions:

- **The engine adapter is the only layer that references PDFium.** This contains engine risk: if PDFium's editing primitives prove insufficient for a later phase, or a better open-source engine emerges, migration cost is confined to one project. It also makes the engine mockable for tests.
- **All PDF operations run off the UI thread.** Rendering, hit-testing, detection heuristics, and saves execute on a worker pool; the UI thread only composites bitmaps and routes input. Page renders are cancellable (fast scrolling cancels stale renders).
- **Rendering pipeline:** visible pages render at current zoom × DPI into GPU bitmaps; a low-res preview of ±2 adjacent pages is pre-rendered for instant scroll; a small LRU cache (capped ≈ 150 MB) bounds memory (P4).
- **Undo model:** command pattern — every edit is a reversible `IEditOperation` (TextEdit, CheckToggle, SignaturePlace/Move/Resize/Delete) on a bounded stack (500 ops). The recovery journal (§3.4) serializes these same operations, so undo and crash recovery share one implementation.

### 4.3 PDF engine selection (resolved: open source, $0 licensing)

**Decision (Appendix B):** the engine licensing budget is $0 and MegaPDF itself ships as free, permissively licensed open source. Commercial SDKs (Apryse, Foxit) are out. License compatibility with our Apache-2.0 release is a hard selection criterion, which also rules out the AGPL family for anything we link against.

| Option | License | Verdict |
|---|---|---|
| **PDFium** | BSD-3 (permissive) | **Primary engine.** Production-grade rendering (it powers Chrome's PDF viewer), AcroForm form-fill, annotation API, page-object editing (`FPDFText_SetText`, object insert/remove), and incremental save. Consumed via prebuilt binaries; the policy above the C API lives in the shared engine core (`core/`, ADR-003) and each platform's binding to it is thin marshalling we own in-repo. |
| iText / MuPDF | AGPL | License-compatible only if MegaPDF itself went AGPL, which would constrain downstream users and contributors; rejected. Neither offers interactive in-place editing anyway. |
| PdfPig / PDFsharp | Apache / MIT | Useful read/create utilities; no in-place editing or reliable incremental save. Retained as candidates for test tooling and structural verification, not the engine. |

**Attribution obligation** *(amendment — 2026-08-12)*. Permissive is not the same as free of conditions: the BSD/MIT licenses of PDFium and the libraries it bundles (abseil, FreeType, ICU, libjpeg-turbo, libpng, libtiff, zlib, and the rest) require their copyright notices and license text to **travel with the binary**. A public source repository does not satisfy this for a user who installs from a store. Therefore `tools/gen_third_party_notices.py` generates a `THIRD-PARTY-NOTICES.txt` per platform from the vendored license sets under `libs/pdfium/<flavor>/licenses/` plus this repository's Apache-2.0 `LICENSE`, and each app **bundles that file as a resource and displays it in full** from its About surface (§5.3): Windows `src/MegaPDF.App/Assets/`, Android `android/app/src/main/assets/`, iOS `ios/MegaPDF/Resources/`. The Windows set additionally carries the MIT notice for the Windows App SDK / WinUI 3 and the .NET runtime. The generator is run by hand and its output is committed, so the notices are reviewable in the repo and diffable in review. It is **not** wired into any build or CI job, which makes re-running it a manual release obligation whenever the pinned PDFium version (§6.1) moves; wiring it into the release pipeline as a check is an open follow-up.

**Consequence — we own the hard part.** No $0 library provides interactive in-place body-text editing (glyph metrics, font subsetting/substitution, content-stream rewriting, line reflow). That layer is built in-house on top of PDFium's page-object API.

**Scope decision (stakeholder, 2026-07-08): v1.0 ships all four features in full, including body-text editing tiers 1 and 2.** There is no phased F1 rollout. Because the text-edit layer is the product's dominant schedule risk, it is managed by build order rather than by scope cuts:

- The text-edit layer is built **first**, before UI polish and secondary features, so risk is retired at the start of the schedule, not discovered at the end.
- An early spike must prove the pipeline end-to-end (click → hit-test text run → mutate content stream via `FPDFText_SetText`/page-object APIs → incremental save → renders correctly in Acrobat and Edge) on the internal corpus before the rest of the app is layered on.
- The `IPdfEngine` adapter (§4.2) keeps the door open to swapping engines if PDFium's primitives prove insufficient.

Being open source is also a mitigation here, not just a distribution choice: the text-edit layer is exactly the kind of hard, well-scoped problem that attracts community contribution.

### 4.4 Data & privacy

- **No account, no cloud, no document upload — ever.** All processing is local. This is a marketable feature for offices handling confidential documents, and it removes an entire class of compliance concern.
- Signature images: local-only, per-user, under `%LOCALAPPDATA%` (§3.3).
- Settings: JSON in `%LOCALAPPDATA%\MegaPDF\settings.json` (simple, inspectable, survives MSIX updates).
- Telemetry: **off by default**, one-toggle opt-in, never includes document content, file names, or signature data.

### 4.5 Performance budgets (P4, testable)

| Metric | Budget | Reference hardware |
|---|---|---|
| Cold start → interactive | < 2.0 s | i5-8250U, 8 GB, SSD |
| Open 50-page PDF → first page rendered | < 1.5 s | same |
| Scroll frame rate | 60 fps sustained | same |
| Idle memory, 50-page doc | < 200 MB | same |
| Installed footprint | < 150 MB | — |
| Installer download | < 60 MB | — |

---

## 5. Installation & Deployment Strategy

### 5.1 Packaging decision: MSIX (primary)

**MSIX** is the primary and recommended packaging technology:

| Requirement | How MSIX satisfies it |
|---|---|
| Clean initial install | Declarative package; no custom actions that can fail half-way; per-user install requires no admin rights (important — Pat often can't elevate) |
| Automated updates | Built-in differential updates via App Installer; only changed blocks download |
| Complete uninstall | OS-managed containerized install — uninstall is guaranteed-complete removal of binaries and registrations; no orphaned registry keys or Program Files debris |
| Win11 alignment | Native integration with Windows App SDK deployment; Store-ready |

**Distribution channels, in priority order:**

1. **Microsoft Store** — zero-friction install for the persona ("get it from the Store" is an instruction Pat's IT department and Pat herself both trust), automatic updates handled entirely by the OS, and Store signing removes our certificate-management burden for this channel.
2. **Direct download (`.msix` + App Installer)** — from the product website for users/orgs avoiding the Store. `<AppInstaller>` manifest configured with `OnLaunch` update checks (`HoursBetweenUpdateChecks="24"`), so the direct channel also gets automated updates. Requires our own code-signing certificate (EV or Azure Trusted Signing) — budgeted as a release-infrastructure line item.
3. **winget** (`winget install MegaPDF`) — published to the community repo, pointing at the signed MSIX; serves IT departments scripting deployments.

*(Amendment — 2026-09-11: the Store listing went live on 2026-09-10 and is now the only Windows channel. The self-signed sideload flow that carried testers until then — `Build-Installer.ps1`, `Install-MegaPDF.ps1`, `Setup.exe`, the tag-triggered GitHub release workflow — was retired the next day, together with the in-app GitHub self-updater it required. Channels 2 and 3 remain plans, not builds; either would need our own signing certificate first.)*

### 5.2 Enterprise fallback: MSI via WiX (deferred, v1.x)

Some corporate environments still block Store/MSIX sideloading and mandate MSI for SCCM/Intune deployment. Plan: ship MSIX-only in v1.0; produce a WiX v4-built MSI wrapper in v1.x **if and when** enterprise demand materializes. The MSI variant would disable in-app auto-update (updates then flow through the org's deployment tooling, as those orgs require). Building both installers from day one is premature complexity for a product aimed first at individuals and small offices.

### 5.3 Update experience

- Updates are **silent and automatic** by default (Store or App Installer mechanisms). The persona should never see a "new version available!" interstitial, never click through an update wizard, and never be interrupted mid-document — updates apply on next launch.
- In-app "About" flyout shows current version and a "Check for updates" button (links to Store/App Installer check) for support scenarios. It also carries the licence and attribution block: *"Free & open source · Apache-2.0"*, the copyright line, the credit line, a link to the GitHub repository, and a **Third-party notices** entry that opens the bundled `THIRD-PARTY-NOTICES.txt` in full (§4.3). *(Amendment — 2026-08-12: the same About surface exists on mobile — a sheet on iOS, a dialog on Android, both reached from the home screen — carrying the same version / copyright / credit / GitHub / notices content. Windows reaches it from the `⚙` settings flyout.)*
- **Versioning:** semantic `MAJOR.MINOR.PATCH.0` (MSIX requires 4-part). Release cadence: patch releases as needed; feature releases quarterly at most — churn is a cost to this persona, not a benefit.
- *(Amendment — 2026-09-11: with the Store the only channel, updates are entirely the OS's. The app no longer polls GitHub, has no update bar, and no "check for updates" setting; the About block below is unchanged.)*
- **Rollback:** Store and App Installer both support publishing a rolled-back package version; the recovery journal format (§3.4) is versioned and backward-compatible so a rollback never strands unsaved-work journals.

### 5.4 Install-time integrations

Declared in the MSIX manifest (all OS-managed, all cleanly removed on uninstall):

- **File association** for `.pdf` — registered as an *available* handler, **never** silently seizing the default (respects user choice; Windows 11 requires explicit user action to change defaults anyway). First-run offers a one-click "Make MegaPDF your PDF app?" card, dismissible forever.
- **Shell context menu:** "Edit with MegaPDF" verb on `.pdf` files — the discoverable entry point for a persona who lives in File Explorer and Outlook attachments (save → right-click → edit).
- **Start menu / taskbar:** standard app-list entry; jump list shows recent documents.

### 5.5 Uninstall guarantee

Uninstall via Settings → Apps removes the package completely. Per-user data under `%LOCALAPPDATA%\MegaPDF\` (signatures, settings, recovery journals) is removed with the app container. Because signatures are personal data, the uninstaller behavior is documented plainly on the website and in the About flyout: *"Uninstalling removes your signature library."*

### 5.6 Release pipeline (summary)

- Source lives in a **public GitHub repository** (Apache-2.0). CI (GitHub Actions, `windows-latest` — free for public repos): build → unit tests (engine adapter mocked) → integration tests against the document corpus → MSIX package → sign (Azure Trusted Signing — the product's only recurring infrastructure cost) → publish to Store submission API / website / winget PR.
- **Test corpus:** assembled from our own internal documents (Appendix B). Because these are confidential business documents, the corpus lives in a **private** artifact store, never in the public source repo; corpus-dependent integration tests run only on maintainer-triggered CI, and the public repo includes a small synthetic corpus so outside contributors can still run meaningful tests.
- Every release candidate must pass the kill-during-save torture test (§3.4) and the performance budget suite (§4.5) before publish.

---

## 6. Multi-Platform Strategy *(scope amendment — 2026-08-08)*

Mobile was an explicit v1 non-goal (§1.4); tester and stakeholder demand promoted it. The
Windows app is unaffected — this section governs the new platforms only. The roadmap is
tracked as GitHub issues #11–#20 (milestones *Android M1–M3*, *iOS M0*).

### 6.1 Decisions

- **Native UI per platform; one shared engine core beneath it** *(amended 2026-09-13,
  ADR-003)*. Android is **Kotlin + Jetpack Compose**; iOS is **Swift + SwiftUI**; the
  desktops are WinUI 3 and Avalonia over `MegaPDF.Core`. Everything between the UI
  and PDFium's C API — the policy that used to be reimplemented per platform — is
  written once in C++17 in `core/` behind a C ABI, and each platform binds to it
  (P/Invoke, JNI, Swift C interop). Until a contract has migrated, `MegaPDF.Core`
  remains the behavioural reference the other ports are tested against. No shared
  UI framework; MAUI and Uno stay rejected. `src/` remains .NET; Android lives in
  `android/`, iOS in `ios/`, each with its own path-filtered CI.
- **Reduced mobile v1 scope: fill-check-sign.** View/zoom, tap-to-check checkboxes
  (both AcroForm widgets and drawn squares), signature library + placement, save.
  Signature capture on mobile offers both **on-screen drawing** (finger/stylus,
  transparent ink, trim-only cleanup) and **photo import** (full cleanup contract)
  — stakeholder decision 2026-08-08; applies to Android and iOS alike.
  **Not** in mobile v1: interactive text editing, whiteout, shrink-for-email, printing.
  The product principles (P1–P5) apply unchanged; "no accounts, no cloud, all local"
  is non-negotiable on every platform.
- **Beyond mobile v1: find in document** *(amendment — 2026-08-12)*. **F6 (§3.6)** is
  implemented on Android and iOS as well as Windows — the first capability to cross the
  fill-check-sign line above, and the first shipped simultaneously on all three
  platforms. It does not reopen the v1 scope: it landed after the 1.0 mobile builds and
  belongs to a later update, and everything listed as **not** in mobile v1 stays out.
  Search is a natural mobile fit — a phone screen shows less of a long document than a
  desktop does, so finding a clause matters more there, not less. The **About surface**
  and bundled third-party notices (§4.3, §5.3) landed with it on both mobile platforms.
- **Sequencing: Android first.** iOS follows once the Android engine work has settled
  the parity contracts; iOS development runs Mac-less via GitHub Actions macOS runners
  (issue #20), and the engine choice there (Apple PDFKit vs a PDFium xcframework) is an
  open ADR decided before the iOS milestone starts.
- **Engine version pinning.** All platforms pin the same PDFium major version
  (currently 152.x, from bblanchon/pdfium-binaries) so heuristics and rendering
  don't drift across platforms.

### 6.2 Cross-platform behavioral contracts

A document edited on one platform must round-trip editable on the others. These
behaviors are contracts — a change on any platform is a breaking change everywhere:

1. **Stamp identity.** Every MegaPDF-placed annotation is tagged with the custom key
   `MegaPDF_Id`, id prefixed `mark:` (check marks) or `sig:` (signatures). This is
   what lets any platform find, select, move, and remove stamps placed by another.
2. **Drawn-checkbox detection heuristic.** Stroked-not-filled path objects, 6–24 pt on
   both axes, squareness within 25% (reference: `PdfiumEngine.DetectCheckboxSquares`).
   Shared fixture PDFs with expected rects live in `tests/` and must pass on every
   platform.
3. **Signature cleanup pixel math.** Near-white removal: luminance
   `0.114·B + 0.587·G + 0.299·R > 235` → alpha 0; trim to the bounding box of pixels
   with alpha > 16, plus a 4 px margin (reference: `SignatureImageProcessor`).
4. **Text-box identity** *(amendment — 2026-08-16, #34)*. Added text is a page
   **text object** carrying the `MegaPDFTextBox` page-object mark (reference:
   `PdfiumEngine.AppendTextBox`), which is what makes it a movable MegaPDF text box
   rather than part of the document's own body text. The mark also carries an `id`
   string param, prefixed `text:` — the page-object equivalent of contract 1, and
   the handle mobile undo addresses, since page-object indices shift as objects are
   added and removed. A marked object with no `id` is still a text box (desktop
   boxes predate the param); it is simply not individually addressable. Shared
   fixture: `textbox.pdf`.

   Note the asymmetry with contract 1: stamps are annotations, text boxes are page
   content. Text boxes are therefore real, searchable, selectable text in every
   viewer — which is the point — but they are edited through the content stream,
   so `FPDFPage_GenerateContent` must follow every change.

   **Font and size** *(amendment — 2026-08-26, #43)*. A box records the face the
   user picked as a **`font` string param on the same mark**, beside the `id`.
   It is written down rather than read back off the font resource because pdfium
   is free to normalise a standard font's reported name, and a cross-platform
   contract has to be exactly what was chosen. Permitted values are three
   base-14 names, passed verbatim to `FPDFText_LoadStandardFont` so nothing has
   to be mapped:

   | Value | |
   |---|---|
   | `Helvetica` | sans — the default |
   | `Times-Roman` | serif |
   | `Courier` | monospace |

   Three, not fourteen: §3.1 keeps formatting controls out of the app, and a
   choice between serif, sans and monospace is what "make this match the form I
   am filling in" needs. An engine must **reject** any other name rather than
   substitute — the apps pass one of three constants, so anything else is a bug.
   A box carrying no `font` param reads as `Helvetica`, which is what every box
   written before this amendment is. Size was already a parameter on every
   engine's add path and needed no representation change. Shared fixture:
   `textbox.pdf` carries an 18 pt `Times-Roman` box (`text:fixture-times`)
   alongside the pre-#43 boxes that carry no face at all.

   **Anchor convention** *(amendment — 2026-08-26, #36)*. Two different points
   address a box, and mixing them silently shifts text:

   | Call | Anchors |
   |---|---|
   | `addTextBox(text, size, x, y, id)` | the text **baseline** left |
   | `textBoxes()` → `rect` | the object's **bounds** |
   | `moveTextBox(id, x, y)` | the object's **bounds** lower-left |

   Baseline placement is deliberate for the tap that creates a box: the text
   should sit *on* the printed rule the user tapped. But any operation that puts
   a box back where a rect said it was — undoing a removal, replacing the text of
   a box to fix a typo — must re-add and then `moveTextBox` to the same
   coordinates. Adding at the reported rect alone leaves the box a descender's
   depth too high, so undo would not restore the position. Regression tests pin
   this on both mobile platforms (`movingABoxToItsOwnRectIsANoOp`).

5. **Redaction marks are not page objects** *(amendment — 2026-09-17, #173)*. Every
   other MegaPDF affordance is written into the document: a stamp is an annotation, a
   whiteout and a text box are page objects. A redaction mark is the exception. It lives
   in the core, on the open document (`megapdf_redaction_mark` and the list, move, remove
   and clear calls), and is **never serialised**. Saving a document that carries marks
   writes a document with no marks in it.

   That asymmetry is the contract, and it is deliberate. The failure #173 exists to stop
   is a file that *looks* redacted and is not; a mark written into the file would be one,
   and would also point at where the secrets are. Making it unwritable is a property of
   the design rather than a rule an app has to remember. Two consequences follow for every
   platform: marks are drawn by the app, in the overlay layer where find highlights and
   selection handles already live — the core hands over the rectangles — and marking costs
   no `FPDFPage_GenerateContent` and invalidates no layout verdict (#137), so marking a
   dozen words on a heavy page is free.

   What *is* written is the result: after `megapdf_redact_apply`, a plain filled path
   where the content was, carrying no mark and no annotation, indistinguishable from any
   other filled rectangle.

   **What an app may do with one** *(amendment — 2026-09-20, #329)*. A mark carries an id
   that is stable for its life and never reused by the document, which is what lets an app
   address a mark it drew a moment ago — and what lets an undo address the same one later.
   Moving a mark and taking one off are per-page core calls
   (`megapdf_redaction_move_mark`, `megapdf_redaction_remove_mark`) and clearing every mark
   in the document is one call on the document (`megapdf_redaction_clear`), and none of the
   three rewrites a page, regenerates content or invalidates a layout verdict — a mark was
   never in the content to begin with. Removing a
   mark that is already gone counts as success, so an undo cannot fail on one that is no
   longer there. The apps keep their own copy of the rectangles to draw them, which is a
   cache of core state and not a second truth: the core keeps the marks for as long as the
   document is open, and the app reads them back after every operation and lets go of them
   when the document closes (ADR-005 decision 4).

   **Two numbers, one contract.** The engine's header (`core/megapdf_core.h`) numbers the
   API surfaces it was split into for the shared-core migration (#106–#111, #173), where
   redaction is **contract 8**; §6.2 numbers the cross-platform behaviours, where this is
   **contract 5**. The code and its comments cite the engine's number, so a reader arriving
   from `megapdf_redact_apply` and a reader arriving from here are describing the same
   promise under different names.

6. **Block text is canonical** *(amendment — 2026-09-24, #142, #353)*. `megapdf_structure_*`
   (§3.9) returns one block's text as exactly the concatenation of its spans — word spacing,
   hyphen-joining and duplicate-copy removal already applied. Every consumer (the plain-text
   and Markdown writers, #168's reflow view, a future "Share as text") reads the same string
   for the same block; none of them re-joins spans a different way. `source` on each page
   says whether a block came from the structure tree or the heuristic (this phase ships the
   heuristic only); the two are never mixed on one page, so a consumer never has to reconcile
   disagreeing halves of a page.

   **Two numbers, one contract.** The header numbers this **contract 9**; §6.2 numbers it
   **contract 6**, for the reason given above.

---

## Appendix A — Traceability: features → principles

| Design choice | Principle |
|---|---|
| No modes; click-determines-action | P1, P2 |
| No text-formatting toolbar in v1 | P1 |
| Search with no regex/case/whole-word options | P1 |
| Search highlights never intercept clicks | P2 |
| Drawn-square checkbox detection | P2 |
| Atomic saves + recovery journal | P3 |
| Signature flatten off by default | P3 |
| MSIX per-user, no-admin install | P1, P4 |
| Local-only signatures, no cloud | P3 |
| 60 MB installer / 2 s cold start budgets | P4 |
| WinUI 3 + Mica + Segoe UI Variable | P5 |

## Appendix B — Resolved decisions (2026-07-08)

The open questions from v1.0 were resolved by the stakeholder as follows; the resolutions are incorporated throughout this document.

1. **PDF engine licensing budget: $0.** Open-source libraries only ("PDF is an open standard; any open source library as a start, otherwise we write it"). Resolved to **PDFium as primary engine + in-house text-edit layer**. All four features, including full body-text editing, ship in v1.0 — see §4.3.
2. **Monetization: none — free and open source.** MegaPDF ships under **Apache-2.0** in a public repository — see §1.2 and §5.6. (Apache-2.0 chosen over MIT for its explicit patent grant; over AGPL to keep contribution and reuse friction low and stay compatible with PDFium's BSD license.)
3. **Checkbox mark default: ✗**, with a settings picker offering ✓, ✗, and regional variants — see §3.2.
4. **Test corpus: internal documents.** Held privately, never published in the source repo; a synthetic public corpus supports outside contributors — see §5.6.
