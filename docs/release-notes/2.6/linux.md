# Linux — what's new, 2.6.0

The Linux channel's what's new is a `<release>` entry in
[`tools/linux/flatpak/ca.electricrv.MegaPDF.metainfo.xml`](../../../tools/linux/flatpak/ca.electricrv.MegaPDF.metainfo.xml).
AppStream sets no character limit; the `[4000]` below is nominal, there only so that
`check_copy.py` counts and derives these blocks the way it does the store fields.

Wording approved by Dave on 2026-12-28 for 2.6.0 (#932). Three lines, each one `<p>` in the metainfo: redaction, as in the stores (#822, #887, #893); Markdown export without reading scans, which Linux cannot do (#842 and others); and `--format layout`, new in this version (#882). **Draft: not yet released.** **`FR-REVIEW #932`, `ES-REVIEW #932`: the French and the Spanish below were reviewed** by Fable on 2026-12-28, with its required corrections made. Any change needs another Fable review; the markers stay by design. The France and Spain blocks are derived by `check_copy.py` in this folder: edit the Canadian or Latin American block, then run it.

## English — `en`

**Release description** [4000] (266)

```
Redaction now also removes the hidden copy some forms carry, and finds the redacted words in more bookmarks and attached files.
Exporting to Markdown gives cleaner headings, lists and bold text.
megapdf-cli extract --format layout keeps the rows of a table together.
```

## Français (Canada) — `fr-CA`

**Description de la version** [4000] (343)

```
Le caviardage retire maintenant aussi la copie cachée que contiennent certains formulaires, et trouve les mots caviardés dans davantage de signets et de fichiers joints.
L'exportation en Markdown donne des titres, des listes et du texte en gras plus nets.
megapdf-cli extract --format layout garde chaque ligne d'un tableau en un seul morceau.
```

## Français (France) — `fr`

**Description de la version** [4000] (343)

```
Le caviardage retire maintenant aussi la copie cachée que contiennent certains formulaires, et trouve les mots caviardés dans davantage de signets et de fichiers joints.
L'exportation en Markdown donne des titres, des listes et du texte en gras plus nets.
megapdf-cli extract --format layout garde chaque ligne d'un tableau en un seul morceau.
```

## Español (Latinoamérica) — `es`

**Descripción de la versión** [4000] (321)

```
La censura ahora también quita la copia oculta que llevan algunos formularios y encuentra las palabras censuradas en más marcadores y archivos adjuntos.
La exportación a Markdown produce títulos, listas y texto en negrita más limpios.
megapdf-cli extract --format layout mantiene cada fila de una tabla en una sola línea.
```

## Español (España) — `es-ES`

**Descripción de la versión** [4000] (321)

```
La censura ahora también quita la copia oculta que llevan algunos formularios y encuentra las palabras censuradas en más marcadores y archivos adjuntos.
La exportación a Markdown produce títulos, listas y texto en negrita más limpios.
megapdf-cli extract --format layout mantiene cada fila de una tabla en una sola línea.
```
