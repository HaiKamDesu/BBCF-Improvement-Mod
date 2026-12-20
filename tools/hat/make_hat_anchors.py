#!/usr/bin/env python3
"""Head anchors for the Santa hat editor (dev builds, src/Overlay/Window/HatEditor).

For every sprite a character's scripts draw, finds where its face is (the centroid of the
palette indices only the face uses: glasses, eyes) and the top of its head (the first row of
hair above the face, within 40 px of it). The editor turns each into a suggested hat. Writes
src/Overlay/Window/HatEditor/HatAnchors_<tag>.inc.

    python3 tools/hat/make_hat_anchors.py "<BBCF>/data/Char" kk

The index sets are per character, picked by looking at the idle sprite's head (palette
indices inside the head hurtbox that the body never uses). Only Kokonoe has them so far.

Formats (same as the mod's GameArchive / the editor's loader):
  .pac   "DFASFPAC" + zlib(FPAC), FPAC: data start @4, count @12, name length @0x14, entries
         from 0x20: name, index, offset, size.
  .hip   "HIP\\0", palette count @0x0C, canvas w/h @0x10, encoding @0x18 (1 = 8-bit indices,
         RLE pairs value,count), header size @0x1C (0x20: w, h, x, y of the stored image in
         the canvas, pixels from 0x40), then the palette, then the pixels.
  .jonbin u16 image count @4, 32-byte image names, then a header: chunk count u32 @+3,
         hurtbox/hitbox counts u16 @+7/+9; chunks from +93, 0x50 each: src x,y,w,h,
         dst x,y,w,h (floats), 12 u32 (index 7: the image). Destinations are sprite space,
         pixels, y down, origin = the entity's position.
"""
import os, re, struct, sys, time, zlib
from PIL import Image

FACE = {'kk': {36, 37, 38, 44, 45}}
HAIR = {'kk': {5, 6, 7, 8, 9}}


def entries(d):
    if d[:8] == b'DFASFPAC':
        cs = struct.unpack_from('<I', d, 12)[0]
        d = zlib.decompress(d[16:16 + cs])
    assert d[:4] == b'FPAC'
    ds = struct.unpack_from('<I', d, 4)[0]
    n = struct.unpack_from('<I', d, 12)[0]
    nl = struct.unpack_from('<I', d, 0x14)[0]
    st = (ds - 0x20) // n if n else 0
    for i in range(n):
        p = 0x20 + i * st
        name = d[p:p + nl].split(b'\0')[0].decode('ascii', 'replace')
        _, off, size = struct.unpack_from('<III', d, p + nl)
        yield name, d[ds + off:ds + off + size]


def hip(b):
    pc = struct.unpack_from('<I', b, 0xC)[0]
    cw, ch = struct.unpack_from('<II', b, 0x10)
    w, h, ox, oy, p = cw, ch, 0, 0, 0x20
    if b[0x1C] == 0x20:
        w, h, ox, oy = struct.unpack_from('<IIII', b, 0x20)
        p = 0x40
    p += pc * 4
    raw = b[p:]
    out = b''.join(bytes((raw[i],)) * raw[i + 1] for i in range(0, len(raw) - 1, 2))[:w * h]
    out += bytes(w * h - len(out))
    return dict(cw=cw, ch=ch, w=w, h=h, ox=ox, oy=oy, pix=Image.frombytes('L', (w, h), out))


def jon(b):
    n = struct.unpack_from('<H', b, 4)[0]
    pos = 6
    imgs = [b[pos + i * 32:pos + i * 32 + 32].split(b'\0')[0].decode() for i in range(n)]
    pos += n * 32
    cc = struct.unpack_from('<I', b, pos + 3)[0]
    p = pos + 93
    return imgs, [struct.unpack_from('<8f12I', b, p + i * 0x50) for i in range(cc)]


def compose(imgs, chunks, H):
    rects = []
    for c in chunks:
        _, _, _, _, dx, dy, dw, dh = c[:8]
        rects.append((min(dx, dx + dw), min(dy, dy + dh), max(dx, dx + dw), max(dy, dy + dh)))
    if not rects:
        return None
    x0 = int(min(r[0] for r in rects)); y0 = int(min(r[1] for r in rects))
    x1 = int(max(r[2] for r in rects)); y1 = int(max(r[3] for r in rects))
    img = Image.new('L', (x1 - x0, y1 - y0), 0)
    for c in chunks:
        sx, sy, sw, sh, dx, dy, dw, dh = [int(round(v)) for v in c[:8]]
        name = imgs[c[15]] if c[15] < len(imgs) else imgs[0]
        hp = H(name.rsplit('.', 1)[0])
        if hp is None or sw <= 0 or sh <= 0 or dw == 0 or dh == 0:
            continue
        canvas = Image.new('L', (max(hp['cw'], sx + sw, hp['ox'] + hp['w']), max(hp['ch'], sy + sh, hp['oy'] + hp['h'])), 0)
        canvas.paste(hp['pix'], (hp['ox'], hp['oy']))
        piece = canvas.crop((sx, sy, sx + sw, sy + sh))
        if (abs(dw), abs(dh)) != (sw, sh):
            piece = piece.resize((abs(dw), abs(dh)), Image.NEAREST)
        if dw < 0: piece = piece.transpose(Image.FLIP_LEFT_RIGHT)
        if dh < 0: piece = piece.transpose(Image.FLIP_TOP_BOTTOM)
        img.paste(piece, (min(dx, dx + dw) - x0, min(dy, dy + dh) - y0), piece.point(lambda v: 255 if v else 0))
    return img, -x0, -y0


def main():
    D, tag = sys.argv[1], sys.argv[2]
    out = sys.argv[3] if len(sys.argv) > 3 else os.path.join(os.path.dirname(__file__), '..', '..', 'src', 'Overlay', 'Window', 'HatEditor', f'HatAnchors_{tag}.inc')
    face, hair = FACE[tag], HAIR[tag]
    col = {k[:-7]: v for k, v in entries(open(f'{D}/char_{tag}_col.pac', 'rb').read()) if k.endswith('.jonbin')}
    raw = {}
    for kind in ('img', 'vri'):
        for k, v in entries(open(f'{D}/char_{tag}_{kind}.pac', 'rb').read()):
            raw[k.rsplit('.', 1)[0]] = v
    cache = {}
    def H(k):
        if k not in cache:
            cache[k] = hip(raw[k]) if k in raw else None
        return cache[k]
    # The sprites the scripts draw: "sprite" commands are id 2, then a 32-byte name.
    used = set()
    for _, b in entries(open(f'{D}/char_{tag}_scr.pac', 'rb').read()):
        for m in re.finditer(rb'\x02\x00\x00\x00([a-z0-9_]{3,31})\x00', b):
            nm = m.group(1).decode()
            if nm in col and nm.startswith(tag):
                used.add(nm)
    t = time.time()
    rows = []
    for n in sorted(used):
        imgs, chunks = jon(col[n])
        r = compose(imgs, chunks, H)
        if r is None:
            continue
        img, ox, oy = r
        W, Hh = img.size
        data = img.tobytes()
        fx = fy = fc = 0
        for y in range(0, Hh, 2):
            row = data[y * W:(y + 1) * W]
            for x in range(0, W, 2):
                if row[x] in face:
                    fx += x; fy += y; fc += 1
        if fc < 3:
            continue
        cx, cy = fx / fc, fy / fc
        top = None
        for y in range(max(0, int(cy) - 110), int(cy)):
            row = data[y * W:(y + 1) * W]
            if any(row[x] in hair for x in range(max(0, int(cx) - 40), min(W, int(cx) + 40))):
                top = y
                break
        rows.append((n, cx - ox, cy - oy, (top - oy) if top is not None else None))
    with open(out, 'w', newline='\n') as f:
        f.write(f'// Generated by tools/hat/make_hat_anchors.py ({tag}): sprite, face x, face y, head top y\n')
        f.write('// (sprite space, pixels, y down; -100000 = no head top found). Do not edit by hand.\n')
        for n, x, y, top in rows:
            f.write('{ "%s", %.1ff, %.1ff, %.1ff },\n' % (n, x, y, top if top is not None else -100000.0))
    print(f'{len(used)} sprites drawn by the scripts, {len(rows)} with a face, '
          f'{sum(1 for r in rows if r[3] is not None)} with a head top, {time.time() - t:.0f} s -> {out}')


if __name__ == '__main__':
    main()
