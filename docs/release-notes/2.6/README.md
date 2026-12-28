# MegaPDF 2.6 — what's new

This folder holds the copy for **2.6.0** (#932). The store tools read `docs/release-notes/2.6/`
(`msstore_submit.py` from `VERSION.rsplit`, `asc_publish.py`'s `ASC_NOTES_VERSION`,
`gen_listing_copy.py`'s `NOTES_VERSION`).

**Draft: not yet released.** Dave approved the wording on 2026-12-28 (#932).

| Channel | Says |
|---|---|
| Microsoft Store, App Store, Google Play | redaction, Markdown export |
| Mac App Store | the same, then VoiceOver |
| Linux (AppStream `<release>`) | redaction, Markdown export without reading scans, `--format layout` |

> Redaction now also removes the hidden copy some forms carry, and finds the redacted words in more bookmarks and attached files.
>
> Exporting to Markdown can now read scanned pages, and headings, lists and bold text come out cleaner.
>
> VoiceOver now speaks results such as "Saved". *(Mac only)*
>
> Exporting to Markdown gives cleaner headings, lists and bold text. *(Linux, in place of the second line: it has no text recognition)*
>
> megapdf-cli extract --format layout keeps the rows of a table together. *(Linux only: no store package has the CLI)*

Behind each line:

- **Redaction:** the hidden copy is a form's XFA data (#822, #887). Bookmarks and attached files used to be
  missed when the area was drawn a little wide (#893). An area that takes in part of the next word can
  still miss (#920), so the line says "more" and not "all".
- **Markdown:** scanned pages (#683); stray asterisks (#842), list markers (#836, #841), page numbers (#837),
  signature blocks (#843), split words (#756), headings in Black and Heavy faces (#878).
- **VoiceOver:** #727. Checked on the Mac mini from VoiceOver's own captions and an event log. Orca on Linux
  was not checked, so the Linux notes do not claim it.
- **`--format layout`:** #882.

Left out on purpose: pages whose box does not start at 0,0 (#894, 6 of 5,998 documents), the page redraw on
the Mac and Linux (#923), the iOS signature notice (#729) and faster text loading (#881).

**Review.** Fable read these sentences and every app string new in 2.6 (37 in each of the four variants) on
2026-12-28. Required and made: *retirer* and *quitar* for redaction, the app's own verbs, not *supprimer* and
*eliminar*; curly quotes in the Mac's Spanish line; the Spanish table line, which could be read as rows
staying next to each other; and, in the app, *y esta ya no es válida* in the notice about a copy's signature,
because the shorter form could mean that the copy was no longer valid. `FR-REVIEW #932` and `ES-REVIEW #932`
stay by design.

```
python3 docs/release-notes/2.6/check_copy.py          # derive fr-FR and es-ES, recount, check
python3 docs/release-notes/2.6/check_copy.py --check  # fail on drift
```
