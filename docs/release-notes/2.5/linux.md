# Linux — what's new, 2.5.1

The Linux channel's what's new is a `<release>` entry in
[`tools/linux/flatpak/ca.electricrv.MegaPDF.metainfo.xml`](../../../tools/linux/flatpak/ca.electricrv.MegaPDF.metainfo.xml).
AppStream sets no character limit; the `[4000]` below is nominal, there only so that
`check_copy.py` counts and derives these blocks the way it does the store fields.

Wording set by Dave on 2026-12-15 for 2.5.1 (#879). Three sentences, one per line, each
becoming one `<p>` in the metainfo:

1. the shared sentence every store carries, the PDF engine security update (#875, PR #877);
2. Linux on arm64, new in this release (#871, PR #872);
3. text on Linux now matching Windows and Mac (#873, PR #874).

2.5.0's entry, the About link to the support page (#730), stays in the metainfo below this
one. **Released with 2.5.1 on 2026-12-15.** **`FR-REVIEW #879`, `ES-REVIEW #879`: the French
and the Spanish below were reviewed** by Fable on 2026-12-15, all twelve locale-sentences approved, with its two
pre-approved French polishes taken. Any change needs another Fable review; the markers stay by design. The France and Spain blocks are derived by
`check_copy.py`, which also fails unless the metainfo's 2.5.1 entry carries exactly these
sentences, in this order, for each of its five languages.

## English — `en`

**Release description** [4000] (205)

```
Security update: MegaPDF's PDF engine now includes the latest security fixes.
MegaPDF now also runs on 64-bit ARM computers (arm64).
Text that you copy, find or export on Linux now matches Windows and Mac.
```

## Français (Canada) — `fr-CA`

**Description de la version** [4000] (309)

```
Mise à jour de sécurité : le moteur PDF de MegaPDF comprend maintenant les derniers correctifs de sécurité.
MegaPDF fonctionne maintenant aussi sur les ordinateurs ARM 64 bits (arm64).
Le texte que vous copiez, recherchez ou exportez sous Linux est maintenant identique à celui obtenu sous Windows et sur Mac.
```

## Français (France) — `fr`

**Description de la version** [4000] (309)

```
Mise à jour de sécurité : le moteur PDF de MegaPDF comprend maintenant les derniers correctifs de sécurité.
MegaPDF fonctionne maintenant aussi sur les ordinateurs ARM 64 bits (arm64).
Le texte que vous copiez, recherchez ou exportez sous Linux est maintenant identique à celui obtenu sous Windows et sur Mac.
```

## Español (Latinoamérica) — `es`

**Descripción de la versión** [4000] (264)

```
Actualización de seguridad: el motor PDF de MegaPDF ahora incluye las correcciones de seguridad más recientes.
MegaPDF ahora también funciona en equipos ARM de 64 bits (arm64).
El texto que copias, buscas o exportas en Linux ahora coincide con el de Windows y Mac.
```

## Español (España) — `es-ES`

**Descripción de la versión** [4000] (264)

```
Actualización de seguridad: el motor PDF de MegaPDF ahora incluye las correcciones de seguridad más recientes.
MegaPDF ahora también funciona en equipos ARM de 64 bits (arm64).
El texto que copias, buscas o exportas en Linux ahora coincide con el de Windows y Mac.
```
