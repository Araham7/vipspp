"""Re-creates the test images in this folder (needs Pillow: pip install pillow).

    cd tests/fixtures && python3 make_fixtures.py
"""
from PIL import Image
import struct
import zlib

# 400x300 gradient: something for the crop modes to look at
im = Image.new("RGB", (400, 300))
px = im.load()
for y in range(300):
    for x in range(400):
        px[x, y] = (x * 255 // 400, y * 255 // 300, 120)
im.save("landscape.jpg", quality=85)

# stored 300x200 with EXIF orientation 6 (rotate 90 clockwise to display) -> shown as 200x300
ex = Image.Exif()
ex[0x0112] = 6
ex[0x010F] = "vipspp-test-camera"
Image.new("RGB", (300, 200), (30, 160, 90)).save("exif6.jpg", quality=85, exif=ex.tobytes())

Image.new("RGBA", (64, 48), (0, 0, 255, 100)).save("alpha.png")
Image.new("RGB", (120, 80), (200, 50, 50)).save("photo.webp", quality=80)
Image.new("I;16", (40, 30), 30000).save("grey16.png")
Image.new("CMYK", (50, 40), (0, 100, 200, 0)).save("cmyk.jpg", quality=85)
f1 = Image.new("RGB", (32, 32), (255, 0, 0))
f2 = Image.new("RGB", (32, 32), (0, 255, 0))
f1.save("anim.gif", save_all=True, append_images=[f2], duration=100, loop=0)
open("garbage.bin", "wb").write(b"this is not an image at all, just text" * 10)


# decompression bomb: a valid PNG header that claims 20000x20000 pixels
def chunk(kind, data):
    return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data) & 0xFFFFFFFF)


ihdr = struct.pack(">IIBBBBB", 20000, 20000, 8, 0, 0, 0, 0)
with open("bomb.png", "wb") as f:
    f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(b"\x00" * 100)) + chunk(b"IEND", b""))

# text metadata that must not survive: PNG tEXt/iTXt, JPEG comment + XMP
SECRET = b"SECRET-NOTE-123"
c = Image.new("RGB", (40, 30), (10, 20, 30))
from PIL import PngImagePlugin
info = PngImagePlugin.PngInfo()
info.add_text("Comment", SECRET.decode())
info.add_itxt("XML:com.adobe.xmp", "<x>" + SECRET.decode() + "</x>")
c.save("comment.png", pnginfo=info)
c.save("comment.jpg", quality=85, comment=SECRET, xmp=b"<x>" + SECRET + b"</x>")
