"""Scorecard of a Replay AI bot (feature/replay-ai): how close the bot plays to the player.

  plan  <bot folder> <plan file>              a test plan of every kind of situation (held-out replays)
  score <bot folder> <plan file> [<plan> ...]  reads the mod's <plan>.out.csv files and writes
                                              <bot folder>/scorecard.txt, which the mod shows

The test itself is the whole-exchange test of replayai_eval.py: the bot takes the player's seat
in replays it was not built from, at moments of every kind, and plays ~4 seconds. Each metric
compares the bot with what the player really did from the same moments.

How each metric is scored (0-100, 100 = the same as the player):
  a rate or amount (how often, how much): 100 * (1 - |bot - player| / max(bot, player, floor))
  a distribution (which moves, how often): 100 - the share of uses that would have to change
  telling the clips apart: 100 * (1 - 2 * (AUC - 0.5)); 100 = a classifier cannot tell them apart
"Same choice" rates (did the bot pick his very move) are shown but not scored: the player
does not repeat himself either, so 100% is not the goal.
A category scores the mean of its metrics; the overall score is the mean of the categories.

scorecard.txt is UTF-8, one record per line, fields separated by tabs:
  scorecard  <version>
  meta       <key> <value>
  overall    <score>
  category   <id> <title> <score> <help>
  metric     <category id> <metric id> <title> <kind> <row format> <player> <bot> <score> <n> <help>
             kind: rate (player/bot are 0-1), value (numbers, unit in the title), match (bot only, 0-1),
             score (the score itself, no player/bot), info (rows only); score -1 = not scored
             row format: pct (row values are 0-1) or num
  row        <metric id> <label> <player> <bot> <n>     (breakdown of a metric)
"""
import collections, datetime, os, sys
import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import replayai_eval as E

# 'defend' twice: its combos come only after the bot's own first hit, so it needs more moments to score
KINDS = ('neutral', 'combo', 'pressure', 'defence', 'oki', 'lethal', 'hit', 'guard', 'odmid', 'corner', 'punish', 'threat', 'wakeup',
         'defend', 'defend')
WINDOW = 240
KIND_NAMES = {'defend': 'Own combos vs a defender', 'neutral': 'Neutral', 'combo': 'Combos', 'corner': 'Corner combos', 'pressure': 'Pressure', 'defence': 'Blocking',
              'oki': 'Wake-up', 'lethal': 'Round-winning combos', 'hit': 'Being hit (Burst ready)', 'guard': 'Blocking (50 meter)',
              'odmid': 'In Overdrive', 'odon': 'Combos in Overdrive', 'odcombo': 'Combos into Overdrive',
              'punish': 'Punish chances', 'threat': 'Projectiles coming', 'wakeup': 'Getting up'}
ODB = ('CmnActOverDriveBegin', 'CmnActAirOverDriveBegin')
SPECIAL = [('Super', lambda n: n.startswith(('Ultimate', 'BloodWeaponFinish')) and '2nd' not in n and '3rd' not in n and 'Add' not in n),
           ('Overdrive', lambda n: n.startswith(ODB)),
           ('Burst', lambda n: n.startswith(('CmnActBurstBegin', 'CmnActAirBurstBegin'))),
           ('Throw', lambda n: n in ('NmlAtkThrow', 'NmlAtkBackThrow', 'NmlAtkAirThrow')),
           ('Crush Trigger', lambda n: n == 'NmlAtkGuardCrush'),
           ('Counter Assault', lambda n: n == 'NmlAtkDeadAngle'),
           ('Astral Heat', lambda n: n == 'AstralHeat')]
BURST, CA = SPECIAL[2][1], SPECIAL[5][1]
MOVE = lambda n: bool(n) and not n.startswith('Cmn') and n != '_NEUTRAL'


def close(p, b, floor):
    """100 = the same; floor keeps tiny rates from swinging the score on one event."""
    if p != p or b != b: return -1
    return max(0.0, 100.0 * (1.0 - abs(b - p) / max(abs(p), abs(b), floor)))


BETTER_CAP = 150.0


def close_low(p, b, floor):
    """For a mistake (a drop, a missed hit): the bot making it less often than the player is not a
    difference to score down - he asked for bots at or under their player (2026-11-27). Under him it
    scores above 100, in proportion (half his rate = 150, the cap), so "better than the player" shows
    (2026-12-02). Categories and the overall average min(score, 100): closeness, as before."""
    if p != p or b != b: return -1
    if b < p: return min(BETTER_CAP, 100.0 + 100.0 * (p - b) / max(abs(p), floor))
    return 100.0 if b == p else close(p, b, floor)


def close_high(p, b, floor):
    """For something good (damage dealt): the mirror of close_low - the bot doing more than the player scores
    above 100, in proportion (half again his amount = 150, the cap), so "better than the player" shows instead of
    counting as a difference (Kam 2026-12-11: bananaken's Offence fell for dealing more on wake-up than him)."""
    if p != p or b != b: return -1
    if b > p: return min(BETTER_CAP, 100.0 + 100.0 * (b - p) / max(abs(p), floor))
    return 100.0 if b == p else close(p, b, floor)


def auc(s, t):
    o = np.argsort(s); r = np.empty(len(s)); r[o] = np.arange(1, len(s) + 1); p = t.sum(); q = len(t) - p
    return float((r[t == 1].sum() - p * (p + 1) / 2) / max(p * q, 1))


def logistic(Z, y, iters=400, lr=0.1, l2=0.002):
    w = np.zeros(Z.shape[1]); b = 0.0; m = np.zeros_like(w); v = np.zeros_like(w); mb = vb = 0.0
    for t in range(1, iters + 1):   # Adam
        p = 1 / (1 + np.exp(-(Z @ w + b))); g = Z.T @ (p - y) / len(y) + 2 * l2 * w; gb = float(np.mean(p - y))
        m = 0.9 * m + 0.1 * g; v = 0.999 * v + 0.001 * g * g; mb = 0.9 * mb + 0.1 * gb; vb = 0.999 * vb + 0.001 * gb * gb
        w -= lr * (m / (1 - 0.9 ** t)) / (np.sqrt(v / (1 - 0.999 ** t)) + 1e-8); b -= lr * (mb / (1 - 0.9 ** t)) / (np.sqrt(vb / (1 - 0.999 ** t)) + 1e-8)
    return w, b


def clip_features(acts, inputs, heat, ohp, shp, dx, sy):
    n = len(acts); f = collections.OrderedDict()
    starts = [acts[i] for i in range(1, n) if acts[i] != acts[i - 1]]
    for a in starts: f['uses ' + a] = f.get('uses ' + a, 0) + 1
    f['moves started'] = len(starts); f['different moves'] = len(set(starts))
    f['input changes'] = sum(1 for i in range(1, n) if inputs[i] != inputs[i - 1])
    f['frames a button is held'] = sum(1 for v in inputs if v & 0xF0)
    for d in range(1, 10): f['frames holding %d' % d] = sum(1 for v in inputs if (v & 0xF) == d)
    press = [i for i in range(1, n) if (inputs[i] & 0xF0) & ~(inputs[i - 1] & 0xF0)]
    f['button presses'] = len(press)
    f['shortest gap between presses'] = min([b - a for a, b in zip(press, press[1:])] or [n])
    f['meter spent'] = sum(max(0, heat[i - 1] - heat[i]) for i in range(1, n)) / 100.0
    f['damage dealt'] = (ohp[0] - min(ohp)) / 100.0; f['damage taken'] = (shp[0] - min(shp)) / 100.0
    f['distance'] = float(np.mean(np.abs(dx))) / 10000.0
    f['frames in the air'] = sum(1 for y in sy if y > 0)
    f['frames standing still'] = sum(1 for a in acts if a in ('CmnActStand', 'CmnActCrouch'))
    f['frames blocking'] = sum(1 for a in acts if 'Guard' in a and a.startswith('CmnAct'))
    f['first move at frame'] = next((i for i in range(1, n) if acts[i] != acts[0]), n)
    return f


def pretty(name):
    """Game-internal move names in the notation players use: NmlAtk5B -> 5B, NmlAtkAIR5C -> j.C."""
    common = {'CmnActAirFDash': 'Air dash', 'CmnActAirBDash': 'Air backdash', 'CmnActFDash': 'Dash', 'CmnActBDash': 'Backdash',
              'CmnActJumpPre': 'Jump', 'CmnActJumpUpper': 'Jump', 'CmnActFWalk': 'Walk forward', 'CmnActBWalk': 'Walk back',
              'CmnActCrouch': 'Crouch', 'CmnActStand': 'Stand', 'NmlAtkThrow': 'Throw', 'NmlAtkBackThrow': 'Back throw',
              'NmlAtkAirThrow': 'Air throw', 'NmlAtkGuardCrush': 'Crush Trigger', 'NmlAtkDeadAngle': 'Counter Assault',
              'CmnActOverDriveBegin': 'Overdrive', 'CmnActAirOverDriveBegin': 'Air Overdrive', 'CmnActBurstBegin': 'Burst',
              'CmnActAirBurstBegin': 'Air Burst', 'AstralHeat': 'Astral Heat'}
    if name.startswith('uses '): return 'Uses of ' + pretty(name[5:])
    if name in common: return common[name]
    if name.startswith('NmlAtkAIR'): return 'j.' + name[9:].lstrip('5')
    if name.startswith('NmlAtk') and name[6:7].isdigit(): return name[6:]
    return name


# Which replays are the test: every 5th (a bot's own held-out replays), or for a bot cut down by
# replayai_subset.py HOLDOUT_MOD=1000000 (only its replays marked test-only).
MOD = int(os.environ.get('HOLDOUT_MOD', '5'))
REM = MOD - 1 if MOD > 5 else 0


def ending(sa, oa, ohs, obs, ohp, common, down, burst=frozenset()):
    """how the combo starting at 0 ends: kill, knockdown, reversal (the opponent acts), burst (the
    opponent Burst out of it), blocked (they got out and blocked), dropped (he was attacking when
    they got out: it whiffed or came late), stopped (he was not attacking at all: he let the combo go),
    None (still going). A Burst is a CmnAct action, so it used to read as the combo ending with nobody
    acting: the attacker's combo counted as 'stopped' (or 'dropped') though the opponent cut it off
    (2026-12-02: some of the bot's "stops where the player dropped" were Bursts)."""
    for i in range(1, len(sa)):
        if ohp[i] <= 0: return 'kill'
        if int(oa[i]) in burst: return 'burst'
        if int(oa[i]) in down: return 'knockdown'
        if ohs[i] == 0 and ohs[i - 1] == 0 and int(oa[i]) not in common: return 'reversal'
        if ohs[i] == 0 and i > 2 and ohs[i - 1] == 0 and ohs[i - 2] == 0:
            if obs[i] > 0 or obs[i - 1] > 0: return 'blocked'
            if any(int(sa[j]) not in common for j in range(max(0, i - 6), i + 1)): return 'dropped'
            return 'stopped'
    return None


def notes(W, by, held, names, metric):
    """one scored line per thing players noticed in the bots (each compares the bot with what the
    player did from the very same moments)"""
    idle, down, burst, common = E.name_sets(names)
    def side(w, bot):
        """the arrays both sides are judged on: self/opp action, hp, hitstun, blockstun, input"""
        if bot:
            return dict(sa=w['b_act'], oa=w['b_oact'], shp=w['b_shp'], ohp=w['b_ohp'], shs=w['b_shs'], ohs=w['b_ohs'],
                        sbs=w['b_sbs'], obs=w['b_obs'], inp=w['b_in'], sx=w['b_sx'], ox=w['b_ox'])
        T = w['T']
        return dict(sa=T['s']['action'], oa=T['o']['action'], shp=T['s']['hp'].astype(np.int64), ohp=T['o']['hp'].astype(np.int64),
                    shs=T['s']['hitstun'], ohs=T['o']['hitstun'], sbs=T['s']['blockstun'], obs=T['o']['blockstun'],
                    inp=np.array([int(v) & 0xFF for v in w['sin']]), sx=T['s']['x'], ox=T['o']['x'])
    def both(ws, fn):
        p = [fn(side(w, False)) for w in ws]; b = [fn(side(w, True)) for w in ws]
        keep = [i for i in range(len(ws)) if p[i] is not None and b[i] is not None]
        return [p[i] for i in keep], [b[i] for i in keep]
    # Each line goes to the category it is about (2026-11-28: no 'Problems players noticed' category); the
    # mistakes among them score 100 when the bot makes them less often than the player.
    where = {'punish': 'offence', 'projectile': 'defence', 'projectileblock': 'defence', 'wakeidle': 'defence', 'wakehit': 'defence',
             'lowburst': 'defence', 'ib': 'defence', 'blue': 'combos', 'dropped': 'combos', 'stopped': 'combos',
             'cornerdrop': 'combos', 'oddrop': 'combos', 'helperdrop': 'combos'}
    mistakes = {'projectile', 'wakehit', 'blue', 'dropped', 'stopped', 'cornerdrop', 'oddrop', 'helperdrop'}
    def rate(mid, title, ws, fn, floor, help_, need=8):
        p, b = both(ws, fn)
        if len(p) < need: return
        p, b = float(np.mean(p)), float(np.mean(b))
        sc = close_low(p, b, floor) if mid in mistakes else close(p, b, floor)
        metric(where[mid], mid, title, 'rate', p, b, sc, len(ws), help_ + (' Doing it less often than the player scores 100.' if mid in mistakes else ''))

    # punishes: of his blockstun ending against a move he punishes, the share punished
    def punished(c):
        a = c['oa'][0]
        for j in range(min(len(c['oa']), 60)):
            if c['ohs'][j] > 0 or c['ohp'][j] < c['ohp'][0]: return 1.0
            if c['oa'][j] != a and j > 0: return 0.0
        return 0.0
    rate('punish', 'Punishes blocked moves', by['punish'], punished, 0.10,
         'His blockstun ends while the opponent is still stuck in a move he himself punishes at least half the time '
         '(a blocked DP, super or big special): how often he hits them before they can act.')
    # projectiles: a live opponent helper within 260 px while he stands free: is he hit within 45 frames?
    hit45 = lambda c: float(any(c['shs'][j] > 0 and c['shs'][j - 1] == 0 for j in range(1, min(len(c['shs']), 45))))
    rate('projectile', 'Hit by projectiles and traps', by['threat'], hit45, 0.10,
         'An opponent projectile, trap or summon with a live hitbox comes within 260 px while he stands free: '
         'how often he is hit in the next 45 frames.')
    blocked45 = lambda c: float(any(c['sbs'][j] > 0 for j in range(1, min(len(c['sbs']), 45))))
    rate('projectileblock', 'Blocks projectiles and traps', by['threat'], blocked45, 0.10,
         'The same moments: how often he blocks something in the next 45 frames.')
    # wake-up: frames with nothing pressed in the 45 after getting up
    idle45 = lambda c: float(np.mean([(int(v) & 0xFF) == 5 for v in c['inp'][:45]])) if len(c['inp']) >= 45 else None
    rate('wakeidle', 'Nothing pressed on wake-up', by['wakeup'], idle45, 0.10,
         'He gets up from a knockdown: the share of the next 45 frames with nothing pressed at all (not even holding block).')
    rate('wakehit', 'Hit on wake-up', by['wakeup'], hit45, 0.10, 'He gets up from a knockdown: how often he is hit within 45 frames.')
    # Burst to survive: being comboed under ~3000 life with Burst ready
    low = [w for w in by['hit'] if int(w['T']['s']['hp'][0]) < 3000]
    bursts = lambda c: float(np.isin(c['sa'][:240], list(burst)).any())
    rate('lowburst', 'Bursts to survive', low, bursts, 0.10,
         'Being comboed under ~3000 life with a Burst ready: how often he Bursts out.', need=6)
    # hitting again after a combo instead of waiting for the wake-up ("blue" hits)
    def blue(c):
        oa, ohp, ohs, obs = c['oa'], c['ohp'], c['ohs'], c['obs']
        return float(any(ohp[i] < ohp[i - 1] and ohs[i - 1] == 0 and obs[i - 1] == 0 and obs[i] == 0 and
                         int(oa[i - 1]) in common and int(oa[i - 1]) not in idle for i in range(1, len(oa))))
    rate('blue', 'Hits after the combo is over', by['oki'], blue, 0.10,
         'His combo knocked the opponent down: how often he then hits them while they are teching or getting up and '
         'could have blocked (the hit shows blue), instead of waiting for the wake-up.')
    # how combos end: dropped (attacking when they got out) vs stopped (not attacking)
    def ends(kind_of):
        def fn(c):
            e = ending(c['sa'], c['oa'], c['ohs'], c['obs'], c['ohp'], common, down, burst)
            return None if e is None else float(e == kind_of)
        return fn
    combos = by['combo'] + by['corner']
    rate('dropped', 'Combos dropped mid-route', combos, ends('dropped'), 0.05,
         'Of the combos from the same opening hits: how often the opponent gets out while he is still attacking '
         '(the next hit whiffed or came too late: a drop).')
    rate('stopped', 'Combos left unfinished', combos, ends('stopped'), 0.05,
         'Of the combos from the same opening hits: how often the opponent gets out while he is not attacking at all '
         '(he stopped the combo).')
    # Paired (2026-12-02): the same moment both ways - the bot ending the combo where the player went on (a knockdown,
    # a kill, still going) against the player ending it where the bot went on. A stop where he himself whiffed the
    # follow-up is not counted against the bot: 340 of the 382 stops over all bots were such moments (Kam's rule: a
    # mistake the player makes too is fine; and the bot does not press what would not work live).
    def paired(kind_of):
        def fn_(ws):
            ps, bs = [], []
            for w in ws:
                ep = ending(**{k: v for k, v in side(w, False).items() if k in ('sa', 'oa', 'ohs', 'obs', 'ohp')}, common=common, down=down, burst=burst)
                eb = ending(**{k: v for k, v in side(w, True).items() if k in ('sa', 'oa', 'ohs', 'obs', 'ohp')}, common=common, down=down, burst=burst)
                went_on = lambda e: e in ('knockdown', 'kill', None)
                ps.append(float(ep == kind_of and went_on(eb))); bs.append(float(eb == kind_of and went_on(ep)))
            return ps, bs
        return fn_
    for mid, title, kind_of, help_ in (
            ('droppedpair', 'Combos dropped where the other went on', 'dropped',
             'The same moments both ways: the bot dropping where the player went on (bot), against the player dropping where the bot went on (player).'),
            ('stoppedpair', 'Combos left unfinished where the other went on', 'stopped',
             'The same moments both ways: the bot stopping where the player went on (bot), against the player stopping where the bot went on (player). '
             'Stops where the player himself whiffed are not counted.')):
        ps, bs = paired(kind_of)(combos)
        if len(ps) >= 8:
            p, b = float(np.mean(ps)), float(np.mean(bs))
            metric('combos', mid, title, 'rate', p, b, close_low(p, b, 0.05), len(ps), help_ + ' Doing it less often than the player scores 100 or more.')
    # Defence, paired (2026-12-02, goal phase 2): in the defending moments (blocking, blocking with 50 meter, wake-up)
    # the first time each side is opened, by how: a crossup (hit out of guard with the opponent switched sides in the
    # last 20 frames), a low (out of a standing guard), an overhead (out of a crouching guard), a throw, or a hit right
    # after leaving guard without pressing anything. Counted where the other side was not opened at all.
    gname = {}
    def opened(c):
        sa, shs, sx, ox = c['sa'], c['shs'], c['sx'], c['ox']
        last_guard = None; age = 999; pressed = False; n = min(len(sa), 241)
        for i in range(1, n):
            a = gname.get(int(sa[i]))
            if a is None: a = gname.setdefault(int(sa[i]), names.get(int(sa[i]), ''))
            if a == 'CmnActLockWait': return 'thrown'
            if 'Guard' in a and 'GuardBreak' not in a:
                last_guard = 'crouch' if 'Crouch' in a else ('air' if 'Air' in a else 'stand'); age = 0; pressed = False
            else:
                age += 1
                if not (a.startswith('CmnAct') or a == '_NEUTRAL' or a == ''): pressed = True
            if shs[i] > 0 and shs[i - 1] == 0:
                if pressed or age > 12 or last_guard not in ('stand', 'crouch'): return 'other'
                side_now = np.sign(int(ox[i]) - int(sx[i]))
                if any(np.sign(int(ox[j]) - int(sx[j])) not in (0, side_now) for j in range(max(0, i - 20), i)): return 'crossup'
                prev = gname.get(int(sa[i - 1]), names.get(int(sa[i - 1]), ''))
                if 'Guard' not in prev: return 'leftguard'
                return 'low' if last_guard == 'stand' else 'high'
        return None
    def techs(c):
        t = th = 0; prev = ''
        for v in c['sa'][:241]:
            a = names.get(int(v), '')
            if 'LockReject' in a and 'LockReject' not in prev: t += 1
            if a == 'CmnActLockWait' and prev != 'CmnActLockWait': th += 1
            prev = a
        return t, th
    dws = by['defence'] + by['guard'] + by['wakeup']
    if len(dws) >= 20:
        op_p, op_b, tp, tb = [], [], [0, 0], [0, 0]
        for w in dws:
            cp, cb = side(w, False), side(w, True)
            op_p.append(opened(cp)); op_b.append(opened(cb))
            for acc, c in ((tp, cp), (tb, cb)):
                t, th = techs(c); acc[0] += t; acc[1] += th
        for mid, title, what, help_ in (
                ('openlow', 'Opened by lows', 'low', 'Hit out of a standing guard.'),
                ('openhigh', 'Opened by overheads', 'high', 'Hit out of a crouching guard.'),
                ('opencross', 'Opened by crossups', 'crossup', 'Hit out of guard with the opponent switching sides in the 20 frames before.'),
                ('openthrow', 'Thrown while defending', 'thrown', 'Thrown and not teching it.'),
                ('openleft', 'Hit right after leaving guard', 'leftguard', 'Hit within 12 frames of letting go of guard, without pressing anything.')):
            p = float(np.mean([a == what and b is None for a, b in zip(op_p, op_b)]))
            b = float(np.mean([b == what and a is None for a, b in zip(op_p, op_b)]))
            metric('defence', mid, title + ' where the other was not', 'rate', p, b, close_low(p, b, 0.03), len(dws),
                   'The defending moments (blocking, wake-up), the same moments both ways: ' + help_ +
                   ' Bot: opened like this where the player was not opened at all; player: the reverse. Less often than the player scores 100 or more.')
        if tp[0] + tp[1] >= 5 and tb[0] + tb[1] >= 5:
            p, b = tp[0] / (tp[0] + tp[1]), tb[0] / (tb[0] + tb[1])
            sc = min(BETTER_CAP, 100.0 + 100.0 * (b - p) / max(1 - p, 0.05)) if b > p else close(p, b, 0.05)
            metric('defence', 'techs', 'Throws teched', 'rate', p, b, sc, tp[0] + tp[1] + tb[0] + tb[1],
                   'In the defending moments: of the throws he was caught by, the share he teched. Teching more often than the player scores above 100.')
    rate('cornerdrop', 'Corner combos dropped', by['corner'], ends('dropped'), 0.05,
         'Combos started with the opponent near the wall: how often they are dropped (corner-only routes tried too far out).')
    rate('oddrop', 'Overdrive combos dropped', by['odmid'], ends('dropped'), 0.05,
         'Hits landed while in Overdrive: how often the combo from there is dropped (Overdrive routes are different routes).')
    own = [w for w in combos if w['Te'] is not None and int(w['Te']['sc'][0]) > 0]
    rate('helperdrop', 'Combos dropped with own objects out', own, ends('dropped'), 0.05,
         'Combos started while one of his own projectiles, traps or summons is out (a Kokonoe graviton, a puppet...): '
         'how often they are dropped.', need=6)
    # instant blocks: blockstun shorter than the move's usual (his own recordings)
    seen = collections.defaultdict(collections.Counter)
    for fr in held.values():
        for f in E.rounds_of(fr).values():
            sb = f['s']['blockstun']
            for t in np.nonzero((sb[1:] > 0) & (sb[:-1] == 0))[0] + 1:
                seen[int(f['o']['action'][t])][int(sb[t])] += 1
    usual = {a: c.most_common(1)[0][0] for a, c in seen.items() if sum(c.values()) >= 5}
    def ib(c):
        sb, oa = c['sbs'], c['oa']
        for t in range(3, min(len(sb), 120)):
            if sb[t] > 0 and sb[t - 1] == 0 and int(oa[t]) in usual:
                return float(sb[t] < usual[int(oa[t])])
        return None
    rate('ib', 'Instant blocks', by['defence'], ib, 0.10,
         'Blocking the next hit of a blockstring: how often it is an instant block (less blockstun than that move usually gives).')


def character_lines(bot, W, names, metric):
    """lines about the character's own mechanic (its puppet: in the combos, broken), each comparing
    the bot with the player from the same moments; needs version 5 recordings and test logs with the
    tracked object (own_obj)"""
    try:
        ini = open(os.path.join(bot, 'bot.ini'), encoding='utf-8', errors='replace').read()
        char = int(ini.split('Character=')[1].split()[0])
    except (OSError, IndexError, ValueError):
        return
    rule = E.PUPPETS.get(char)
    ws = [w for w in W if w.get('To') is not None and w.get('b_obj') is not None]
    if not rule or len(ws) < 20:
        return
    nm = lambda h: names.get(int(h), '')
    def combos(ohs, ohp):
        out = []; i = 0; n = len(ohs)
        while i < n:
            if ohs[i] > 0:
                hp0 = ohp[i - 1] if i > 0 else ohp[i]; j = i; last = i
                while j < n and (ohs[j] > 0 or j - last <= 12):
                    if ohs[j] > 0: last = j
                    j += 1
                d = int(hp0 - min(ohp[i:last + 1]))
                if d > 0: out.append((i, last, d))
                i = j
            else:
                i += 1
        return out
    def sides(w):
        T = w['T']
        p = (T['o']['hitstun'].astype(int), T['o']['hp'].astype(int), [nm(h) for h in w['To']])
        b = (w['b_ohs'], w['b_ohp'], [nm(h) for h in w['b_obj']])
        return p, b
    with_p, with_b, dmg_p, dmg_b, brk_p, brk_b = [], [], [], [], [], []
    for w in ws:
        for (ohs, ohp, obj), with_, dmg, brk in ((sides(w)[0], with_p, dmg_p, brk_p), (sides(w)[1], with_b, dmg_b, brk_b)):
            cs = combos(ohs, ohp)
            for a, e, d in cs:
                used = any(rule['attack'](obj[k]) for k in range(a, min(e + 1, len(obj))))
                with_.append(1.0 if used else 0.0)
                if used: dmg.append(d)
            brk.append(1.0 if any(n_ in rule['broken'] for n_ in obj) else 0.0)
    P = rule['name']
    if len(with_p) >= 20 and len(with_b) >= 20:
        p, b = float(np.mean(with_p)), float(np.mean(with_b))
        metric('character', 'puppetcombo', 'Combos with %s' % P, 'rate', p, b, close(p, b, 0.2), len(with_p),
               'Of the combos in the test moments, how many %s takes part in (attacks during the combo).' % P)
    if len(dmg_p) >= 15 and len(dmg_b) >= 15:
        p, b = float(np.mean(dmg_p)), float(np.mean(dmg_b))
        metric('character', 'puppetdmg', 'Damage of combos with %s' % P, 'value', p, b, close(p, b, 800), len(dmg_p),
               'Average damage of the combos %s takes part in.' % P)
    p, b = float(np.mean(brk_p)), float(np.mean(brk_b))
    metric('character', 'puppetbroken', '%s broken' % P, 'rate', p, b, close(p, b, 0.05), len(brk_p),
           'How often %s gets broken within a test moment (four seconds).' % P)


def plan(bot, path):
    # SETS="name=value,..." sets runtime weights for the test (BotRuntime::SetTunable).
    # 2 frames of input delay for the bot and the defender (2026-11-25..27, the Ghost Bots development notes), and a
    # window keeps running while a combo is still going (240 frames cut 62% of first combos short).
    sets = ['rewind=1', 'botlate=2', 'evalLookahead=2', 'extend=1'] + [x for x in os.environ.get('SETS', '').split(',') if '=' in x]
    # plansets.txt in the bot folder (a dev measuring marker like halfb.txt; the build never writes one): more
    # "name=value" sets, e.g. seed=7 to measure how far a card moves on its random draws alone (2026-12-06)
    marker = os.path.join(bot, 'plansets.txt')
    if os.path.isfile(marker):
        sets += [x.strip() for x in open(marker).read().replace(',', '\n').split('\n') if '=' in x]
        print('plan sets from plansets.txt: %s' % ', '.join(sets[4:]))
    E.plan(bot, path, 1, MOD, REM, WINDOW, KINDS, sets, 240)
    # A bot whose route models learned from its held-out replays keeps half-A models for tests
    # (routescore_test*.bin): the test then plays only the other half (crc32 of the file name odd),
    # as every route measurement of 2026-11-25..27 did. A halfb.txt in the bot folder asks for the same half
    # without route models (2026-12-05: comparing a bot with and without them on the same moments).
    if os.path.isfile(os.path.join(bot, 'routescore_test.bin')) or os.path.isfile(os.path.join(bot, 'halfb.txt')):
        import zlib
        lines = open(path).read().split('\n')
        keep = [l for l in lines if not l or l.split()[0] in ('eval', 'set', 'opp') or zlib.crc32(l.split()[0].encode()) % 2 == 1]
        open(path, 'w', newline='\n').write('\n'.join(keep))
        print('half B only (the bot has test route models): %d of %d replays' % (sum(1 for l in keep if l and l.split()[0] not in ('eval', 'set', 'opp')),
              sum(1 for l in lines if l and l.split()[0] not in ('eval', 'set', 'opp'))))


def combo_end(ohp, shp, ohs, oact, knocked, oy=None):
    """The frame a combo starting at 0 ends, as a human opponent allows it: the first frame out of
    hitstun, whatever state they are in - or the attacker is hit. (2026-11-24: a knockdown whose
    hitstun has run out can be teched, in the air or on landing; a quarter of the drops noted live
    were such gaps, taken by the live opponent where the recorded one stayed down. A knockdown that
    cannot be teched keeps its hitstun.) knocked and oy are kept for callers; no longer used."""
    for i in range(1, len(ohp)):
        if shp[i] < shp[i - 1]: return i
        if ohs[i] <= 0: return i
    return len(ohp)


def strict_combo(ohp, shp, ohs, oact, knocked, oy=None):
    """A combo as a human opponent allows it (combo_end). Its damage."""
    end = combo_end(ohp, shp, ohs, oact, knocked, oy)
    last = 0
    for i in range(1, min(end + 1, len(ohp))):
        if ohp[i] < ohp[i - 1]: last = i
    return int(ohp[0] - ohp[last])


def missed_followup(sa, ohp, shp, ohs, oact, knocked, common, oy=None):
    """Did the combo starting at 0 end on a missed hit: a move the attacker started while the
    opponent was still in hitstun, after his last hit landed, and that never hit before they got
    free (it whiffed, or came out too late) - the drop players notice (2026-11-24 notes)."""
    end = combo_end(ohp, shp, ohs, oact, knocked, oy)
    if end >= len(ohp) or ohp[min(end, len(ohp) - 1)] <= 0:
        return False   # still going at the window's end, or a kill
    last = 0
    for i in range(1, min(end, len(ohp))):
        if ohp[i] < ohp[i - 1]: last = i
    # a knockdown after his last hit is the combo's ender: what he presses then is oki, not a miss
    if any(int(oact[i]) in knocked for i in range(last, min(end, len(oact)))):
        return False
    for i in range(last + 1, min(end, len(sa))):
        if int(sa[i]) != int(sa[i - 1]) and int(sa[i]) not in common and ohs[i] > 0:
            return True
    return False


def wall_px(sx, ox):
    """The opponent's distance to the wall behind them (the one the attacker pushes them toward)."""
    return ((E.WALL - ox) if ox > sx else (E.WALL + ox)) / 1000.0


def own_combo_metric(D, his, knocked, nm, metric, his_missed=None, common=frozenset()):
    """Combos from the bot's OWN hits against an opponent who techs and blocks (the 'defend' moments,
    BotEval DefenderInput), against the player's own combos in his replays, both with the strict rule.
    The other combo metrics start from his hits, against a recorded opponent who never techs on cue:
    they could not see the drops live fights show (replayai_combo_audit.py, 2026-11-22)."""
    by_opener = collections.defaultdict(list)
    for op, d, _, _ in his: by_opener[op].append(d)
    med = {k: float(np.median(v)) for k, v in by_opener.items() if len(v) >= 15}
    bot = []; bot_missed = []
    for w in D:
        ohs, shs = w['b_ohs'], w['b_shs']
        for i in range(1, len(ohs) - 60):
            if ohs[i] > 0 and ohs[i - 1] == 0 and shs[i] == 0:
                op = nm(w['b_act'][i])
                oy = w['b_oy'][i:] if w.get('b_oy') is not None else None
                d = strict_combo(w['b_ohp'][i:], w['b_shp'][i:], ohs[i:], w['b_oact'][i:], knocked, oy)
                bot_missed.append(missed_followup(w['b_act'][i:], w['b_ohp'][i:], w['b_shp'][i:], ohs[i:], w['b_oact'][i:], knocked, common, oy))
                bot.append((op, d, wall_px(int(w['b_sx'][i]), int(w['b_ox'][i])), abs(int(w['b_sx'][i]) - int(w['b_ox'][i])) / 1000.0))
                break   # the defender takes over after the first hit: one combo per moment
    drop = lambda xs: [x[1] < 0.5 * med[x[0]] for x in xs if x[0] in med]
    hb, bb = drop(his), drop(bot)
    if len(bb) < 10: return
    def row(label, f):
        h_, b_ = drop([x for x in his if f(x)]), drop([x for x in bot if f(x)])
        return (label, '%.4f' % np.mean(h_), '%.4f' % np.mean(b_), len(b_)) if len(b_) >= 3 and h_ else None
    rows = [row('Corner (under 300 px)', lambda x: x[2] < 300), row('Midscreen (700 px+)', lambda x: x[2] >= 700),
            row('Between', lambda x: 300 <= x[2] < 700), row('Close (under 150 px)', lambda x: x[3] < 150),
            row('Mid range (150-300 px)', lambda x: 150 <= x[3] < 300), row('Far (300 px+)', lambda x: x[3] >= 300)]
    for op, _ in collections.Counter(x[0] for x in bot if x[0] in med).most_common(8):
        rows.append(row(pretty(op), lambda x, op=op: x[0] == op))
    p, b = float(np.mean(hb)), float(np.mean(bb))
    # (its overall drop rate against his overall rate: replaced by sit_drop_metric, the same situations)
    if his_missed and len(bot_missed) >= 10:
        p, b = float(np.mean(his_missed)), float(np.mean(bot_missed))
        metric('combos', 'ownmissed', 'Combos ended by a missed hit', 'rate', p, b, close_low(p, b, 0.10), len(bot_missed),
               'Its own hits in neutral against an opponent who defends as a person does: how often the combo ends on a '
               'move it started while the opponent was still being hit and that never connected (it whiffed, or came out '
               'too late) - the drops players notice. Player: the same in his test replays.')


def sit_drop_metric(D, his_sit, knocked, nm, metric):
    """Dropped combos the way the goal of 2026-11-25..27 measured them (D:\\Temp\\tc\\sit_rate2.py): the bot's own
    first hits in neutral against a defender who techs and blocks like a person, with 2 frames of delay, each held to
    the player's own drop rate from the same opening move at a similar distance and heights (his first hits within
    40 px, widened to 80 and 160 until 8 are found; none = not comparable, left out). A drop: the combo as a person
    allows it ends with under half of his median damage from that opening move."""
    by = collections.defaultdict(list)
    for op, d, dx, sy, oy in his_sit: by[op].append((dx, sy, oy, d))
    med = {op: float(np.median([x[3] for x in v])) for op, v in by.items() if len(v) >= 15}
    H = {op: np.array([(a, b_, c, d < 0.5 * med[op]) for a, b_, c, d in v], float) for op, v in by.items() if op in med}
    bot = []   # (opener, dropped, his rate there)
    left_out = 0
    for w in D:
        ohs, shs = w['b_ohs'], w['b_shs']
        for i in range(1, len(ohs) - 30):
            if ohs[i] > 0 and ohs[i - 1] == 0 and shs[i] == 0:
                op = nm(w['b_act'][i])
                if op not in H: break
                d = strict_combo(w['b_ohp'][i:], w['b_shp'][i:], ohs[i:], w['b_oact'][i:], knocked) < 0.5 * med[op]
                dx = abs(int(w['b_sx'][i]) - int(w['b_ox'][i])) / 1000.0; sy = int(w['b_sy'][i]) / 1000.0; oy = int(w['b_oy'][i]) / 1000.0
                h = H[op]; e = None
                for tol in (40, 80, 160):
                    m = (np.abs(h[:, 0] - dx) <= tol) & (np.abs(h[:, 1] - sy) <= tol) & (np.abs(h[:, 2] - oy) <= tol)
                    if m.sum() >= 8:
                        e = float(h[m, 3].mean()); break
                if e is None: left_out += 1
                else: bot.append((op, float(d), e))
                break   # the defender takes over after the first hit: one combo per moment
    if len(bot) < 10: return
    p = float(np.mean([x[2] for x in bot])); b = float(np.mean([x[1] for x in bot]))
    rows = []
    for op, n in collections.Counter(x[0] for x in bot).most_common(10):
        xs = [x for x in bot if x[0] == op]
        if n >= 3: rows.append((pretty(op), '%.4f' % np.mean([x[2] for x in xs]), '%.4f' % np.mean([x[1] for x in xs]), n))
    metric('combos', 'drops', 'Dropped combos', 'rate', p, b, close_low(p, b, 0.10), len(bot),
           'Its own hits in neutral, then the opponent defends as a person does (techs at the first frame, blocks when free), '
           'with 2 frames of input delay: how often the combo ends with under half of the damage the player usually gets from '
           'that opening move. Player: his own rate from the same opening move at a similar distance and height. Dropping less '
           'than the player scores 100. Rows: per opening move.' + (' %d hits with no hit of his like them were left out.' % left_out if left_out else ''),
           rows)


def live_combo_metric(bot, his, his_missed, knocked, common, nm, metric, his_vs=()):
    """Combos from the bot's own hits in its real fights (its fight logs next to the bots: bot against
    bot, training and versus, BBCF_IM\\ReplayAI\\Logs), against the player's own in his test replays, both with
    the true-combo rule. The test moments start the bot in the player's own situations against a
    recorded opponent; real fights are where the drops players note happen (2026-11-24: the test said
    Heythan's bot dropped less than he did, live it dropped far more)."""
    import glob
    key = os.path.basename(os.path.normpath(bot))
    logs = sorted(glob.glob(os.path.join(os.path.dirname(os.path.dirname(os.path.normpath(bot))), 'Logs', 'fight_%s_*.csv' % key)))
    by_opener = collections.defaultdict(list)
    for op, d, _, _ in his: by_opener[op].append(d)
    med = {k: float(np.median(v)) for k, v in by_opener.items() if len(v) >= 15}
    combos = []   # (opener, damage, missed, unused, opponent character)
    for path in logs[-40:]:   # the newest 40 fights
        try:
            with open(path, encoding='utf-8', errors='replace') as f:
                head = f.readline().rstrip('\n').split(',')
                ix = {c: i for i, c in enumerate(head)}
                if 'self_action' not in ix: continue
                vs = -1; rows = []
                for line in f:
                    c = line.rstrip('\n').split(',')
                    if c[0] == 'match':
                        oc = [x for x in c if x.startswith('opp_char=')]
                        vs = int(oc[0][9:]) if oc else -1
                        continue
                    if c[0] != '0' or len(c) < len(head) - 8: continue
                    rows.append((int(c[ix['self_action']], 16), int(c[ix['opp_action']], 16), int(c[ix['self_hp']]), int(c[ix['opp_hp']]),
                                 int(c[ix['self_hitstun']]), int(c[ix['opp_hitstun']]), 0, vs))
        except OSError:
            continue
        if len(rows) < 300: continue
        A = np.array([r[:6] for r in rows], dtype=np.int64); onl = [r[6] for r in rows]; vsl = [r[7] for r in rows]
        sa, oa, shp, ohp, shs, ohs = A[:, 0], A[:, 1], A[:, 2], A[:, 3], A[:, 4], A[:, 5]
        for i in range(1, len(rows) - 600):
            if ohs[i] > 0 and ohs[i - 1] == 0 and shs[i] == 0:
                op = nm(sa[i])
                if op not in med: continue
                d = strict_combo(ohp[i:i + 601], shp[i:i + 601], ohs[i:i + 601], oa[i:i + 601], knocked)
                m = missed_followup(sa[i:i + 601], ohp[i:i + 601], shp[i:i + 601], ohs[i:i + 601], oa[i:i + 601], knocked, common)
                combos.append((op, d, m, onl[i], vsl[i]))
    if len(combos) < 30 or not his_missed: return
    hd = float(np.mean([d < 0.5 * med[op] for op, d, _, _ in his if op in med]))
    bd = float(np.mean([d < 0.5 * med[op] for op, d, _, _, _ in combos]))
    rows_ = []
    metric('combos', 'livedrops', 'Combos dropped in real fights', 'rate', hd, bd, close_low(hd, bd, 0.10), len(combos),
           'Its own hits in its real fights (bot against bot, training, versus), cut at the first frame the opponent could act: how '
           'often the combo ends under half of what the player usually gets from that opening move. Player: his combos in '
           'the test replays, the same rule. From its newest 40 fight logs.', rows_)
    # Per matchup (fight logs from 2026-11-24 on say whom they were against): the bot against the
    # player's own rate against that character - a matchup he never played has no rate to hold it to.
    his_by_vs = collections.defaultdict(list)
    for op, d, vs in his_vs:
        if op in med: his_by_vs[vs].append(d < 0.5 * med[op])
    known = [x for x in combos if x[4] >= 0 and len(his_by_vs.get(x[4], ())) >= 20]
    unknown = [x for x in combos if x[4] >= 0 and len(his_by_vs.get(x[4], ())) < 20]
    if len(known) >= 30:
        # his rate, weighted by how often the bot met each character
        cnt = collections.Counter(x[4] for x in known)
        hm_ = sum(n * np.mean(his_by_vs[v]) for v, n in cnt.items()) / len(known)
        bm_ = float(np.mean([d < 0.5 * med[op] for op, d, _, _, _ in known]))
        rows_ = []
        for v, n in cnt.most_common(8):
            xs = [x for x in known if x[4] == v]
            rows_.append(('Against %s' % E.CHAR_NAMES.get(v, v), '%.4f' % np.mean(his_by_vs[v]),
                          '%.4f' % np.mean([d < 0.5 * med[op] for op, d, _, _, _ in xs]), n))
        if unknown:
            rows_.append(('Characters he never played (not scored)', '-', '%.4f' % np.mean([d < 0.5 * med[op] for op, d, _, _, _ in unknown]), len(unknown)))
        metric('combos', 'livedropsvs', 'Combos dropped in real fights, matchup by matchup', 'rate', float(hm_), bm_, close_low(float(hm_), bm_, 0.10), len(known),
               'Its own hits in real fights against characters the player has test replays against, each held to his own drop '
               'rate against that character. Fight logs from 2026-11-24 on (they say whom the fight was against).', rows_)
    hm = float(np.mean(his_missed)); bm = float(np.mean([x[2] for x in combos]))
    metric('combos', 'livemissed', 'Missed hits in real fights', 'rate', hm, bm, close_low(hm, bm, 0.10), len(combos),
           'Its own hits in its real fights: how often the combo ends on a move it started while the opponent was still '
           'being hit and that never connected. Player: the same in his test replays.')


def score(bot, paths):
    held, files, names = E.load(bot, MOD, REM)
    idx = {f: i for i, f in enumerate(files)}
    nm = lambda h: names.get(int(h), '')
    opp_of = E.OPP
    # --- the player's own combos in the held-out replays: his median damage per opening move
    his_by_starter = collections.defaultdict(list)
    his_strict = []   # (opener, strict damage, wall px, distance px): combos as his human opponents allowed them
    knocked = {h for h, n_ in names.items() if n_.startswith('CmnAct') and 'Down' in n_ and 'Ukemi' not in n_ and 'Jump' not in n_}
    common_ids = frozenset(h for h, n_ in names.items() if n_.startswith('CmnAct') or n_ == '_NEUTRAL')
    his_missed = []
    his_vs = []   # (opener, strict damage, opponent's character) of his test replays
    his_sit = []  # (opener, strict damage, distance px, own height px, opponent height px): the same-situation drop rate
    for k in held:
        for r, tr in E.rounds_of(held[k]).items():
            s, o = tr['s'], tr['o']
            for i in range(1, len(tr) - 600):
                if o['hitstun'][i] > 0 and o['hitstun'][i - 1] == 0 and s['hitstun'][i] == 0:
                    d, _ = E.combo_damage(o['hp'][i:i + 601], s['hp'][i:i + 601], o['hitstun'][i:i + 601])
                    his_by_starter[nm(s["action"][i])].append(d)
                    his_missed.append(missed_followup(s['action'][i:i + 601], o['hp'][i:i + 601], s['hp'][i:i + 601], o['hitstun'][i:i + 601],
                                                      o['action'][i:i + 601], knocked, common_ids, o['y'][i:i + 601]))
                    his_vs.append((nm(s['action'][i]), strict_combo(o['hp'][i:i + 601], s['hp'][i:i + 601], o['hitstun'][i:i + 601],
                                                                     o['action'][i:i + 601], knocked), opp_of.get(k, -1)))
                    his_sit.append((nm(s['action'][i]), his_vs[-1][1], abs(int(s['x'][i]) - int(o['x'][i])) / 1000.0,
                                    int(s['y'][i]) / 1000.0, int(o['y'][i]) / 1000.0))
                    his_strict.append((nm(s['action'][i]), strict_combo(o['hp'][i:i + 601], s['hp'][i:i + 601], o['hitstun'][i:i + 601],
                                                                        o['action'][i:i + 601], knocked, o['y'][i:i + 601]),
                                       wall_px(int(s['x'][i]), int(o['x'][i])), abs(int(s['x'][i]) - int(o['x'][i])) / 1000.0))
    median = {k: float(np.median(v)) for k, v in his_by_starter.items() if len(v) >= 15}
    # --- windows
    rows = collections.defaultdict(list)
    for path in paths:
        for line in open(path + '.out.csv'):
            c = line.rstrip('\n').split(',')
            if c[0] != 'job' and len(c) >= 28: rows[(path, int(c[0]), int(c[2]))].append(c)
    W = []
    for key, rr in sorted(rows.items()):
        k_ = idx.get(rr[0][1])
        tre = E.rounds_with_ext(held[k_], E.EXT.get(k_)).get(int(rr[0][4])) if k_ in held else None
        tr, te = tre if tre else (None, None)
        st = [int(c[5]) for c in rr if c[6] == '1']
        if tr is None or not st: continue
        start = st[0]; t0 = int(tr['frame'][0]); B = [c for c in rr if int(c[5]) >= start]; si = start - t0
        # combo moments run on while the combo does (plan's extend): read them whole
        cap = 601 if rr[0][3] in ('combo', 'corner', 'defend', 'odmid', 'lethal') else WINDOW + 1
        n = min(len(B), len(tr) - si - 1, cap)
        # a round that ended inside the window (the bot's KO row - BotEval writes the life the round ended on - or the
        # recording's round ending: the player's kill) keeps the moment: leaving it out took both sides' kills out of
        # every metric, and which moments counted moved with the bot's kills between runs (2026-12-11)
        ended = (int(B[-1][9]) <= 0 or int(B[-1][10]) <= 0) or len(tr) - si - 1 < 120
        if n < (20 if ended else 120): continue
        T = tr[si:si + n]; B = B[:n]
        ob = E.OBJ.get(k_)
        if ob is not None:
            ob = ob[held[k_]['round'] == int(rr[0][4])]
        To = ob['so'][:, 0]['action'][si:si + n] if ob is not None and len(ob) >= si + n else None
        W.append(dict(kind=rr[0][3], opp=opp_of.get(idx[rr[0][1]], -1), n=n, T=T, sin=tr['sin'][si + 1:si + n + 1],
                      Te=te[si:si + n] if te is not None else None,
                      b_oact=np.array([int(c[8], 16) for c in B], np.uint32), b_shs=np.array([int(c[15]) for c in B]),
                      b_sbs=np.array([int(c[17]) for c in B]), b_obs=np.array([int(c[18]) for c in B]),
                      b_act=np.array([int(c[7], 16) for c in B], np.uint32), b_ohp=np.array([int(c[10]) for c in B]),
                      b_shp=np.array([int(c[9]) for c in B]), b_ohs=np.array([int(c[16]) for c in B]),
                      b_in=np.array([int(c[19]) & 0xFF for c in B[1:]] + [int(B[-1][19]) & 0xFF]),
                      b_heat=np.array([int(c[26]) for c in B]), b_sx=np.array([int(c[11]) for c in B]),
                      b_ox=np.array([int(c[12]) for c in B]), b_sy=np.array([int(c[13]) for c in B]),
                      b_oy=np.array([int(c[14]) for c in B]),
                      cut=len(rr) < WINDOW - 2 and rr[0][3] == 'lethal',
                      To=To, b_obj=np.array([int(c[28], 16) for c in B], np.uint32) if len(B[0]) > 29 else None))
    if not W: sys.exit('no usable windows in ' + ', '.join(paths))
    # the 'defend' moments are scored for their combos alone (the opponent stops playing his replay)
    D = [w for w in W if w['kind'] == 'defend']
    W = [w for w in W if w['kind'] != 'defend']
    by = collections.defaultdict(list)
    for w in W: by[w['kind']].append(w)
    cats = collections.OrderedDict(); out_rows = []
    def metric(cat, mid, title, kind, p, b, sc, n, help_, rows_=(), rowfmt='pct'):
        cats.setdefault(cat, []).append((mid, title, kind, rowfmt, p, b, sc, n, help_))
        for r in rows_: out_rows.append((mid, pretty(r[0])) + tuple(r[1:]))

    # ===== Combos
    def combo(w):
        cb, eb = E.combo_damage(w['b_ohp'], w['b_shp'], w['b_ohs']); ct, et = E.combo_damage(w['T']['o']['hp'], w['T']['s']['hp'], w['T']['o']['hitstun'])
        return cb, eb, ct, et
    starts_combo = [w for w in W if w['kind'] in ('combo', 'corner')]
    drop_b = collections.defaultdict(list)
    dmg = collections.defaultdict(lambda: ([], []))
    for w in starts_combo:
        cb, eb, ct, et = combo(w)
        s = nm(w['T']['s']['action'][0])
        if s in median: drop_b[s].append(cb < 0.5 * median[s])
        if ct >= 300:
            tags = ['All combos']
            if w['kind'] == 'corner': tags.append('In the corner')
            if (((w['T']['o']['flags'][:8] >> 1) & 3) == 2).any(): tags.append('Counter-hit start')
            if int(w['T']['o']['hp'][0]) < 3500: tags.append('Opponent under 3500 HP')
            for t in tags: dmg[t][0].append(ct); dmg[t][1].append(cb)
    for w in by['odmid']:
        cb, eb, ct, et = combo(w)
        if ct >= 300: dmg['Hits while in Overdrive'][0].append(ct); dmg['Hits while in Overdrive'][1].append(cb)
    sit_drop_metric(D, his_sit, knocked, nm, metric)
    if dmg['All combos'][0]:
        p, b = float(np.mean(dmg['All combos'][0])), float(np.mean(dmg['All combos'][1]))
        metric('combos', 'damage', 'Combo damage', 'value', p, b, close(p, b, 1), len(dmg['All combos'][0]),
               'Average damage of the combo after the opening hit, the player and the bot from the very same hit.',
               [(t, '%.0f' % np.mean(v[0]), '%.0f' % np.mean(v[1]), len(v[0])) for t, v in dmg.items() if len(v[0]) >= 5], 'num')
    own_combo_metric(D, his_strict, knocked, nm, metric, his_missed, common_ids)
    live_combo_metric(bot, his_strict, his_missed, knocked, common_ids, nm, metric, his_vs)
    odw = [w for w in starts_combo if int(w['T']['s']['od'][0]) >= 100000]
    if len(odw) >= 10:
        h = []; bb = []
        for w in odw:
            cb, eb, ct, et = combo(w)
            h.append(any(nm(a).startswith(ODB) for a in w['T']['s']['action'][1:et + 1]))
            bb.append(any(nm(a).startswith(ODB) for a in w['b_act'][1:max(eb, 1) + 1]))
        p, b = float(np.mean(h)), float(np.mean(bb))
        metric('combos', 'odcombo', 'Overdrive in combos', 'rate', p, b, close(p, b, 0.10), len(odw),
               'Of the combos started with Overdrive ready, how many go into Overdrive.')
    if by['lethal']:
        k = [w['cut'] or int(w['b_ohp'].min()) <= 0 for w in by['lethal']]
        metric('combos', 'lethal', 'Finishes the round', 'rate', 1.0, float(np.mean(k)), close(1.0, float(np.mean(k)), 0.1), len(k),
               'From the hit that started the combo with which the player won the round: how often the bot wins the round from there too.')

    # ===== Neutral
    nw = by['neutral']
    if nw:
        def first(a):
            ch = np.nonzero(a[1:31] != a[0])[0]
            return int(a[1 + ch[0]]) if len(ch) else 0
        same = [first(w['b_act']) == first(w['T']['s']['action']) for w in nw]
        per = collections.defaultdict(list)
        for w, s in zip(nw, same): per[w['opp']].append(s)
        metric('neutral', 'firstmove', 'Same next move as the player', 'match', float('nan'), float(np.mean(same)), -1, len(same),
               'From the very moments the player was in neutral, how often the bot does the same next move he did. '
               'Players do not repeat themselves either, so this is not scored: it shows how predictable the bot is of him.',
               [('vs ' + E.CHAR_NAMES.get(o, str(o)), '', '%.4f' % np.mean(v), len(v)) for o, v in sorted(per.items(), key=lambda x: -len(x[1])) if len(v) >= 5])
        dist_b = float(np.mean([np.mean(np.abs(w['b_ox'] - w['b_sx'])) for w in nw])) / 1000
        dist_t = float(np.mean([np.mean(np.abs(w['T']['o']['x'] - w['T']['s']['x'])) for w in nw])) / 1000
        metric('neutral', 'distance', 'Distance kept (px)', 'value', dist_t, dist_b, close(dist_t, dist_b, 1), len(nw),
               'Average distance to the opponent during the seconds after a neutral moment.')
        air_b = float(np.mean([np.mean(w['b_sy'] > 0) for w in nw])); air_t = float(np.mean([np.mean(w['T']['s']['y'] > 0) for w in nw]))
        metric('neutral', 'air', 'Time in the air', 'rate', air_t, air_b, close(air_t, air_b, 0.05), len(nw),
               'Share of the time spent off the ground in neutral.')
    frames = sum(w['n'] for w in W)
    ch_b = sum(int(np.sum(w['b_in'][1:] != w['b_in'][:-1])) for w in W) * 60.0 / frames
    ch_t = sum(int(np.sum(w['sin'][1:] & 0xFF != w['sin'][:-1] & 0xFF)) for w in W) * 60.0 / frames
    metric('neutral', 'inputs', 'Input changes per second', 'value', ch_t, ch_b, close(ch_t, ch_b, 1), len(W),
           'How busy the hands are: the controller changes per second, in every kind of moment.')
    ad = lambda acts: sum(1 for a in E.starts_of(acts)[1:] if nm(a) == 'CmnActAirFDash')
    ad_b = sum(ad(w['b_act']) for w in W) * 3600.0 / frames; ad_t = sum(ad(w['T']['s']['action']) for w in W) * 3600.0 / frames
    metric('neutral', 'airdash', 'Air dashes per minute', 'value', ad_t, ad_b, close(ad_t, ad_b, 2), len(W), 'Forward air dashes per minute of play.')

    # ===== Move choice
    ub, ut = collections.Counter(), collections.Counter()
    for w in W:
        for a in E.starts_of(w['b_act'])[1:]: ub[nm(a)] += 1
        for a in E.starts_of(w['T']['s']['action'])[1:]: ut[nm(a)] += 1
    sb, st_ = sum(ub.values()), sum(ut.values())
    keys = set(ub) | set(ut)
    gap = 0.5 * sum(abs(ub[k] / sb - ut[k] / st_) for k in keys)
    mv = sorted([k for k in keys if MOVE(k)], key=lambda k: -ut[k])[:20]
    metric('moves', 'usage', 'Moves used as often as the player', 'score', float('nan'), float('nan'), 100 * (1 - gap), sb,
           'How the bot shares its time among moves, against the player: 100 means each move is used exactly as often. '
           'The rows are the share of all moves started.', [(k, '%.4f' % (ut[k] / st_), '%.4f' % (ub[k] / sb), ut[k]) for k in mv])
    sp = []; srows = []
    for name, fn in SPECIAL:
        h = sum(1 for w in W if any(fn(nm(a)) for a in E.starts_of(w['T']['s']['action'])[1:]))
        b = sum(1 for w in W if any(fn(nm(a)) for a in E.starts_of(w['b_act'])[1:]))
        if h + b >= 3:
            srows.append((name, '%.4f' % (h / len(W)), '%.4f' % (b / len(W)), len(W)))
            sp.append(close(h / len(W), b / len(W), 0.02))
    if sp:
        metric('moves', 'system', 'Supers and system moves', 'score', float('nan'), float('nan'), float(np.mean(sp)), len(W),
               'How often supers, Overdrive, Burst, throws, Crush Triggers, Counter Assaults and Astral Heats are used. '
               'The rows are the share of the test moments in which each one is used.', srows)

    # ===== Defence
    def used(w, fn, bot):
        acts = w['b_act'] if bot else w['T']['s']['action']
        return any(fn(nm(a)) for a in E.starts_of(acts)[1:])
    if len(by['hit']) >= 10:
        p = float(np.mean([used(w, BURST, False) for w in by['hit']])); b = float(np.mean([used(w, BURST, True) for w in by['hit']]))
        metric('defence', 'burst', 'Bursts when hit', 'rate', p, b, close(p, b, 0.10), len(by['hit']),
               'Being hit with a Burst ready: how often a Burst follows.')
    if len(by['guard']) >= 10:
        p = float(np.mean([used(w, CA, False) for w in by['guard']])); b = float(np.mean([used(w, CA, True) for w in by['guard']]))
        metric('defence', 'ca', 'Counter Assaults when blocking', 'rate', p, b, close(p, b, 0.10), len(by['guard']),
               'Blocking with 50 meter: how often a Counter Assault follows.')
    for kind, mid, title, help_ in (('defence', 'aftertaken', 'Damage taken after blocking', 'In the 4 seconds after starting to block.'),
                                    ('defence', 'afterdealt', 'Damage dealt after blocking', 'In the 4 seconds after starting to block: the counter-attack.')):
        ws = by[kind]
        if len(ws) < 10: continue
        h = 120
        if 'taken' in mid: p = np.mean([w['T']['s']['hp'][0] - w['T']['s']['hp'][min(h, w['n'] - 1)] for w in ws]); b = np.mean([w['b_shp'][0] - w['b_shp'][min(h, w['n'] - 1)] for w in ws])
        else: p = np.mean([w['T']['o']['hp'][0] - w['T']['o']['hp'][min(h, w['n'] - 1)] for w in ws]); b = np.mean([w['b_ohp'][0] - w['b_ohp'][min(h, w['n'] - 1)] for w in ws])
        metric('defence', mid, title, 'value', float(p), float(b), close(float(p), float(b), 300), len(ws), help_)

    # ===== Offence
    for kind, mid, title, help_ in (('pressure', 'pressure', 'Damage from pressure', 'In the 2 seconds after the opponent starts blocking.'),
                                    ('oki', 'oki', 'Damage on wake-up', 'In the 2 seconds after the opponent is knocked down.')):
        ws = by[kind]
        if len(ws) < 10: continue
        p = float(np.mean([w['T']['o']['hp'][0] - w['T']['o']['hp'][min(120, w['n'] - 1)] for w in ws]))
        b = float(np.mean([w['b_ohp'][0] - w['b_ohp'][min(120, w['n'] - 1)] for w in ws]))
        metric('offence', mid, title, 'value', p, b, close_high(p, b, 300), len(ws), help_ + ' Dealing more than the player scores 100 or more.')
        # life lost (a character that heals itself would otherwise show negative damage)
        tk_p = float(np.mean([max(0, int(w['T']['s']['hp'][0]) - int(w['T']['s']['hp'][:min(121, w['n'])].min())) for w in ws]))
        tk_b = float(np.mean([max(0, int(w['b_shp'][0]) - int(w['b_shp'][:min(121, w['n'])].min())) for w in ws]))
        metric('offence', mid + 'taken', title.replace('Damage from', 'Damage taken during').replace('Damage on', 'Damage taken on'), 'value',
               tk_p, tk_b, close_low(tk_p, tk_b, 300), len(ws), help_ + ' Damage the player took meanwhile: getting hit out of it. Taking less than the player scores 100 or more.')

    # ===== The things players noticed (the Ghost Bots development notes "Behaviour probes"), each in the category it is about
    notes(W, by, held, names, metric)

    # ===== The character's own lines (its puppet: replayai_eval.py PUPPETS)
    character_lines(bot, W, names, metric)

    # ===== Hard to tell apart
    X = []; y = []; kinds = []
    for w in W:
        T = w['T']; n = min(w['n'], 180)
        fb = clip_features([nm(a) for a in w['b_act'][:n]], list(w['b_in'][:n]), list(w['b_heat'][:n]), list(w['b_ohp'][:n]), list(w['b_shp'][:n]),
                           list(w['b_ox'][:n] - w['b_sx'][:n]), list(w['b_sy'][:n]))
        ft = clip_features([nm(a) for a in T['s']['action'][:n]], [int(v) & 0xFF for v in w['sin'][:n]], [int(v) for v in T['s']['heat'][:n]],
                           [int(v) for v in T['o']['hp'][:n]], [int(v) for v in T['s']['hp'][:n]],
                           [int(a) - int(b) for a, b in zip(T['o']['x'][:n], T['s']['x'][:n])], [int(v) for v in T['s']['y'][:n]])
        X += [fb, ft]; y += [1, 0]; kinds += [w['kind']] * 2
    if len(W) >= 50:
        cnt = collections.Counter(k for f in X for k in f)
        cols = [k for k, v in cnt.items() if v >= 15]
        M = np.array([[f.get(k, 0) for k in cols] for f in X], np.float64); yy = np.array(y, np.float64)
        Z = (M - M.mean(0)) / (M.std(0) + 1e-6)
        # Feel (2026-12-07, Kam: "no one will ever look at how inputs change"): the scored classifier sees only what shows
        # on screen (moves, spacing, life, meter, air); the controller-only clip measures (input changes, buttons held /
        # pressed, directions held) are left out. The classifier with them is kept as the info row 'tellall'.
        hidden = ('input changes', 'frames a button is held', 'button presses', 'shortest gap between presses')
        vis = [i for i, c in enumerate(cols) if c not in hidden and not c.startswith('frames holding ')]
        folds = (np.arange(len(yy)) // 2) % 5
        def cv(Zx):
            s_ = np.zeros(len(yy))
            for k in range(5):
                w_, b_ = logistic(Zx[folds != k], yy[folds != k]); s_[folds == k] = Zx[folds == k] @ w_ + b_
            return s_
        Zv = Z[:, vis]; sc = cv(Zv); sa = cv(Z)
        a = auc(sc, yy); kinds = np.array(kinds)
        tell = lambda a_: max(0.0, 100.0 * (1 - 2 * (a_ - 0.5)))
        w_, b_ = logistic(Zv, yy); order = [vis[i] for i in np.argsort(-np.abs(w_))[:10]]
        metric('feel', 'tell', 'Hard to tell apart from the player', 'score', float('nan'), float('nan'), tell(a), len(W),
               'A classifier is trained to tell 3-second clips of the bot from the player\'s own clips of the same moments, '
               'from what shows on screen (moves, spacing, life, meter, air). '
               '100 = it cannot (a coin flip); 0 = it always can. The rows are per kind of moment.',
               [(KIND_NAMES.get(k, k), '', '%.1f' % tell(auc(sc[kinds == k], yy[kinds == k])), int((kinds == k).sum()) // 2)
                for k in sorted(set(kinds)) if (kinds == k).sum() >= 40], 'num')
        metric('feel', 'giveaway', 'What gives the bot away', 'info', float('nan'), float('nan'), -1, len(W),
               'The on-screen clip measures that best tell the bot from the player, the player\'s average against the bot\'s.',
               [(cols[i], '%.2f' % M[yy == 0, i].mean(), '%.2f' % M[yy == 1, i].mean(), len(W)) for i in order], 'num')
        # tellall: the same classifier with the controller-only measures too (the scored Feel before 2026-12-07). Info only,
        # the value is in the player column.
        metric('feel', 'tellall', 'Hard to tell apart, inputs included (info)', 'info', tell(auc(sa, yy)), float('nan'), -1, len(W),
               'The same classifier also given the controller inputs (input changes, buttons held and pressed). Not scored.')

    # ===== write
    titles = {'combos': ('Combos', 'Drops, missed hits, damage, Overdrive and finishing rounds, against the player in the same situations. Dropping less than the player scores 100.'),
              'neutral': ('Neutral', 'Spacing and how busy the bot is when nobody has the advantage.'),
              'moves': ('Move choice', 'Which moves it uses and how often, supers and system moves included.'),
              'defence': ('Defence', 'Blocking, instant blocks, Bursts (to survive too), Counter Assaults, wake-up and projectiles: how it gets out of pressure.'),
              'offence': ('Offence', 'Pressure, wake-up and punishes: damage dealt and taken.'),
              'feel': ('Feels like the player', 'Whether its clips can be told apart from the player\'s.'),
              'character': ('Character', 'This character\'s own play: its puppet, its mechanics.')}
    lines = ['scorecard\t1']
    steam, char = os.path.basename(os.path.normpath(bot)).split('_')[:2]
    lines.append('meta\tdate\t%s' % datetime.date.today().isoformat())
    lines.append('meta\twindows\t%d' % len(W))
    lines.append('meta\treplays\t%d' % len(held))
    lines.append('meta\tmoments\t' + ','.join('%s:%d' % (k, len(v)) for k, v in by.items()))
    cat_scores = []; body = []
    def f(v): return '' if v != v else ('%.4f' % v if abs(v) < 10 else '%.1f' % v)
    for cid, ms in cats.items():
        scored = [min(100.0, m[6]) for m in ms if m[6] >= 0]
        cs = float(np.mean(scored)) if scored else -1
        if cs >= 0: cat_scores.append(cs)
        body.append('category\t%s\t%s\t%.1f\t%s' % (cid, titles[cid][0], cs, titles[cid][1]))
        for mid, title, kind, rowfmt, p, b, sc, n, help_ in ms:
            body.append('metric\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%.1f\t%d\t%s' % (cid, mid, title, kind, rowfmt, f(p), f(b), sc, n, help_))
    lines.append('overall\t%.1f' % float(np.mean(cat_scores)))
    lines += body
    lines += ['row\t%s\t%s\t%s\t%s\t%d' % r for r in out_rows]
    out = os.environ.get('SC_OUT') or os.path.join(bot, 'scorecard.txt')   # SC_OUT: score elsewhere (offline A/B)
    open(out, 'w', encoding='utf-8', newline='\n').write('\n'.join(lines) + '\n')
    print('overall %.1f | %s' % (float(np.mean(cat_scores)), ' | '.join(l.split('\t')[2] + ' ' + l.split('\t')[3] for l in body if l.startswith('category'))))
    for l in body:
        if l.startswith('metric'):
            q = l.split('\t'); print('  %-40s player %-8s bot %-8s score %5s n %s' % (q[3], q[6], q[7], q[8], q[9]))
    print('wrote', out)


if __name__ == '__main__':
    cmd, bot = sys.argv[1], sys.argv[2]
    if cmd == 'plan': plan(bot, sys.argv[3])
    else: score(bot, sys.argv[3:])
