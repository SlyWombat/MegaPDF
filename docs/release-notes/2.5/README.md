# MegaPDF 2.5 — what's new

This folder holds the copy for **2.5.1** (#879). The store tools read
`docs/release-notes/2.5/` for both 2.5.0 and 2.5.1 (`msstore_submit.py` from `VERSION.rsplit`,
`asc_publish.py`'s `ASC_NOTES_VERSION`, `gen_listing_copy.py`'s `NOTES_VERSION`), so 2.5.1's text
replaced 2.5.0's here. 2.5.0's is in git history (`git show 977be14f:docs/release-notes/2.5/<file>`)
and its record follows below.

## 2.5.1 (released)

**Released.** Live on 2.5.1: Windows (2.5.1.0, submission 1152921505702724648), Google Play (vc 18), Linux (APT, `.deb`, tarball; amd64 and arm64), Snap stable (revision 6 amd64, revision 7 arm64) and both CLI archives on 2026-12-15; iOS (build 38, released 2026-12-16T05:13Z) and Mac (build 2.5.1) on 2026-12-16. Release checklist #879.

A hotfix release. Dave set the wording on 2026-12-15 (#879, his answer "Use it"):

| Channel | Says |
|---|---|
| Microsoft Store, App Store, Mac App Store, Google Play | the security line only |
| Linux (AppStream `<release>`) | the security line, then arm64, then text matching Windows and Mac |

> Security update: MegaPDF's PDF engine now includes the latest security fixes.
>
> MegaPDF now also runs on 64-bit ARM computers (arm64). *(Linux only)*
>
> Text that you copy, find or export on Linux now matches Windows and Mac. *(Linux only)*

Behind each line:

- **Security:** #875 (PR #877). PDFium moved from a July snapshot (`chromium/7934`), which never
  received security fixes, to the Chrome 160 branch (`chromium/8195`) at its newest commit:
  16 PDFium security fixes, 11 rated High, on every platform.
- **arm64:** #871 (PR #872). The first release with an arm64 `.deb`, tarball, APT `binary-arm64` and Snap.
- **Text on Linux:** #873 (PR #874). Text from documents whose fonts are not embedded differed on
  Linux because of the system's substitute fonts; it now matches Windows and Mac. Checked on 513
  public files, identical on all three (TESTING.md, #875's cross-platform check).

`check_copy.py` changed with this release. Play's block is now the shared sentence exactly (2.5.0's
led with the Android rotation fix). `linux.md` holds counted, derived blocks, one sentence per line,
and the script writes them into the metainfo's `<release version="2.5.1">` entry; `--check` fails if
the two drift.

**Review.** Fable approved all twelve French and Spanish locale-sentences on 2026-12-15 (3 fr-CA,
3 es-419, and the derived fr-FR and es-ES). Two optional French polishes it pre-approved were taken:
*les derniers correctifs de sécurité* (reads equally well in Quebec and France) and *celui obtenu
sous Windows et sur Mac* (the prepositions the 2.0 notes use). It ruled that the glossary's
*sécurité* rule keeps the word off the signature feature and does not forbid a note about security
fixes. `FR-REVIEW #879` and `ES-REVIEW #879` stay by design.

## 2.5.0 (released)

**Approved and released.** Live on 2.5.0: Google Play (vc 17), Linux (APT, `.deb`, tarball) and both CLI archives on 2026-11-16; Snap stable (revision 5) on 2026-11-17 UTC; iOS (build 37, released 2026-11-17T20:34Z) and Windows (2.5.0.0, submission 1152921505702432143) on 2026-11-17; Mac (build 2.5.0) on 2026-11-18. Release checklist #862. There are two things to say:

- **On every channel:** the About link to the support page, which #730 added to all four apps (PR #850): Windows, the Avalonia app for Mac and Linux, iOS and Android.
- **On Google Play only, first:** the Android rotation fix (#826). Turning the phone used to reopen the document the app was launched with.

Dave, 2026-11-16, on the support line: "Just say linked to support page, no need for additional description." That cut the first draft's description of what the support page offers. It did not cut the Android fix.

Everything else merged since 2.4.0 is tests, tooling or docs (#820, #847, #726). None of it changes anything a user can see.

| File | Channel | Field | Limit | Says |
|---|---|---|---|---|
| [`microsoft-store.md`](microsoft-store.md) | Microsoft Store | What's new in this version | 1500 | support link |
| [`app-store.md`](app-store.md) | App Store (iPhone, iPad) | What's New in This Version | 4000 | support link |
| [`mac-app-store.md`](mac-app-store.md) | Mac App Store | What's New in This Version | 4000 | support link |
| [`google-play.md`](google-play.md) | Google Play | Release notes | 500 | rotation fix + support link |
| [`linux.md`](linux.md) | Linux (AppStream) | `<release><description>` | none | support link |
| [`check_copy.py`](check_copy.py) | — | derives the France and Spain blocks, recounts, and checks the limits and the code points | — | — |

```
python3 docs/release-notes/2.5/check_copy.py          # derive fr-FR and es-ES, recount, check
python3 docs/release-notes/2.5/check_copy.py --check  # fail on drift
```

## The text, in five blocks

The shared sentence, in English, on all five channels:

> About MegaPDF now links to the new support page.

Français (Canada) is written by hand, and Français (France) is derived from it. The France
block comes out identical, because nothing in the sentence is in `FR_CA_TO_FR_FR`:

> La section À propos de MegaPDF comprend maintenant un lien vers la nouvelle page de soutien.

Español (Latinoamérica) is written by hand, and Español (España) is derived from it by
`to_spain`. It also comes out identical:

> La sección Acerca de MegaPDF ahora incluye un enlace a la nueva página de soporte.

"About" is a window on the desktops and a screen or sheet on the phones. So the French and the
Spanish say *section* and *sección* instead of naming a window. They use the apps' own words:
*À propos* and *Acerca de* (glossary, "About MegaPDF"), and *soutien* and *soporte* (the link
labels #730 added).

Google Play puts the rotation fix in front of the shared sentence:

> Turning your phone no longer reopens a different document; you stay on the one you're reading.
>
> Faire pivoter votre téléphone ne rouvre plus un autre document. Vous restez sur celui que vous lisez.
>
> Girar el teléfono ya no vuelve a abrir otro documento. Te quedas en el que estás leyendo.

`check_copy.py` requires every channel's block to equal the shared sentence, except Play's,
which must end with it.

## Headings the tools read

These are unchanged from 2.4; see [`../2.4/README.md`](../2.4/README.md#headings-the-tools-read).
`check_copy.py` fails if a heading's code is not the one its tool wants.

## Review status, and what remains

- **French: reviewed.** `FR-REVIEW #730` stays by design. Fable approved the fr-CA sentences on 2026-11-16, and the fr-FR
  block is derived from it.
- **Spanish: reviewed.** `ES-REVIEW #730` stays by design. Fable approved the es-419 sentences on 2026-11-16, and the
  es-ES block is derived from it.
- **Dave's wording: given** (2026-11-16, above). His approval to go live comes at release time.
- **The claim must be true in every build that ships these words.** It is. #850 merged the
  About links on all four apps before any 2.5 tag.
- **Version strings.** `NOTES_VERSION` in `tools/gen_listing_copy.py` is still `"2.4"`. It and
  the strings in `tools/msstore_submit.py` and `tools/asc_publish.py` are bumped at release
  time, per `docs/RELEASING.md`, not in this folder.
