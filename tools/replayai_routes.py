"""Route models of a Replay AI bot: BotPipeline's route steps (2026-12-05).

They were made by hand until then (D:\\Temp\\tc route_pipeline2.py, route_bot2.sh, train_half.py; 25 of 38 bots had
them), so a bot rebuilt in the game came out without them. Now every build makes them, the same way:

  plan <bot> <out prefix>   the route data plans: <prefix>_s.txt (his held-out moments against a scripted defender)
                            and, when another player's bot of his main matchup's character is in the bots folder,
                            <prefix>_o.txt (against that bot). Prints their paths. The game plays each (BotEval,
                            "set branch": every route option of a combo decision played out from one save state)
                            and writes <plan>.picks.bin next to it (one per hidden copy: <plan>.copy<n>.picks.bin).
  train <bot> <plan>...     from <plan>.picks.bin: routescore_test*.bin (half A of the held-out replays only: the
                            scorecard's test then plays half B, replayai_scorecard.plan) and routescore*.bin (all of
                            them), five models each (BotRuntime reads routescore.bin, routescore_1.bin, ...).
"""
import os, re, sys, collections, glob, zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))   # the embeddable Python leaves the script's folder out
os.environ.setdefault('MAX_HELD', '100')
import numpy as np
import replayai_eval as E
import replayai_scorecard as S

DATA_SETS = ['rewind=1', 'routeScore=0', 'botlate=2', 'evalLookahead=2', 'routeCommit=5', 'routeOptions=15', 'extend=1',
             'branch=200', 'pickLog=1']
MODELS, HIDDEN, EPOCHS = 5, 64, 80
FOLDS = 3   # holdout folds whose replays give route data (big_bot.sh had 3)


def opponents(bots):
    """per character: the bot folder with the most replays"""
    best = {}
    for d in os.listdir(bots):
        p = d.split('_')
        if len(p) != 2 or not os.path.isfile(os.path.join(bots, d, 'frames.bin')):
            continue
        try:
            n = sum(1 for _ in open(os.path.join(bots, d, 'replays.txt'), encoding='utf-8', errors='replace'))
            c = int(p[1])
        except (OSError, ValueError):
            continue
        if c not in best or n > best[c][1]:
            best[c] = (d, n)
    return best


def plans(bot, prefix):
    bot = os.path.normpath(bot)
    key = os.path.basename(bot)
    out = []
    os.environ.pop('OPP_CHAR', None)
    path = prefix + '_s.txt'
    E.plan(bot, path, 1, S.MOD, S.REM, S.WINDOW, ('defend',), DATA_SETS + ['seed=13'], 240)
    out.append(path)
    held, files, names = E.load(bot, S.MOD, S.REM)
    counts = collections.Counter(E.OPP.get(i) for i in held)
    opp = opponents(os.path.dirname(bot))
    for c, n in counts.most_common():
        if c not in opp or n < 5 or opp[c][0].split('_')[0] == key.split('_')[0]:
            continue
        path = prefix + '_o.txt'
        os.environ['OPP_CHAR'] = str(c)
        E.plan(bot, path, 1, S.MOD, S.REM, S.WINDOW, ('defend',), DATA_SETS + ['seed=41'], 240)
        lines = open(path).read().split('\n')
        lines.insert(1, 'opp %s %d' % (opp[c][0].split('_')[0], c))
        open(path, 'w', newline='\n').write('\n'.join(lines))
        out.append(path)
        break   # the main matchup only
    os.environ.pop('OPP_CHAR', None)
    # More data, as the best hand-made route models had (D:\Temp\tc big_bot.sh, 2026-11-27): the replays of the
    # other holdout folds too (<prefix>_x1.txt, _x2.txt). They train both model sets: the scorecard's test plays
    # fold 0's half B only, which they never hold.
    for rem in range(1, FOLDS):
        path = prefix + '_x%d.txt' % rem
        E.plan(bot, path, 1, S.MOD, rem, S.WINDOW, ('defend',), DATA_SETS + ['seed=13'], 240)
        out.append(path)
    return out


def fit(X, Y, epochs, seed, hidden):
    """a regressor of a committed route's strict damage from its option features"""
    import torch
    torch.manual_seed(seed)
    mu = X.mean(0); sd = X.std(0) + 1e-3
    Xt = torch.tensor(((X - mu) / sd).astype(np.float32)); Yt = torch.tensor((Y / 1000.0).astype(np.float32))
    net = torch.nn.Sequential(torch.nn.Linear(X.shape[1], hidden), torch.nn.ReLU(), torch.nn.Linear(hidden, hidden),
                              torch.nn.ReLU(), torch.nn.Linear(hidden, 1))
    opt = torch.optim.AdamW(net.parameters(), lr=2e-3, weight_decay=1e-3)
    for ep in range(epochs):
        perm = torch.randperm(len(Xt))
        for s in range(0, len(Xt), 512):
            idx = perm[s:s + 512]
            loss = torch.nn.functional.smooth_l1_loss(net(Xt[idx]).squeeze(-1), Yt[idx])
            opt.zero_grad(); loss.backward(); opt.step()
    return net, mu, sd


def train(bot, plan_paths):
    import replayai_pickscore as R
    groups = []
    for p in plan_paths:
        data = sorted(glob.glob(glob.escape(p) + '*.picks.bin'))   # <plan>.picks.bin, or one per hidden copy of the game
        if not data:
            print('no route data from %s' % os.path.basename(p))
            continue
        jobs = [l.split()[0] for l in open(p) if l.strip() and l.split()[0] not in ('eval', 'set', 'opp', 'envaxis', 'envvar')]
        # In plan order, whichever file (copy of the game, or what was left of the plan after a stop: <plan>.r<n>)
        # each replay's data is in: the models are the same however the plan was played.
        b = R.load(data)
        b = b[np.argsort(b['job'], kind='stable')]
        print('route data %s: %d branch points of %d replays, crc %08x' % (
            os.path.basename(p), len(b), len(np.unique(b['job'])), zlib.crc32(b.tobytes())))
        b = R.clean(b)
        if not len(b):
            print('no usable route data in %s' % os.path.basename(p))
            continue
        f, mask = R.features(b)
        if re.search(r'_x\d+$', os.path.splitext(os.path.basename(p))[0]):
            half_b = np.zeros(len(b), dtype=bool)   # another fold's replays: never in the scorecard's test
        else:
            half_b = np.array([zlib.crc32(jobs[j].encode()) % 2 == 1 for j in b['job']], dtype=bool)
        groups.append(dict(f=f, mask=mask, st=b['strict'].astype(np.float32), hb=half_b))
    if not groups:
        raise SystemExit('the route data is empty')
    for stem, test in (('routescore_test', True), ('routescore', False)):
        keep = [(~g['hb']) if test else np.ones(len(g['hb']), bool) for g in groups]
        X = np.concatenate([g['f'][k][g['mask'][k]] for g, k in zip(groups, keep)])
        Y = np.concatenate([g['st'][k][g['mask'][k]] for g, k in zip(groups, keep)])
        print('%s: %d route options' % (stem, len(X)))
        for s in range(MODELS):
            path = os.path.join(bot, stem + ('.bin' if s == 0 else '_%d.bin' % s))
            R.save(fit(X, Y, EPOCHS, s, HIDDEN), path + '.part')
        for s in range(MODELS):
            path = os.path.join(bot, stem + ('.bin' if s == 0 else '_%d.bin' % s))
            os.replace(path + '.part', path)


if __name__ == '__main__':
    if sys.argv[1] == 'plan':
        for p in plans(sys.argv[2], sys.argv[3]):
            print(p)
    elif sys.argv[1] == 'train':
        train(sys.argv[2], sys.argv[3:])
