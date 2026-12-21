"""Redraw game glyphs within their existing metrics and atlas cells."""
import io
from functools import lru_cache
from pathlib import Path
from struct import unpack_from, pack_into
from zipfile import ZipFile

import numpy as np
from PIL import Image, ImageDraw, ImageFont


@lru_cache(None)
def face(name):
    return ImageFont.truetype(str(Path('C:/Windows/Fonts') / name),128)


@lru_cache(4096)
def glyph(char, size, name):
    font = face(name)
    x,y,r,b = font.getbbox(char)
    im = Image.new('L',(r-x,b-y))
    ImageDraw.Draw(im).text((-x,-y),char,font=font,fill=255)
    return im.crop(im.getbbox()).resize(size,Image.Resampling.LANCZOS)


def codes(data):
    count,ranges = unpack_from('<HH',data,4)
    start = 16+4*count
    for i in range(ranges):
        block, length, entry = unpack_from('<3H',data,start+i*6)
        for j in range(length):
            index, mask = unpack_from('<HH',data,start+6*ranges+(entry+j)*4)
            for bit in range(16):
                if mask & (1<<bit):
                    yield index,chr((block+j)*16+bit)
                    index += 1


def encode(mask, aa, bits):
    # TN v2 stores alternating off/on runs, LSB first. A zero run
    # introduces one coverage value (zero coverage toggles the run).
    result = bytearray()
    buf = used = 0

    def emit(value, width):
        nonlocal buf, used
        buf |= value << used
        used += width
        if used >= 8:
            result.append(buf & 255)
            buf >>= 8
            used -= 8

    limit = (1<<bits)-1
    white = (1<<aa)-1 if aa else 1
    values = bytes(round(v*white/255) for v in mask.tobytes())
    i = color = 0
    while i < len(values):
        value = values[i]
        if value not in (0,white):
            emit(0,bits)
            emit(value,aa)
            i += 1
        elif value != color:
            emit(0,bits)
            emit(0,aa)
            color = value
        else:
            start = i
            while i < len(values) and values[i] == color:
                i += 1
            runs,last = divmod(i-start,limit)
            for _ in range(runs):
                emit(limit,bits)
            emit(last,bits)
            color = white-color
    if used:
        result.append(buf)
    return result


def mono_mask(record):
    """Expand old one-bit runs when promoting the whole face to 4-bit coverage."""
    h,w = record[:2]
    pixels = bytearray()
    color = length = 0
    for byte in record[5:]:
        for nibble in (byte & 15, byte >> 4):
            length += nibble
            if nibble != 15:
                pixels.extend([color]*length)
                length = 0
                color = 255-color
            if len(pixels)==w*h:
                return Image.frombytes('L',(w,h),bytes(pixels))
    raise ValueError('Incomplete monochrome glyph')


def redraw_bmf(data, name):
    count, = unpack_from('<H',data,4)
    offsets = unpack_from(f'<{count}I',data,16)
    assert data[:4] == b'TN\x02\x00' and offsets[-1] == len(data)
    chars = dict(codes(data))
    out = bytearray(data[:offsets[0]])
    if not out[12]:
        assert out[13] == 4
        out[12] = 4
    style = 'seguisb.ttf'
    if 'impact' in name or 'bold' in name:
        style = 'segoeuib.ttf'
    if 'italic' in name:
        style = 'seguisbi.ttf'
    changed = 0
    for i,offset in enumerate(offsets):
        pack_into('<I',out,16+4*i,len(out))
        if i+1 == count:
            break
        record = data[offset:offsets[i+1]]
        ch = chars.get(i,' ')
        # Keep regional characters, symbols and any private control icons
        # without a known Segoe equivalent intact.
        if len(record)>=5 and record[0] and record[1]:
            h,w = record[:2]
            if ch.isprintable() and not ch.isspace() and 32<=ord(ch)<=0x17f:
                # Some italic artwork extends into the following character.
                # Reserve a gap without changing the title's advance widths.
                advance, bearing = unpack_from('<Bb',record,2)
                width = max(1,min(w,advance-max(0,bearing)-1))
                m = Image.new('L',(w,h))
                m.paste(glyph(ch,(width,h),style),(0,0))
                changed += 1
            elif not data[12]:
                m = mono_mask(record)
            else:
                out.extend(record)
                continue
            record = record[:5]+encode(m,out[12],out[13])
        out.extend(record)
    print(name,changed,'glyphs')
    return out


def original_colors(cell):
    """The original glyph's own colouring, row by row (tints and vertical gradients carry over to the redrawn
    glyph): the coverage-weighted colour of each row of the glyph's box, gaps filled from the nearest coloured row."""
    a = np.asarray(cell.convert('RGBA'), dtype=np.float32)/255
    w = a[..., 3]**2
    sums = w.sum(1)
    rows = (a[..., :3]*w[..., None]).sum(1)/np.maximum(sums, 1e-6)[:, None]
    have = np.flatnonzero(sums > .05)
    if not len(have):
        return Image.new('RGB', cell.size, 'white')
    near = have[np.abs(np.arange(len(rows))[:, None]-have[None]).argmin(1)]
    rows = rows[near]
    return Image.fromarray(np.uint8(np.repeat(rows[:, None], cell.width, 1)*255+.5), 'RGB')


def redraw_atlas(data, metrics, hud):
    atlas = Image.open(io.BytesIO(data)).convert('RGBA')
    w,h = atlas.size
    start, = unpack_from('<H',metrics,20)
    count, = unpack_from('<I',metrics,24)
    for i in range(count):
        char = chr(i+start)
        if not 32<ord(char)<127 or (hud and char not in '$+-0123456789'):
            continue
        uv = unpack_from('<4f',metrics,28+i*24)
        cell = tuple(round(v*scale) for v,scale in zip(uv,(w-1,h-1,w-1,h-1)))
        patch = atlas.crop(cell)
        bounds = patch.getchannel('A').getbbox()
        if not bounds:
            continue
        x,y,r,b = bounds
        m = glyph(char,(r-x,b-y),'segoeuib.ttf' if hud else 'seguisb.ttf')
        ink = original_colors(patch.crop(bounds))
        patch.paste((255,255,255,0),(0,0,*patch.size))
        patch.paste(ink,bounds,m)
        atlas.paste(patch,cell)
    # Retain original orientation, dimensions and TGA header/footer.
    assert data[2]==2 and data[16]==32
    if not data[17]&32:
        atlas = atlas.transpose(Image.Transpose.FLIP_TOP_BOTTOM)
    return data[:18]+atlas.tobytes('raw','BGRA')+data[18+4*w*h:]


def build_fonts(source, target):
    tmp = target.with_suffix('.tmp')
    with ZipFile(source) as original, ZipFile(tmp,'w') as pack:
        files = {s.lower():original.read(s) for s in original.namelist()}
        for entry in original.infolist():
            key = entry.filename.lower()
            data = files[key]
            if key.endswith('.bmf'):
                data = redraw_bmf(data,Path(key).name)
            elif key.endswith('.tga'):
                data = redraw_atlas(data,files[key[:-3]+'abc'],Path(key).name.startswith('hud'))
            pack.writestr(entry,data)
    with ZipFile(tmp) as test:
        assert test.testzip() is None
    tmp.replace(target)
