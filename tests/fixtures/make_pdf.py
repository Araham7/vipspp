"""Writes pages.pdf: a tiny synthetic 2-page PDF for the PDF tests (no libraries needed).
Page 1: 300x200 pt, red rectangle on white. Page 2: 200x300 pt, blue rectangle on white."""
pages = [((300, 200), "1 0 0 rg 20 20 260 160 re f"), ((200, 300), "0 0 1 rg 20 20 160 260 re f")]
objs = ["<< /Type /Catalog /Pages 2 0 R >>",
        "<< /Type /Pages /Kids [%s] /Count %d >>" % (" ".join("%d 0 R" % (3 + 2 * i) for i in range(len(pages))), len(pages))]
for i, ((w, h), draw) in enumerate(pages):
    objs.append("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 %d %d] /Contents %d 0 R >>" % (w, h, 4 + 2 * i))
    objs.append("<< /Length %d >>\nstream\n%s\nendstream" % (len(draw), draw))
out, offsets = b"%PDF-1.4\n", []
for n, o in enumerate(objs, 1):
    offsets.append(len(out))
    out += b"%d 0 obj\n%s\nendobj\n" % (n, o.encode())
xref = len(out)
out += b"xref\n0 %d\n0000000000 65535 f \n" % (len(objs) + 1)
for off in offsets:
    out += b"%010d 00000 n \n" % off
out += b"trailer\n<< /Size %d /Root 1 0 R >>\nstartxref\n%d\n%%%%EOF\n" % (len(objs) + 1, xref)
open("pages.pdf", "wb").write(out)
