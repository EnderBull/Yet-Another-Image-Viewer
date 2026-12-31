# SPDX-License-Identifier: GPL-3.0-or-later
"""Build only the four small Windows TypeOverlay resources. Run on Windows with Pillow."""
from io import BytesIO
from pathlib import Path
import struct

from PIL import Image, ImageDraw, ImageFont

OUTPUT = Path(__file__).resolve().parents[1] / 'src' / 'Yaiv.Native' / 'src'
SIZES = (16, 20, 24, 32, 40, 48, 64, 96, 128, 256)


def draw(size, text, background, foreground):
    side = size * 6
    image = Image.new('RGBA', (side, side))
    g = ImageDraw.Draw(image)
    height = int(side * (0.92 if text == 'Ai' else 0.73))
    g.rounded_rectangle((0, side-height, side-1, side-1), radius=side//6,
                        fill=background, outline=foreground, width=max(3, side//38))
    font = ImageFont.truetype('segoeuib.ttf', side)
    left, top, right, bottom = font.getbbox(text)
    label = Image.new('L', (right-left, bottom-top))
    ImageDraw.Draw(label).text((-left, -top), text, 255, font)
    w, h = int(side * (0.68 if text == 'Ai' else 0.85)), int(height * 0.57)
    image.paste(foreground, ((side-w)//2, side-(height+h)//2, (side-w)//2+w, side-(height+h)//2+h),
                label.resize((w, h), Image.Resampling.LANCZOS))
    return image.resize((size, size), Image.Resampling.LANCZOS)


def build(text, bg, fg):
    header = bytearray(struct.pack('<HHH', 0, 1, len(SIZES)))
    data = bytearray()
    for size in SIZES:
        buf = BytesIO()
        draw(size, text, bg, fg).save(buf, 'PNG')
        png = buf.getvalue()
        header += struct.pack('<BBBBHHII', size % 256, size % 256, 0, 0, 1, 32,
                              len(png), 6+16*len(SIZES)+len(data))
        data += png
    (OUTPUT / f'overlay-{text.lower()}.ico').write_bytes(header+data)


if __name__ == '__main__':
    build('PSD', '#09284A', '#79CBFF')
    build('PSB', '#09284A', '#79CBFF')
    build('Ai', '#421C06', '#FFB24C')
    build('EPS', '#793509', '#FFF2DC')
