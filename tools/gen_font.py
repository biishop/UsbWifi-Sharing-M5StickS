"""Genere main/font8x16.c (ASCII 32..126, 8x16, 1 bit/pixel) depuis une police Windows."""
import sys
from PIL import Image, ImageDraw, ImageFont

W, H = 8, 16
out = sys.argv[1]
font = ImageFont.truetype("C:/Windows/Fonts/consola.ttf", 14)
asc, desc = font.getmetrics()
y0 = (H - (asc + desc)) // 2
rows = []
for c in range(32, 127):
    img = Image.new("L", (W, H), 0)
    d = ImageDraw.Draw(img)
    d.fontmode = "1"
    d.text((0, y0), chr(c), fill=255, font=font)
    g = []
    for y in range(H):
        b = 0
        for x in range(W):
            if img.getpixel((x, y)) > 127:
                b |= 0x80 >> x
        g.append(b)
    rows.append((c, g))
with open(out, "w", newline="\n") as f:
    f.write("// Genere par tools/gen_font.py (Consolas 14) - ne pas editer a la main\n")
    f.write('#include "font8x16.h"\n\nconst uint8_t font8x16[95][16] = {\n')
    for c, g in rows:
        name = chr(c) if c not in (92,) else "backslash"
        f.write("    {" + ",".join("0x%02X" % b for b in g) + "}, // %s\n" % name)
    f.write("};\n")
# apercu ASCII de controle
for ch in "Ag8":
    g = rows[ord(ch) - 32][1]
    for b in g:
        print("".join("#" if b & (0x80 >> x) else "." for x in range(W)))
    print()
