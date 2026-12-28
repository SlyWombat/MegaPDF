# Localisation glossary — English → French (Canada)

The one vocabulary every platform's catalogue follows. Same English concept,
same French word on Windows, macOS, Android and iOS. Add a row before you coin a
new term; a term that exists here is not re-translated per platform.

The Spanish sibling of this file is [localisation-glossary-es.md](localisation-glossary-es.md)
(#724); its main table covers every English term below, and a test keeps the two in step.

The exception is a platform's own idiom for its own system screen — Settings is
the one case of this so far (Dave, 2026-10-01): it is *Paramètres* on Windows
and Android, *Réglages* on iOS and macOS, each row below says so, and neither
row is a conflict with the other.

Conventions (OQLF, Canadian French):

- Non-breaking space (U+00A0) before `:` only — none before `?`, `!` or `;`.
- Quotation marks are guillemets with non-breaking spaces inside: `« {0} »`.
- *Courriel*, never *e-mail*; *enregistrer*, never *sauvegarder*.
- Sentence case for buttons and titles, as in the English.
- Product and brand names stay as they are: MegaPDF, Electric RV,
  Mega Woman, GitHub, Apache-2.0, Helvetica, Times, Courier.
- Language names are written in their own language: *English*, *Français (Canada)*.
- Units: *Mo* for MB. Numbers take the platform's culture formatting (`1,4 Mo`).
- Desktop says *cliquez*, mobile says *touchez*.

## Signatures: two different things, and the words for each (#602)

MegaPDF's own feature stamps a drawn, typed or photographed image on a page. A
document can also carry a cryptographic signature, which MegaPDF detects and
warns about before a save destroys it (#481). Same noun, same session, different
things — so the vocabulary is **Adobe's**, not ours, because it is what the PDF
specification calls these objects, what other viewers say when they report a
broken signature, and what the 2.2 warning already says.

| meaning | English | Français (Canada) |
|---|---|---|
| the drawn, typed or photographed mark someone places on a page | **electronic signature**, and in the interface simply *signature*, *sign*, *your signature* | **signature électronique**, et dans l'interface simplement *signature*, *signer*, *vos signatures* |
| a cryptographic signature backed by a certificate | **digital signature** | **signature numérique** |
| the certificate and private key behind one | **digital ID** | **ID numérique** (Adobe's own French interface; *identifiant numérique* if a sentence needs the long form) |

Rules that follow, and they are wording rules, not a rename:

- The graphic feature **keeps its friendly naming**: Signatures, sign, your
  signature / Signatures, signer, vos signatures. That is the word people look
  for in a toolbar.
- Nothing may suggest that placing a signature makes a document verifiable,
  tamper-evident, certified, legally binding or secure.
- *Sign* must not sit beside *secure*, *verified*, *authenticated* or
  *protected* in the same breath.
- Where a document's own cryptographic signature is meant, write **digital
  signature** / **signature numérique** on its first mention in that string; a
  later back-reference inside the same string may say just *signature* /
  *la signature*.
- *Protected* and *secure* / *protégé* and *sécurité* belong to the password
  feature. Keep them there.
- A digital signature does not encrypt anything: it signs a hash with a private
  key, and the document stays readable to anyone. Where that needs saying, say
  it — *signed with a certificate so a reader can verify it has not changed*,
  not *signed so nobody else can read it*.
- **"Digital Encrypted Signature" is withdrawn** (#601, #602) and must not
  appear in any string, listing, page or document. It is recorded here only so
  nothing claims the term again.

One thing to watch in French, raised rather than papered over: *signature
électronique* carries eIDAS connotations in France (*simple / avancée /
qualifiée*), so it is the right **glossary** word for the broad sense but not a
phrase to put in shipped copy about the mark someone places — shipped copy says
plain *signature*. *Signature numérique* has no such problem and is the
established French for the cryptographic sense.

| English | Français (Canada) | Notes |
|---|---|---|
| Open | Ouvrir | |
| Open a PDF | Ouvrir un PDF | |
| Open PDF… | Ouvrir un PDF… | #172, the iPad keyboard command (⌘O) in iPadOS 26's menu bar and the ⌘ overlay; the ellipsis because a picker follows |
| Save | Enregistrer | |
| Save As | Enregistrer sous | |
| Save a copy | Enregistrer une copie | |
| Save a smaller copy for email | Enregistrer une copie réduite pour courriel | |
| Your changes can't be undone after this | Vos modifications ne pourront plus être annulées ensuite | #633, desktops (Windows and macOS/Linux): the title of the question put before a save or a password change takes away what Undo could reach back to. Shared by both reasons, which differ only in the body |
| "Make marks & signatures permanent when saving" is on, so this save makes your changes part of the page. MegaPDF won't ask again while this document is open. | L'option «&nbsp;Rendre les marques et signatures permanentes à l'enregistrement&nbsp;» est activée&nbsp;: cet enregistrement intègre donc vos modifications à la page. MegaPDF ne vous le redemandera pas tant que ce document est ouvert. | #633, **Windows** body for a save with that setting on. Quotes the setting's own label (`FlattenToggle.Header`, above in the Settings rows) exactly; the last sentence is #558's once-per-open-document rule |
| "Flatten when saving" is on, so this save bakes your changes into the page. MegaPDF won't ask again while this document is open. | L'option «&nbsp;Aplatir à l'enregistrement&nbsp;» est activée&nbsp;: cet enregistrement intègre donc vos modifications à la page. MegaPDF ne vous le redemandera pas tant que ce document est ouvert. | #633, **macOS/Linux** body for a save with that setting on. Quotes `FlattenWhenSaving` exactly; the French is the Windows sentence with the Mac/Linux label, so the two read alike |
| Setting, changing or removing a password saves the document and opens it again. After that, what you've done so far can't be undone. | Définir, changer ou retirer un mot de passe enregistre le document et le rouvre. Ensuite, vous ne pourrez plus annuler ce que vous avez fait jusqu'ici. | #633, both desktops: the body for the Password command, asked every time (the reopen it describes resets the once-per-document flag anyway). Says *password*, never *encrypted* or *protected* |
| can't be undone (after a step that clears the undo history) | ne pourront plus être annulées / vous ne pourrez plus annuler | #633: the verb, never the bare noun « Annuler », which is also Cancel — and Cancel is a button in this very dialog (see the Undo and Cancel rows) |
| Shrink | Réduire | toolbar label |
| Shrink for email | Réduire pour courriel | UIA name |
| Print | Imprimer | |
| printer | imprimante | |
| network | réseau | macOS Local Network prompt (Info.plist) |
| Scroll up, down, left, right | Défiler vers le haut, le bas, la gauche, la droite | #144, accessible names of a scroll bar's arrow buttons |
| Page up, down, left, right | Une page vers le haut, le bas, la gauche, la droite | #144, accessible names of a scroll bar's track either side of the thumb |
| Undo | Annuler | |
| Redo | Rétablir | |
| Cancel | Annuler | same word as Undo; standard on every French OS |
| Continue | Continuer | |
| OK | OK | |
| Close | Fermer | |
| Done | Terminé | |
| Add | Ajouter | |
| Clear | Effacer | |
| Delete | Supprimer | |
| Delete (the key) | Suppr (Windows) / Supprimer (Mac) | the key's own name on each keyboard: a French Windows keycap reads *Suppr*, and « Supprimer la retire » would read as *deleting removes it* (#242) |
| Remove | Retirer | from a library or a page |
| Discard | Abandonner | |
| Share | Partager | #378, the OS share sheet row in the More menu |
| Share without saving | Partager sans enregistrer | #378, the unsaved-changes dialog's Share-flow button — deliberately not "Discard"/"Abandonner", since nothing is discarded (Fable review, 2026-09-26) |
| Couldn't share. Try again. | Impossible de partager. Réessayez. | #378, Android |
| share sheet | feuille de partage | #378, store copy only: Apple's own French for the iOS share sheet, and the phrase Google's French uses for Android's Sharesheet; neither app has the words as a string |
| Open with | Ouvrir avec | #376, #377, store copy only: the OS's own menu (Android's chooser, iOS's Files and Mail) that now offers MegaPDF; not an app string |
| tab | onglet | #348, the noun: Windows, Mac, Linux and every store block |
| Close tab | Fermer l'onglet | #348; the Mac menu writes it Close Tab, in title case, and the French does not change |
| Close window | Fermer la fenêtre | #348 |
| New window | Nouvelle fenêtre | #348 |
| Show Next Tab / Show Previous Tab | Afficher l'onglet suivant / Afficher l'onglet précédent | #348, macOS Window menu |
| {0}, tab | {0}, onglet | #348, the accessible name of a tab |
| {0}, unsaved changes, tab | {0}, modifications non enregistrées, onglet | #348, the same with the unsaved dot |
| Move tab to new window | Déplacer l'onglet vers une nouvelle fenêtre | #711, Windows: the tab's context menu, the keyboard way to drag a tab off the strip |
| Tab {0} moved to another window | Onglet {0} déplacé dans une autre fenêtre | #711, Windows: what Narrator says after a tab changes window |
| Move Tab to New Window | Déplacer l'onglet vers une nouvelle fenêtre | #711, Linux tab context menu; the Mac shows AppKit's own « Placer l'onglet dans une nouvelle fenêtre », never ours |
| Box to tick / Box, ticked | Case à cocher / Case cochée | #2, Windows: what a screen reader says for a drawn box before and after it is ticked |
| Don't save | Ne pas enregistrer | |
| Restore | Restaurer | |
| Signatures | Signatures | |
| Your signatures | Vos signatures | |
| Sign | Signer | |
| Draw | Dessiner | |
| Draw your signature | Dessinez votre signature | |
| Type your signature | Tapez votre signature | |
| Add from image… | Ajouter à partir d'une image… | |
| Photos | Photos | iOS picker |
| Signature name | Nom de la signature | |
| My signature | Ma signature | default name |
| Remove from library | Retirer de la bibliothèque | |
| Remove from Recent | Retirer des récents | #165 |
| Whiteout | Correcteur | the toolbar noun |
| Cover | Masquer | macOS verb |
| Cover an area with whiteout | Masquer une zone avec du correcteur | |
| Add text | Ajouter du texte | |
| Edit text | Modifier le texte | |
| Text | Texte | |
| Size | Taille | |
| Font | Police | |
| Find | Rechercher | |
| Search | Rechercher | |
| More | Plus | overflow menu: phones and the desktop toolbars (#143, #144); *Plus d'options* where the label is "More options" |
| Find in document | Rechercher dans le document | |
| No results | Aucun résultat | |
| Not found | Introuvable | |
| {0} of {1} | {0} sur {1} | match counter and page counter |
| Page {0} of {1} | Page {0} sur {1} | |
| Picture {0} of {1} | Image {0} sur {1} | #593, busy strip while shrinking for email. The desktops said « Image {0} de {1} », against the {0} of {1} row above; #593 put them back on it |
| Extract text | Extraire le texte | #142, #168, #356 — `megapdf-cli extract`; not yet a UI string, added ahead so #168's reflow view reuses it |
| Markdown | Markdown | #142, #168, #356 — `megapdf-cli --format md`; unchanged in French, as elsewhere on the platforms (product/brand-name-like technical terms) |
| Export as Markdown | Exporter en Markdown | #386, #409 — the phones' menu row beside Save a copy (iOS since #386, Android since #409) and their redact-confirmation dialog; the desktops' Save As Markdown option; a one-way, lossy text export, not a Save-a-copy PDF variant — the word is *Exporter*, not *Enregistrer*, on every platform |
| Markdown document | Document Markdown | #386, macOS/Linux Save As picker's Markdown file-type choice — "Markdown" itself unchanged, as above |
| Exported | Exporté | #386, the Markdown export's completion message — deliberately not "Saved"/"Enregistré" |
| Exported as Markdown | Exporté en Markdown | #386, Android's completion message |
| Couldn't export as Markdown. | Impossible d'exporter en Markdown. | #386, Android |
| Exported {0}. | {0} exporté. | #386, macOS/Linux's parameterized form of the same completion message, filename included |
| Exporting… | Exportation… | #386, busy strip while a Markdown export is written |
| Couldn't prepare the export. | Impossible de préparer l'exportation. | #386, Markdown export failure — the export-side twin of "Couldn't prepare the copy." |
| Couldn't export the text. | Impossible d'exporter le texte. | #386 |
| Could not export. | Impossible d'exporter. | #386, macOS/Linux's generic form of the same export-failure family — deliberately not "Could not save."/"Impossible d'enregistrer." |
| Next match | Résultat suivant | |
| Previous match | Résultat précédent | |
| Zoom in | Zoom avant | |
| Zoom out | Zoom arrière | |
| Fit width | Ajuster à la largeur | |
| Fit page | Page entière | |
| Actual size | Taille réelle | |
| Zoom and fit | Zoom et ajustement | |
| Zoom level | Niveau de zoom | #144, the toolbar's zoom menu button |
| {0}% | {0} % | #144, a zoom level; non-breaking space (U+00A0) before % |
| File, Edit, View, Tools | Fichier, Édition, Présentation, Outils | #144, macOS menu bar: the names macOS itself uses in French |
| Ctrl+Plus, Ctrl+Minus | Ctrl+Plus, Ctrl+Moins | #144, Windows zoom shortcuts in tooltips; Shift is *Maj* |
| Settings | Paramètres | Windows and Android — the word both platforms' own system settings use. **Not** Apple's word: iOS and macOS use *Réglages* instead (Dave, 2026-10-01; Fable's review found iOS carrying this Windows word and Android carrying Apple's — the per-platform split is the fix, not an override of it) |
| Settings (iOS/macOS) | Réglages | Apple's own word for its Settings screen, on the phone and on the Mac; see the exception noted on the row above. Previously mis-set to *Paramètres* on iOS, which is the error the exception records |
| Options | Options | macOS |
| Checkbox mark | Marque des cases à cocher | |
| Cross | Croix | |
| Check | Crochet | ✓ is a *crochet* in Canada |
| Filled square | Carré plein | |
| Theme | Thème | |
| Use system setting | Selon le système | |
| Light | Clair | |
| Dark | Sombre | |
| Language | Langue | |
| Use Windows setting | Selon Windows | |
| Reopen last file at startup | Rouvrir le dernier fichier au démarrage | |
| Make marks & signatures permanent when saving | Rendre les marques et signatures permanentes à l'enregistrement | |
| Flatten when saving | Aplatir à l'enregistrement | macOS |
| Check for updates at startup | Vérifier les mises à jour au démarrage | |
| About MegaPDF | À propos de MegaPDF | Windows Settings panel |
| Version {0} | Version {0} | |
| Free & open source · Apache-2.0 | Libre et à code source ouvert · Apache-2.0 | |
| Copyright © 2026 ElectricRV.ca Corporation. All rights reserved. | © 2026 ElectricRV.ca Corporation. Tous droits réservés. | |
| Special thanks to Mega Woman. | Merci tout spécial à Mega Woman. | |
| Third-party notices | Avis de tiers | |
| Recent | Récents | |
| Drag a PDF here, or click Open | Glissez un PDF ici ou cliquez sur Ouvrir | |
| Open. Fix. Save. Done. | Ouvrir. Corriger. Enregistrer. Terminé. | tagline |
| Password | Mot de passe | |
| Password required | Mot de passe requis | |
| That password wasn't right — try again. | Ce mot de passe est incorrect. Réessayez. | |
| "{0}" is protected. Enter its password to open it. | « {0} » est protégé. Entrez son mot de passe pour l'ouvrir. | |
| Owner password | Mot de passe du propriétaire | #131 |
| Unlock | Déverrouiller | #131 |
| Unlock with owner password… | Déverrouiller avec le mot de passe du propriétaire… | #131 |
| ~~restricted (changes)~~ | ~~restreint (les modifications)~~ | #131, **retired by #558**. The English never says *restricted*, *locked*, *protected* or *not allowed* of a permission bit any more, and the French never says *restreint* or *verrouillé*: those bits are advisory (any tool with the owner password clears them; plenty ignore them), so MegaPDF reports a *request* — see the rows below. Still correct for the Password command, which really is refused without the owner password |
| The author of this document asked that it not be changed. You can still change it — MegaPDF will say so first. | L'auteur de ce document a demandé qu'il ne soit pas modifié. Vous pouvez tout de même le modifier&#160;: MegaPDF vous le dira d'abord. | #558, ADR-004 decision 11: the persistent notice on opening a restricted document. Replaces #131's « Le propriétaire… a restreint les modifications. Pour le modifier, déverrouillez-le avec le mot de passe du propriétaire », which said a wall was there and named the password as the way through it. **auteur**, not *propriétaire*: the person reading this may be the owner |
| Change this document? / Rearrange these pages? / Copy these pages out? | Modifier ce document? / Réorganiser ces pages? / Extraire ces pages? | #558: the three titles, one per class of operation (the permission bit — ADR-004 decision 11c). A question, as *Modifier cette page?* (#139) already is |
| The author of this document asked that its contents not be changed. | L'auteur de ce document a demandé que son contenu ne soit pas modifié. | #558, the editing class: modify, fill-forms or annotate withheld |
| The author of this document asked that its pages not be reordered, removed or added to. | L'auteur de ce document a demandé que ses pages ne soient pas réordonnées, retirées ni complétées. | #558, the assembly class: assemble-and-modify withheld. **Since #800 the desktops' `PageToolsRestricted`** too (replaces « Ce document ne permet pas de modifier ses pages. Son mot de passe de propriétaire le déverrouillerait »). No way-through sentence, as on the phones: the restricted-document banner already carries the Unlock button |
| The author of this document asked that nothing be copied out of it. | L'auteur de ce document a demandé que rien n'en soit copié. | #558, the extraction class: copy withheld. **Since #800 the desktops' `ExtractRestricted`** (new key: Windows' extract refusal used to borrow `PageToolsRestricted`, Avalonia's `ActionRestricted`), word for word |
| That's a request rather than a lock, so it's your call. The request stays in the document, and MegaPDF won't ask again while it's open. | C'est une demande et non un verrou&#160;: à vous de décider. La demande reste dans le document, et MegaPDF ne vous le redemandera pas tant qu'il est ouvert. | #558: the one sentence all three questions share — **demande**, never *restriction*; **verrou** appears only to be denied. Says the request survives the change (a save keeps the document's security) and discloses the grain of the asking, so the second sentence is the promise the once-per-document rule keeps. One string rather than three, so three languages cannot drift apart on it |
| asked (of a permission bit) | a demandé | #558: the verb for every advisory permission, on all four platforms. *The author asked that…*, « L'auteur a demandé que… ». Never *requires*, *forbids*, *doesn't allow*; never *exige*, *interdit*, *n'autorise pas* |
| The author of that file asked that nothing be copied out of it, so its pages can't be added here. | L'auteur de ce fichier a demandé que rien n'en soit copié, alors ses pages ne peuvent pas être ajoutées ici. | #800, both phones: the page-tools refusal when the file being imported has its copy permission off (the *source* file, not the open document). MegaPDF really does refuse here, so the sentence is #558's extraction-class row (*nothing be copied out of it*) with *that file*, plus the consequence. Replaces « Ce fichier n'autorise aucune copie de son contenu… » |
| The author of this document asked that it not be changed. Unlock it with the owner password to edit it. | L'auteur de ce document a demandé qu'il ne soit pas modifié. Déverrouillez-le avec le mot de passe du propriétaire pour le modifier. | #800, iOS (and, in the next lines, the desktops): the notice on a restricted open and on every refused edit. iOS has not taken #558's ask-first flow, so it still refuses until the owner password is entered and the unlock path stays named; the first sentence is the notice row's (above) word for word. Replaces « Le propriétaire de ce document a restreint les modifications… », #131's. When iOS and the desktops take the ask-first flow this row goes and the notice row above serves. **Since #800 also the desktops** (Windows `RestrictedNoticeBar.Message`, Avalonia `RestrictedBanner` and `ActionRestricted`): they have not taken the ask-first flow either, so they still refuse and the unlock path stays named. Replaces « Le propriétaire de ce document a restreint ce qu'on peut en faire; certains outils ne sont pas disponibles » and « Le propriétaire du document ne permet pas cette action… ». One sentence for the heads-up and for the refused edit, so the two can't drift |
| Enter the owner password to allow every change to this document. | Entrez le mot de passe du propriétaire pour permettre toutes les modifications de ce document. | The unlock dialog's body (Android `security_unlock_body`, since #131) and, since #800, the footer of iOS's unlock sheet, which replaces « Le propriétaire de ce document a restreint ce qui peut y être modifié… ». Says what the owner password does and never what the owner forbade. The desktops' unlock dialog uses the next row, which is this one with the file name |
| Enter the owner password to allow every change to “{0}”. | Entrez le mot de passe du propriétaire pour permettre toutes les modifications de «&#160;{0}&#160;». | #800, desktops: the unlock dialog's prompt (`UnlockPrompt`, both). The row above with the file name in place of *this document*, because the desktops' dialog is the only place the file is named and the retry prompt (*Ce mot de passe n'a pas déverrouillé «&#160;{0}&#160;»*) already names it. Replaces « Le propriétaire de «&#160;{0}&#160;» a restreint ce qu'on peut en faire… » |
| The author of this document asked that its contents not be changed, so it can't be redacted. | L'auteur de ce document a demandé que son contenu ne soit pas modifié, alors il ne peut pas être caviardé. | #800, iOS: the redaction refusal. The editing-class row (above) word for word, with the consequence. Android's `redact_needs_permission` said the same thing the old way and nothing referenced it, so it was deleted rather than reworded. **Since #800 also the desktops** (`RedactNeedsPermission`, both): replaces « Ce document n'autorise pas les modifications; il ne peut pas être caviardé » |
| Without the owner password, MegaPDF can't make that change. Unlock the document first. | Sans le mot de passe du propriétaire, MegaPDF ne peut pas effectuer cette modification. Déverrouillez d'abord le document. | #800, both phones (Android `security_restricted_edit`, iOS `PdfError.restricted`): setting, changing or removing the document's password without full access. Not an advisory bit — there is no credential to write a new copy with — so it stays a refusal and names what is missing: the Password command's exception in the *restricted (changes)* row above. Never *n'autorise pas*. **Since #800 also the desktops** (Windows `ErrorRestricted`, Avalonia `ErrorRestricted`, split out of `ActionRestricted`): `DocumentRestrictedException` is thrown only by the Password command's two saves, so it is this credential refusal and never an advisory bit |
| {0} selected (phone page-grid title while pages are ticked) | Sélection&#160;: {0} | #801, Android and iOS: the noun form, which has no number to agree with. « {0} sélectionnées » read « 1 sélectionnées » at one, and French treats 0 and 1 as singular. **U+00A0 before the colon in fr-CA as well as fr-FR** (Québec keeps the space before a colon), verified by code point |
| Set password | Définir un mot de passe | #131 |
| Remove password | Retirer le mot de passe | #131; *Retirer*, as for Remove |
| crash recovery | récupération après une fermeture inattendue | #131, desktops |
| This form is built to be filled in with Adobe Reader. You can still view, print, save and share it here — only filling it in isn't possible. | Ce formulaire est conçu pour être rempli dans Adobe Reader. Vous pouvez tout de même l'afficher, l'imprimer, l'enregistrer et le partager ici — seul le remplir n'est pas possible. | #456, #457: the dynamic-XFA notice (desktop banner/InfoBar, iOS's persistent `DynamicXfaBanner`). Says what still works before naming the one thing that doesn't, per the house rule against implying the whole document is broken |
| This form needs Adobe Reader to fill in. | Ce formulaire doit être rempli dans Adobe Reader. | #457: said instead of arming signature/checkmark placement on a dynamic-XFA document (desktop, iOS) — explains rather than silently landing the mark nowhere |
| Get Adobe Reader | Obtenir Adobe Reader | #457, the notice's action button/link (desktop, iOS). Opens the same reader-download page (adobe.com/go/reader_download) the document's own placeholder text already names (#456), not a different link of our own |
| Save over the signed original? | Enregistrer par-dessus l'original signé? | #476, #481 phase 1 (iOS): the Save confirmation's title when the open document carries a signature and no redaction marks are pending. Reused for the Password sheet's own confirmation, which writes over the file the same way |
| This document has a digital signature. Saving here will invalidate it. Save a copy to keep the signed original intact. | Ce document porte une signature numérique. L'enregistrer ici invalidera la signature. Enregistrez une copie pour garder l'original signé intact. | #476, #481: the ordinary-signature wording — says what will happen, then the safe alternative |
| This document is certified as closed to changes. Saving here will invalidate that certification. Save a copy to keep the signed original intact. | Ce document est certifié fermé aux modifications. L'enregistrer ici invalidera cette certification. Enregistrez une copie pour garder l'original signé intact. | #476, #481: the certification (`/DocMDP`) wording — measured as the common case, not the edge case (33/33 of #476's real corpus), so it says the document is *certified closed to changes*, not merely that a signature will stop verifying |
| Overwrite the signed original | Écraser l'original signé | #481, the Save confirmation's destructive button, ordinary signature |
| Save over the certified original? | Enregistrer par-dessus l'original certifié? | #481, found missing by #602's audit: the Password sheet's confirmation title when the document carries a certification (/DocMDP) signature — the twin of *Save over the signed original?*, which the sheet reuses for an ordinary one |
| This document has a digital signature. Saving here will invalidate it. | Ce document porte une signature numérique. L'enregistrer ici invalidera la signature. | #481, found missing by #602's audit: the Password sheet's own message. Shorter than the Save confirmation's because the sheet offers Continue/Cancel, not Save a copy |
| This document is certified as closed to changes. Saving here will invalidate that certification. | Ce document est certifié fermé aux modifications. L'enregistrer ici invalidera cette certification. | #481, found missing by #602's audit: the certification twin of the message above |
| Overwrite the certified original | Écraser l'original certifié | #481, the same button, certification signature |
| This document is also digitally signed; overwriting it will invalidate the signature too. | Ce document porte aussi une signature numérique; l'écraser invalidera aussi la signature. | #481: appended to the redaction confirmation's (#173) message when the document is also signed, rather than asking a second question for the same write |
| This document is also certified as closed to changes; overwriting it will invalidate that certification too. | Ce document est aussi certifié fermé aux modifications; l'écraser invalidera aussi cette certification. | #481, the certification twin of the note above |
| This document's digital signature doesn't carry over to the copy. | La signature numérique de ce document ne sera pas reportée dans la copie. | #481, #602: the quiet, once-per-open note on Save a copy for a signed document — the common, already-safe path still deserves to know the copy isn't signed |
| ~~This document is signed~~ | ~~Ce document est signé~~ | #476, #481; **retired by #602, and #576 arrived at the same replacement independently** — it was the one place the desktop could be read as talking about the picture someone places with the Signatures tool. #602's rule: say *digital signature* where the document's own cryptographic signature is meant |
| This document has a digital signature | Ce document porte une signature numérique | #476, #481, #602: Save's warning before overwriting a signed original (ordinary/approval signature), desktop. Says *digital signature* so the title cannot be read as "you have signed this" in a session where the user also placed a signature from the library |
| Saving will leave that signature invalid. MegaPDF rewrites the whole file when it saves, so the signature no longer describes the file it signed, and no way of saving can keep it valid. Save a copy to keep the signed original intact. | L'enregistrement rendra cette signature invalide. MegaPDF réécrit le fichier au complet lorsqu'il enregistre&nbsp;: la signature ne décrit donc plus le fichier qu'elle a signé, et aucune façon d'enregistrer ne peut la garder valide. Enregistrez une copie pour garder l'original signé intact. | #476, #481, #576: it says the save breaks the signature and that nothing can prevent it — #476 is closed as an accepted, permanent limitation, so "no way of saving" is a fact rather than a hedge |
| This document is certified against changes | Ce document est certifié contre toute modification | #476, #481, #602: shown instead of the row above when the signature carries a /DocMDP certification — measured as the common case, not the rare one, on real signed documents (33/33 of #476's corpus) |
| This document's digital signature certifies it — its author declared that it should not be changed at all. Saving will leave that signature invalid: MegaPDF rewrites the whole file when it saves, so the signature no longer describes the file it signed, and no way of saving can keep it valid. Save a copy to keep the signed original intact. | La signature numérique de ce document le certifie — son auteur a déclaré qu'il ne devait subir aucune modification. L'enregistrement rendra cette signature invalide&nbsp;: MegaPDF réécrit le fichier au complet lorsqu'il enregistre, la signature ne décrit donc plus le fichier qu'elle a signé, et aucune façon d'enregistrer ne peut la garder valide. Enregistrez une copie pour garder l'original signé intact. | #476, #481, #576, #602 |
| Signed on {0}. | Signé le {0}. | #576: names the signature by the date it records — the signer's own stated date, not converted to the reader's timezone, because a signature says when its signer thought they signed. Present on 33 of 33 of #476's real signed documents |
| The signer gave this reason: “{0}” | Le signataire a donné cette raison&nbsp;: «&nbsp;{0}&nbsp;» | #576: the signature's own /Reason, in the signer's words — frequently the most identifying thing a document says about its signature, and present on 33 of 33 of #476's. Long: the real ones run to 86 and 118 characters |
| This document has {0} digital signatures. | Ce document a {0} signatures numériques. | #576: said instead of naming one, when there is more than one — naming "the signature" beside four would name the first and imply it is the only one |
| Also remove the signature, which will no longer be valid | Supprimer aussi la signature, qui ne sera plus valide | #576: Dave's tick in the dialog body rather than a fourth button, ticked by default. His own sketch said "the invalid signature"; before the save that invalidates it the tense is wrong, which is the only change from his wording. *Supprimer*, not *retirer*: the same verb the app uses everywhere else for removing something |
| Left in, it travels with the file being saved and goes on claiming to describe a file it no longer describes, so MegaPDF and other readers report that file as signed. The document you opened is not changed either way — this reaches only the file being written. And a digital signature says a file has not changed since it was signed: it has never kept anyone from opening this document, so a file saved without it is readable by exactly the same people. | Si elle reste, elle suit le fichier enregistré et continue d'affirmer qu'elle décrit un fichier qu'elle ne décrit plus&nbsp;: MegaPDF et les autres lecteurs présenteront donc ce fichier comme signé. Le document que vous avez ouvert n'est modifié en aucun cas — ce choix ne touche que le fichier enregistré. Et une signature numérique indique qu'un fichier n'a pas changé depuis sa signature&nbsp;: elle n'a jamais empêché qui que ce soit d'ouvrir ce document, alors un fichier enregistré sans elle est lisible par exactement les mêmes personnes. | #576, #602: what the tick means. Three things it must keep saying — the original file is untouched, the choice reaches only the file being written, and a digital signature is not encryption and never was. No *protégé*, *sécurisé*, *verrouillé* or *chiffré* anywhere near it: those belong to the password feature |
| ~~The signature on the original doesn't carry over to this copy.~~ | ~~La signature de l'original ne s'applique pas à cette copie.~~ | #476, #481; **retired by #576, as untrue rather than as a rewording.** The signature dictionary does carry over — `FPDF_SaveAsCopy` re-serialises it, measured on 98 of 98 saved files in #476 §5a, and confirmed for #576 with poppler's `pdfsig` on a real GPO document: the copy is still listed as signed, byte ranges and all. Only the validity does not carry over |
| ~~The original's digital signature doesn't carry over to this copy.~~ | ~~La signature numérique de l'original ne s'applique pas à cette copie.~~ | #602's rewording of the row above, **retired by #576 for the same reason the row above is: it is not true.** The signature dictionary does carry over — `FPDF_SaveAsCopy` re-serialises it, measured on 98 of 98 saved files in #476 §5a and confirmed for #576 with poppler's `pdfsig` on a real GPO document, which still lists the copy as signed. #602 made the sentence clearer without knowing it was false; only the *validity* fails to carry over |
| The copy carries the original's digital signature, and it is no longer valid. | La copie porte la signature numérique de l'original, et celle-ci n'est plus valide. | #476, #481, #576: said once, quietly, after a Save a copy that kept the signature — never a dialog to dismiss |
| Saved. The copy carries the original's digital signature, and it is no longer valid. | Enregistré. La copie porte la signature numérique de l'original, et celle-ci n'est plus valide. | #729 (iOS): the same fact as the row above, in one notice with « Enregistré », shown once per open after the export sheet closes, so that neither notice replaces the other |
| Saved without the document's digital signature. The document you opened is unchanged. | Enregistré sans la signature numérique du document. Le document que vous avez ouvert est inchangé. | #576: said once, quietly, after a save that removed the signature. It repeats that the opened document is untouched, because that is the promise the tick made |
| Save a copy, keeping the invalid signature | Enregistrer une copie en gardant la signature invalide | #576, iOS: the signature-confirm sheet's own row for keeping the author's bytes verbatim — SwiftUI's `confirmationDialog` has no room for a `Toggle` the way the other platforms' dialogs can host a checkbox inline, so the choice is two explicit rows instead; the plain "Save a copy" row above it removes the signature by default |
| Copy | Copier | #710, iOS: the system edit menu's item over a text selection; the system's own French |
| This page has no text to select. | Cette page ne contient aucun texte à sélectionner. | #710, iOS: long press on a scan |
| The author of this document asked that nothing be copied out of it. | L'auteur de ce document a demandé que rien n'en soit copié. | #710, iOS notice (and Android toast): the copy permission is off; the text still selects. Reuses #558's extraction-class row (above) word for word; Dave 2026-10-23: the phones follow #558, replacing « Le propriétaire… n'autorise pas la copie de son texte ». Not "chiffrement" or "protégé": it is a request, not encryption |
| Start of selection / End of selection | Début de la sélection / Fin de la sélection | #710, iOS: VoiceOver names of the two handles; Android: the same words, TalkBack's names for them |
| Next word / Previous word | Mot suivant / Mot précédent | #710, Android: the two TalkBack custom actions on each selection handle, moving that end one word later or earlier |
| This field is read-only. | Ce champ est en lecture seule. | #712, iOS: a form field marked read-only by its author |
| Save as a copy, keeping the invalid signature | Enregistrer une copie en gardant la signature invalide | #576, iOS: the *redaction*-confirm sheet's twin of the row above, keyed "Save **as a** copy" rather than "Save a copy" because that is what its own plain row is already keyed — same French either way, since French does not need the English distinction |
| Saved. The copy carries the document's digital signature, and it is no longer valid. | Enregistré. La copie porte la signature numérique du document, et celle-ci n'est plus valide. | #576, Android's own idiom: a snackbar message starting "Saved.", and naming the document rather than the original, since Android's string never otherwise mentions "the original" — the canonical row above is Windows/Avalonia's own phrasing |
| Change this page? | Modifier cette page? | #139, title of the warning below |
| Changing this page may slightly alter parts of it you haven't touched. | Modifier cette page pourrait légèrement changer des parties que vous n'avez pas touchées. | #139, once per page before a whiteout, text box or removal on a page PDFium's rewrite would alter; *changer*, not *altérer* |
| Unsaved changes | Modifications non enregistrées | |
| Save changes to {0}? | Enregistrer les modifications de {0}? | |
| Your changes will be lost if you don't save them. | Vos modifications seront perdues si vous ne les enregistrez pas. | |
| Restore unsaved changes? | Restaurer les modifications non enregistrées? | |
| This document has unsaved changes. They won't be in the shared copy unless you save first. | Ce document contient des modifications non enregistrées. Elles ne feront pas partie de la copie partagée si vous ne l'enregistrez pas d'abord. | #378, unsaved-changes alert's Share-case message |
| Couldn't open that file | Impossible d'ouvrir ce fichier | |
| This file is too large for MegaPDF to open. | Ce fichier est trop volumineux pour que MegaPDF puisse l'ouvrir. | #147; *volumineux* for a file's size, never *gros* |
| Couldn't save | Impossible d'enregistrer | |
| Couldn't shrink | Impossible de réduire | |
| Couldn't export | Impossible d'exporter | Windows Save As → Markdown export error title (#386); short-title twin of the fuller iOS "Couldn't export the text."/"Couldn't prepare the export." above |
| Couldn't update | Impossible de mettre à jour | |
| Save first | Enregistrez d'abord | |
| Nothing to shrink | Rien à réduire | |
| Shrinking wouldn't make this document any smaller. | La réduction ne rendrait pas ce document plus petit. | #6, both desktops: the notice when the smaller copy would not be smaller than the file on disk (Windows body under *Couldn't shrink*; Mac/Linux status line). *réduire*/*document* as above; says nothing failed Also the phones' copy that would not be smaller (#593). |
| Smaller copy saved | Copie réduite enregistrée | |
| Smaller copy ready | Copie réduite prête | #593, title of the phones' result sheet |
| The document you have open is unchanged. | Le document ouvert n'est pas modifié. | #593, under Was/now on the phones' result sheet |
| Was {0} MB, now {1} MB. Saved as {2}, ready to email. | Avant : {0} Mo, après : {1} Mo. Enregistrée sous {2}, prête pour le courriel. | #632, the Windows shrink notice; Mac/Linux say this on the status line in their own words |
| Saved | Enregistré | |
| Saving… | Enregistrement… | |
| Opening… | Ouverture… | busy strip (#145) |
| Checking the saved file… | Vérification du fichier enregistré… | busy strip, while a save is read back (#145) |
| Checking this page… | Vérification de cette page… | page spinner, the #139 check and the text-edit check (#145) |
| Applying… | Modification en cours… | page spinner while a change is made (#145); « Application… » alone would read as *the app*, and the long form was three times the English on the smallest label in the app (#242) |
| Searching… | Recherche… | busy strip (#145) |
| Making a smaller copy… | Création d'une copie réduite… | busy strip, shrink for email (#145) |
| Preparing to print… | Préparation de l'impression… | busy strip (#145) |
| Restoring your edits… | Restauration de vos modifications… | busy strip, crash recovery (#145) |
| Do you want to save the changes made to the document “{0}”? | Voulez-vous enregistrer les modifications apportées au document « {0} »? | macOS unsaved-changes sheet (#145); Windows keeps "Save changes to {0}?" |
| Don't Save | Ne pas enregistrer | macOS button, title case (#145) |
| Couldn't print | Impossible d'imprimer | (#145) |
| Couldn't make that change | Impossible d'effectuer cette modification | (#145) |
| The change could not be made. | La modification n'a pas pu être effectuée. | macOS status line (#145) |
| Couldn't restore your edits | Impossible de restaurer vos modifications | (#145) |
| Couldn't search this document. | Impossible de rechercher dans ce document. | Android (#145) |
| Couldn't move this signature | Impossible de déplacer cette signature | Android (#145) |
| PDF document | Document PDF | file-type name |
| Markdown document | Document Markdown | Windows Save As file-type name (#386); *Markdown* itself is unchanged in French — see its own glossary row above |
| {name} - edited | {name} - modifié | suggested file name |
| {name} - smaller | {name} - réduit | suggested file name |
| Scanned image | Image numérisée | |
| scanned page | page numérisée | (#683) |
| text recognition | reconnaissance de texte | (#683) |
| Read the scanned pages? | Lire les pages numérisées? | (#683) |
| Read and export | Lire et exporter | button (#683) |
| Export without reading | Exporter sans lire | button (#683) |
| Reading scanned pages… | Lecture des pages numérisées… | (#683) |
| Read scanned pages | Lire les pages numérisées | switch, phones' export sheet (#683) |
| Export | Exporter | button, phones' export sheet (#683) |
| Esc cancels | Échap pour annuler | |
| Update | Mettre à jour | |
| Restart now | Redémarrer maintenant | |
| A new version of MegaPDF is available ({0}). | Une nouvelle version de MegaPDF est disponible ({0}). | |
| Make MegaPDF your PDF app? | Faire de MegaPDF votre application PDF? | |
| Choose default apps | Choisir les applications par défaut | |
| Something went wrong. | Une erreur s'est produite. | generic error body, technical detail follows on its own line |
| Tap the page where the text should go | Touchez la page à l'endroit où placer le texte | mobile |
| Tap the page where the signature should go | Touchez la page à l'endroit où placer la signature | mobile |
| Signature added | Signature ajoutée | |
| Signature {0} | Signature {0} | default mobile name, persisted |
| Redact | Caviarder | #173. The verb Termium and the Quebec public service use for removing content from a document; "expurger" is the alternative and is less specific. **For francophone review.** |
| Redaction | Caviardage | #173 |
| Marked for redaction | Marqué pour caviardage | #173 |
| Selects this mark. | Sélectionne cette marque. | #644, iOS VoiceOver hint on a redaction mark; Apple's hint style says what happens, never the gesture |
| Remove content from the file | Retirer du contenu du fichier | #173. "Retirer" (take out), not "supprimer" (delete), because the point is that it leaves the file |
| Cover an area — this doesn't remove what's under it | Masquer une zone : ce qui est dessous n'est pas retiré | #173. The whiteout tooltip, reworded so the tool says what it does |
| Whiteout covers — it doesn't remove | Le correcteur masque sans rien retirer | #173 first-use hint; no comma splice (#242) |
| Save as a copy | Enregistrer une copie | #173 |
| Overwrite the original | Remplacer l'original | #173 |
| -redacted | -caviardé | #173 file-name suffix. With its accent, like the app's other suggested names (`{0} - modifié`, `{0} - réduit`); without it it reads as the verb *il caviarde* (#242) |
| {0} areas redacted: {1} | {0} zones caviardées : {1} | #173 summary after saving |
| {0} attached files | {0} fichiers joints | #822/#887, in the redaction summary, after annotations; one is *1 fichier joint*. FR-REVIEW #822 |
| a hidden copy of the form | une copie cachée du formulaire | #822, in the redaction summary: the form's XFA data. Lower case, it sits in a list. FR-REVIEW #822 |
| {0} off | {0} : désactivé | #268, Windows: spoken when Add text, Whiteout or Redact turns off; {0} is the tool's label |
| Nothing was removed | Rien n'a été retiré | #173, when a redaction fails closed |
| About MegaPDF | À propos de MegaPDF | #176, macOS app menu and the window it opens; every platform spells the product MegaPDF (2026-09-18) |
| Version {0} ({1}) | Version {0} ({1}) | #176; the build number only appears once it differs from the version |
| Third-Party Notices… | Avis de tiers… | #176, the button that opens the notices window |
| The notices file is missing from this build. | Le fichier des avis est absent de cette version. | #176 |
| Window | Fenêtre | #176, macOS menu bar |
| Help | Aide | #176, macOS menu bar |
| Support (the link to the support page) | Soutien | #730, About on every platform; « Soutien » and « page de soutien » are the website's own words for the page (#845), so the link names the page it opens. FR-REVIEW |
| Source code (the link to the GitHub repository) | Code source | #730, About on every platform. FR-REVIEW |
| Minimize | Minimiser | #176, macOS Window menu. macOS's own word, read from AppKit's MenuCommands.loctable (fr and fr_CA alike) on the Mac mini, 2026-09-19 (#242) |
| Zoom | Zoom | #176, macOS Window menu; the same word in French |
| Hide {0} | Masquer {0} | #191, macOS app menu. These five are macOS's own words, copied from TextEdit's Edit.loctable rather than translated — fr and fr-CA are identical there |
| Hide Others | Masquer les autres | #191 |
| Show All | Tout afficher | #191 |
| Quit {0} | Quitter {0} | #191 |
| Services | Services | #191, the system's submenu; the same word in French |
| Show in Finder | Afficher dans le Finder | #165, macOS context menu on a recent document. Apple's own wording (Migration.loctable) |
| Show in Files | Afficher dans Fichiers | #165, iOS context menu. **For francophone review** — not confirmed against an Apple catalogue |
| Save to Files | Enregistrer dans Fichiers | #593, iOS result sheet; iOS's own name for the Files app, as in the row above. **For francophone review** |
| {0}, in {1} | {0}, dans {1} | #165, the accessible name of a recent document: the file name and where it lives |
| Not found · {0} | Introuvable · {0} | #165, a recent document that is no longer where it was |
| iCloud Drive | iCloud Drive | #165; the Files app's sidebar says iCloud Drive in French too |
| On My iPhone / On My iPad | Sur mon iPhone / Sur mon iPad | #165, where a recent file lives |
| Downloads | Téléchargements | #165; on macOS the folder's name comes from the system (displayNameAtPath:), not from here |
| Couldn't show {0} in the Finder. | Impossible d'afficher {0} dans le Finder. | #165 |
| Built for Adobe Reader | Conçu pour Adobe Reader | #456/#457, the dynamic-XFA banner's title — persistent, on the document, not a dialog or a snackbar |
| This form is designed to be filled in using Adobe Reader. MegaPDF can't fill it in, but you can still view, save, share and export it. | Ce formulaire est conçu pour être rempli avec Adobe Reader. MegaPDF ne peut pas le remplir, mais vous pouvez quand même le consulter, l'enregistrer, le partager et l'exporter. | #456/#457, the banner's body — says plainly what still works, rather than implying the document is unusable |
| Get Adobe Reader | Obtenir Adobe Reader | #456/#457, the banner's link — the same address (adobe.com/go/reader_download) the form's own placeholder page names |
| This form can only be filled in using Adobe Reader. | Ce formulaire ne peut être rempli qu'avec Adobe Reader. | #456/#457, shown when Sign or Add text is armed on a dynamic-XFA document: explains rather than silently doing nothing |
| Form field | Champ de formulaire | #701, iOS: the title of the editor opened by tapping a PDF form's text field. *Champ*, as in Adobe's French interface; the same word the other platforms use when they name a form field |
| This will invalidate the digital signature | Ceci invalidera la signature numérique | #476/#481/#602, the overwrite-warning dialog's title for an ordinary (non-certification) signature — asked only at the point of Save, never a banner on open |
| MegaPDF rewrites the whole file when it saves, so the document's digital signature will no longer verify once you save here. Save a copy instead to leave the signed original untouched. | MegaPDF réécrit le fichier au complet lors de l'enregistrement, donc la signature numérique du document ne sera plus valide une fois que vous aurez enregistré ici. Enregistrez plutôt une copie pour laisser l'original signé intact. | #476/#481, the ordinary case's body — Save a copy is offered as the prominent, already-safe choice |
| This document does not allow changes | Ce document n'autorise aucune modification | #476/#481, the certification (/DocMDP) case's title — stronger wording: a DocMDP permission can forbid modification outright, not merely be invalidated by it. Measured as the common case on real signed documents (33/33 in the #476 corpus), not the edge case |
| This document was certified not to be modified — its author declared that no changes are allowed at all. Saving here will break that certification as well as the digital signature. Save a copy instead to leave the signed original untouched. | Ce document a été certifié comme ne pouvant être modifié — son auteur a déclaré qu'aucune modification n'est permise. L'enregistrer ici brisera cette certification en plus de la signature numérique. Enregistrez plutôt une copie pour laisser l'original signé intact. | #476/#481, the certification case's body |
| Saved. The digital signature doesn't carry over to a copy. | Enregistré. La signature numérique ne se transfère pas à une copie. | #476/#481/#602, shown once and quietly after Save a copy of a signed document — the signed original is untouched, but the new copy is not itself signed either |
| Reading mode | Mode lecture | #168 decision 1 / #505 — the name on every platform. Not *Mode de lecture*: the shorter form is what the View menu and the mobile More menus carry, and it matches Acrobat's and Word's French |
| Enter Full Screen / Exit Full Screen | Activer le mode plein écran / Désactiver le mode plein écran | #505, the View menu item — macOS's own French for this item, so it reads as the system's rather than as ours |
| Reading mode on / Reading mode off | Mode lecture activé / Mode lecture désactivé | #505, announced to a screen reader on entering and leaving |
| Exit | Sortir | #505, the reading pill's last button. Never *Quitter*, which is Quit |
| Exit reading mode | Sortir du mode lecture | #505, the accessible name and tooltip of that button |
| Reading controls | Commandes de lecture | #505, the accessible name of the floating pill |
| Previous page / Next page | Page précédente / Page suivante | #505, the reading pill. Distinct from the find bar's *Précédent* / *Suivant*, which are about matches |
| Go to page | Aller à la page | #505, the reading pill's page number opens a box to type one into |
| Page colours | Couleurs de la page | #511, the Options row. British spelling in the English, as everywhere else in this app |
| Normal / Sepia / Night | Normales / Sépia / Nuit | #511, the three page colours. *Normales* agrees with *couleurs*, the label above the list |
| Night inverts the page, pictures included. | Le mode nuit inverse la page, images comprises. | #511, said in the settings copy because it is a decision (#168 decision 3), not a defect: a photograph reads as a negative at night |
| Open documents in reading mode | Ouvrir les documents en mode lecture | #511, the Options checkbox; off by default (#168 decision 2) |
| Page %lld of %lld | Page %1$lld sur %2$lld | #506, what VoiceOver hears on the phones' reading bar, whose page number shows as digits with no room for words |
| Page | Page | #506, the field in the phones' *Go to page* box. The same word in French |
| Go | Aller | #506, the button that goes to the typed page number. Shorter than *Aller à la page*, which is the box's own title above it |
| Settings… | Réglages… | #512, the iOS ⋯ menu row that opens the settings sheet. *Settings* itself is *Réglages* on iOS — Apple's own idiom — not *Paramètres*, which is Windows and Android's word (see the Settings exception rows above); both were briefly swapped in the shipped strings (Fable review, 2026-10-01) |
| Reading | Lecture | #512, the section of reading preferences in the iOS settings sheet. The noun on its own, not *Mode lecture*: the section holds page colours, which apply whether or not reading mode is on |
| Hide the tools and read the page (Ctrl+H) | Masquer les outils et lire la page (Ctrl+H) | #504, the Windows-only tooltip on the Reading mode command. "The tools", not "the toolbar": on Windows the command also sits in the "…" overflow, where the row itself is not what goes |
| Copy (selected text) | Copier | #710, the desktops' page context menu and the Mac's Edit menu. The verb, as every OS's own Copy says it; not *Copie*, which is the noun in *Enregistrer une copie* |
| Select all / Select All | Tout sélectionner | #710, the desktops' page context menu and the Mac's Edit menu; the same words the phones' page tools already use (`pages_select_all`). Title case in the Mac's English only, its menu idiom |
| The author of this document asked that nothing be copied out of it. (Copy unavailable) | L'auteur de ce document a demandé que rien n'en soit copié. | #710 reuses #558's extraction-class row word for word as the reason Copy is greyed on a document without the copy permission: selecting still works, only Copy is off. A request, never *interdit* |
| Selected: {0} (announced) | Sélectionné : {0} | #710, the desktops: what Narrator or VoiceOver says when a text selection settles; {0} is the first 80 characters of the selection. Spoken only. The Canadian rule: U+00A0 before the colon; France derives its own |
| Copied (announced) | Copié | #710, the desktops: spoken after a successful copy; the past participle, as the Android toast says it (*select_copied*) |

## Français (France)

France French is not translated separately: `tools/gen_strings.py fr-fr`
derives it from the Canadian catalogues with the table below, then applies
France punctuation (a non-breaking space before `?`, `!` and `;` as well as
`:`). Add a row here **and** to `FR_CA_TO_FR_FR` in the script when a new
Canadian term needs a France counterpart; never edit a derived file.

| Français (Canada) | Français (France) |
|---|---|
| courriel | e-mail |
| pour courriel / pour le courriel | pour l'e-mail |
| infonuagique | cloud |
| crochet | coche |
| Merci tout spécial à | Un grand merci à |
| fin de semaine | week-end |
| ramassage | enlèvement |

The demo documents the store captures show are the exception: their text is
written per listing language, not derived (#310, Dave 2026-09-26).
`tools/gen_test_fixtures.py` (`DEMO_TEXT["fr"]` for fr-CA, `DEMO_TEXT["fr-FR"]`)
and `tools/screenshots-windows/gen_store_docs.py` (`--lang fr-CA` / `fr-FR`)
each carry both pages: Quebec's says *fin de semaine*, *ramassage*, pi, lb and $;
France's says *week-end*, *enlèvement*, m, kg and €. Same layout, same demo
person per language (Hélène Bélanger, Céline Lefèvre), and the lines the
screenshot poses key on — *location* three times, *sections 1 à 4* on one
line — are the same in both.
