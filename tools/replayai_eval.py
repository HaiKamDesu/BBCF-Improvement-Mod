"""Whole-exchange test of a Replay AI bot (feature/replay-ai): plan and score.

The offline benchmark (replayai_bench.py) scores single decisions from the player's exact
situation. This one puts the bot in the player's seat inside replays it was not built from
(the mod's BotEval, automation command 11) and compares the seconds that follow with what
the player really did.

  plan  <bot folder> <plan file> [passes] [mod] [rem] [frames] [kind,kind] [name=value ...]
        rewind=1 makes a dense plan: a save state at each takeover and a rewind after it, so a
        round gives many windows (240 frames apart) instead of one.
        Writes the plan the mod plays: every mod-th replay of the bot is held out, and each
        of its rounds gets one window per pass (neutral / combo / pressure / defence starts).
        name=value sets a matching weight or choice setting for the run (BotRuntime::SetTunable).
  score <bot folder> <plan file>
        Reads <plan file>.out.csv (written by the mod) and prints the comparison.

Needs numpy. Replays are matched to recordings by position: replays.txt line i = segment i.
"""
import collections, os, random, struct, sys, zlib
import numpy as np

side_dt = np.dtype([('x', '<i4'), ('y', '<i4'), ('action', '<u4'), ('atime', '<i2'), ('hitstun', '<i2'),
                    ('blockstun', '<i2'), ('hitstop', '<i2'), ('hp', '<i4'), ('heat', '<i4'), ('barrier', '<i4'),
                    ('od', '<i4'), ('odtime', '<i2'), ('facing', 'u1'), ('flags', 'u1')])
frame_dt = np.dtype([('round', '<u2'), ('frame', '<u2'), ('sin', '<u2'), ('oin', '<u2'), ('s', side_dt), ('o', side_dt)])
assert frame_dt.itemsize == 88
# BotData::FrameExt (49 bytes): the round clock and the nearest helpers (projectiles, traps, summons)
helper_dt = np.dtype([('action', '<u4'), ('x', '<i2'), ('y', '<i2'), ('flags', 'u1')])   # x, y: game units / 100; flags bit 0 hitbox live
ext_dt = np.dtype([('timer', '<i2'), ('sc', 'u1'), ('oc', 'u1'), ('sh', helper_dt, (2,)), ('oh', helper_dt, (3,))])
assert ext_dt.itemsize == 49
IDLE = ('CmnActStand', 'CmnActCrouch', 'CmnActFWalk', 'CmnActBWalk', 'CmnActStand2Crouch', 'CmnActCrouch2Stand',
        'CmnActStandTurn', 'CmnActCrouchTurn')
KINDS = ('neutral', 'combo', 'pressure', 'defence')
ALL_KINDS = KINDS + ('oki', 'lethal', 'hit', 'guard', 'odcombo', 'odon', 'odmid', 'corner', 'punish', 'threat', 'wakeup', 'defend')   # what a plan may hold and the scorer reports
CHAR_NAMES = dict(enumerate('Ragna Jin Noel Rachel Taokaka Tager Litchi Arakune Bang Carl Hakumen Nu Tsubaki Hazama Mu Makoto '
    'Valkenhayn Platinum Relius Izayoi Amane Bullet Azrael Kagura Kokonoe Terumi Celica Lambda Hibiki Nine Naoto Izanami '
    'Susanoo Es Mai Jubei'.split()))
OPP = {}   # segment index -> opponent character, filled by load()
OBJ = {}   # held segment index -> its tracked objects (recording version 5), filled by load()
obj_dt = np.dtype([('action', '<u4'), ('x', '<i2'), ('y', '<i2'), ('age', '<u2'), ('hp', 'u1'), ('flags', 'u1')])
objframe_dt = np.dtype([('so', obj_dt, 4), ('oo', obj_dt, 4)])
# Characters with a puppet (mirrors src/Game/ReplayAi/BotCharRules.cpp): its name, the prefix of
# its actions, its broken states, its "being hit" states and which of its actions are attacks.
PUPPETS = {
    9: dict(name='Nirvana', prefix='Nirvana', broken=('NirvanaDie',), hit='NirvanaDamage',
            attack=lambda n: n.startswith(('NirvanaAtk', 'Nirvana214D', 'NirvanaRush', 'NirvanaStrike', 'NirvanaBomb', 'NirvanaLock'))),
    18: dict(name='Ignis', prefix='IGAct_', broken=('IGAct_OverHeat', 'IGAct_DamageDelete'), hit='IGAct_Damage',
             attack=lambda n: n.startswith('IGAct_') and ('Attack' in n or 'Throw' in n or 'AstralHeat' in n)),
}
EXT = {}   # held segment index -> its FrameExt records (helpers), filled by load()
WALL = 1865000   # characters stop at x = +-WALL on every stage (measured on the recordings)


def od_active(names_of_actions, od):
    """Per frame: is this side in Overdrive? From the start of an Overdrive until its meter moves
    again (the meter drops to the cost at the start and stays there while it runs)."""
    on = np.zeros(len(od), bool); active = False; in_begin = False
    for t, n in enumerate(names_of_actions):   # the same rule as BotRuntime's OdTrack
        begin = n in ('CmnActOverDriveBegin', 'CmnActAirOverDriveBegin')
        if begin: active = True
        elif active and not in_begin and t > 0 and od[t] != od[t - 1]: active = False
        in_begin = begin; on[t] = active
    return on
# Also: 'lethal' (his hit that starts the combo that ends the round; the window runs to his kill)
# and 'oki' (the opponent goes down after his hit: what he does as they get up).


def unpack_columns(raw, n, ver):
    """Version 4 recordings store each array by columns, every byte as the difference from the
    record before (BotData::PackColumns). Returns the plain records."""
    if ver < 4:
        return raw
    out = b''; o = 0
    for width in (88, 49, 84) + ((96,) if ver >= 5 else ()) + ((10,) if ver >= 6 else ()) + ((80,) if ver >= 7 else ()) + ((96,) if ver >= 8 else ()):
        a = np.frombuffer(raw[o:o + n * width], np.uint8).reshape(width, n)
        out += np.cumsum(a, axis=1, dtype=np.uint8).T.tobytes(); o += n * width
    return out


def load(bot, mod, rem):
    """Held-out segments only: {index: (frames, side)} and the replay file of each index."""
    d = open(bot + '/frames.bin', 'rb').read()
    files = [l.strip() for l in open(bot + '/replays.txt', encoding='utf-8', errors='replace') if l.strip()]
    o = 0; i = 0; held = {}
    while o + 52 <= len(d):
        magic, ver, side, opp, n, cs, win = struct.unpack_from('<IHBBIIb', d, o)
        if magic != 0x53494142 or o + 52 + cs > len(d): break
        OPP[i] = opp
        if d[o + 51] != 3 and (i % mod == rem or d[o + 51] == 1):   # (or a test replay of a sub-sampled bot, kTestOnlyMark; never an augmented window, kAugmentMark)
            raw = unpack_columns(zlib.decompress(d[o + 52:o + 52 + cs]), n, ver)
            held[i] = np.frombuffer(raw[:n * 88], dtype=frame_dt)
            if ver >= 2 and len(raw) >= n * (88 + 49):
                EXT[i] = np.frombuffer(raw[n * 88:n * (88 + 49)], dtype=ext_dt)
            if ver >= 5 and len(raw) >= n * 317:
                OBJ[i] = np.frombuffer(raw[n * 221:n * 317], dtype=objframe_dt)
        o += 52 + cs; i += 1
    assert i == len(files), 'replays.txt (%d) and frames.bin (%d) disagree' % (len(files), i)
    names = {}
    for line in open(bot + '/actions.txt', encoding='utf-8', errors='replace'):
        h, n = line.rstrip('\n').split('\t'); names[int(h, 16)] = n
    return held, files, names


def rounds_of(fr):
    """{round: frames of that round, contiguous}"""
    out = {}
    for r in np.unique(fr['round']):
        f = fr[fr['round'] == r]
        if len(f) > 1 and np.all(np.diff(f['frame'].astype(np.int32)) == 1):
            out[int(r)] = f
    return out


def rounds_with_ext(fr, ext):
    """{round: (frames, FrameExt records or None)} like rounds_of"""
    out = {}
    for r in np.unique(fr['round']):
        m = fr['round'] == r; f = fr[m]
        if len(f) > 1 and np.all(np.diff(f['frame'].astype(np.int32)) == 1):
            out[int(r)] = (f, ext[m] if ext is not None and len(ext) == len(fr) else None)
    return out


def name_sets(names):
    """action hash sets the behaviour checks share: idle, down (knocked down / teching), Burst, common (CmnAct*)"""
    idle = {h for h, n in names.items() if n in IDLE}
    down = {h for h, n in names.items() if n.startswith('CmnAct') and ('Down' in n or 'Ukemi' in n) and 'Jump' not in n and 'Stagger' not in n}
    burst = {h for h, n in names.items() if n.startswith(('CmnActBurstBegin', 'CmnActAirBurstBegin'))}
    common = {h for h, n in names.items() if n.startswith('CmnAct') or n == '_NEUTRAL'}
    return idle, down, burst, common


def punish_table(held, common):
    """opponent moves the player punishes at least half the time when his blockstun ends against
    them (seen 3+ times): the "punish" moments are those, his chance to punish a blocked move"""
    seen, hit = collections.Counter(), collections.Counter()
    for fr in held.values():
        for f in rounds_of(fr).values():
            s, o = f['s'], f['o']; n = len(f)
            for t in np.nonzero((s['blockstun'][:-1] > 0) & (s['blockstun'][1:] == 0))[0] + 1:
                a = int(o['action'][t])
                if a in common or o['hitstun'][t] or o['blockstun'][t]: continue
                u = t; punished = False
                while u < n and o['action'][u] == a and u < t + 60:
                    if s['blockstun'][u] or s['hitstun'][u]: break
                    if o['hitstun'][u] > 0: punished = True; break
                    u += 1
                if u < n and not punished and o['hitstun'][u] > 0: punished = True
                seen[a] += 1; hit[a] += punished
    return {a for a in seen if seen[a] >= 3 and hit[a] * 2 >= seen[a]}


def plan(bot, path, passes, mod, rem, frames, kinds=KINDS, sets=(), spacing=240):
    held, files, names = load(bot, mod, rem)
    idle = np.array([h for h, n in names.items() if n in IDLE], dtype=np.uint32)
    down = np.array([h for h, n in names.items() if n.startswith('CmnAct') and ('Down' in n or 'Ukemi' in n) and 'Jump' not in n and 'Stagger' not in n], dtype=np.uint32)
    punishable = np.array(sorted(punish_table(held, name_sets(names)[3])), dtype=np.uint32)
    rng = random.Random(11)
    parts = bot.rstrip('/\\').replace('\\', '/').split('/')[-1].split('_')
    steam, char = parts[0], parts[1]
    if len(parts) > 2 and parts[2].startswith('v'):   # a player's second (third...) bot: BotData::BotKey
        steam = str((int(steam) & ((1 << 58) - 1)) | (int(parts[2][1:]) << 58))
    dense = any(x.startswith('rewind=') and x != 'rewind=0' for x in sets)
    lines = ['eval %s %s %d %d %d' % (steam, char, mod, rem, frames)] + ['set %s %s' % tuple(x.split('=')) for x in sets]
    count = collections.Counter()
    # MAX_HELD: test on at most this many held-out replays (the same ones every time), so a test
    # in the mod takes minutes, not a quarter of an hour (60 replays: about +-2 points of noise).
    items = sorted(held.items())
    # OPP_CHAR: only replays against this character (a test against a bot of that character, "opp" plan line)
    if os.environ.get('OPP_CHAR'):
        items = [(i, fr) for i, fr in items if OPP.get(i) == int(os.environ['OPP_CHAR'])]
    cap = int(os.environ.get('MAX_HELD', '0'))
    if cap and len(items) > cap:
        items = sorted(random.Random(5).sample(items, cap))
    for p in range(passes):
        for n, (i, fr) in enumerate(items):
            wins = []
            for r, (f, e) in sorted(rounds_with_ext(fr, EXT.get(i)).items()):
                s, o = f['s'], f['o']
                ok = np.zeros(len(f), bool)
                ok[60:max(60, len(f) - (frames + 30 if dense else 90))] = True   # not the first second; rewinding plans end before the round does
                prev = lambda a: np.concatenate([[1], a[:-1]])
                starts = {
                    'neutral': ok & np.isin(s['action'], idle) & (s['hitstun'] == 0) & (s['blockstun'] == 0) &
                               (o['hitstun'] == 0) & (o['blockstun'] == 0),
                    'combo': ok & (o['hitstun'] > 0) & (prev(o['hitstun']) == 0) & (s['hitstun'] == 0),
                    'pressure': ok & (o['blockstun'] > 0) & (prev(o['blockstun']) == 0) & (s['hitstun'] == 0),
                    'defence': ok & (s['blockstun'] > 0) & (prev(s['blockstun']) == 0),
                }
                # neutral moments again, where the opponent defends once the bot lands a hit (BotEval
                # DefenderInput): combos from its own hits against someone who techs and blocks
                starts['defend'] = starts['neutral']
                length = {}
                head = np.zeros(len(f), bool); head[60:] = True
                starts['lethal'] = np.zeros(len(f), bool)
                # A recording stops just before the last hit lands: he won the round when it ends
                # with the opponent nearly dead and behind. The window is the combo that does it,
                # plus the moment after the recording where the kill itself happens.
                if len(f) > 200 and o['hp'][-1] < 1500 and o['hp'][-1] < s['hp'][-1]:
                    cand = head & (o['hitstun'] > 0) & (prev(o['hitstun']) == 0) & (s['hitstun'] == 0)
                    cand[:max(0, len(f) - frames + 40)] = False; cand[max(0, len(f) - 20):] = False
                    at = np.nonzero(cand)[0]
                    if len(at):
                        starts['lethal'][int(at[-1])] = True
                        length[int(at[-1])] = len(f) - int(at[-1]) + 40
                # he starts being hit with a Burst in hand: does he use it?
                starts['hit'] = ok & (s['hitstun'] > 0) & (prev(s['hitstun']) == 0) & (s['od'] >= 100000)
                # he starts blocking with 50 meter: does he Counter Assault?
                starts['guard'] = ok & (s['blockstun'] > 0) & (prev(s['blockstun']) == 0) & (s['heat'] >= 5000)
                combo_start = ok & (o['hitstun'] > 0) & (prev(o['hitstun']) == 0) & (s['hitstun'] == 0)
                sname = [names.get(int(a), '') for a in s['action']]
                odon = od_active(sname, s['od'])
                # a combo in which he goes into Overdrive: its opening hit; one he starts while in it
                starts['odcombo'] = np.zeros(len(f), bool); starts['odon'] = combo_start & odon
                # any hit of his that lands while he is in Overdrive (mid-combo too): its routes
                starts['odmid'] = ok & odon & (o['hitstun'] > 0) & (o['hp'] < prev(o['hp'])) & (s['hitstun'] == 0)
                for t in np.nonzero(odon & ~np.concatenate([[False], odon[:-1]]) & (o['hitstun'] > 0))[0]:
                    back = np.nonzero(combo_start[max(0, t - 150):t + 1])[0]
                    if len(back): starts['odcombo'][max(0, t - 150) + int(back[-1])] = True
                # the opponent within 300 px of the wall behind them
                facing = np.where(s['facing'] > 0, -1, 1)
                starts['corner'] = combo_start & (WALL - o['x'] * facing < 300000)
                in_down = np.isin(o['action'], down)
                hit_lately = np.convolve((o['hitstun'] > 0).astype(np.int32), np.ones(40, np.int32))[:len(f)] > 0
                starts['oki'] = ok & in_down & ~prev(in_down).astype(bool) & (s['hitstun'] == 0) & (s['blockstun'] == 0) & hit_lately
                # his blockstun ends against a move he punishes (punish_table): does he punish it?
                starts['punish'] = ok & (s['blockstun'] == 0) & (prev(s['blockstun']) > 0) & (s['hitstun'] == 0) & \
                    np.isin(o['action'], punishable) & (o['hitstun'] == 0) & (o['blockstun'] == 0)
                # an opponent helper with a live hitbox within 260 px of him while he stands free
                starts['threat'] = np.zeros(len(f), bool)
                if e is not None:
                    h = e['oh'][:, 0]
                    near = (h['action'] != 0) & ((h['flags'] & 1) > 0) & (np.abs(h['x'].astype(np.int32) - s['x'] // 100) < 2600)
                    free = (s['hitstun'] == 0) & (s['blockstun'] == 0) & np.isin(s['action'], idle)
                    starts['threat'] = ok & near & free & ~(prev(near & free).astype(bool))
                # he gets up from a knockdown
                s_down = np.isin(s['action'], down)
                starts['wakeup'] = ok & ~s_down & prev(s_down).astype(bool) & (s['hitstun'] == 0)
                if dense:
                    # as many windows as fit, `spacing` frames apart, kinds in turn
                    taken = []; turn = n + r + p
                    for _ in range(200):
                        k = kinds[turn % len(kinds)]; turn += 1
                        if k not in starts: continue
                        at = [int(x) for x in np.nonzero(starts[k])[0] if all(abs(int(x) - t) >= spacing for t, _ in taken)]
                        if at: taken.append((rng.choice(at), k))
                        elif all(not any(all(abs(int(x) - t) >= spacing for t, _ in taken) for x in np.nonzero(starts[kk])[0]) for kk in kinds): break
                    for t, k in sorted(taken):
                        wins.append('%d:%d:%s' % (r, int(f['frame'][t]), k) + (':%d' % length[t] if k == 'lethal' and t in length else '')); count[k] += 1
                    continue
                kind = kinds[(n + r + p) % len(kinds)]
                for k in (kind, 'neutral'):
                    at = np.nonzero(starts[k])[0]
                    if len(at):
                        wins.append('%d:%d:%s' % (r, int(f['frame'][rng.choice(at.tolist())]), k)); count[k] += 1
                        break
            if wins:
                lines.append(files[i] + ' ' + ' '.join(wins))
    open(path, 'w', newline='\n').write('\n'.join(lines) + '\n')
    print('%d replay plays (%d held-out replays x %d passes), windows: %s' % (len(lines) - 1 - len(sets), len(items), passes, dict(count)))


def starts_of(actions):
    """Actions in order, one entry per action started."""
    out = []
    for a in actions:
        if not out or out[-1] != a: out.append(int(a))
    return out


def overlap(a, b):
    ca, cb = collections.Counter(a), collections.Counter(b)
    tot = sum((ca | cb).values())
    return sum((ca & cb).values()) / tot if tot else 1.0


def combo_damage(ohp, shp, ohs=None):
    """Damage after the opening hit: until 60 frames pass without another hit, or the attacker is hit.
    With the opponent's hitstun (ohs), frames they spend in hitstun do not count toward the 60, so a
    combo through an Overdrive activation or a long super (no hit for 90+ frames) stays one combo."""
    last = 0; held = 0
    for i in range(1, len(ohp)):
        if ohs is not None and ohs[i] > 0: held = i
        if shp[i] < shp[i - 1] or i - max(last, held) > 60: break
        if ohp[i] < ohp[i - 1]: last = i
    return int(ohp[0] - ohp[last]), last


def score(bot, path):
    hdr = open(path).readline().split()
    mod, rem, frames = int(hdr[3]), int(hdr[4]), int(hdr[5])
    held, files, names = load(bot, mod, rem)
    index_of = {f: i for i, f in enumerate(files)}
    nm = lambda h: names.get(int(h), '%08X' % int(h))
    rows = collections.defaultdict(list)
    for line in open(path + '.out.csv'):
        c = line.rstrip('\n').split(',')
        if c[0] == 'job': continue
        rows[(int(c[0]), int(c[2]))].append(c)
    print('windows logged:', len(rows))
    stats = collections.defaultdict(lambda: collections.defaultdict(list))
    bad = collections.Counter(); align = [0, 0, 0, 0]
    truth_seq = collections.defaultdict(list)
    wins = []
    for (job, w), rr in sorted(rows.items()):
        f = rr[0][1]; kind = rr[0][3]; rnd = int(rr[0][4])
        tr = rounds_of(held[index_of[f]]).get(rnd)
        if tr is None: bad['no such round']; continue
        fr = np.array([int(c[5]) for c in rr]); isbot = np.array([int(c[6]) for c in rr])
        if not isbot.any(): bad['never reached'] += 1; continue
        start = int(fr[isbot == 1][0])
        t0 = int(tr['frame'][0])
        # the lead-in (and the takeover frame itself) must be the recording, exactly
        okstate = True
        for c in rr:
            fi = int(c[5]) - t0
            if int(c[5]) > start or fi < 0 or fi >= len(tr): continue
            t = tr[fi]
            if (int(c[7], 16) != t['s']['action'] or int(c[8], 16) != t['o']['action'] or int(c[9]) != t['s']['hp'] or
                    int(c[10]) != t['o']['hp'] or int(c[11]) != t['s']['x'] or int(c[12]) != t['o']['x']):
                okstate = False
            align[0] += 1; align[1] += int(int(c[19]) == int(c[20]))
        if not okstate: bad['state differs from the recording at the takeover'] += 1; continue
        # the bot's input of one tick is the input the game used on the next
        for a, b in zip(rr, rr[1:]):
            if int(a[6]) == 1 and int(b[5]) == int(a[5]) + 1:
                align[2] += 1; align[3] += int((int(b[19]) & 0xFF) == max(int(a[21]), 5 if int(a[21]) < 0 else 0))
        B = [c for c in rr if int(c[5]) >= start]
        si = start - t0
        n = min(len(B), len(tr) - si, frames + 1)
        if n < 30: bad['too short'] += 1; continue
        T = tr[si:si + n]
        b_act = np.array([int(c[7], 16) for c in B[:n]], dtype=np.uint32)
        b_ohp = np.array([int(c[10]) for c in B[:n]]); b_shp = np.array([int(c[9]) for c in B[:n]])
        b_ohs = np.array([int(c[16]) for c in B[:n]])
        t_act = T['s']['action']
        S = stats[kind]
        # first new action within 30 frames
        def first(a):
            ch = np.nonzero(a[1:31] != a[0])[0]
            return (int(a[1 + ch[0]]), int(ch[0]) + 1) if len(ch) else (0, 99)
        fb, ft = first(b_act), first(t_act)
        S['first'].append(fb[0] == ft[0])
        if fb[0] == ft[0] and fb[0]: S['first_dt'].append(abs(fb[1] - ft[1]))
        same = np.nonzero(b_act != t_act)[0]
        S['locked'].append(int(same[0]) if len(same) else n)
        for h in (60, 120, 180):
            if n > h:
                sb, st = starts_of(b_act[1:h + 1]), starts_of(t_act[1:h + 1])
                k = 0
                while k < min(len(sb), len(st)) and sb[k] == st[k]: k += 1
                S['prefix%d' % h].append(k); S['overlap%d' % h].append(overlap(sb, st))
                S['dealt_b%d' % h].append(int(b_ohp[0] - b_ohp[h])); S['dealt_t%d' % h].append(int(T['o']['hp'][0] - T['o']['hp'][h]))
                S['taken_b%d' % h].append(int(b_shp[0] - b_shp[h])); S['taken_t%d' % h].append(int(T['s']['hp'][0] - T['s']['hp'][h]))
        if n > 120: truth_seq[kind].append(starts_of(t_act[1:121]))
        if kind == 'combo':
            cb, eb = combo_damage(b_ohp, b_shp, b_ohs); ct, et = combo_damage(T['o']['hp'], T['s']['hp'], T['o']['hitstun'])
            if et < n - 61 and eb < n - 61:    # both combos ended inside the window
                S['combo_b'].append(cb); S['combo_t'].append(ct)
                wins.append((f, rnd, start, cb, ct, [nm(a) for a in starts_of(b_act[:eb + 1])][:14], [nm(a) for a in starts_of(t_act[:et + 1])][:14]))
    print('unusable windows:', dict(bad))
    print('input timing: lead-in ticks whose input is the table entry before the frame %d / %d; bot inputs used on the next tick %d / %d'
          % (align[1], align[0], align[3], align[2]))
    rng = random.Random(3)
    for kind in ALL_KINDS:
        S = stats[kind]
        if not S['first']: continue
        m = lambda k: float(np.mean(S[k])) if S[k] else float('nan')
        print('\n== %s: %d windows ==' % (kind, len(S['first'])))
        print('  first move is his: %.0f%% (timing off by %.1f f when it is) | follows his exact actions for a median %d frames'
              % (100 * m('first'), m('first_dt'), int(np.median(S['locked']))))
        seqs = truth_seq[kind]
        chance = np.mean([overlap(*rng.sample(seqs, 2)) for _ in range(2000)]) if len(seqs) > 2 else float('nan')
        for h in (60, 120, 180):
            if S['prefix%d' % h]:
                print('  %3d f: leading moves in his order %.2f | same moves used %.0f%%%s | damage dealt %d (he: %d) | taken %d (he: %d)'
                      % (h, m('prefix%d' % h), 100 * m('overlap%d' % h),
                         ' (two unrelated moments of his: %.0f%%)' % (100 * chance) if h == 120 else '',
                         m('dealt_b%d' % h), m('dealt_t%d' % h), m('taken_b%d' % h), m('taken_t%d' % h)))
        if S['combo_b']:
            b, t = np.array(S['combo_b']), np.array(S['combo_t'])
            real = t >= 500
            print('  combos that end inside the window: %d | bot damage %d, his %d | of his %d combos worth 500+ after the opening hit: bot gets at least 80%% of his damage in %.0f%%, under half in %.0f%%'
                  % (len(b), b.mean(), t.mean(), real.sum(), 100 * np.mean(b[real] >= 0.8 * t[real]), 100 * np.mean(b[real] < 0.5 * t[real])))
    if wins:
        print('\nSample combo windows (bot / him):')
        for f, rnd, start, cb, ct, sb, st in wins[:8]:
            print('  %s r%d f%d  bot %d: %s\n%s him %d: %s' % (f[:10], rnd, start, cb, ' > '.join(sb), ' ' * 22, ct, ' > '.join(st)))
    return stats


if __name__ == '__main__':
    cmd, bot, path = sys.argv[1], sys.argv[2], sys.argv[3]
    if cmd == 'plan':
        rest = sys.argv[4:]
        sets = [x for x in rest if '=' in x]
        kinds = [x for x in rest if x[0].isalpha() and '=' not in x]
        a = [int(x) for x in rest if x.isdigit()] + [None] * 4
        plan(bot, path, a[0] or 1, a[1] or 5, a[2] or 0, a[3] or 180, tuple(kinds[0].split(',')) if kinds else KINDS, sets,
             int(os.environ.get('SPACING', '240')))
    else:
        score(bot, path)
