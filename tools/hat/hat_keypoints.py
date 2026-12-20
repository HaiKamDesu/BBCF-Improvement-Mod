#!/usr/bin/env python3
"""Santa hat editor (developer tool): a small learned model that finds the hat on every sprite of a
character from the hats placed so far, as a second opinion next to the editor's Learn & re-place.

Trained on the character's good hats (placed by hand, adjusted, or AI hats accepted), from the
sprite pixels alone:
  stage 1  the whole sprite at 1/4 size -> a heatmap of the brim centre (where the head is)
  stage 2  a 112 px crop around that point at 1/2 size -> heatmaps of brimL, brimR, curve and tip
           (soft-argmax: sub-pixel points), i.e. the hat itself
Both see the sprite mirrored too (the hat's brim ends swap) and turned / scaled a little.

Measured on Kam's Kokonoe review (D:/Temp/hatplan/PLAN.md), held out by animation (no hat of that
animation seen): 49 % of the hats within tolerance (centre 0.15 brim, size 15 %, angle 12 deg) and
74 % within the lenient one, against 40 % / 62 % for Learn & re-place; where the two agree (half the
sprites) 70 % are right.

    python3 tools/hat/hat_keypoints.py predict  <cache hat_<tag>.bin> <HatPlacements/<tag>.txt> <out hatcnn_<tag>.txt>
    python3 tools/hat/hat_keypoints.py holdout  <cache> <placements> <fold> <folds> <out.txt>   (harness holdout format)

The editor reads BBCF_IM\\cache\\hatcnn_<tag>.txt with "Load CNN hats". Lines: "cnn <sprite> <peak 0..1>
brimL.x brimL.y brimR.x brimR.y curve.x curve.y tip.x tip.y" (sprite space, as the placements file).
Needs numpy and torch (CPU is fine: ~20-40 min for a character on 12 threads), e.g.
    uv venv ~/.venvs/hat && uv pip install --python ~/.venvs/hat/bin/python numpy torch --index-url https://download.pytorch.org/whl/cpu
Never run it on the game's own HatPlacements while the editor has unsaved changes (it only reads).
"""
import math, os, random, struct, sys, time
import numpy as np
import torch, torch.nn as nn, torch.nn.functional as F

E1 = int(os.environ.get('HATKP_E1', '25'))       # stage 1 epochs
E2 = int(os.environ.get('HATKP_E2', '40'))       # stage 2 epochs
CROP = int(os.environ.get('HATKP_CROP', '112'))  # stage 2 crop, sprite px (2.7 usual brims)
DS = int(os.environ.get('HATKP_DS', '2'))        # stage 2 at 1/DS
C1 = 96                                          # stage 1 canvas at 1/4 (384 sprite px; bigger sprites shrink more)
H2 = CROP // DS
torch.set_num_threads(int(os.environ.get('HATKP_THREADS', str(max(1, (os.cpu_count() or 4) - 2)))))


# ---- the editor's files ---------------------------------------------------------------------------

class Sprite:
    __slots__ = ('name', 'group', 'w', 'h', 'ox', 'oy', 'rle')


def read_cache(path):
    """BBCF_IM\\cache\\hat_<tag>.bin (HatSprites.cpp): palette and every sprite as run lengths."""
    d = open(path, 'rb').read()
    count = struct.unpack_from('<I', d, 16)[0]
    p = 20
    palette = struct.unpack_from('<256I', d, p)
    p += 1024
    sprites = []
    for _ in range(count):
        s = Sprite()
        n = d[p]; p += 1
        s.name = d[p:p + n].decode(); p += n
        s.w, s.h, s.ox, s.oy = struct.unpack_from('<4i', d, p)
        rs = struct.unpack_from('<I', d, p + 25)[0]
        p += 29
        s.rle = d[p:p + rs]; p += rs
        s.group = s.name.split('_')[0]
        sprites.append(s)
    return palette, sprites


def read_placements(path):
    """The good hats of HatPlacements\\<tag>.txt: done lines with points (by hand or accepted), less "nolearn"."""
    good, nolearn = {}, set()
    for line in open(path):
        w = line.split()
        if len(w) < 2 or w[0].startswith('#'):
            continue
        if len(w) == 2 and w[1] == 'nolearn':
            nolearn.add(w[0])
        elif w[1] == 'done' and len(w) >= 10:
            good[w[0]] = [float(v) for v in w[2:10]]
    return {k: v for k, v in good.items() if k not in nolearn}


def fold_of(group, folds):
    h = 2166136261
    for ch in group.encode():
        h = ((h ^ ch) * 16777619) & 0xFFFFFFFF
    return h % folds


# ---- the model --------------------------------------------------------------------------------------

def block(cin, cout):
    return nn.Sequential(nn.Conv2d(cin, cout, 3, padding=1), nn.BatchNorm2d(cout), nn.ReLU(inplace=True),
                         nn.Conv2d(cout, cout, 3, padding=1), nn.BatchNorm2d(cout), nn.ReLU(inplace=True))


class UNet(nn.Module):
    def __init__(self, cin, cout, ch):
        super().__init__()
        self.e1, self.e2, self.e3, self.e4 = block(cin, ch[0]), block(ch[0], ch[1]), block(ch[1], ch[2]), block(ch[2], ch[3])
        self.d3, self.d2, self.d1 = block(ch[3] + ch[2], ch[2]), block(ch[2] + ch[1], ch[1]), block(ch[1] + ch[0], ch[0])
        self.out = nn.Conv2d(ch[0], cout, 1)

    def forward(self, x):
        a = self.e1(x); b = self.e2(F.max_pool2d(a, 2)); c = self.e3(F.max_pool2d(b, 2)); d = self.e4(F.max_pool2d(c, 2))
        u = self.d3(torch.cat([F.interpolate(d, scale_factor=2), c], 1))
        u = self.d2(torch.cat([F.interpolate(u, scale_factor=2), b], 1))
        u = self.d1(torch.cat([F.interpolate(u, scale_factor=2), a], 1))
        return self.out(u)


class Points(nn.Module):
    """Stage 2: four heatmaps, read out as sub-pixel points (soft-argmax)."""
    def __init__(self):
        super().__init__()
        self.u = UNet(4, 4, (16, 32, 64, 96))

    def forward(self, x):
        hm = self.u(x)
        B, K, H, W = hm.shape
        pr = F.softmax(hm.view(B, K, -1), -1).view(B, K, H, W)
        xs = torch.arange(W).float() + 0.5; ys = torch.arange(H).float() + 0.5
        return torch.stack([(pr.sum(2) * xs).sum(-1), (pr.sum(3) * ys).sum(-1)], -1), hm


def affine(x, pts, rot, scl, flip, size):
    """Turns / scales about the centre and mirrors a batch of images and their points (pixels)."""
    B = x.shape[0]
    c, s = torch.cos(rot), torch.sin(rot)
    fx = torch.where(flip, -1.0, 1.0)
    A = torch.stack([torch.stack([c * scl * fx, -s * scl], 1), torch.stack([s * scl * fx, c * scl], 1)], 1)
    th = torch.zeros(B, 2, 3)
    th[:, :, :2] = torch.linalg.inv(A)
    xo = F.grid_sample(x, F.affine_grid(th, x.shape, align_corners=False), align_corners=False)
    n = pts / size * 2 - 1
    return xo, (torch.einsum('bij,bkj->bki', A, n) + 1) / 2 * size


def heat(pts, size, sigma):
    r = torch.arange(size).float() + 0.5
    gx = torch.exp(-((r[None, None, :] - pts[:, :, 0:1]) ** 2) / (2 * sigma * sigma))
    gy = torch.exp(-((r[None, None, :] - pts[:, :, 1:2]) ** 2) / (2 * sigma * sigma))
    return gy[:, :, :, None] * gx[:, :, None, :]


class HatModel:
    def __init__(self, palette, sprites, seed=0):
        torch.manual_seed(seed); np.random.seed(seed); random.seed(seed)
        self.sprites = sprites
        lut = np.zeros((256, 4), np.float32)
        for i, c in enumerate(palette):
            a = ((c >> 24) & 255) / 255.0
            lut[i] = [((c >> 16) & 255) / 255.0 * a, ((c >> 8) & 255) / 255.0 * a, (c & 255) / 255.0 * a, a]
        lut[0] = 0
        self.lut = lut
        self.cache = {}

    def img(self, i):
        if i not in self.cache:
            s = self.sprites[i]
            idx = np.zeros(s.w * s.h, np.uint8)
            pos, r = 0, s.rle
            for k in range(0, len(r) - 1, 2):
                if r[k]:
                    idx[pos:pos + r[k + 1]] = r[k]
                pos += r[k + 1]
            self.cache[i] = self.lut[idx.reshape(s.h, s.w)]
        return self.cache[i]

    def stage1_input(self, i):
        im = self.img(i)
        h, w = im.shape[:2]
        f = max(4, int(math.ceil(max(h, w) / C1)))
        hh, ww = (h + f - 1) // f, (w + f - 1) // f
        pad = np.zeros((hh * f, ww * f, 4), np.float32)
        pad[:h, :w] = im
        small = pad.reshape(hh, f, ww, f, 4).mean(axis=(1, 3))
        canvas = np.zeros((C1, C1, 4), np.float32)
        ox, oy = (C1 - ww) // 2, (C1 - hh) // 2
        canvas[oy:oy + hh, ox:ox + ww] = small[:C1 - oy, :C1 - ox]
        return torch.from_numpy(canvas).permute(2, 0, 1), f, np.array([ox, oy], np.float32)

    def crop(self, i, cx, cy):
        im = self.img(i)
        h, w = im.shape[:2]
        x0, y0 = int(round(cx - CROP / 2)), int(round(cy - CROP / 2))
        out = np.zeros((CROP, CROP, 4), np.float32)
        sx0, sy0, sx1, sy1 = max(0, x0), max(0, y0), min(w, x0 + CROP), min(h, y0 + CROP)
        if sx1 > sx0 and sy1 > sy0:
            out[sy0 - y0:sy1 - y0, sx0 - x0:sx1 - x0] = im[sy0:sy1, sx0:sx1]
        small = out.reshape(H2, DS, H2, DS, 4).mean(axis=(1, 3))
        return torch.from_numpy(small).permute(2, 0, 1), np.array([x0, y0], np.float32)

    def train(self, items, log=print):
        """items: (sprite index, 4x2 points in sprite pixels: placement + origin)."""
        S1 = [self.stage1_input(i) for i, _ in items]
        T1 = [torch.from_numpy(((pts[0] + pts[1]) / 2) / f + off) for (i, pts), (_, f, off) in zip(items, S1)]
        self.net1 = UNet(4, 1, (16, 32, 48, 64))
        self._fit(self.net1, E1, len(items), lambda ids: self._batch1(ids, S1, T1), 's1', log)
        self.net2 = Points()
        self._fit(self.net2, E2, len(items), lambda ids: self._batch2(ids, items), 's2', log)

    def _fit(self, net, epochs, n, batch, name, log):
        opt = torch.optim.AdamW(net.parameters(), 2e-3, weight_decay=1e-4)
        sched = torch.optim.lr_scheduler.OneCycleLR(opt, 3e-3, total_steps=epochs * ((n + 15) // 16))
        net.train()
        t0 = time.time()
        for ep in range(epochs):
            order = np.random.permutation(n)
            tot = 0.0
            for b0 in range(0, n, 16):
                loss = batch(order[b0:b0 + 16])
                opt.zero_grad(); loss.backward(); opt.step(); sched.step()
                tot += loss.item()
            if ep % 10 == 9 or ep == epochs - 1:
                log(f'  {name} epoch {ep + 1}/{epochs} loss {tot / ((n + 15) // 16):.4f} ({time.time() - t0:.0f} s)')
        net.eval()

    def _batch1(self, ids, S1, T1):
        x = torch.stack([S1[k][0] for k in ids]); p = torch.stack([T1[k] for k in ids])[:, None, :]
        B = len(ids)
        x, p = affine(x, p, (torch.rand(B) - 0.5) * math.radians(50), 0.85 + 0.3 * torch.rand(B), torch.rand(B) < 0.5, C1)
        x = x * (0.8 + 0.4 * torch.rand(B, 4, 1, 1))
        return F.binary_cross_entropy_with_logits(self.net1(x), heat(p, C1, 1.5), pos_weight=torch.tensor(20.0))

    def _batch2(self, ids, items):
        xs, ps = [], []
        for k in ids:
            i, pts = items[k]
            W = float(np.linalg.norm(pts[1] - pts[0]))
            c = (pts[0] + pts[1]) / 2 + np.random.randn(2) * 0.25 * W   # stage 1 is about that far off
            x, o = self.crop(i, c[0], c[1])
            xs.append(x); ps.append(torch.from_numpy((pts - o) / float(DS)))
        x = torch.stack(xs); p = torch.stack(ps).float()
        B = len(ids)
        flip = torch.rand(B) < 0.5
        x, p = affine(x, p, (torch.rand(B) - 0.5) * math.radians(40), 0.9 + 0.2 * torch.rand(B), flip, H2)
        p = torch.where(flip[:, None, None], p[:, [1, 0, 2, 3]], p)   # mirrored: the brim's ends swap
        x = x * (0.8 + 0.4 * torch.rand(B, 4, 1, 1))
        pred, hm = self.net2(x)
        return (pred - p).abs().mean() + 0.5 * F.binary_cross_entropy_with_logits(hm, heat(p, H2, 2.0 / DS), pos_weight=torch.tensor(20.0))

    def predict(self, i):
        """The hat on sprite i (4x2 sprite pixels) and stage 1's peak (0..1)."""
        x, f, off = self.stage1_input(i)
        with torch.no_grad():
            hm = torch.sigmoid(self.net1(x[None]))[0, 0]
            hm = (hm + torch.flip(torch.sigmoid(self.net1(torch.flip(x[None], [3])))[0, 0], [1])) / 2
        v, k = hm.view(-1).max(0)
        cy, cx = divmod(k.item(), C1)
        ys, xs = slice(max(0, cy - 1), cy + 2), slice(max(0, cx - 1), cx + 2)
        w = hm[ys, xs]
        gy, gx = torch.meshgrid(torch.arange(ys.start, ys.stop).float(), torch.arange(xs.start, xs.stop).float(), indexing='ij')
        c = (np.array([(((gx + 0.5) * w).sum() / w.sum()).item(), (((gy + 0.5) * w).sum() / w.sum()).item()]) - off) * f
        pts = None
        for _ in range(2):   # crop, predict, centre on the predicted brim, predict again
            xc, o = self.crop(i, c[0], c[1])
            with torch.no_grad():
                a = self.net2(xc[None])[0][0].numpy()
                b = self.net2(torch.flip(xc[None], [3]))[0][0].numpy()[[1, 0, 2, 3]]
            b[:, 0] = H2 - b[:, 0]
            pts = (a + b) / 2 * float(DS) + o
            c = (pts[0] + pts[1]) / 2
        return pts, v.item()


def main():
    if len(sys.argv) < 5 or sys.argv[1] not in ('predict', 'holdout'):
        print(__doc__)
        sys.exit(1)
    mode, cachePath, placePath = sys.argv[1], sys.argv[2], sys.argv[3]
    palette, sprites = read_cache(cachePath)
    good = read_placements(placePath)
    byName = {s.name: i for i, s in enumerate(sprites)}
    items = []
    for name, p in good.items():
        i = byName.get(name)
        if i is not None:
            s = sprites[i]
            items.append((i, np.array(p, np.float32).reshape(4, 2) + np.array([s.ox, s.oy], np.float32)))
    fmt = lambda v: ' '.join(f'{z:.2f}' for z in v)
    model = HatModel(palette, sprites)
    t0 = time.time()
    if mode == 'predict':
        outPath = sys.argv[4]
        print(f'{len(items)} good hats of {len(sprites)} sprites: training', flush=True)
        model.train(items, lambda s: print(s, flush=True))
        with open(outPath + '.tmp', 'w') as o:
            o.write('# hat_keypoints.py: cnn <sprite> <peak> brimL.x brimL.y brimR.x brimR.y curve.x curve.y tip.x tip.y\n')
            for i, s in enumerate(sprites):
                pts, peak = model.predict(i)
                o.write(f'cnn {s.name} {peak:.3f} {fmt((pts - np.array([s.ox, s.oy], np.float32)).reshape(-1))}\n')
        os.replace(outPath + '.tmp', outPath)
        print(f'{len(sprites)} hats -> {outPath} in {time.time() - t0:.0f} s')
    else:
        fold, folds, outPath = int(sys.argv[4]), int(sys.argv[5]), sys.argv[6]
        train = [it for it in items if fold_of(sprites[it[0]].group, folds) != fold]
        test = [it for it in items if fold_of(sprites[it[0]].group, folds) == fold]
        print(f'fold {fold}/{folds}: {len(train)} train, {len(test)} test', flush=True)
        model.train(train, lambda s: print(s, flush=True))
        with open(outPath, 'w') as o:
            for i, pts in test:
                s = sprites[i]
                pp, peak = model.predict(i)
                org = np.array([s.ox, s.oy], np.float32)
                t = (pts - org).reshape(-1); q = (pp - org).reshape(-1)
                o.write(f'{s.name} 1 {fmt(t)} {fmt(t)} {fmt(q)} 0 {peak:.3f} 0 1 1\n')
        print(f'fold {fold}: {len(test)} predictions -> {outPath} in {time.time() - t0:.0f} s')


if __name__ == '__main__':
    main()
