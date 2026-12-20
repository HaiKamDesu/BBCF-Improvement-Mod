"""Pick scorer for a Replay AI bot's combo decisions.

At a combo decision the bot weighs up to six recorded frames of his ("options") plus the
recording it is following, and picks one by how alike the situations are. Whether the
pick connects from the bot's exact spot is not part of that. BotEval "set branch P" plays
out every option of some decisions from one save state (BotEval::BranchLog, <plan>.picks.bin):
full-information labels, no off-policy correction needed. This reads those logs.

  stats <picks.bin>...     how much a perfect choice among the options would add
  cv    <picks.bin>...     cross-validated (by combo start): what choosing by the scorer would deal
  train <out> <picks.bin>... the scorer for the bot (BotRuntime reads <bot>/pickscore.bin)
"""
import sys
import numpy as np

import os
K = int(os.environ.get('PICK_OPTIONS', '16'))   # BotRuntime::kPickOptions (16 since 2026-11-25; PICK_OPTIONS=8 reads older files)
TERMS = 34     # BotRuntime::kPickTerms (33 before 2026-11-20: older picks.bin files no longer read)
DELTAS = 8
import os
# BotRuntime::kPickExtras: his damage from the option on, more live - recorded differences, and (12 since
# 2026-11-25) the live - recorded hitstun and his route's links ahead. PICK_EXTRAS=8 reads older picks.bin files.
EXTRAS = int(os.environ.get('PICK_EXTRAS', '14'))
LIVE = 16      # BotRuntime::kPickLive: the live situation
# BotRuntime::kPickMech (2026-11-25): the character's mechanics columns, live - recorded, last; PICK_MECH=0 reads older files
MECH = int(os.environ.get('PICK_MECH', '8'))
opt_dt = np.dtype([('case', '<i4'), ('follow', '<i4'), ('his_left', '<i4'), ('next', '<i4'), ('cost', '<f4'), ('prob', '<f4'), ('off', '<f4'),
                   ('terms', '<f4', TERMS), ('delta', '<f4', DELTAS), ('extra', '<f4', EXTRAS)]
                  + ([('mech', '<f4', MECH)] if MECH else []))
rec_dt = np.dtype([('valid', '<i4'), ('n', '<i4'), ('chosen', '<i4'), ('pad', '<i4'), ('live', '<f4', LIVE), ('opt', opt_dt, K)])
# 2026-11-25: strict damage per option (to the opponent's first frame out of hitstun); the extra rollout is
# the bot's own play without routeCommit, noise_strict its strict damage. PICK_STRICT=0 reads older files.
STRICT_COLS = os.environ.get('PICK_STRICT', '1') == '1'
log_dt = np.dtype([('job', '<i4'), ('window', '<i4'), ('run', '<i4'), ('round', '<i4'), ('frame', '<i4'), ('chosen', '<i4'), ('n', '<i4'), ('mismatches', '<i4'),
                   ('noise_damage', '<i4'), ('noise_last_hit', '<i4'), ('noise_frames', '<i4'), ('noise_strict', '<i4'),
                   ('damage', '<i4', K), ('last_hit', '<i4', K), ('frames', '<i4', K)]
                  + ([('strict', '<i4', K)] if STRICT_COLS else []) + [('rec', rec_dt)])
assert log_dt.itemsize == 48 + 12 * K + (4 * K if STRICT_COLS else 0) + 80 + K * (196 + 4 * EXTRAS + 4 * MECH), log_dt.itemsize   # BranchLog: 12 + 3x8 ints, then PickRecord


def load(paths):
    return np.concatenate([np.fromfile(p, dtype=log_dt) for p in paths])


def stats(b):
    n = b['n']; ok = b['mismatches'] == 0
    b = b[ok]; n = n[ok]
    dmg = b['damage'].astype(float); mask = np.arange(K)[None, :] < n[:, None]
    dmg[~mask] = np.nan
    own = dmg[np.arange(len(b)), b['chosen']]
    best = np.nanmax(dmg, 1); worst = np.nanmin(dmg, 1)
    # what picking by the expected damage of the bot's own weighted choice gives
    p = np.where(mask, b['rec']['opt']['prob'], 0.0)
    fol = b['rec']['opt']['follow'] == 1
    print('branch points %d (%d replayed differently, dropped), options %.1f each (follow among them %.0f%%)' % (
        len(b) + (~ok).sum(), (~ok).sum(), n.mean(), 100 * (fol & mask).any(1).mean()))
    print('damage from the branch point: own choice %.0f, best option %.0f, worst %.0f, mean option %.0f' % (
        np.mean(own), np.mean(best), np.mean(worst), np.nanmean(dmg)))
    same = (best - worst) < 1
    print('points where every option deals the same: %.0f%%; own choice is the best (or tied) at %.0f%%' % (
        100 * same.mean(), 100 * (own >= best - 0.5).mean()))
    print('gain of a perfect choice over the own one: %.0f per point (%.0f where options differ)' % (
        np.mean(best - own), np.mean((best - own)[~same]) if (~same).any() else 0))


def features(b):
    """per option: [points, K, F] and the mask of filled options"""
    o = b['rec']['opt']; n = b['n']
    mask = np.arange(K)[None, :] < n[:, None]
    cost = o['cost'].astype(np.float32)
    big = np.where(mask, cost, np.inf)
    rel = cost - big.min(1, keepdims=True)
    rank = np.argsort(np.argsort(big, 1, kind='stable'), 1, kind='stable').astype(np.float32)   # ties: the earlier option first (as BotRuntime)
    left = np.minimum(o['his_left'], 120).astype(np.float32)
    f = np.concatenate([o['terms'], o['delta'], np.abs(o['delta']),
                        np.stack([o['off'], rel, rank, o['follow'].astype(np.float32), left], -1), o['extra'],
                        np.broadcast_to(b['rec']['live'][:, None, :], o['extra'].shape[:2] + (LIVE,))]
                       + ([o['mech']] if MECH else []), -1).astype(np.float32)
    f[~mask] = 0
    return f, mask


def fit(f, mask, y, epochs=60, seed=0, hidden=64):
    import torch
    torch.manual_seed(seed)
    F = f.shape[-1]
    flat = f[mask]
    mu = flat.mean(0); sd = flat.std(0) + 1e-3
    X = torch.tensor((f - mu) / sd * mask[..., None]); M = torch.tensor(mask); Y = torch.tensor(y, dtype=torch.float32)
    net = torch.nn.Sequential(torch.nn.Linear(F, hidden), torch.nn.ReLU(), torch.nn.Linear(hidden, hidden), torch.nn.ReLU(), torch.nn.Linear(hidden, 1))
    opt = torch.optim.AdamW(net.parameters(), lr=2e-3, weight_decay=1e-3)
    for ep in range(epochs):
        perm = torch.randperm(len(X))
        for i in range(0, len(X), 256):
            idx = perm[i:i + 256]
            out = net(X[idx]).squeeze(-1)
            # the damage advantage of each option over the point's mean option (the state's own worth cancels)
            m = M[idx].float(); yy = Y[idx]
            mean = (yy * m).sum(1, keepdim=True) / m.sum(1, keepdim=True)
            loss = (((out - (yy - mean) / 1000.0) ** 2) * m).sum() / m.sum()
            opt.zero_grad(); loss.backward(); opt.step()
    return net, mu, sd


def predict(model, f, mask):
    import torch
    net, mu, sd = model
    with torch.no_grad():
        out = net(torch.tensor((f - mu) / sd * mask[..., None])).squeeze(-1).numpy()
    return np.where(mask, out, -np.inf)


def clean(b):
    return b[(b['mismatches'] == 0) & (b['n'] >= 2)]


def cv(b, folds=5):
    b = clean(b); f, mask = features(b); y = b['damage'].astype(np.float32)
    start = b['job'] * 1000 + b['window']
    keys = np.unique(start); rng = np.random.default_rng(0); rng.shuffle(keys)
    part = {k: i % folds for i, k in enumerate(keys)}
    fold = np.array([part[s] for s in start])
    pick = np.zeros(len(b), int)
    for k in range(folds):
        tr = fold != k; te = fold == k
        model = fit(f[tr], mask[tr], y[tr])
        pick[te] = predict(model, f[te], mask[te]).argmax(1)
    dmg = np.where(mask, y, np.nan); i = np.arange(len(b))
    own = dmg[i, b['chosen']]; best = np.nanmax(dmg, 1); sc = dmg[i, pick]
    lowest = dmg[i, np.where(mask, b['rec']['opt']['cost'], np.inf).argmin(1)]
    print('points %d: own choice %.0f, scorer %.0f, cheapest option %.0f, mean option %.0f, best %.0f' % (
        len(b), np.mean(own), np.mean(sc), np.mean(lowest), np.nanmean(dmg), np.mean(best)))
    d = sc - own; boots = [rng.choice(d, len(d)).mean() for _ in range(2000)]
    print('scorer - own %+.0f (95%% %+.0f..%+.0f); scorer picks the own choice %.0f%%, the follow %.0f%%' % (
        d.mean(), np.percentile(boots, 2.5), np.percentile(boots, 97.5), 100 * (pick == b['chosen']).mean(),
        100 * (b['rec']['opt']['follow'][i, pick] == 1).mean()))


def save(model, path):
    """pickscore.bin: 'PKSC', version 1, features, hidden; mu, sd, then the three layers (BotRuntime PickScorer)"""
    import struct
    net, mu, sd = model
    l1, l2, l3 = net[0], net[2], net[4]
    with open(path, 'wb') as f:
        f.write(struct.pack('<4I', 0x43534B50, 2, len(mu), l1.out_features))
        for a in (mu, sd, l1.weight, l1.bias, l2.weight, l2.bias, l3.weight, l3.bias):
            f.write(np.ascontiguousarray(a.detach().numpy() if hasattr(a, 'detach') else a, dtype='<f4').tobytes())
    print('pick scorer -> %s' % path)


if __name__ == '__main__':
    if sys.argv[1] == 'stats':
        stats(load(sys.argv[2:]))
    elif sys.argv[1] == 'cv':
        cv(load(sys.argv[2:]))
    elif sys.argv[1] == 'train':
        b = clean(load(sys.argv[3:])); f, mask = features(b)
        save(fit(f, mask, b['damage'].astype(np.float32)), sys.argv[2])
