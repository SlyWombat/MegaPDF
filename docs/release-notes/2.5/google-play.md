# Google Play — what's new, 2.5.1

Play Console → the release → **Release notes**, per language. `tools/play_listing.py` pushes it once `tools/gen_listing_copy.py` has copied it into `android/RELEASING.md`. Limit **500 characters**.

Wording set by Dave on 2026-12-15 for 2.5.1 (#879): one line on every channel, the PDF engine security update (PDFium moved to Chrome 160's branch, #875, PR #877). Linux adds two lines of its own, in [`linux.md`](linux.md). 2.5.0's text, the About link to the support page (#730), is in git history and in [`README.md`](README.md). **Draft for 2.5.1: not yet released.** **`FR-REVIEW #879`, `ES-REVIEW #879`: the French and the Spanish below were reviewed.** Fable approved all twelve locale-sentences on 2026-12-15, with two optional French polishes it pre-approved and which were taken (*les derniers correctifs*; *celui obtenu sous Windows et sur Mac*). Any change needs another Fable review; the markers stay by design. The France and Spain blocks are derived by `check_copy.py` in this folder: edit the Canadian or Latin American block, then run it.

## English (Canada) — `en-CA`

**Release notes** [500] (77)

```
Security update: MegaPDF's PDF engine now includes the latest security fixes.
```

## Français (Canada) — `fr-CA`

**Notes de version** [500] (107)

```
Mise à jour de sécurité : le moteur PDF de MegaPDF comprend maintenant les derniers correctifs de sécurité.
```

## Français (France) — `fr-FR`

**Notes de version** [500] (107)

```
Mise à jour de sécurité : le moteur PDF de MegaPDF comprend maintenant les derniers correctifs de sécurité.
```

## Español (Latinoamérica) — `es-419`

**Notas de la versión** [500] (110)

```
Actualización de seguridad: el motor PDF de MegaPDF ahora incluye las correcciones de seguridad más recientes.
```

## Español (España) — `es-ES`

**Notas de la versión** [500] (110)

```
Actualización de seguridad: el motor PDF de MegaPDF ahora incluye las correcciones de seguridad más recientes.
```
