# SPDX-License-Identifier: GPL-3.0-or-later
"""Generate the Explorer file icons and the local review sheet.

Run with Python and Pillow on Windows: python scripts/generate-format-icons.py
"""

from dataclasses import dataclass
from io import BytesIO
from pathlib import Path
import json
import re
import struct
import textwrap

from PIL import Image, ImageDraw, ImageFont


ROOT = Path(__file__).resolve().parents[1]
ICONS = ROOT / 'installer' / 'format-icons'
PREVIEW = ROOT / '.cache' / 'phase15' / 'full-set'
SIZES = (16, 20, 24, 32, 40, 48, 64, 96, 128, 256)
GROUPS = ('通用图像与动图', '相机 RAW', '专业图像')


@dataclass(frozen=True)
class Design:
    type_name: str
    label: str
    small_label: str
    color: str
    symbol: str
    band: str = ''

    @property
    def icon_name(self):
        return self.type_name.replace(' ', '') + '.ico'


DESIGNS = (
    (
        Design('JPEG', 'JPG', 'JPG', '#25897D', 'photo', '#238479'),
        Design('PNG', 'PNG', 'PNG', '#3971BA', 'tiles', '#3870B8'),
        Design('APNG', 'APNG', 'APN', '#8F588C', 'frames', '#8D578A'),
        Design('WebP', 'WebP', 'WBP', '#537C54', 'photo'),
        Design('BMP', 'BMP', 'BMP', '#7E6958', 'photo'),
        Design('GIF', 'GIF', 'GIF', '#9A596F', 'frames'),
        Design('TIFF', 'TIFF', 'TIF', '#477786', 'layers'),
        Design('ICO', 'ICO', 'ICO', '#796180', 'icon'),
        Design('SVG', 'SVG', 'SVG', '#4F786B', 'vector'),
        Design('JPEG XR', 'JXR', 'JXR', '#865F68', 'photo'),
        Design('JPEG XL', 'JXL', 'JXL', '#5B6B9F', 'photo'),
        Design('AVIF', 'AVIF', 'AVF', '#A7732F', 'photo', '#9E6C2C'),
        Design('HEIF', 'HEIF', 'HIF', '#566E4D', 'photo'),
    ),
    (
        Design('DNG RAW', 'DNG', 'DNG', '#6A6E9B', 'camera'),
        Design('ARW RAW', 'ARW', 'ARW', '#567181', 'camera', '#546F7F'),
        Design('NEF RAW', 'NEF', 'NEF', '#8B7134', 'camera'),
        Design('CR2 RAW', 'CR2', 'CR2', '#945F50', 'camera'),
        Design('CR3 RAW', 'CR3', 'CR3', '#865B72', 'camera'),
        Design('ORF RAW', 'ORF', 'ORF', '#546F91', 'camera'),
        Design('RW2 RAW', 'RW2', 'RW2', '#4A777D', 'camera'),
        Design('RAF RAW', 'RAF', 'RAF', '#5D7860', 'camera'),
        Design('PEF RAW', 'PEF', 'PEF', '#79674E', 'camera'),
        Design('SRW RAW', 'SRW', 'SRW', '#596A91', 'camera'),
        Design('3FR RAW', '3FR', '3FR', '#655E7A', 'camera'),
        Design('IIQ RAW', 'IIQ', 'IIQ', '#746759', 'camera'),
        Design('RWL RAW', 'RWL', 'RWL', '#A56364', 'camera', '#A46162'),
    ),
    (
        Design('FITS', 'FITS', 'FIT', '#5C5F87', 'star', '#5B5D85'),
        Design('XISF', 'XISF', 'XIS', '#3F7674', 'star'),
        Design('PSD', 'PSD', 'PSD', '#786BA6', 'layers', '#7669A5'),
        Design('PSB', 'PSB', 'PSB', '#82607F', 'layers'),
        Design('OpenEXR', 'EXR', 'EXR', '#536C91', 'sun'),
        Design('Radiance HDR', 'HDR', 'HDR', '#A06943', 'sun'),
        Design('JPEG 2000', 'JP2', 'JP2', '#477A77', 'photo'),
    ),
)

# Hand-drawn bitmap letters keep the white labels sharp at 100% display scale.
BITMAP = {
    '2': '111 001 001 111 100 111', '3': '111 001 111 001 001 111',
    'A': '010 101 101 111 101 101', 'B': '110 101 110 101 101 110',
    'C': '011 100 100 100 100 011', 'D': '110 101 101 101 101 110',
    'E': '111 100 110 100 100 111', 'F': '111 100 100 110 100 100',
    'G': '111 100 100 101 101 111', 'H': '101 101 111 101 101 101',
    'I': '111 010 010 010 010 111', 'J': '001 001 001 001 101 111',
    'L': '100 100 100 100 100 111', 'M': '101 111 111 101 101 101',
    'N': '101 111 111 111 101 101', 'O': '111 101 101 101 101 111',
    'P': '110 101 101 110 100 100', 'Q': '111 101 101 101 111 001',
    'R': '110 101 101 110 101 101', 'S': '111 100 100 111 001 111',
    'T': '111 010 010 010 010 010', 'V': '101 101 101 101 101 010',
    'W': '101 101 101 111 111 101', 'X': '101 101 010 010 101 101',
}


def registered_formats():
    source = (ROOT / 'installer' / 'yaiv.iss').read_text(encoding='utf-8-sig')
    count, table = re.search(r'#dim Formats\[(\d+)\]\s*\{([^}]+)\}', source).groups()
    rows = re.findall(r'"([^"|]+)\|([^"|]+)"', table)
    extensions = {name: suffixes.split() for name, suffixes in rows}
    design_names = [design.type_name for group in DESIGNS for design in group]
    suffixes = [suffix for values in extensions.values() for suffix in values]
    if len(rows) != len(extensions) or len(rows) != int(count):
        raise ValueError('Duplicate or missing format in installer table')
    if len(suffixes) != len(set(suffixes)):
        raise ValueError('Duplicate extension in installer table')
    if sorted(design_names) != sorted(extensions):
        raise ValueError('Icon designs must match the types in installer/yaiv.iss')
    return extensions


def blend(color, fraction):
    return tuple(round(c * (1 - fraction) + 255 * fraction) for c in bytes.fromhex(color[1:]))


def white_contrast(color):
    channels = [value / 255 for value in bytes.fromhex(color[1:])]
    linear = [value / 12.92 if value <= .04045 else ((value + .055) / 1.055) ** 2.4 for value in channels]
    return 1.05 / (.05 + sum(channel * weight for channel, weight in zip(linear, (.2126, .7152, .0722))))


def label_color(design):
    if design.band:
        return design.band
    rgb = bytes.fromhex(design.color[1:])
    for strength in range(100, 0, -1):
        shade = '#' + ''.join(f'{round(channel * strength / 100):02X}' for channel in rgb)
        if white_contrast(shade) >= 4.5:
            return shade
    raise ValueError(f'No readable label color for {design.type_name}')


def draw_small_icon(design, band):
    color, symbol = design.color, design.symbol
    icon = Image.new('RGBA', (16, 16))
    draw = ImageDraw.Draw(icon)
    body = [(1, 1), (10, 1), (14, 5), (14, 14), (13, 15), (2, 15), (1, 14)]
    draw.polygon(body, fill=blend(color, .90), outline=color)
    draw.polygon([(10, 1), (10, 5), (14, 5)], fill=blend(color, .63))
    draw.line([(10, 1), (10, 5), (14, 5)], fill=color)
    if symbol == 'camera':
        draw.line([(4, 5), (5, 5), (6, 4), (8, 4), (9, 5), (10, 5)], fill=color)
        draw.rectangle((4, 6, 10, 7), fill=color)
        draw.point((7, 6), fill='white')
    elif symbol == 'star':
        draw.line((6, 4, 6, 7), fill=color)
        draw.line((4, 5, 8, 5), fill=color)
        draw.point((9, 7), fill=color)
    elif symbol in ('frames', 'layers', 'tiles', 'icon'):
        draw.rectangle((4, 4, 8, 7), outline=color)
        if symbol in ('tiles', 'icon'):
            draw.point((6, 6), fill=color)
        else:
            draw.line([(10, 5), (10, 7)], fill=color)
    elif symbol == 'vector':
        draw.point([(6, 4), (7, 4), (8, 4), (5, 5), (7, 5), (9, 5),
                    (4, 6), (10, 6), (3, 7), (4, 7), (10, 7), (11, 7)], fill=color)
    elif symbol == 'sun':
        draw.line((4, 5, 8, 5), fill=color)
        draw.line((6, 3, 6, 7), fill=color)
        draw.ellipse((5, 4, 7, 6), fill=color)
    else:
        draw.polygon([(3, 7), (6, 4), (8, 7), (10, 6), (12, 7)], fill=color)
    draw.rectangle((1, 8, 14, 14), fill=band)
    for index, letter in enumerate(design.small_label):
        for y, row in enumerate(BITMAP[letter].split()):
            for x, pixel in enumerate(row):
                if pixel == '1':
                    draw.point((2 + index * 4 + x, 9 + y), fill='white')
    return icon


def draw_icon(size, design, band):
    if size == 16:
        return draw_small_icon(design, band)

    scale = size * 3 / 48
    icon = Image.new('RGBA', (size * 3, size * 3))
    draw = ImageDraw.Draw(icon)
    color, symbol = design.color, design.symbol

    def points(vertices):
        return [(round(x * scale), round(y * scale)) for x, y in vertices]

    def polygon(vertices, fill):
        draw.polygon(points(vertices), fill=fill)

    def line(vertices, fill, width):
        draw.line(points(vertices), fill=fill, width=max(1, round(width * scale)), joint='curve')

    def ellipse(bounds, fill):
        draw.ellipse(tuple(round(value * scale) for value in bounds), fill=fill)

    def rectangle(bounds, fill):
        draw.rounded_rectangle(tuple(round(value * scale) for value in bounds), max(1, round(1.5 * scale)), fill=fill)

    body = [(8, 3), (31, 3), (42, 14), (42, 41), (38, 45), (10, 45), (6, 41), (6, 6)]
    polygon(body, blend(color, .91))
    polygon([(31, 3), (42, 14), (31, 14)], blend(color, .66))
    line([(31, 3), (31, 14), (42, 14)], color, 1.45)
    line(body + [body[0]], color, 1.7)

    if symbol == 'photo':
        ellipse((23, 11, 27, 15), color)
        polygon([(13, 25), (20, 17), (25, 22), (29, 18), (36, 25)], color)
    elif symbol == 'tiles':
        for x, y in [(16, 13), (23, 13), (16, 20), (23, 20), (30, 20)]:
            rectangle((x, y, x + 4.7, y + 4.7), color if (x + y) % 2 else blend(color, .35))
    elif symbol == 'frames':
        rectangle((15, 13, 34, 25), color)
        polygon([(22, 15.9), (28, 19), (22, 22.1)], 'white')
        line([(13, 15), (13, 22)], color, 1.3)
    elif symbol == 'camera':
        rectangle((14, 15, 34, 26), color)
        polygon([(19, 15), (21, 12), (27, 12), (29, 15)], color)
        ellipse((20.3, 16.4, 27.7, 24), 'white')
        ellipse((22.1, 18.1, 25.9, 22.1), color)
    elif symbol == 'star':
        polygon([(23, 10), (25.2, 17), (32, 19), (25.2, 21.1), (23, 28), (20.8, 21.1), (14, 19), (20.8, 17)], color)
        ellipse((29, 11, 32, 14), color)
        ellipse((14, 23, 17, 26), color)
    elif symbol == 'layers':
        polygon([(24, 12), (35, 17), (24, 22), (13, 17)], color)
        line([(13, 21), (24, 26), (35, 21)], color, 2)
    elif symbol == 'icon':
        rectangle((15, 13, 33, 26), color)
        polygon([(18, 22), (22, 17), (26, 21), (29, 19), (31, 24), (18, 24)], 'white')
    elif symbol == 'vector':
        line([(x, 16 + .08 * (x - 24) ** 2) for x in range(14, 35)], color, 1.6)
        for x, y in [(14, 24), (24, 16), (34, 24)]:
            rectangle((x - 2, y - 2, x + 2, y + 2), color)
    elif symbol == 'sun':
        ellipse((19, 14, 29, 24), color)
        for ray in [[(24, 10), (24, 12)], [(24, 26), (24, 28)], [(15, 19), (17, 19)], [(31, 19), (33, 19)]]:
            line(ray, color, 1.6)

    polygon([(6, 30), (42, 30), (42, 41), (38, 45), (10, 45), (6, 41)], band)
    font = ImageFont.truetype('segoeuib.ttf', max(1, round(10.5 * scale)))
    draw.text((24 * scale, 37.2 * scale), design.label, font=font, fill='white', anchor='mm')
    return icon.resize((size, size), Image.Resampling.LANCZOS)


def write_ico(path, design):
    offset = 6 + 16 * len(SIZES)
    entries = []
    frames = []
    band = label_color(design)
    for size in SIZES:
        buffer = BytesIO()
        draw_icon(size, design, band).save(buffer, 'PNG')
        frame = buffer.getvalue()
        entries.append(struct.pack('<BBBBHHII', size % 256, size % 256, 0, 0, 1, 32, len(frame), offset))
        frames.append(frame)
        offset += len(frame)
    path.write_bytes(struct.pack('<HHH', 0, 1, len(SIZES)) + b''.join(entries + frames))


def write_preview(extensions):
    sheet = Image.new('RGB', (1084, 742), '#F6F8FC')
    draw = ImageDraw.Draw(sheet)
    title = ImageFont.truetype('msyhbd.ttc', 26)
    heading = ImageFont.truetype('msyhbd.ttc', 17)
    label = ImageFont.truetype('segoeuib.ttf', 14)
    compact_label = ImageFont.truetype('segoeuib.ttf', 12)
    suffix_font = ImageFont.truetype('segoeui.ttf', 11)
    draw.text((27, 19), '盯帧文件格式图标', fill='#1B2942', font=title)
    y = 69
    for heading_text, designs in zip(GROUPS, DESIGNS):
        draw.text((27, y), heading_text, fill='#1B2942', font=heading)
        y += 28
        for index, design in enumerate(designs):
            x, top = 27 + index % 7 * 148, y + index // 7 * 106
            draw.rounded_rectangle((x, top, x + 141, top + 98), radius=12, fill='white', outline='#DDE4EF')
            icon = draw_icon(46, design, label_color(design))
            sheet.paste(icon, (x + 9, top + 18), icon)
            type_label = design.type_name.removesuffix(' RAW')
            title_font = label if label.getlength(type_label) <= 79 else compact_label
            draw.text((x + 56, top + 22), type_label, font=title_font, fill='#1B2942')
            suffixes = extensions[design.type_name]
            if design.type_name == 'FITS':
                suffixes = [*suffixes, '.fits.fz']
            lines = textwrap.wrap(' '.join(suffixes), 16)
            draw.multiline_text((x + 56, top + 47), '\n'.join(lines), font=suffix_font, fill='#465573', spacing=2)
        y += (len(designs) + 6) // 7 * 106 + 12
    sheet.save(PREVIEW / 'format-icons.png')


def main():
    extensions = registered_formats()
    ICONS.mkdir(exist_ok=True)
    PREVIEW.mkdir(parents=True, exist_ok=True)
    review_types = []
    for group, designs in zip(GROUPS, DESIGNS):
        for design in designs:
            write_ico(ICONS / design.icon_name, design)
            review_types.append({
                'group': group, 'type': design.type_name, 'icon': design.icon_name,
                'extensions': extensions[design.type_name],
            })
    (PREVIEW / 'types.json').write_text(json.dumps(review_types, ensure_ascii=False, indent=2), encoding='utf-8')
    write_preview(extensions)
    print(f'Generated {len(review_types)} file icons for {sum(map(len, extensions.values()))} extensions.')


if __name__ == '__main__':
    main()
