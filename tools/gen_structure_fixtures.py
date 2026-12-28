#!/usr/bin/env python3
"""Contract 9 fixtures (#142, #353): columns, furniture, lists, headings, a form-XObject
text run, a scanned page and a mixed text/scan document — design §7's list — plus #358's
two tagged documents (a structure tree written by hand: marked content, /StructTreeRoot,
/ParentTree, /RoleMap) and #382's tiny-font-size page.

    tools/gen_structure_fixtures.py tests/MegaPDF.Core.Tests/Fixtures/structure

The output is not byte-deterministic (fontTools stamps each subset), so a run rewrites every
fixture; commit only the ones a change is about, or every golden moves for nothing.

Unlike tools/gen_test_fixtures.py (stdlib only, run by CI on every OS on every push), these
fixtures embed real TrueType font programs so their glyph metrics — and so the golden block
files core_tests.cpp compares byte-for-byte — are the same on ubuntu, macos and windows,
which a non-embedded base-14 fixture is not (core/tests/core_tests.cpp's kSameFontsAsExpectation
comment explains why: PDFium substitutes a different system face per platform for an
unembedded standard font). fontTools is not on the CI runners (the same reason
tools/gen_subset_font_fixture.py and tools/gen_cid_font_fixture.py give), so — like those —
this script is not part of core-tests.yml's fixture-generation step; its *output* is
committed here, generated once on a machine that has fontTools and a DejaVu Sans install
(this one: /usr/share/fonts/truetype/dejavu/, Ubuntu's fonts-dejavu-core package).

Both weights are embedded whole (not subsetted to one fixture's own text, unlike
gen_subset_font_fixture.py's deliberately-partial subset for #130): every fixture uses one
shared FONT_REGULAR/FONT_BOLD pair, and subsetting per fixture would mean seven divergent
font programs to keep in sync instead of one.
"""
import io
import os
import sys
import zlib

from fontTools import subset
from fontTools.ttLib import TTFont

REGULAR_PATH = os.environ.get("MEGAPDF_DEJAVU_REGULAR", "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf")
BOLD_PATH = os.environ.get("MEGAPDF_DEJAVU_BOLD", "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf")

# Every character any fixture below draws, so one subset serves all seven files.
KEEP_TEXT = (
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789 "
    ".,:;!?()-•\n"
    "Two-ColumnLayoutDemo TpHdingBrqcvw'stMFxjkyz"  # slack for words composed above
)


def build(objects):
    out = bytearray(b"%PDF-1.7\n%\xe2\xe3\xcf\xd3\n")
    offsets = [0]
    for i, body in enumerate(objects, start=1):
        offsets.append(len(out))
        out += b"%d 0 obj\n" % i + body + b"\nendobj\n"
    xref_pos = len(out)
    out += b"xref\n0 %d\n" % (len(objects) + 1)
    out += b"0000000000 65535 f \n"
    for off in offsets[1:]:
        out += b"%010d 00000 n \n" % off
    catalog = next(i for i, b in enumerate(objects, start=1) if b.startswith(b"<< /Type /Catalog"))
    out += (b"trailer\n<< /Size %d /Root %d 0 R >>\nstartxref\n%d\n%%%%EOF\n"
            % (len(objects) + 1, catalog, xref_pos))
    return bytes(out)


def stream(dict_extra, content):
    return b"<< %s /Length %d >>\nstream\n%s\nendstream" % (dict_extra, len(content), content)


def winansi(text):
    """A PDF string literal in WinAnsi (cp1252): ASCII plus the bullet (U+2022 -> 0x95) and
    the other Latin-1-supplement punctuation the fixtures use, exactly as PDFium's own
    WinAnsiEncoding table maps them."""
    raw = text.encode("cp1252")
    return raw.replace(b"\\", b"\\\\").replace(b"(", b"\\(").replace(b")", b"\\)")


class FontKit:
    """Embeds one TrueType face (subsetted to KEEP_TEXT) as a WinAnsiEncoding-keyed simple
    font, the shape tools/gen_subset_font_fixture.py established for #130: FirstChar 32,
    real widths for every code up to 255 so the bullet and Latin-1 punctuation the fixtures
    use have a real advance, not the 0 a narrower range would silently give them.
    """

    def __init__(self, font_path, extra_text=""):
        self.path = font_path
        self.extra_text = extra_text
        self.program = self._subset(font_path)
        full = TTFont(io.BytesIO(self.program))
        self.upem = full["head"].unitsPerEm
        self.cmap = full.getBestCmap()
        self.hmtx = full["hmtx"]
        head = full["head"]
        self.bbox = [round(v * 1000 / self.upem) for v in (head.xMin, head.yMin, head.xMax, head.yMax)]
        self.ascent = self.bbox[3]
        self.descent = self.bbox[1]
        self.glyph_count = len(full.getGlyphOrder())

    def _subset(self, font_path):
        options = subset.Options()
        options.notdef_outline = True
        options.name_IDs = []
        options.layout_features = []
        sub = subset.Subsetter(options)
        sub.populate(text=KEEP_TEXT + self.extra_text)
        font = TTFont(font_path)
        sub.subset(font)
        buf = io.BytesIO()
        font.save(buf)
        return buf.getvalue()

    def width(self, codepoint):
        glyph = self.cmap.get(codepoint)
        if glyph is None:
            return 0
        return round(self.hmtx[glyph][0] * 1000 / self.upem)

    def add(self, add, base_name, weight=None, remap=()):
        codes = [b for b in range(32, 256) if b not in (0x81, 0x8D, 0x8F, 0x90, 0x9D)]
        widths = [self.width(ord(bytes([b]).decode("cp1252"))) if b not in (0x81, 0x8D, 0x8F, 0x90, 0x9D) else 0
                  for b in range(32, 256)]
        program_z = zlib.compress(self.program)
        font_file = add(stream(b"/Length1 %d /Filter /FlateDecode" % len(self.program), program_z))
        descriptor = add(
            ("<< /Type /FontDescriptor /FontName /%s /Flags 32 /FontBBox [%s] /ItalicAngle 0 "
             "/Ascent %d /Descent %d /CapHeight %d /StemV 80 /FontFile2 %d 0 R%s >>"
             % (base_name, " ".join(map(str, self.bbox)), self.ascent, self.descent, self.ascent, font_file,
                "" if weight is None else " /FontWeight %d" % weight)).encode())
        cmap = self._to_unicode_cmap(codes)
        for char, utf16 in remap:   # a character drawn as itself that stands for another
            cmap = cmap.replace(b"<%02X> <%04X>\n" % (ord(char), ord(char)), b"<%02X> <%s>\n" % (ord(char), utf16))
        to_unicode = add(stream(b"", cmap))
        font = add(
            ("<< /Type /Font /Subtype /TrueType /BaseFont /%s /FirstChar 32 /LastChar 255 "
             "/Widths [%s] /Encoding /WinAnsiEncoding /FontDescriptor %d 0 R /ToUnicode %d 0 R >>"
             % (base_name, " ".join(map(str, widths)), descriptor, to_unicode)).encode())
        return font

    @staticmethod
    def _to_unicode_cmap(codes):
        """A ToUnicode CMap mapping every WinAnsi byte code to its real Unicode codepoint.

        Without one, a PDF reader must GUESS a simple TrueType font's per-character Unicode
        from its embedded cmap table, which is exactly the kind of thing that goes quietly
        wrong for a subsetted font: FPDFText_GetUnicode came back 2 (PDFium's "could not
        determine" placeholder) for the hyphen in this fixture's own hyphen-joining test,
        with no ToUnicode present, even though /Encoding /WinAnsiEncoding + /Widths were
        both correct and the glyph rendered fine. An explicit CMap removes the guess.
        """
        # The PDF spec caps a beginbfchar/endbfchar block at 100 entries.
        blocks = b""
        for start in range(0, len(codes), 100):
            chunk = codes[start:start + 100]
            entries = b"".join(b"<%02X> <%04X>\n" % (b, ord(bytes([b]).decode("cp1252"))) for b in chunk)
            blocks += b"%d beginbfchar\n%sendbfchar\n" % (len(chunk), entries)
        return (b"/CIDInit /ProcSet findresource begin\n12 dict begin\nbegincmap\n"
                b"/CIDSystemInfo << /Registry (MegaPDF) /Ordering (UCS) /Supplement 0 >> def\n"
                b"/CMapName /MegaPDF-UCS def\n/CMapType 2 def\n"
                b"1 begincodespacerange\n<20> <FF>\nendcodespacerange\n"
                b"%sendcmap\nCMapName currentdict /CMap defineresource pop\nend\nend\n" % blocks)


class Doc:
    """One fixture PDF under construction: shared object list, a page list, and the two
    embedded fonts (added once, referenced by every page)."""

    def __init__(self, regular, bold):
        self.objs = []
        self.pages = []
        self.regular_kit = regular
        self.bold_kit = bold
        self.regular = regular.add(self.add, "MegaPDFStructureFixture-Regular")
        self.bold = bold.add(self.add, "MegaPDFStructureFixture-Bold")
        self.catalog_extra = b""

    def add(self, body):
        self.objs.append(body)
        return len(self.objs)

    def reserve(self):
        """An object number to fill in later with set() -- the structure tree needs parents
        and children to reference each other."""
        return self.add(b"<< >>")

    def set(self, num, body):
        self.objs[num - 1] = body

    def font_refs(self):
        return b"/F1 %d 0 R /F2 %d 0 R" % (self.regular, self.bold)

    def add_page(self, content, extra_resources=b"", annots=None, page_extra=b""):
        content_ref = self.add(stream(b"", content))
        placeholder = self.add(b"<< /Type /Page >>")   # patched below once Pages' object number is known
        self.pages.append((placeholder, content_ref, extra_resources, annots, page_extra))
        return placeholder

    def finish(self):
        pages_num = len(self.objs) + 1   # patching below adds nothing; Pages is the next object
        # Patch each page object in place (same object number, real content).
        kids = []
        for placeholder, content_ref, extra_resources, annots, page_extra in self.pages:
            self.objs[placeholder - 1] = (
                b"<< /Type /Page /Parent %d 0 R /MediaBox [0 0 612 792] "
                b"/Resources << /Font << %s >>%s >> /Contents %d 0 R%s%s >>"
                % (pages_num, self.font_refs(), extra_resources, content_ref,
                   b" /Annots [%s]" % b" ".join(b"%d 0 R" % a for a in annots) if annots else b"",
                   page_extra))
            kids.append(placeholder)
        pages = self.add(b"<< /Type /Pages /Kids [%s] /Count %d >>"
                         % (b" ".join(b"%d 0 R" % k for k in kids), len(kids)))
        assert pages == pages_num
        self.add(b"<< /Type /Catalog /Pages %d 0 R%s >>" % (pages, self.catalog_extra))
        return build(self.objs)


def text_ops(font_ref, size, x, y, text):
    return b"BT /%s %s Tf %s %s Td (%s) Tj ET\n" % (font_ref, str(size).encode(), str(x).encode(), str(y).encode(),
                                                     winansi(text))


# ---------------------------------------------------------------------------
# Tagged PDF (#358): marked content in the page stream + a structure tree in the catalog.
# Written by hand here rather than with pikepdf (the design's first suggestion) because this
# generator already writes every object itself, and a tree built from the same Doc keeps the
# fixture's fonts, metrics and goldens on the same footing as the other structure fixtures.
# ---------------------------------------------------------------------------

def marked(tag, mcid, ops):
    """`ops` wrapped in a marked-content sequence carrying MCID `mcid`."""
    return b"/%s << /MCID %d >> BDC\n%sEMC\n" % (tag.encode(), mcid, ops)


def artifact(ops):
    """`ops` wrapped in a pagination artifact -- outside the tree by definition."""
    return b"/Artifact << /Type /Pagination >> BDC\n%sEMC\n" % ops


class Elem:
    """A structure element: its /S type, its kids in order -- (page_index, mcid) pairs for
    marked content, or nested Elems -- and an optional /Alt."""

    def __init__(self, s, kids=(), alt=None):
        self.s = s
        self.kids = list(kids)
        self.alt = alt
        self.num = None

    def first_page(self):
        for k in self.kids:
            if isinstance(k, Elem):
                p = k.first_page()
                if p is not None:
                    return p
            else:
                return k[0]
        return None


def emit_tree(d, roots, page_nums, role_map=b""):
    """Writes the /StructTreeRoot, every element (with /P, /Pg and /K), the /ParentTree the
    page-level tree is built from (PDFium's FPDF_StructTree_GetForPage reads a page's tree
    bottom-up from /StructParents -> /ParentTree, so an element missing there is invisible
    to it, whatever /K says) and the catalog's /MarkInfo. Every page gets /StructParents = its
    index. Integer kids need the element's own /Pg to be that page; a kid on another page is
    written as an /MCR dictionary."""
    root = d.reserve()

    def alloc(e):
        e.num = d.reserve()
        for k in e.kids:
            if isinstance(k, Elem):
                alloc(k)

    for r in roots:
        alloc(r)
    parent_nums = [dict() for _ in page_nums]

    def emit(e, parent_num):
        pg = e.first_page()
        kids_out = []
        for k in e.kids:
            if isinstance(k, Elem):
                emit(k, e.num)
                kids_out.append(b"%d 0 R" % k.num)
            else:
                pi, mcid = k
                if pi == pg:
                    kids_out.append(b"%d" % mcid)
                else:
                    kids_out.append(b"<< /Type /MCR /Pg %d 0 R /MCID %d >>" % (page_nums[pi], mcid))
                parent_nums[pi][mcid] = e.num
        body = b"<< /Type /StructElem /S /%s /P %d 0 R" % (e.s.encode(), parent_num)
        if pg is not None:
            body += b" /Pg %d 0 R" % page_nums[pg]
        body += b" /K [%s]" % b" ".join(kids_out)
        if e.alt:
            body += b" /Alt (%s)" % winansi(e.alt)
        d.set(e.num, body + b" >>")

    for r in roots:
        emit(r, root)
    nums = []
    for pi, owners in enumerate(parent_nums):
        entries = []
        for mcid in range(max(owners.keys()) + 1 if owners else 0):
            entries.append(b"%d 0 R" % owners[mcid] if mcid in owners else b"null")
        nums.append(b"%d [%s]" % (pi, b" ".join(entries)))
    parent_tree = d.add(b"<< /Nums [%s] >>" % b" ".join(nums))
    d.set(root, b"<< /Type /StructTreeRoot /K [%s] /ParentTree %d 0 R /ParentTreeNextKey %d%s >>"
          % (b" ".join(b"%d 0 R" % r.num for r in roots), parent_tree, len(page_nums), role_map))
    d.catalog_extra = b" /MarkInfo << /Marked true >> /StructTreeRoot %d 0 R" % root


GREY_IMAGE = (b"/Type /XObject /Subtype /Image /Width 2 /Height 2 /ColorSpace /DeviceRGB /BitsPerComponent 8",
              b"\x80\x80\x80\x80\x80\x80\x80\x80\x80\x80\x80\x80")


def tagged_page_one():
    """The first page's content stream, shared by tagged.pdf and tagged-wrong.pdf: a running
    header as an artifact, an H1, a two-line P (two MCIDs in one element), an H2, a bulleted
    list whose second item nests a two-item sub-list, and a closing P. MCIDs 0..14."""
    c = artifact(text_ops(b"F1", 10, 72, 760, "Tagged Fixture"))
    c += marked("H1", 0, text_ops(b"F2", 20, 72, 720, "Tagged Document Title"))
    c += marked("P", 1, text_ops(b"F1", 12, 72, 690, "First paragraph of tagged text with a"))
    c += marked("P", 2, text_ops(b"F1", 12, 72, 675, "second line inside the same paragraph."))
    c += marked("H2", 3, text_ops(b"F2", 16, 72, 640, "Items"))
    c += marked("Lbl", 4, text_ops(b"F1", 12, 72, 615, "•"))
    c += marked("LBody", 5, text_ops(b"F1", 12, 90, 615, "Milk"))
    c += marked("Lbl", 6, text_ops(b"F1", 12, 72, 595, "•"))
    c += marked("LBody", 7, text_ops(b"F1", 12, 90, 595, "Bread"))
    c += marked("Lbl", 8, text_ops(b"F1", 12, 100, 575, "-"))
    c += marked("LBody", 9, text_ops(b"F1", 12, 114, 575, "Whole wheat"))
    c += marked("Lbl", 10, text_ops(b"F1", 12, 100, 555, "-"))
    c += marked("LBody", 11, text_ops(b"F1", 12, 114, 555, "Rye"))
    c += marked("Lbl", 12, text_ops(b"F1", 12, 72, 535, "•"))
    c += marked("LBody", 13, text_ops(b"F1", 12, 90, 535, "Eggs"))
    c += marked("P", 14, text_ops(b"F1", 12, 72, 500, "Closing paragraph on the first page."))
    return c


def gen_tagged(regular, bold):
    """#358: a two-page tagged document, every design §1.1 kind at once. Page one is
    tagged_page_one(); page two has a heading whose /S is a custom /MyHeading that the
    /RoleMap resolves to /H2 (proving PDFium's FPDF_StructElement_GetType applies the map),
    a three-column table with a /THead row of /TH cells, a /Figure with /Alt over a small
    image, and -- drawn ABOVE the heading on the page but LAST in the tree -- a paragraph
    containing a /Link, so the tagged output's order visibly comes from the tree and the
    --heuristic output's from geometry."""
    d = Doc(regular, bold)
    image = d.add(stream(*GREY_IMAGE))
    p1 = d.add_page(tagged_page_one(), page_extra=b" /StructParents 0")
    c = artifact(text_ops(b"F1", 10, 72, 760, "Tagged Fixture"))
    # Word gaps of 15-16 pt: wider than BuildWords' 0.8 em (9.6 pt at 12 pt) so the three
    # runs stay separate words, narrower than BuildLines' 2 x font size line split.
    c += marked("P", 11, text_ops(b"F1", 12, 72, 740, "See the"))
    c += marked("Link", 12, text_ops(b"F1", 12, 128, 740, "project site"))
    c += marked("P", 13, text_ops(b"F1", 12, 212, 740, "for details."))
    c += marked("MyHeading", 0, text_ops(b"F2", 16, 72, 705, "Table of Values"))
    c += marked("TH", 1, text_ops(b"F2", 12, 72, 675, "Name"))
    c += marked("TH", 2, text_ops(b"F2", 12, 200, 675, "Count"))
    c += marked("TH", 3, text_ops(b"F2", 12, 330, 675, "Price"))
    c += marked("TD", 4, text_ops(b"F1", 12, 72, 655, "Apples"))
    c += marked("TD", 5, text_ops(b"F1", 12, 200, 655, "12"))
    c += marked("TD", 6, text_ops(b"F1", 12, 330, 655, "3.50"))
    c += marked("TD", 7, text_ops(b"F1", 12, 72, 635, "Pears"))
    c += marked("TD", 8, text_ops(b"F1", 12, 200, 635, "7"))
    c += marked("TD", 9, text_ops(b"F1", 12, 330, 635, "4.25"))
    c += marked("Figure", 10, b"q 120 0 0 80 72 500 cm /Im1 Do Q\n")
    p2 = d.add_page(c, extra_resources=b" /XObject << /Im1 %d 0 R >>" % image, page_extra=b" /StructParents 1")
    doc = Elem("Document", [
        Elem("H1", [(0, 0)]),
        Elem("P", [(0, 1), (0, 2)]),
        Elem("H2", [(0, 3)]),
        Elem("L", [
            Elem("LI", [Elem("Lbl", [(0, 4)]), Elem("LBody", [(0, 5)])]),
            Elem("LI", [Elem("Lbl", [(0, 6)]), Elem("LBody", [(0, 7), Elem("L", [
                Elem("LI", [Elem("Lbl", [(0, 8)]), Elem("LBody", [(0, 9)])]),
                Elem("LI", [Elem("Lbl", [(0, 10)]), Elem("LBody", [(0, 11)])]),
            ])])]),
            Elem("LI", [Elem("Lbl", [(0, 12)]), Elem("LBody", [(0, 13)])]),
        ]),
        Elem("P", [(0, 14)]),
        Elem("MyHeading", [(1, 0)]),
        Elem("Table", [
            Elem("THead", [Elem("TR", [Elem("TH", [(1, 1)]), Elem("TH", [(1, 2)]), Elem("TH", [(1, 3)])])]),
            Elem("TBody", [
                Elem("TR", [Elem("TD", [(1, 4)]), Elem("TD", [(1, 5)]), Elem("TD", [(1, 6)])]),
                Elem("TR", [Elem("TD", [(1, 7)]), Elem("TD", [(1, 8)]), Elem("TD", [(1, 9)])]),
            ]),
        ]),
        Elem("Figure", [(1, 10)], alt="A grey square standing in for a chart"),
        Elem("P", [(1, 11), Elem("Link", [(1, 12)]), (1, 13)]),
    ])
    emit_tree(d, [doc], [p1, p2], role_map=b" /RoleMap << /MyHeading /H2 >>")
    return d.finish()


def gen_tagged_wrong(regular, bold):
    """#358's trust-rule fixture: tagged.pdf's first page with a tree that is deliberately
    wrong -- it references only 95 of the page's 163 real characters (58%, counting the
    artifact header the rule credits as furniture: the two-line paragraph and one nested item
    are left out) and lists what it does reference in a scrambled order. The rule must reject
    it: the page extracts through the heuristic path, source HEURISTIC, confidence <= 80."""
    d = Doc(regular, bold)
    p1 = d.add_page(tagged_page_one(), page_extra=b" /StructParents 0")
    doc = Elem("Document", [
        Elem("P", [(0, 14)]),
        Elem("L", [
            Elem("LI", [Elem("Lbl", [(0, 12)]), Elem("LBody", [(0, 13)])]),
            Elem("LI", [Elem("Lbl", [(0, 4)]), Elem("LBody", [(0, 5)])]),
            Elem("LI", [Elem("Lbl", [(0, 6)]), Elem("LBody", [(0, 7), Elem("L", [
                Elem("LI", [Elem("Lbl", [(0, 8)]), Elem("LBody", [(0, 9)])]),
            ])])]),
        ]),
        Elem("H2", [(0, 3)]),
        Elem("H1", [(0, 0)]),
    ])
    emit_tree(d, [doc], [p1])
    return d.finish()


def gen_tm_scaled_size(regular, bold):
    """#496/#524: the same ink three ways, so the only thing that differs between the pages is
    how the producer split the glyph size between the `Tf` operand and the text matrix.

    `/F1 (10/s) Tf  s 0 0 s x y Tm` draws the same 10 pt glyphs in the same place for every
    `s` -- identical advances, identical boxes, identical extracted characters -- while
    FPDFText_GetFontSize reports `10/s`. Page 0 is `s=1`, the producer that puts the size in
    Tf and the only case the raw operand ever read correctly. Page 1 is `s=10` (`/F1 1 Tf`),
    the shape of the 190-page UN document #496 was found on: the size reads 1 for 10 pt text,
    so BuildLines' threshold came out 10x too small and every ordinary word gap split the
    line. Page 2 is `s=0.1` (`/F1 100 Tf`), the opposite producer: the size reads 100, the
    threshold comes out 10x too large, and text that should be two separate lines is merged
    into one.

    Each page carries a wrapped paragraph (which the too-small threshold shreds into one
    block per word) and, below it, two short runs on shared baselines either side of a 60 pt
    gutter -- wider than 2 em at 10 pt, narrower than 2 em at an overstated 100 pt, so the
    too-large threshold merges them. The pages must come out identical; #524's test asserts
    exactly that."""
    d = Doc(regular, bold)
    para = ["The quick brown fox jumps over the lazy dog and then",
            "runs past the river bank where the heron stands",
            "waiting for a fish to swim by in the morning light"]
    for s in (1, 10, 0.1):
        c = b""
        for i, line in enumerate(para):
            c += b"BT /F1 %s Tf %s 0 0 %s 72 %s Tm (%s) Tj ET\n" % (
                repr(round(10.0 / s, 8)).encode(), repr(s).encode(), repr(s).encode(),
                repr(700 - i * 14).encode(), winansi(line))
        for i, (left, right) in enumerate((("Left cell one", "Right cell one"),
                                            ("Left cell two", "Right cell two"))):
            y = 600 - i * 14
            for x, text in ((72, left), (252, right)):   # 60 pt of clear space between them
                c += b"BT /F1 %s Tf %s 0 0 %s %s %s Tm (%s) Tj ET\n" % (
                    repr(round(10.0 / s, 8)).encode(), repr(s).encode(), repr(s).encode(),
                    repr(x).encode(), repr(y).encode(), winansi(text))
        d.add_page(c)
    return d.finish()


def gen_tiny_font_size(regular, bold):
    """#382: the body-size-rounds-to-0 shape, as a fixture. An invisible OCR-style text layer
    (text render mode 3) drawn with `/F1 0.01 Tf` and a text matrix scaled by 1200 -- so
    FPDFText_GetFontSize reports 0.01 for most of the page's characters while the glyphs
    are drawn at 12 pt -- over a placeholder image, plus a visible 12 pt caption and a
    visible 20 pt bold heading. Before the fix the modal 0.5 pt bucket was 0 and every line
    on the page passed the size-based heading test; after it the caption's 12 pt is the body
    size, the heading is the only HEADING and the OCR lines are ordinary paragraphs."""
    d = Doc(regular, bold)
    image = d.add(stream(*GREY_IMAGE))
    c = b"q 468 0 0 300 72 400 cm /Im1 Do Q\n"
    ocr = ["Recognised text line one of the invisible layer.",
           "Recognised text line two of the invisible layer.",
           "Recognised text line three of the invisible layer.",
           "Recognised text line four of the invisible layer."]
    for i, line in enumerate(ocr):
        y = 680 - i * 15
        c += b"BT 3 Tr /F1 0.01 Tf 1200 0 0 1200 72 %d Tm (%s) Tj ET\n" % (y, winansi(line))
    c += text_ops(b"F2", 20, 72, 740, "Scan Heading")
    c += text_ops(b"F1", 12, 72, 370, "Scanned page with an invisible text layer.")
    d.add_page(c, extra_resources=b" /XObject << /Im1 %d 0 R >>" % image)
    return d.finish()


# ---------------------------------------------------------------------------

def gen_columns(regular, bold):
    d = Doc(regular, bold)
    body = text_ops(b"F2", 20, 72, 730, "Two-Column Layout Demo")
    left = ["Left column line one.", "Left column line two.", "Left column line three.",
            "Left column line four.", "Left column line five."]
    right = ["Right column line one.", "Right column line two.", "Right column line three.",
             "Right column line four.", "Right column line five."]
    y = 680
    for line in left:
        body += text_ops(b"F1", 12, 72, y, line)
        y -= 20
    y = 680
    for line in right:
        body += text_ops(b"F1", 12, 330, y, line)
        y -= 20
    d.add_page(body)
    return d.finish()


def gen_furniture(regular, bold):
    d = Doc(regular, bold)
    for n in range(1, 4):
        body = text_ops(b"F1", 10, 72, 760, "MegaPDF Furniture Fixture")
        body += text_ops(b"F1", 12, 72, 400, "This is the content of page %d." % n)
        body += text_ops(b"F1", 10, 260, 40, "Page %d of 3" % n)
        d.add_page(body)
    return d.finish()


def gen_lists(regular, bold):
    # Two spaces between a marker and its body text, not one: design §1.2 needs the gap
    # >= 0.5 em, and a single space glyph's advance in most text faces (DejaVuSans included)
    # falls close enough to that line that whether a given marker (a period's narrow glyph,
    # a wider bullet) clears it becomes a coin flip — measured while building this fixture,
    # where a single space put half the markers just under the threshold.
    d = Doc(regular, bold)
    body = text_ops(b"F2", 16, 72, 740, "Shopping List")
    for i, item in enumerate(["Milk", "Bread", "Eggs"]):
        body += text_ops(b"F1", 12, 72, 700 - i * 20, "•  %s" % item)
    for i, item in enumerate(["First step", "Second step", "Third step"]):
        body += text_ops(b"F1", 12, 72, 620 - i * 20, "%d.  %s" % (i + 1, item))
    body += text_ops(b"F1", 12, 72, 540, "1.  Preparation")
    body += text_ops(b"F1", 12, 100, 520, "a.  Wash vegetables")
    body += text_ops(b"F1", 12, 100, 500, "b.  Chop vegetables")
    body += text_ops(b"F1", 12, 72, 460, "This paragraph demonstrates a hyphen-")
    body += text_ops(b"F1", 12, 72, 445, "ated line ending that should join without a space.")
    body += text_ops(b"F1", 12, 72, 410, "Standards like ISO-")
    body += text_ops(b"F1", 12, 72, 395, "8859 are common encodings.")
    d.add_page(body)
    return d.finish()


def gen_symbol_bullets(regular, bold):
    """#664: a list whose bullet glyph reads back as an ordinary letter.

    The 257-page manual #664 reports draws all 576 of its bullets with a symbol face whose
    ToUnicode maps the glyph to U+006C, lowercase L, so every list in it came out as prose.
    What the engine sees of that is only the code point and the geometry -- it never looks at
    the glyph -- so this fixture reproduces the same input the short way, by drawing the
    letter itself. A second font whose ToUnicode lied about its glyphs would give the engine
    byte-identical text and cost a font program to build.

    No code point rule can resolve this ('l' is a letter, and a roman numeral), and measuring
    the corpus killed the font-based rules too (see IsBulletCodepoint's comment). What is left
    is repetition, so the fixture has to pin both sides of it:

      page 1  five items marked "l", at one indent -- markers
      page 2  ONE line beginning "l", and three beginning "A" at one indent -- not markers,
              the first for want of repetition and the rest because "A" is a word

    Page 2 is the regression half. A rule that fired on page 2 would turn the first word of
    any line into a bullet.
    """
    d = Doc(regular, bold)
    body = text_ops(b"F2", 16, 72, 740, "Getting Help")
    body += text_ops(b"F1", 11, 72, 710, "Have this ready before you call:")
    for i, item in enumerate(["Your phone number, address and company name.",
                              "Machine model and serial number.",
                              "The version of the software you are running.",
                              "A description of what the machine was doing.",
                              "Whether the fault repeats."]):
        # Two spaces, as gen_lists uses, so the marker clears the gap test comfortably.
        body += text_ops(b"F1", 11, 72, 685 - i * 18, "l  %s" % item)
    d.add_page(body)

    second = text_ops(b"F2", 16, 72, 740, "Not Markers")
    # One "l" line and no other: a marker needs the page to repeat it.
    second += text_ops(b"F1", 11, 72, 710, "l  A lone line like this one is prose, not a list.")
    second += text_ops(b"F1", 11, 72, 680, "Three lines beginning with a real word follow.")
    for i, item in enumerate(["bird flew past the window.",
                              "second one followed it south.",
                              "third stayed on the wire."]):
        second += text_ops(b"F1", 11, 72, 655 - i * 18, "A  %s" % item)
    d.add_page(second)
    return d.finish()


def gen_symbol_bullets_document(regular, bold):
    """#669: a bullet the DOCUMENT has proved, on pages too short to prove it themselves.

    #664's rule trusts a letter-valued marker only where its page repeats it three times at
    one indent. A manual that draws every bullet with one symbol face has pages with one or
    two items, and 2.2.1 left their literal "l " in the text. The fix borrows the evidence of
    the other pages: the same glyph, in the same NAMED face, at the same indent, already
    passed the per-page rule on at least two pages. The per-page threshold is unchanged.

    The marker is drawn in a face named MegaPDFSymbolBulletFace and the body in the fixture's
    regular face, two different families, which is what the signature is made of:

      page 1  three "l" markers (bold face, x=72)   -- confirms the signature
      page 2  three more                            -- confirms it on a second page
      page 3  TWO markers, same face and indent     -- borrow: list items
      page 4  ONE marker, same face and indent      -- borrow: a list item
      page 5  one line "l  ..." in the body face -- prose: a lone letter in an ordinary face
              is not the signature, however the line is indented
      page 6  one "l" marker in the marker face at an indent no other page uses (x=250) -- a
              list item: the indent is not part of the signature (a nested list on a page of
              its own, as in the reporter's manual, sits at an indent the confirming pages
              never do). The first version of the rule required it and left such items prose.
    """
    d = Doc(regular, bold)
    # The marker's face needs a family of its own -- "DejaVu Sans Bold" beside "DejaVu Sans" is
    # one typeface in two styles, which the rule rightly refuses (a form's bold "b"/"c" line
    # labels look exactly like that). Same glyph program, a name no body face shares.
    d.bold = bold.add(d.add, "MegaPDFSymbolBulletFace")

    def bullets(heading, items, x_marker=72, x_body=90, y0=700):
        body = text_ops(b"F2", 16, 72, 740, heading)
        for i, item in enumerate(items):
            body += text_ops(b"F2", 11, x_marker, y0 - i * 18, "l")
            body += text_ops(b"F1", 11, x_body, y0 - i * 18, item)
        return body

    d.add_page(bullets("Safety", ["Wear eye protection.", "Keep the guard closed.", "Never reach past the chuck."]))
    d.add_page(bullets("Setup", ["Level the machine.", "Check the coolant level.", "Home all axes."]))
    d.add_page(bullets("Two Items", ["Clean the way covers.", "Oil the lead screw."]))
    d.add_page(bullets("One Item", ["Check the spindle belt."]))

    fifth = text_ops(b"F2", 16, 72, 740, "Prose One")
    fifth += text_ops(b"F1", 11, 72, 700, "l  A lone line in the ordinary face is prose, not a list.")
    d.add_page(fifth)

    sixth = text_ops(b"F2", 16, 72, 740, "Prose Two")
    sixth += text_ops(b"F1", 11, 72, 700, "Some body text sits here to be read.")
    sixth += text_ops(b"F2", 11, 250, 660, "l")
    sixth += text_ops(b"F1", 11, 268, 660, "Marker face, at an indent the other pages never use.")
    d.add_page(sixth)
    return d.finish()


def gen_headings(regular, bold):
    d = Doc(regular, bold)
    body = text_ops(b"F2", 24, 72, 750, "Top Level Heading")
    body += text_ops(b"F1", 12, 72, 715, "Body text under the top heading.")
    body += text_ops(b"F2", 20, 72, 670, "Second Level Heading")
    body += text_ops(b"F1", 12, 72, 645, "Body text under the second heading.")
    body += text_ops(b"F2", 16, 72, 610, "Third Level Heading")
    body += text_ops(b"F1", 12, 72, 588, "Body text under the third heading.")
    body += text_ops(b"F2", 14, 72, 555, "Fourth Level Heading")
    body += text_ops(b"F1", 12, 72, 533, "Body text under the fourth heading.")
    body += text_ops(b"F2", 12, 72, 490, "Notice")
    body += text_ops(b"F1", 12, 72, 440, "Text following the bold notice heading.")
    d.add_page(body)
    return d.finish()


def gen_tabular_headings(regular, bold):
    """#375: the bold-at-body-size heading rule over-firing on tabular/label-like text, and
    the fix's two suppression signals -- design §7 doesn't name this fixture (written after
    #353 shipped); it lives beside headings.pdf as the #375 regression case.

    Two genuine, isolated bold-at-body headings (same shape as headings.pdf's own "Notice")
    bracket two false-positive shapes: a run of two short bold "form label" lines back to back
    with nothing between them (#375's own coordinator example -- a form's label/value pair,
    e.g. "Status" then "No") and a single isolated bold line with no letters at all (a dollar
    amount standing alone, nothing to cluster it into a run).
    """
    d = Doc(regular, bold)
    body = text_ops(b"F2", 12, 72, 750, "Summary")
    body += text_ops(b"F1", 12, 72, 700, "Body text under the summary heading.")
    body += text_ops(b"F2", 12, 72, 650, "Status")
    body += text_ops(b"F2", 12, 72, 610, "Paid")
    body += text_ops(b"F1", 12, 72, 560, "Body text resuming after the label run.")
    body += text_ops(b"F1", 12, 72, 510, "Body text before the amount line.")
    body += text_ops(b"F2", 12, 72, 465, "12,345.67")
    body += text_ops(b"F1", 12, 72, 415, "Body text after the amount line.")
    body += text_ops(b"F2", 12, 72, 365, "Conclusion")
    body += text_ops(b"F1", 12, 72, 315, "Body text under the conclusion heading.")
    d.add_page(body)
    return d.finish()


def gen_reading_order_jump(regular, bold):
    """#384: the confidence-penalty mitigation's own regression case -- a page whose reading
    order takes an implausible geometric jump between two adjacent blocks, isolated from every
    other confidence deduction so this fixture pins down HasImplausibleReadingOrderJump()
    alone (design §1 item 6's other three penalties, plus the pre-existing overlap check,
    all stay unfired here -- see the assertions this earns in test_structure_goldens()'s
    caller, core_tests.cpp).

    A normal multi-line body paragraph near the BOTTOM of the page, plus a short snippet of
    ROTATED text (30 degrees, the same technique tools/gen_redaction_fixtures.py's
    gen_text_rotated() uses) near the TOP, in the same horizontal band as the paragraph.
    Rotated/unclassified text always becomes a trailing paragraph appended AFTER every normal
    content block regardless of its own position on the page (design's rule, BuildLeftoverParagraph)
    -- so the reading order goes from the paragraph at the bottom straight to the rotated
    snippet at the top, a huge same-column backward jump with no real 2D box overlap (so the
    pre-existing overlap penalty does not also fire) and too small a rotated share of the
    page's characters to trip the existing rotated-text penalty on its own (kept well under
    kConfidenceRotatedTextShare) -- isolating the #384 mitigation's own deduction.
    """
    d = Doc(regular, bold)
    body = b""
    y = 300
    for i in range(6):
        body += text_ops(b"F1", 12, 100, y, "Body text line %d of the normal reading flow." % i)
        y -= 16
    # 30 degrees about (100, 700), same matrix gen_redaction_fixtures.py's gen_text_rotated()
    # uses -- short enough that its character count stays under 10% of the page's total.
    body += (b"BT /F1 14 Tf .8660254 .5 -.5 .8660254 100 700 Tm (Rotated top note) Tj ET\n")
    d.add_page(body)
    return d.finish()


def gen_xobject_text(regular, bold):
    d = Doc(regular, bold)
    fm_content = text_ops(b"F1", 14, 0, 0, "Text drawn by a form XObject.")
    fm = d.add(stream(
        b"/Type /XObject /Subtype /Form /BBox [0 0 400 50] "
        b"/Resources << /Font << %s >> >>" % d.font_refs(),
        fm_content))
    page_content = b"q 1 0 0 1 100 700 cm /Fm1 Do Q\n"
    page_content += text_ops(b"F1", 12, 72, 650, "Page-level text above the XObject text.")
    d.add_page(page_content, extra_resources=b" /XObject << /Fm1 %d 0 R >>" % fm)
    return d.finish()


def gen_scan(regular, bold):
    d = Doc(regular, bold)
    image = d.add(stream(
        b"/Type /XObject /Subtype /Image /Width 2 /Height 2 /ColorSpace /DeviceRGB /BitsPerComponent 8",
        b"\x80\x80\x80\x80\x80\x80\x80\x80\x80\x80\x80\x80"))
    content = b"q 468 0 0 648 72 72 cm /Im1 Do Q\n"
    d.add_page(content, extra_resources=b" /XObject << /Im1 %d 0 R >>" % image)
    return d.finish()


# #696: a 16 x 16 grey JPEG 2000 image (made once with Pillow's OpenJPEG encoder, lossless), so
# the fixture needs no encoder to regenerate. PDFium answers FPDFImageObj_GetImageMetadata's
# depth and colour space for JPEG 2000 by decoding the whole image, which made a 1,710-page JPEG
# 2000 scan export 27x slower; the structure pass must not ask.
JPX_16x16 = bytes.fromhex(
    "0000000c6a5020200d0a870a00000014667479706a703220000000006a7032200000002d6a7032680000001669686472"
    "00000010000000100001070700000000000f636f6c7201000000000011000001256a703263ff4fff5100290000000000"
    "10000000100000000000000000000000100000001000000000000000000001070101ff52000c00000001000404040001"
    "ff5c00104040484850484850484850484850ff640025000143726561746564206279204f70656e4a5045472076657273"
    "696f6e20322e352e34ff90000a0000000000a70001ff93c1f202057fc0f90140f90143ed03017f003f05ff7fc1f38583"
    "e7090fb4140de2e5ff7f0c03f62f067e0c557fc3ea0d87d4191f80782453226282d5fdb2fe6ddb347f243234cf9717fe"
    "9eda0cead71222e724430583479bc3ff1e81f5e3c3ea0f87d4233f31301228c294e256387e8f9b5263599b7f1228bf54"
    "d939b9a72709e22a43e56eff7f621ff7c554dcdf2673bd1750e20697d5e5ff7fffd9"
)


def gen_scan_jpx(regular, bold):
    # #696: scan.pdf's shape with the picture stored as JPEG 2000, the format real scanners write.
    d = Doc(regular, bold)
    image = d.add(stream(
        b"/Type /XObject /Subtype /Image /Width 16 /Height 16 /ColorSpace /DeviceGray /BitsPerComponent 8 "
        b"/Filter /JPXDecode",
        JPX_16x16))
    d.add_page(b"q 468 0 0 648 72 72 cm /Im1 Do Q\n", extra_resources=b" /XObject << /Im1 %d 0 R >>" % image)
    return d.finish()


def gen_empty_page(regular, bold):
    # #671: the counterpart to scan.pdf. A page with no text AND no image on it, so the writers
    # can be held to telling the two apart: scan.pdf must name its picture, this must not claim
    # one. Before #671 both produced "[Page 1 has no text layer]" byte for byte, and a caller
    # could not tell a page it might OCR from a sheet with nothing on it.
    d = Doc(regular, bold)
    d.add_page(b"")
    return d.finish()


def gen_mixed(regular, bold):
    d = Doc(regular, bold)
    d.add_page(text_ops(b"F1", 14, 72, 700, "First page has text."))
    image = d.add(stream(
        b"/Type /XObject /Subtype /Image /Width 2 /Height 2 /ColorSpace /DeviceRGB /BitsPerComponent 8",
        b"\x80\x80\x80\x80\x80\x80\x80\x80\x80\x80\x80\x80"))
    d.add_page(b"q 468 0 0 648 72 72 cm /Im1 Do Q\n", extra_resources=b" /XObject << /Im1 %d 0 R >>" % image)
    d.add_page(text_ops(b"F1", 14, 72, 700, "Third page has text too."))
    return d.finish()


def gen_styled_run_edges(regular, bold):
    """#842: where a bold or italic marker may stand. Each line is one paragraph of runs drawn end
    to end; the spaces at their edges are what CommonMark will not have inside a marker. F3 and F4
    are upright glyphs under an oblique name, which is what says italic."""
    d = Doc(regular, bold)
    italic = regular.add(d.add, "MegaPDFStructureFixture-Oblique")
    both = bold.add(d.add, "MegaPDFStructureFixture-BoldOblique")
    kits = {b"F1": regular, b"F2": bold, b"F3": regular, b"F4": bold}
    lines = (
        ((b"F2", "THE LAST WILL "), (b"F1", "of me, "), (b"F2", "NAME, "), (b"F1", "of the City.")),
        ((b"F1", "Space before"), (b"F2", " inside bold"), (b"F1", " and after.")),
        ((b"F1", "Only"), (b"F2", " "), (b"F1", "a space is bold.")),
        ((b"F3", "An italic run "), (b"F1", "then plain, "), (b"F4", "both at once "), (b"F1", "then plain.")),
        ((b"F1", "Marked "), (b"F2", "(a)"), (b"F1", "text cannot be bold, "), (b"F2", "(b)"), (b"F1", " can.")),
        ((b"F2", "bold"), (b"F3", "italic"), (b"F1", " side by side.")),
        ((b"F1", "10000"), (b"F2", "."), (b"F1", " is a number, not a list.")),
    )
    body = b""
    y = 700
    for line in lines:
        x = 72.0
        for font, text in line:
            body += text_ops(font, 12, round(x, 3), y, text)
            x += sum(kits[font].width(ord(c)) for c in text) * 12 / 1000
        y -= 40
    refs = d.font_refs
    d.font_refs = lambda: refs() + b" /F3 %d 0 R /F4 %d 0 R" % (italic, both)
    d.add_page(body)
    return d.finish()


def gen_hanging_markers(regular, bold):
    """#836, #841: list markers a half-inch tab away from their text, as Word sets a hanging
    indent. At 12 pt the gap is over the line split (2 em), so each marker used to be a line of its
    own. This face is wide, so the longer markers and the bold ones get a wider tab to stay over it.

      page 1  a numbered bold heading (which has to stay a heading), roman clauses, numbered
              clauses, and a lettered list after a line that ends in a colon
      page 2  the negative: row numbers more than 6 em from the text beside them, which is a
              column of numbers and still has to be read as one
      page 3  a bold title straight above bold numbered headings, all at body size: the number
              keeps them from being read as a run of form labels (#375)
      page 4  #841: a numbered list under a lettered item, bullets nested three deep, and one of
              the deepest with no item above it to belong to
    """
    d = Doc(regular, bold)
    body = b""

    def clause(y, marker, lines, x=72, tab=36, font=b"F1", size=12):
        out = text_ops(font, size, x, y, marker)
        for i, line in enumerate(lines):
            out += text_ops(font, size, x + tab, y - i * 15, line)
        return out

    body += clause(740, "1.", ["Introduction"], tab=54, font=b"F2", size=16)
    body += clause(700, "I.", ["I HEREBY REVOKE all former wills whatsoever made by me",
                               "before today and declare this to be my last will."])
    body += clause(655, "II.", ["I APPOINT the person named below to hold the estate",
                                "until the last of the gifts has been made."])
    body += clause(610, "4.", ["any trustee may resign on thirty days of notice given",
                               "in writing to the others."])
    body += clause(565, "5.", ["if at any time there are more than two trustees then",
                               "the majority decides."])
    body += clause(520, "6.", ["no trustee has to give security."])
    body += text_ops(b"F1", 12, 72, 480, "The remainder is given to them:")
    body += clause(455, "a)", ["the first of them dies within sixty days; or"], x=108)
    body += clause(430, "b)", ["the second of them refuses the gift."], x=108)
    body += clause(395, "iii)", ["any dividends received from the shares; and"], tab=48)
    body += clause(370, "iv)", ["any loans owing to the estate."], tab=48)
    d.add_page(body)

    body = b""
    rows = ["Rent for the month of June", "Heat and light for June", "Repairs to the front door",
            "Paint for the hallway", "Cleaning of the carpets", "Removal of the old stove"]
    for i, row in enumerate(rows):
        body += text_ops(b"F1", 12, 72, 700 - i * 20, "%d." % (i + 1))
        body += text_ops(b"F1", 12, 172, 700 - i * 20, row)
    d.add_page(body)

    body = text_ops(b"F2", 12, 72, 740, "Purchase of Shares")
    body += clause(710, "1.", ["Subscription"], tab=42, font=b"F2")
    body += text_ops(b"F1", 12, 72, 680, "The buyer agrees to purchase the shares listed below at")
    body += text_ops(b"F1", 12, 72, 665, "the price that is shown beside each of them.")
    body += clause(630, "2.", ["Payment"], tab=42, font=b"F2")
    body += text_ops(b"F1", 12, 72, 600, "The buyer pays for the shares on the day this agreement")
    body += text_ops(b"F1", 12, 72, 585, "is signed by both of the parties.")
    d.add_page(body)

    body = text_ops(b"F1", 12, 72, 740, "The trustees hold these for the family:")
    body += clause(715, "a)", ["the house, which is made up of"])
    body += clause(690, "1.", ["the land; and"], x=108)
    body += clause(665, "2.", ["the building."], x=108)
    body += clause(640, "b)", ["the savings."])
    body += clause(605, "1.", ["Keep the house in good repair"])
    body += clause(580, "•", ["the roof"], x=108)
    body += clause(555, "•", ["the gutters"], x=144)
    body += clause(530, "2.", ["Keep the accounts"])
    body += text_ops(b"F1", 12, 72, 495, "The trustees also look after this:")
    body += clause(470, "•", ["the garden"], x=144)
    d.add_page(body)
    return d.finish()


PAGE_NUMBER_PAGES = (
    # Each page's lines. The first page ends mid-sentence and the second goes on with it, the second
    # ends mid-sentence but the third opens a new one, and the fourth goes on with an accented letter.
    ("Where the family cannot agree the question goes to a person who", "practises in the field of"),
    ("alternative dispute resolution, and the answer is final.", "The list of all the gifts is kept with the"),
    ("This page opens a sentence of its own.", "The costs are shared by the people who asked, and they"),
    ("\u00e9galement by the estate, in equal parts.",),
)


def gen_page_number_in_body(regular, bold):
    """#837: a page number well above the foot of the page (70 pt, where the footer band ends at 63),
    which only its counting gives away, and sentences that run over the page end."""
    d = Doc(regular, bold)
    for i, lines in enumerate(PAGE_NUMBER_PAGES):
        body = b"".join(text_ops(b"F1", 12, 72, 700 - k * 15, t) for k, t in enumerate(lines))
        d.add_page(body + text_ops(b"F1", 12, 300, 70, str(i + 5)))
    return d.finish()


def gen_page_number_tagged(regular, bold):
    """#837: page-number-in-body.pdf with a structure tree that calls the number a paragraph, and on
    the last page leaves it out."""
    d = Doc(regular, bold)
    pages, elems = [], []
    for i, lines in enumerate(PAGE_NUMBER_PAGES):
        last = i + 1 == len(PAGE_NUMBER_PAGES)
        body = b"".join(marked("P", k, text_ops(b"F1", 12, 72, 700 - k * 15, t)) for k, t in enumerate(lines))
        number = text_ops(b"F1", 12, 300, 70, str(i + 5))
        body += number if last else marked("P", len(lines), number)
        pages.append(d.add_page(body, page_extra=b" /StructParents %d" % i))
        elems.append(Elem("P", [(i, k) for k in range(len(lines))]))
        if not last:
            elems.append(Elem("P", [(i, len(lines))]))
    emit_tree(d, [Elem("Document", elems)], pages)
    return d.finish()


def gen_page_totals(regular, bold):
    """#837, the negative: every page ends in a number of its own that does not count up by one."""
    d = Doc(regular, bold)
    for i, total in enumerate(("112", "113", "87", "88")):
        body = text_ops(b"F1", 12, 72, 700, "The amounts for quarter %s are listed here." % "ABCD"[i])
        d.add_page(body + text_ops(b"F1", 12, 300, 200, total))
    return d.finish()


def gen_hyphen_accented(regular, bold):
    """#756, #728: words broken at a line end before a letter that is not plain a to z. Each pair of
    lines is one paragraph. The last pair must keep its hyphen: a capital starts a new word."""
    accents = "\u00ed\u00e9\u00c9\u00f1\u0153\u00e0\u00e7"
    d = Doc(FontKit(regular.path, accents), FontKit(bold.path, accents))
    body = b""
    for i, (first, second) in enumerate((
        ("The bill is for a very peque-", "\u00f1a amount of the total."),
        ("It was sent by the same compa-", "\u00f1\u00eda as the one before."),
        ("The rule was already pr\u00e9-", "\u00e9tabli by the older text."),
        ("Everyone sang along with the ch-", "\u0153ur at the end of it."),
        ("They came over from Saint-", "\u00c9tienne in the spring."),
    )):
        body += text_ops(b"F1", 12, 72, 720 - i * 60, first)
        body += text_ops(b"F1", 12, 72, 705 - i * 60, second)
    d.add_page(body)
    return d.finish()


def gen_jurat(regular, bold):
    """#843: a signature block as Word sets it: text on the left, a column of ")" for a border, and a
    line to sign on with a bold name under it. The name is at body size on page 1 and 2 pt larger on
    page 2. Page 3 is the negative: a list whose markers end in ")", two lone ")" which are too few
    for a border, negative amounts with their ")" in a column, and a bold title above a line to fill
    in, which stays a heading. Page 4 signs on a drawn line, so only the border tells that the name is
    not a title."""
    d = Doc(FontKit(regular.path, "_"), FontKit(bold.path, "_"))
    for size in (12, 14):
        body = text_ops(b"F1", 12, 72, 710, "The people named above have read this paper and agree to it,")
        body += text_ops(b"F1", 12, 72, 695, "and each of them signs it here in front of the other.")
        left = ("Sworn before me at the City", "of Two Rivers, in the Region", "of the Lakes, this first day", "of the month of May.")
        for i in range(8):
            y = 660 - i * 15
            if i < len(left):
                body += text_ops(b"F1", 12, 72, y, left[i])
            body += text_ops(b"F1", 12, 290, y, ")")
        body += text_ops(b"F1" if size == 12 else b"F2", 12, 330, 615, "_" * 24)
        body += text_ops(b"F2", size, 330, 597, "Robin Example")
        body += text_ops(b"F1", 12, 72, 520, "This page is the last one of the paper that was signed today.")
        d.add_page(body)
    body = text_ops(b"F1", 12, 72, 710, "The office needs these three things from everyone who asks:")
    for i, item in enumerate(("a name", "an address", "a date")):
        body += text_ops(b"F1", 12, 72, 685 - i * 15, "%s)" % "abc"[i])
        body += text_ops(b"F1", 12, 100, 685 - i * 15, item)
    body += text_ops(b"F1", 12, 290, 640, ")") + text_ops(b"F1", 12, 290, 625, ")")
    for i, amount in enumerate(("(45,000", "(120,000", "(30,000")):
        body += text_ops(b"F1", 12, 400, 685 - i * 15, amount) + text_ops(b"F1", 12, 470, 685 - i * 15, ")")
    body += text_ops(b"F2", 12, 72, 580, "Your details")
    body += text_ops(b"F1", 12, 72, 550, "_" * 24)
    body += text_ops(b"F1", 12, 72, 510, "Write your name on the line above and hand in the page.")
    d.add_page(body)
    body = text_ops(b"F1", 12, 72, 710, "Both of us were in the room when this paper was signed, and we")
    body += text_ops(b"F1", 12, 72, 695, "sign it here as witnesses on the same day.")
    for i, text in enumerate(("Signed by the person named", "above, in the presence of us", "both, on the first of May.")):
        body += text_ops(b"F1", 12, 72, 660 - i * 15, text)
    for i in range(6):
        body += text_ops(b"F1", 12, 290, 660 - i * 15, ")")
    body += b"330 612 m 500 612 l S\n" + text_ops(b"F2", 14, 330, 597, "Robin Example")
    d.add_page(body)
    return d.finish()


def gen_heavy_weight_names(regular, bold):
    """#878: three faces that differ only in their name and the weight they declare. The first and the
    last are bold, one by its name and one by its number; the middle one is neither. On page 2 the
    first face is under a picture of the whole page, and on page 3 it is not drawn at all, the two
    ways a scan carries its recognised text: its name then says nothing."""
    d = Doc(regular, bold)
    faces = (("Fixture-Black", 400, "This face is called Black and declares 400."),
             ("Blackadder-Regular", 400, "This face is called Blackadder and declares 400."),
             ("Fixture-Plain", 700, "This face has a plain name and declares 700."))
    refs = d.font_refs()
    body = b""
    for i, (name, weight, text) in enumerate(faces):
        refs += b" /F%d %d 0 R" % (i + 3, regular.add(d.add, name, weight))
        body += text_ops(b"F%d" % (i + 3), 12, 72, 700 - i * 15, text)
    cover = b" /XObject << /Cover %d 0 R >>" % d.add(stream(
        b"/Type /XObject /Subtype /Image /Width 1 /Height 1 /ColorSpace /DeviceGray /BitsPerComponent 8", b"\xf0"))
    d.font_refs = lambda: refs
    d.add_page(body)
    d.add_page(text_ops(b"F3", 12, 72, 700, "Black, and under the picture of the page.") +
               b"q 612 0 0 792 0 0 cm /Cover Do Q\n", extra_resources=cover)
    d.add_page(b"3 Tr\n" + text_ops(b"F3", 12, 72, 700, "Black, and never drawn on the page.") + b"0 Tr\n")
    return d.finish()


def gen_statement(regular, bold):
    """#882: an untagged statement. Amounts are right-aligned, one row has no amount, one description
    takes two lines, and a vertical note runs up the margin. Read column by column, a reader cannot
    tell which amount belongs to which row."""
    d = Doc(regular, bold)
    right = lambda text, edge: edge - sum(regular.width(ord(c)) for c in text) * 10 / 1000.0
    body = text_ops(b"F2", 10, 72, 730, "Date") + text_ops(b"F2", 10, 150, 730, "Description")
    body += text_ops(b"F2", 10, 480, 730, "Amount")
    rows = (("Opening balance", "1,204.50"), ("Card payment, corner shop", "12.99"), ("Rent", "950.00"),
            ("Transfer to savings", "200.00"), ("Note: address changed", None), ("Salary", "2,310.75"),
            ("Electricity and water for the", "148.20"), ("Library fine", "0.75"), ("Train ticket", "36.40"),
            ("Refund, train ticket", "36.40"), ("Card payment, bakery", "8.15"), ("Closing balance", "2,195.16"))
    y = 700
    for i, (what, amount) in enumerate(rows):
        body += text_ops(b"F1", 10, 72, y, "%02d May" % (i + 1)) + text_ops(b"F1", 10, 150, y, what)
        if amount:
            body += text_ops(b"F1", 10, round(right(amount, 520), 2), y, amount)
        if what.endswith("the"):
            y -= 14
            body += text_ops(b"F1", 10, 150, y, "months of March and April")
        y -= 14
    body += text_ops(b"F1", 10, 72, 420, "Questions? Ask at any branch.")
    # Two halves in UTF-16: the mathematical bold A, U+1D400.
    refs = d.font_refs() + b" /F3 %d 0 R" % regular.add(d.add, "MegaPDFStructureFixture-Symbols", remap=(("A", b"D835DC00"),))
    d.font_refs = lambda: refs
    body += text_ops(b"F1", 10, 72, 392, "Account type") + text_ops(b"F3", 10, 150, 392, "A")
    body += b"BT /F1 8 Tf 0 1 -1 0 40 300 Tm (Keep this page for your records) Tj ET\n"
    d.add_page(body)
    return d.finish()


def main():
    outdir = sys.argv[1] if len(sys.argv) > 1 else "tests/MegaPDF.Core.Tests/Fixtures/structure"
    os.makedirs(outdir, exist_ok=True)
    regular = FontKit(REGULAR_PATH)
    bold = FontKit(BOLD_PATH)
    print("embedded DejaVu Sans (%d glyphs) and DejaVu Sans Bold (%d glyphs)"
          % (regular.glyph_count, bold.glyph_count))
    generators = (
        ("columns.pdf", gen_columns),
        ("scan-jpx.pdf", gen_scan_jpx),
        ("furniture.pdf", gen_furniture),
        ("lists.pdf", gen_lists),
        ("symbol-bullets.pdf", gen_symbol_bullets),
        ("symbol-bullets-document.pdf", gen_symbol_bullets_document),
        ("headings.pdf", gen_headings),
        ("tabular-headings.pdf", gen_tabular_headings),
        ("reading-order-jump.pdf", gen_reading_order_jump),
        ("xobject-text.pdf", gen_xobject_text),
        ("scan.pdf", gen_scan),
        ("empty-page.pdf", gen_empty_page),
        ("mixed.pdf", gen_mixed),
        ("tagged.pdf", gen_tagged),
        ("tagged-wrong.pdf", gen_tagged_wrong),
        ("tiny-font-size.pdf", gen_tiny_font_size),
        ("tm-scaled-size.pdf", gen_tm_scaled_size),
        ("styled-run-edges.pdf", gen_styled_run_edges),
        ("hanging-markers.pdf", gen_hanging_markers),
        ("page-number-in-body.pdf", gen_page_number_in_body),
        ("page-number-tagged.pdf", gen_page_number_tagged),
        ("page-totals.pdf", gen_page_totals),
        ("hyphen-accented.pdf", gen_hyphen_accented),
        ("jurat.pdf", gen_jurat),
        ("heavy-weight-names.pdf", gen_heavy_weight_names),
        ("statement.pdf", gen_statement),
    )
    for name, gen in generators:
        data = gen(regular, bold)
        path = os.path.join(outdir, name)
        with open(path, "wb") as f:
            f.write(data)
        print("wrote %s (%d bytes)" % (path, len(data)))


if __name__ == "__main__":
    main()
