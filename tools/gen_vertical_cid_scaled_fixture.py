#!/usr/bin/env python3
"""#873: vertical-cid.pdf drawn the other common way, at 1 Tf in a 24x text matrix.

    tools/gen_vertical_cid_scaled_fixture.py \\
        tests/MegaPDF.Core.Tests/Fixtures/structure/vertical-cid.pdf \\
        tests/MegaPDF.Core.Tests/Fixtures/structure/vertical-cid-scaled.pdf

vertical-cid.pdf (tools/gen_vertical_cid_fixture.py, #444) sets its size with `24 Tf` and
moves with `Td`, so the text matrix is the identity. Plenty of producers write the same page
as `1 Tf` and a text matrix scaled by the size instead, and the two must lay out identically.
They did not with the first version of PDFium patch 0034: the advance box of a WMode 1
character was built from the Tf size alone, so at 1 Tf every character's box was 1 unit
square, the characters of a column stopped touching, and "Hello" came apart into five
one-letter words. The corpus battery found it on three veraPDF composite-font fixtures.

This file is derived from the committed vertical-cid.pdf rather than generated from a font,
so the font program, widths and metrics are byte-for-byte the same and only the content
stream differs; it needs nothing but the standard library. The output is committed like its
source, and its golden (core/tests/expected/structure/vertical-cid-scaled.blocks) must say
what vertical-cid.blocks says.
"""
import re
import sys

SOURCE_CONTENT = re.compile(rb"BT /F1 24 Tf (\d+) (\d+) Td (<[0-9A-F]+>) Tj ET")


def scaled_content(body):
    runs = SOURCE_CONTENT.findall(body)
    if len(runs) != 2 or SOURCE_CONTENT.sub(b"", body).strip():
        sys.exit("vertical-cid.pdf's content stream is not the two runs this script rewrites")
    return b" ".join(b"BT /F1 1 Tf 24 0 0 24 %s %s Tm %s Tj ET" % run for run in runs)


def main(src, dst):
    data = open(src, "rb").read()
    header, rest = data.split(b"1 0 obj\n", 1)
    rest = b"1 0 obj\n" + rest
    objects = re.findall(rb"(\d+) 0 obj\n(.*?)\nendobj\n", rest, re.S)
    if [int(n) for n, _ in objects] != list(range(1, len(objects) + 1)):
        sys.exit("vertical-cid.pdf's objects are not numbered 1..n in order")
    bodies = []
    rewritten = 0
    for _, body in objects:
        m = re.fullmatch(rb"<< /Length (\d+) >>\nstream\n(.*)\nendstream", body, re.S)
        if m and SOURCE_CONTENT.search(m.group(2)):
            content = scaled_content(m.group(2))
            body = b"<< /Length %d >>\nstream\n" % len(content) + content + b"\nendstream"
            rewritten += 1
        bodies.append(body)
    if rewritten != 1:
        sys.exit("expected exactly one content stream to rewrite, found %d" % rewritten)

    pdf = bytearray(header)
    offsets = []
    for i, body in enumerate(bodies, 1):
        offsets.append(len(pdf))
        pdf += b"%d 0 obj\n" % i + body + b"\nendobj\n"
    xref = len(pdf)
    pdf += b"xref\n0 %d\n0000000000 65535 f \n" % (len(bodies) + 1)
    for off in offsets:
        pdf += b"%010d 00000 n \n" % off
    pdf += b"trailer\n<< /Size %d /Root 1 0 R >>\nstartxref\n%d\n%%%%EOF\n" % (len(bodies) + 1, xref)
    open(dst, "wb").write(pdf)
    print("%s: %d bytes" % (dst, len(pdf)))


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit("usage: gen_vertical_cid_scaled_fixture.py <vertical-cid.pdf> <out.pdf>")
    main(sys.argv[1], sys.argv[2])
