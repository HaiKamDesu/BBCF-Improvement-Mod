"""Step edges (Kam 12-09, the Ghost Bots development notes): for every step of the player's combos (this hit, then his next
move's hit, opponent standing or airborne), how far the spacing can move and still let the rest of his combo
work. Read by BotRuntime (stepedges.tsv, setting stepEdges): a combo route is kept while the live spacing is
inside the measured edges of its next step, instead of only near the spacing he played it from.

Made by the in-game build (BotPipeline Step_Edges), written to the trainer folder from the DLL:

    plan   <bot folder> <plan .txt> [per_step=8]   the game plays it (BotEval envelope mode, "set envelope 1")
    export <bot folder> <plan .txt> [...]         -> <bot folder>/stepedges.tsv

Each measured hit is one "env" window from the frame of that hit; its run 0 plays the rest of his combo as he
played it (the opponent defends from then on) and the other runs push one situation axis (envaxis lines:
spacing farther / nearer, his inputs later, the opponent higher / lower) to where the combo stops working:
its strict damage under 80% of run 0's (BotEval decides, column "works").
"""
import collections, os, random, struct, sys, zlib
import numpy as np

here = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, here)
import replayai_eval as E

COMBO_END = 40
# the wall axis (12-09, mark 11) is part of every bot's measurement: - = both pushed away from the wall behind the opponent
STEP_AXES = [('dx', 600, 10), ('dx', -150, 10), ('delay', 12, 1), ('oppy', 200, 10), ('oppy', -200, 10), ('wall', -1200, 25)]
# heights (12-09, mark 2: the bot's DP rose 82 px higher than his and its next step was turned away on its own height)
HEIGHT_AXES = [('selfy', 200, 10), ('selfy', -200, 10)]
# the wall (12-09, mark 11: Shot > ShortDash > 2C needs the opponent carried into the wall): - = both away from the wall
WALL_AXES = [('wall', -1200, 25)]
DIMS = ['dx', 'wall', 'delay', 'objx', 'objy', 'selfy', 'oppy']   # BotEval's axis numbers
UNLIMITED = 32767


def bot_ids(bot):
    ini = open(os.path.join(bot, 'bot.ini'), encoding='utf-8', errors='replace').read()
    return int(ini.split('SteamId=')[1].split()[0]), int(ini.split('Character=')[1].split()[0])


def segments(path):
    d = open(path, 'rb').read(); o = 0
    while o + 52 <= len(d):
        magic, ver, side, opp, n, cs = struct.unpack_from('<IHBBII', d, o)
        if magic != 0x53494142 or o + 52 + cs > len(d): break
        name = d[o + 20:o + 52].split(b'\0')[0].decode('ascii', 'replace')
        yield dict(ver=ver, n=n, name=name, mark=d[o + 51], body=d[o + 52:o + 52 + cs])
        o += 52 + cs


def frames_of(seg):
    raw = E.unpack_columns(zlib.decompress(seg['body']), seg['n'], seg['ver'])
    return np.frombuffer(raw[:seg['n'] * 88], dtype=E.frame_dt)


def action_names(bot):
    names = {}
    for line in open(os.path.join(bot, 'actions.txt'), encoding='utf-8', errors='replace'):
        p = line.rstrip('\n').split('\t')
        if len(p) == 2: names[int(p[0], 16)] = p[1]
    return names


def his_combos(fr):
    """(round, frame before the first hit, length, damage) of his combos (30+ frames, 600+ damage)"""
    out = []; ohs = fr['o']['hitstun']; ohp = fr['o']['hp'].astype(int); sh = fr['s']['hitstun']
    i = 1; n = len(fr)
    while i < n:
        if ohs[i] > 0 and ohs[i - 1] == 0 and sh[i] == 0 and fr['round'][i] == fr['round'][i - 1]:
            j = i; last = i
            while j < n and fr['round'][j] == fr['round'][i] and (ohs[j] > 0 or j - last <= 12):
                if ohs[j] > 0: last = j
                j += 1
            dmg = ohp[i - 1] - ohp[i:last + 1].min()
            if last - i >= 30 and dmg >= 600 and fr['frame'][i - 1] > 0:
                out.append((int(fr['round'][i]), int(fr['frame'][i - 1]), last - i, int(dmg)))
            i = j
        else:
            i += 1
    return out


def his_steps(fr, names):
    """per hit of his combos with another hit after it: (key 'A>B[ air]', round, takeover frame = the hit's frame,
    frames of the combo left, recorded spacing px). A move's own multi-hit (same move again within 12 frames) is not a step."""
    out = []; ohs = fr['o']['hitstun']; act = fr['s']['action']; n = len(fr)
    for r, f0, length, dmg in his_combos(fr):
        i0 = next((i for i in range(1, n) if fr['round'][i] == r and fr['frame'][i - 1] == f0), None)
        if i0 is None: continue
        end = i0 + length
        hits = [i for i in range(i0, min(end + 1, n)) if i == i0 or (ohs[i] > ohs[i - 1])]
        hits = [h for k, h in enumerate(hits) if k == 0 or h - hits[k - 1] >= 3]
        for a, b in zip(hits, hits[1:]):
            if names.get(int(act[a]), '?') == names.get(int(act[b]), '?') and b - a < 12: continue
            key = '%s>%s%s' % (names.get(int(act[a]), '?'), names.get(int(act[b]), '?'), ' air' if fr['o']['y'][a] > 0 else '')
            out.append((key, r, int(fr['frame'][a]), end - a, abs(int(fr['o']['x'][a]) - int(fr['s']['x'][a])) // 1000))
    return out


def plan(bot, path, per_step=8, min_seen=8, seed=1, only=None, heights=False, walls=False):
    """per step seen min_seen+ times: up to per_step of its recorded hits, spread over the spacing he did it from
    (only: just these step keys 'A>B[ air]'; heights: also his own height axis)"""
    steam, char = bot_ids(bot)
    names = action_names(bot)
    by = collections.defaultdict(list)
    for seg in segments(os.path.join(bot, 'frames.bin')):
        if seg['mark'] != 0: continue   # his own recordings only (not augmented copies)
        for key, r, f, left, dx in his_steps(frames_of(seg), names):
            by[key].append((dx, seg['name'], r, f, left))
    pick = collections.defaultdict(list); steps = 0; keys = []
    for key, occ in sorted(by.items()):
        if len(occ) < min_seen or (only and key not in only): continue
        steps += 1; occ.sort()
        idx = sorted(set(round(k * (len(occ) - 1) / max(1, per_step - 1)) for k in range(per_step)))
        for k in idx:
            dx, name, r, f, left = occ[k]
            pick[name].append('%d:%d:env:%d' % (r, f, max(60, min(left + COMBO_END + 30, 400))))
            keys.append('%s\t%d\t%d\t%s\t%d' % (name, r, f, key, dx))
    lines = ['eval %d %d 1000 999 240' % (steam, char), 'set rewind 1', 'set envelope 1', 'set repeat 99',
             'set comboend %d' % COMBO_END, 'set envmix 0'] + ['envaxis %s %d %d' % a for a in STEP_AXES + (HEIGHT_AXES if heights else []) ]
    lines += [name + ' ' + ' '.join(ws) for name, ws in pick.items()]
    open(path, 'w', newline='\n').write('\n'.join(lines) + '\n')
    open(path + '.keys', 'w', newline='\n').write('\n'.join(keys) + '\n')
    print('%d steps seen %d+ times (of %d), %d windows in %d replays -> %s' % (steps, min_seen, len(by), sum(len(w) for w in pick.values()), len(pick), path))
    return steps


def export(bot, plans):
    """<bot>/stepedges.tsv: per step, the spacing (px) the rest of his combo still worked from, nearest and
    farthest (median over its measured hits), how many frames late his next input could come (median);
    32767 = worked at the extreme"""
    hashes = {}
    for line in open(os.path.join(bot, 'actions.txt'), encoding='utf-8', errors='replace'):
        p = line.rstrip('\n').split('\t')
        if len(p) == 2: hashes[p[1]] = p[0]
    per = collections.defaultdict(list)
    for path in plans:
        if not os.path.exists(path + '.out.csv'): continue
        keyof = {}
        for line in open(path + '.keys'):
            p = line.rstrip('\n').split('\t')
            if len(p) == 5: keyof[(p[0], int(p[1]), int(p[2]))] = p[3]
        jobs = []; ext = {}
        for line in open(path):
            p = line.split()
            if not p: continue
            if p[0] == 'envaxis': ext[(p[1], 1 if int(p[2]) > 0 else -1)] = abs(int(p[2]))
            if p[0] in ('eval', 'set', 'envaxis', 'envvar'): continue
            jobs.append((p[0], [tuple(int(x) for x in w.split(':')[:2]) for w in p[1:]]))
        runs = collections.defaultdict(list)
        for line in open(path + '.out.csv', encoding='utf-8', errors='replace'):
            c = line.rstrip('\n').split(',')
            if len(c) < 25 or c[3] != 'envrun': continue
            runs[(int(c[0]), int(c[2]) // 100)].append(c)
        for (job, win), rr in runs.items():
            if job >= len(jobs) or win >= len(jobs[job][1]): continue
            base = next((c for c in rr if int(c[2]) % 100 == 0), None)
            if not base or int(base[13]) <= 0: continue
            name = jobs[job][0]; r, f = jobs[job][1][win]
            key = keyof.get((name, r, f))
            if not key: continue
            edge = {}; searched = set()
            for c in rr:
                if c[4] != '1': continue
                axis = DIMS[int(c[5])]; v = [int(x) for x in c[6:13]][DIMS.index(axis)]
                k = (axis, 1 if v > 0 else -1); searched.add(k)
                if c[15] == '1' and abs(v) > edge.get(k, 0): edge[k] = abs(v)
            def side(axis, sign):
                k = (axis, sign)
                if k not in searched: return None
                e = edge.get(k, 0)
                return UNLIMITED if k in ext and e >= ext[k] else e
            dist = int(base[17]); far = side('dx', 1); near = side('dx', -1); late = side('delay', 1)
            if far is None or near is None: continue
            hts = tuple(-1 if v is None else v for v in (side('selfy', 1), side('selfy', -1), side('oppy', 1), side('oppy', -1)))
            out = side('wall', -1)   # how far it could be pushed away from the wall and still work
            wall_far = -1 if out is None else (UNLIMITED if out == UNLIMITED else int(base[18]) + out)
            per[key].append((dist - near, dist + far if far != UNLIMITED else UNLIMITED, late if late is not None else -1, dist) + hts + (wall_far,))
    dst = os.path.join(bot, 'stepedges.tsv'); n = 0
    with open(dst + '.tmp', 'w', newline='\n') as f:
        f.write('# from\tto\tair\tnearest\tfarthest\tlate\tmeasured\trecordedMin\trecordedMax\tselfUp\tselfDown\toppUp\toppDown\twallFar\n')
        for key, v in sorted(per.items()):
            air = key.endswith(' air'); a, b = key[:-4 if air else None].split('>')
            if a not in hashes or b not in hashes: continue
            lo = int(np.median([x[0] for x in v])); hi = int(np.median([x[1] for x in v])); late = int(np.median([x[2] for x in v]))
            def hmed(k):   # median over the hits where that height axis was measured (-1: never)
                xs = sorted(x[k] for x in v if x[k] >= 0)
                return xs[(len(xs) - 1) // 2] if xs else -1   # the lower median: never the mean of 'all the way' and a number
            f.write('%s\t%s\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\n' % (hashes[a], hashes[b], 1 if air else 0, max(0, lo), hi, late, len(v),
                    min(x[3] for x in v), max(x[3] for x in v), hmed(4), hmed(5), hmed(6), hmed(7), hmed(8)))
            n += 1
    os.replace(dst + '.tmp', dst)
    print('%d steps -> %s' % (n, dst))
    return n


if __name__ == '__main__':
    cmd = sys.argv[1]
    if cmd == 'plan':
        plan(sys.argv[2], sys.argv[3], int(sys.argv[4]) if len(sys.argv) > 4 else 8)
    elif cmd == 'planonly':   # planonly <bot> <plan> <per_step> <min_seen> <keys file, one 'A>B[ air]' per line>: with the height axes
        plan(sys.argv[2], sys.argv[3], int(sys.argv[4]), int(sys.argv[5]), only=set(l.rstrip('\n') for l in open(sys.argv[6]) if l.strip()), heights=True,
             walls=len(sys.argv) > 7 and sys.argv[7] == 'walls')
    elif cmd == 'export':
        export(sys.argv[2], sys.argv[3:])
    else:
        sys.exit('usage: plan <bot> <plan> [per_step] | export <bot> <plan...>')
