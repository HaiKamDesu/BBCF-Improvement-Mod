"""Trains a replay bot's network (BBCF Improvement Mod, Replay AI).

    python replayai_train.py <bot folder> [--epochs 12] [--hidden 256] [--holdout N] [--base FILE]

Reads the bot's recordings (frames.bin, actions.txt), trains the plan-first recurrent network the
mod plays as a hybrid (src/Game/ReplayAi/BotNet.*), and writes model.bin into the bot folder.
The mod runs this itself (BotTrainer) with its own copy of Python; it needs numpy and torch.

Lines the mod reads from the output:
    PROGRESS <0..1> <text>      how far along it is
    GPUFAIL <text>              the graphics card failed its startup check: training on the processor
    DONE <text>                 model.bin is written
    ERROR <text>                it stopped; nothing was written
    RESUME <done> <epochs>      it carries on from its save point: <done> of <epochs> passes were trained before

Save points: after every pass over the replays the training state (network, optimiser, learning rate
schedule, half-precision scaler, random generators, pass) goes to <model file>.ckpt, so a training
that was closed or crashed carries on from its last finished pass instead of from nothing. It is only
used when everything the training depends on is unchanged (fingerprint()); the file is deleted once
the model is written.

--holdout N leaves out every N-th replay and reports how often the network is right on them
(for checking the trainer itself; a bot for playing is trained on everything).

Features and their scaling mirror BotNet.cpp: change both together.
"""
import hashlib, os, struct, sys, time, zlib
import numpy as np


def fail(text):
    print('ERROR ' + text, flush=True)
    sys.exit(1)


PROGRESS_NOTE = ''   # said after every progress text (set when the graphics card did not work)


def progress(fraction, text):
    print('PROGRESS %.4f %s%s' % (max(0.0, min(1.0, fraction)), text, PROGRESS_NOTE), flush=True)


args = sys.argv[1:]
if not args:
    fail('no bot folder given')
BOT = args[0]
EPOCHS, HIDDEN, HOLDOUT = 12, 256, 0
OPPONENT = -1     # --opponent C: only the replays against character C (experiments: a matchup's own network
                  # measured no better than the bot's one, Kakuy's Naoto vs Ragna 85.7 vs 86.0)
FOREIGN = False   # --foreign: also train on other players' recordings added to the bot (kForeignMark)
DECIDE = 1.0        # extra weight of the frames just before he starts a move (1 = none)
OUT = None          # where model.bin goes (default: the bot folder)
BASE = None         # a base model of the character (replayai_pool.py) to start from instead of from nothing
BASE_AUTO = None    # --base-auto DIR: DIR/<character>.bin is the base when the bot has fewer than BASE_BELOW replays
BASE_BELOW = 600    # --base-below N (2026-11-21, Xcal's Carl cut down: from the Carl base +1.8 at 100 replays, +1.7 at 300, 0 at 783)
AWR = 0.0           # --awr W: frames of his combos weighted by what the combo dealt (outcome-weighted cloning): x W for 2000+, down to x 1/W under 300
COMBO_W = 1.0       # --combo W: extra weight of the frames where his opponent is in hitstun (his combos' routes)
STRIDE = 0          # --stride N: frames between training windows (default WINDOW // 2: each frame twice per pass)
BATCH_ARG = 0       # --batch N (default 256)
LR_ARG = 0.0        # --lr X: peak learning rate (default 2e-3, 5e-4 from a base)
COMBOFEAT = '--combofeat' in sys.argv   # the game's combo state (recording version 6) as 6 more inputs: model version 5
# Model version 6 (default, 2026-11-20): every object slot a recording kept (8 a side, version 8 recordings) and what
# other characters' moves leave on each player (BotData::FrameVictim, version 7: curse, wind pull, poison, slow field,
# frozen, magnetism, objects on screen, script variables 51-58, raw gauges). --v4 trains the version 4 layout.
V6 = '--v4' not in sys.argv and not COMBOFEAT
MODEL_VER = 6 if V6 else (5 if COMBOFEAT else 4)
AMP = '--fp32' not in sys.argv   # half precision on the graphics card (tensor cores; --fp32 = full): 1.45x faster, same held-out accuracy (Vergil 72.3 vs 72.1%)
FUSED = '--unfused' not in sys.argv   # the two vocabulary-wide heads only on the frames that count (zero weight adds nothing): same loss, less work
CE16 = AMP and '--cefp32' not in sys.argv   # the big heads' cross-entropy on the half-precision logits (2026-11-20: training 321 -> 279 s, held-out 71.3 -> 71.5%)
GPU_DATA = '--cpudata' not in sys.argv   # every training frame on the graphics card once (ids int16, numbers fp16 = what the half-precision input layer reads)
HELD_ALSO = set()   # --heldalso 1,2: with --holdout N, the replays with index % N in this list are left out of training as well (a fold for self-play), but not tested on
SELF_W = 1.0        # --selfw W: weight of the bot's own kept self-play runs (replayai_selfplay.py, "<replay>@<round>.<frame>_s<seed>")
RECENCY = 0.0       # --recency D: a replay counts half as much for every D days it is older than his newest (0 = all equal)
for k in range(1, len(args) - 1):
    if args[k] == '--decide': DECIDE = float(args[k + 1])
    if args[k] == '--out': OUT = args[k + 1]
    if args[k] == '--base': BASE = args[k + 1]
    if args[k] == '--base-auto': BASE_AUTO = args[k + 1]
    if args[k] == '--base-below': BASE_BELOW = int(args[k + 1])
    if args[k] == '--epochs': EPOCHS = int(args[k + 1])
    if args[k] == '--hidden': HIDDEN = int(args[k + 1])
    if args[k] == '--holdout': HOLDOUT = int(args[k + 1])
    if args[k] == '--selfw': SELF_W = float(args[k + 1])
    if args[k] == '--foreign': FOREIGN = True
    if args[k] == '--opponent': OPPONENT = int(args[k + 1])
    if args[k] == '--recency': RECENCY = float(args[k + 1])
    if args[k] == '--stride': STRIDE = int(args[k + 1])
    if args[k] == '--combo': COMBO_W = float(args[k + 1])
    if args[k] == '--awr': AWR = float(args[k + 1])
    if args[k] == '--batch': BATCH_ARG = int(args[k + 1])
    if args[k] == '--lr': LR_ARG = float(args[k + 1])
    if args[k] == '--heldalso': HELD_ALSO = {int(x) for x in args[k + 1].split(',') if x}
WINDOW, BATCH = 128, 256
if BATCH_ARG: BATCH = BATCH_ARG

try:
    import torch, torch.nn as nn
except Exception as e:   # the training tools are not installed (or broken)
    fail('the training library could not be loaded: %s' % e)


def gpu_problem():
    """Why the graphics card cannot train (empty: it can). torch.cuda.is_available() only says a card
    and a driver are there; a torch build without kernels for the card (CUDA 12.4 on an RTX 50, brookie
    2026-12-25) still says True and fails at the first real op, ten seconds into the training. So run
    the kinds of op the network does - a matrix product, a two-layer GRU forward and backward, and the
    half-precision autocast the training uses - before choosing the card."""
    if not torch.cuda.is_available():
        # the graphics card build without a usable card or driver; the processor build says nothing
        return 'no usable NVIDIA graphics card or driver was found' if torch.version.cuda else ''
    try:
        if os.environ.get('BBCF_TRAINER_TEST_GPU_FAIL'):   # for testing this fallback only
            raise RuntimeError('CUDA error: forced by BBCF_TRAINER_TEST_GPU_FAIL')
        a = torch.randn(64, 64, device='cuda')
        (a @ a).sum().item()
        g = nn.GRU(32, 32, num_layers=2, batch_first=True).cuda()
        x = torch.randn(4, 16, 32, device='cuda', requires_grad=True)
        y, _ = g(x)
        y.sum().backward()
        with torch.autocast('cuda', dtype=torch.float16):
            y, _ = g(x)
            (y.float() @ a[:32, :32]).sum().item()
        torch.cuda.synchronize()
        del a, g, x, y
        torch.cuda.empty_cache()
        return ''
    except Exception as e:
        text = ' '.join(str(e).split('\n')[0].split()) or type(e).__name__
        try:
            name = torch.cuda.get_device_name(0)
        except Exception:
            name = 'the graphics card'
        return '%s: %s (torch %s)' % (name, text, torch.__version__)


# BBCF_TRAIN_ON_CPU: the mod decided before starting that this training runs on the processor (the player
# asked for it after a graphics card error, or the card is one the installed build cannot drive): the card
# is not touched at all, so a broken one cannot stop it.
ON_CPU = bool(os.environ.get('BBCF_TRAIN_ON_CPU'))
GPU_PROBLEM = '' if ON_CPU else gpu_problem()
DEV = 'cpu' if ON_CPU or GPU_PROBLEM or not torch.cuda.is_available() else 'cuda'
if ON_CPU:
    PROGRESS_NOTE = ' (on the processor)'
if GPU_PROBLEM:
    # the mod shows this line (BotTrainer: GPUFAIL) and the training carries on, slower
    print('GPUFAIL ' + GPU_PROBLEM, flush=True)
    PROGRESS_NOTE = ' (on the processor: the graphics card did not work)'
if DEV == 'cuda':
    torch.backends.cudnn.benchmark = True   # the window and batch sizes never change: let cuDNN pick its fastest kernels
if DEV == 'cpu':
    torch.set_num_threads(max(1, (os.cpu_count() or 2) - 1))
np.random.seed(0); torch.manual_seed(0)

# ---- the recordings (src/Game/ReplayAi/BotData.h) ------------------------------------------------
side_dt = np.dtype([('x', '<i4'), ('y', '<i4'), ('action', '<u4'), ('atime', '<i2'), ('hitstun', '<i2'),
                    ('blockstun', '<i2'), ('hitstop', '<i2'), ('hp', '<i4'), ('heat', '<i4'), ('barrier', '<i4'),
                    ('od', '<i4'), ('odtime', '<i2'), ('facing', 'u1'), ('flags', 'u1')])
frame_dt = np.dtype([('round', '<u2'), ('frame', '<u2'), ('sin', '<u2'), ('oin', '<u2'), ('s', side_dt), ('o', side_dt)])
helper_dt = np.dtype([('action', '<u4'), ('x', '<i2'), ('y', '<i2'), ('flags', 'u1')])
ext_dt = np.dtype([('timer', '<i2'), ('sc', 'u1'), ('oc', 'u1'), ('sh', helper_dt, 2), ('oh', helper_dt, 3)])
MECH = 42   # BotData::FrameMech: both characters' own mechanics, 21 values each
# BotData::FrameObj (version 5): each side's 4 tracked objects (puppets, summons, traps first)
obj_dt = np.dtype([('action', '<u4'), ('x', '<i2'), ('y', '<i2'), ('age', '<u2'), ('hp', 'u1'), ('flags', 'u1')])
objframe_dt = np.dtype([('so', obj_dt, 4), ('oo', obj_dt, 4)])
OBJ_SLOTS = 8 if V6 else 4   # slots per side the network reads
objframe8_dt = np.dtype([('so', obj_dt, 8), ('oo', obj_dt, 8)])
OBJ_NUM = 9 * 2 * OBJ_SLOTS   # numbers per object slot (obj_features) x slots of both sides
VICT = 40          # BotData::FrameVictim: 20 values a side
VICT_FIXED = 20    # victim_features: 10 numbers a side with a fixed scale
VICT_MM = 22       # values 8-18 of each side (script variables 51-58, raw gauges), scaled by their range like the mechanics
VICT_NUM = VICT_FIXED + VICT_MM if V6 else 0
VICTIMS = []       # per segment of load(), its FrameVictim values (zeros before version 7)
# BotData::FrameComboPacked (version 6): each side's combo as the game keeps it on the one being hit
combo_dt = np.dtype([('st', '<i2'), ('sp', '<i2'), ('sh', 'u1'), ('ot', '<i2'), ('op', '<i2'), ('oh', 'u1')])
assert combo_dt.itemsize == 10
COMBO_NUM = 6 if COMBOFEAT else 0
COMBOS = []   # per segment of load(), its FrameComboPacked frames (zeros before version 6)


def combo_features(c):
    """BotNet::Step (model version 5): the opponent's combo time, damage scaling and hits, then his own."""
    return np.stack([np.clip(c['ot'].astype(np.float32), 0, 600) / 300.0, np.clip(c['op'].astype(np.float32), 0, 100) / 100.0,
                     np.clip(c['oh'].astype(np.float32), 0, 40) / 20.0, np.clip(c['st'].astype(np.float32), 0, 600) / 300.0,
                     np.clip(c['sp'].astype(np.float32), 0, 100) / 100.0, np.clip(c['sh'].astype(np.float32), 0, 40) / 20.0], axis=1)
assert frame_dt.itemsize == 88 and ext_dt.itemsize == 49 and objframe_dt.itemsize == 96


def unpack_columns(raw, n, ver):
    """Version 4 recordings store each array by columns, every byte as the difference from the
    record before (BotData::PackColumns). Returns the plain records."""
    if ver < 4:
        return raw
    parts = []; o = 0   # joined once at the end: out += ... copied everything so far for every array
    for width in (88, 49, 84) + ((96,) if ver >= 5 else ()) + ((10,) if ver >= 6 else ()) + ((80,) if ver >= 7 else ()) + ((96,) if ver >= 8 else ()):
        a = np.frombuffer(raw[o:o + n * width], np.uint8).reshape(width, n)
        parts.append(np.cumsum(a, axis=1, dtype=np.uint8).T.tobytes()); o += n * width
    return b''.join(parts)


def load(path):
    """[(frames, ext or None, position in the file)], without the matches the player was away for."""
    try:
        d = open(path, 'rb').read()
    except OSError as e:
        fail('the bot has no recordings (%s)' % e)
    # The segments decompressed on several threads (zlib and numpy let go of the interpreter lock),
    # then taken in file order as before.
    heads = []; o = 0
    while o + 52 <= len(d):
        magic, ver, side, opp, n, cs, win = struct.unpack_from('<IHBBIIb', d, o)
        if magic != 0x53494142 or o + 52 + cs > len(d): break
        heads.append((o, ver, side, opp, n, cs)); o += 52 + cs
    from concurrent.futures import ThreadPoolExecutor
    with ThreadPoolExecutor(max_workers=min(8, os.cpu_count() or 4)) as pool:
        unpacked = list(pool.map(lambda h: unpack_columns(zlib.decompress(d[h[0] + 52:h[0] + 52 + h[5]]), h[4], h[1]), heads))
    out = []; index = 0
    for (o, ver, side, opp, n, cs), raw in zip(heads, unpacked):
        test_only = d[o + 51] == 1   # BotData::kTestOnlyMark: a test replay of a sub-sampled bot, never trained on
        test_only = test_only or (d[o + 51] == 2 and not FOREIGN)   # kForeignMark: another player's, only with --foreign
        test_only = test_only or (OPPONENT >= 0 and opp != OPPONENT)
        augmented = d[o + 51] == 3   # BotData::kAugmentMark: trained on, never held out, not counted as a replay
        o += 52 + cs   # past the segment, as the name below expects
        if test_only:
            index += 1
            continue
        fr = np.frombuffer(raw[:n * 88], dtype=frame_dt)
        ext = np.frombuffer(raw[n * 88:n * 137], dtype=ext_dt) if ver >= 2 else None
        mech = np.frombuffer(raw[n * 137:n * 137 + n * MECH * 2], dtype='<i2').reshape(n, MECH) if ver >= 3 else np.zeros((n, MECH), np.int16)
        obj = np.frombuffer(raw[n * 221:n * 317], dtype=objframe_dt) if ver >= 5 else np.zeros(n, objframe_dt)
        combo = np.frombuffer(raw[n * 317:n * 327], dtype=combo_dt) if ver >= 6 else np.zeros(n, combo_dt)
        victim = np.frombuffer(raw[n * 327:n * 407], dtype='<i2').reshape(n, VICT) if ver >= 7 else np.zeros((n, VICT), np.int16)
        if V6:
            o8 = np.zeros(n, objframe8_dt)
            o8['so'][:, :4] = obj['so']; o8['oo'][:, :4] = obj['oo']
            if ver >= 8:
                more = np.frombuffer(raw[n * 407:n * 503], dtype=objframe_dt)
                o8['so'][:, 4:] = more['so']; o8['oo'][:, 4:] = more['oo']
            obj = o8
        # As BotRuntime's LoadModel: nothing pressed and the same action for 15 seconds = away.
        same = (fr['s']['action'][1:] == fr['s']['action'][:-1]) & ((fr['sin'][1:] & 0xFF) == 5) & (fr['round'][1:] == fr['round'][:-1])
        brk = np.nonzero(~same)[0]
        longest = int(np.diff(np.concatenate([[-1], brk, [len(same)]])).max()) - 1 if len(same) else 0
        if longest <= 900 and n > WINDOW:
            out.append((fr, ext, -1 if augmented else index, mech, d[o - cs - 52 + 20:o - cs].split(b'\0')[0].decode('ascii', 'replace'), obj))
            COMBOS.append(combo)
            VICTIMS.append(victim)
        if not augmented:
            index += 1
    return out


t0 = time.time()
progress(0.0, 'reading the recordings')
segs = load(os.path.join(BOT, 'frames.bin'))
if len(segs) < 5:
    fail('too few replays to train on (%d)' % len(segs))
names = {}
try:
    for line in open(os.path.join(BOT, 'actions.txt'), encoding='utf-8', errors='replace'):
        h, n = line.rstrip('\n').split('\t'); names[int(h, 16)] = n
except OSError:
    pass

MIRROR = np.array([5, 3, 2, 1, 6, 5, 4, 9, 8, 7, 5, 5, 5, 5, 5, 5])
# What merely happens to the player is not a move he plans. (A Burst is: only what follows it is not.)
INVOLUNTARY = ('Hit', 'Guard', 'Down', 'Ukemi', 'Blow', 'Damage', 'Landing', 'LockReject', 'Stagger', 'Bound', 'Slide', 'Tech', 'Wall', 'BurstLoop', 'BurstEnd', 'OverDriveLoop', 'OverDriveEnd',
               'Lock', 'Kirimomi', 'Spin', 'Skeleton', 'Crash', 'Freeze', '_NEUTRAL')


def obj_features(fr, obj):
    """Per object slot (own 4, then the opponent's 4): there, place from each character, live
    hitbox, hurtbox, age, life. BotNet::Step builds the same numbers."""
    s, o = fr['s'], fr['o']
    sign = np.where(s['facing'] == 1, -1, 1)
    cols = []
    for side in ('so', 'oo'):
        for k in range(obj[side].shape[1]):
            ob = obj[side][:, k]
            p = (ob['action'] != 0).astype(np.float32)
            x = ob['x'].astype(np.int32); y = ob['y'].astype(np.int32)
            cols += [p,
                     p * np.clip((x - s['x'] // 100) * sign, -4000, 4000) / 2000.0, p * np.clip(y - s['y'] // 100, -4000, 4000) / 2000.0,
                     p * np.clip((x - o['x'] // 100) * sign, -4000, 4000) / 2000.0, p * np.clip(y - o['y'] // 100, -4000, 4000) / 2000.0,
                     p * ((ob['flags'] & 1) > 0), p * ((ob['flags'] & 2) > 0), p * np.minimum(ob['age'], 300) / 300.0, p * ob['hp'] / 255.0]
    return np.stack(cols, axis=1).astype(np.float32)


def victim_features(fr, v):
    """BotNet::Step (model version 6): per side, the player's then the opponent's, what other characters'
    moves left on him (BotData::FrameVictim), fixed scales; the pull's place is from that side's own player."""
    s, o = fr['s'], fr['o']
    sign = np.where(s['facing'] == 1, -1, 1)
    v = v.astype(np.float32)
    cols = []
    for side, p in ((0, s), (1, o)):
        b = side * 20
        pull = (v[:, b + 1] > 0).astype(np.float32)
        flags = v[:, b + 6].astype(np.int32)
        cols += [np.clip(v[:, b], 0, 960) / 960.0, np.clip(v[:, b + 1], 0, 120) / 60.0,
                 pull * np.clip((v[:, b + 2] - p['x'] // 100) * sign, -4000, 4000) / 2000.0,
                 pull * np.clip(v[:, b + 3] - p['y'] // 100, -4000, 4000) / 2000.0,
                 np.clip(v[:, b + 4], 0, 600) / 300.0, np.clip(v[:, b + 5], 0, 2000) / 1000.0,
                 (flags & 1) > 0, (flags & 2) > 0, (flags & 4) > 0, np.clip(v[:, b + 7], 0, 8) / 4.0]
    return np.stack(cols, axis=1).astype(np.float32)


VICT_MM_COLS = list(range(8, 19)) + list(range(28, 39))


def raw_features(fr, ext):
    """Everything per frame that does not need the action vocabulary."""
    s, o = fr['s'], fr['o']
    n = len(fr)
    sign = np.where(s['facing'] == 1, -1, 1)
    cont = np.ones(n, bool)
    cont[1:] = (fr['round'][1:] == fr['round'][:-1]) & (fr['frame'][1:] == fr['frame'][:-1] + 1)
    idx = np.arange(n)

    def since(a):   # frames since the action started (or the recording broke)
        start = ~cont
        start[1:] |= a[1:] != a[:-1]
        start[0] = True
        return idx - np.maximum.accumulate(np.where(start, idx, 0))

    act = s['action']
    change = np.zeros(n, bool); change[1:] = cont[1:] & (act[1:] != act[:-1])
    event = change | ~cont; event[0] = False
    ev = np.nonzero(event)[0]
    # the next frame after i where the action changes or the recording breaks
    pos = np.searchsorted(ev, idx, side='right')
    has = pos < len(ev)
    nxt_i = np.where(has, ev[np.minimum(pos, max(len(ev) - 1, 0))] if len(ev) else 0, 0)
    is_change = has & change[nxt_i]
    nxt_any = np.where(is_change, act[nxt_i], 0).astype(np.uint32)       # the next action, however far
    nxt30 = np.where(is_change & (nxt_i - idx <= 30), act[nxt_i], 0).astype(np.uint32)

    d = fr['sin'] & 0xF
    d = np.where((d == 0) | (d > 9), 5, d)
    d = np.where(s['facing'] == 1, MIRROR[d], d).astype(np.int64)
    b = ((fr['sin'] >> 4) & 0xF).astype(np.int64)

    z = np.zeros(n)
    thr = thr_dx = thr_dy = thr_live = z
    thr_a = np.zeros(n, np.uint32)
    if ext is not None:
        oh = ext['oh'][:, 0]
        thr = (oh['action'] != 0).astype(np.float64)
        thr_a = oh['action']
        thr_live = (oh['flags'] & 1).astype(np.float64)
        thr_dx = (oh['x'].astype(np.int32) - s['x'] // 100) * sign
        thr_dy = oh['y'].astype(np.int32) - s['y'] // 100
    ss = np.where(s['hitstun'] > 0, 1, np.where(s['blockstun'] > 0, 2, 0))
    os_ = np.where(o['hitstun'] > 0, 1, np.where(o['blockstun'] > 0, 2, 0))
    num = np.stack([
        np.clip(since(act), 0, 120) / 60.0, np.clip(since(o['action']), 0, 120) / 60.0,
        (o['x'] - s['x']) * sign / 400000.0, s['x'] * sign / 800000.0, s['y'] / 300000.0, o['y'] / 300000.0,
        ss == 1, ss == 2, os_ == 1, os_ == 2, s['y'] > 0, o['y'] > 0,
        s['hp'] / 11000.0, o['hp'] / 11000.0, (s['heat'] // 100) / 100.0, (o['heat'] // 100) / 100.0,
        s['od'] / 100000.0, o['od'] / 100000.0, s['barrier'] / 10000.0,
        np.clip(s['blockstun'].astype(np.int32), 0, 40) / 20.0, np.clip(o['blockstun'].astype(np.int32), 0, 40) / 20.0,
        np.clip(s['hitstun'].astype(np.int32), 0, 60) / 30.0, np.clip(o['hitstun'].astype(np.int32), 0, 60) / 30.0,
        thr, thr * np.clip(thr_dx, -4000, 4000) / 2000.0, thr * np.clip(thr_dy, -4000, 4000) / 2000.0, thr_live,
        (b & 1) > 0, (b & 2) > 0, (b & 4) > 0, (b & 8) > 0,
        (s['flags'] & 0x40) > 0, (o['flags'] & 0x40) > 0, (s['flags'] & 0x80) > 0,   # match point (own, opponent's), Astral Heat available
    ], axis=1).astype(np.float32)
    valid = np.ones(n, bool); valid[:-1] = cont[1:]; valid[-1] = False     # a next frame exists
    return dict(sa=act, oa=o['action'], ha=thr_a, nxt=nxt30, plan=nxt_any, dir=d - 1, nd=np.roll(d, -1) - 1, nb=np.roll(b, -1),
                num=num, valid=valid, cont=cont)


raw = []

def match_date(name):
    """The match date in the replay file's header (year, month, day at 0x20), from the replay cache
    or the database archive next to the bots (BotData::ReplayDate does the same); 0 = unknown."""
    root = os.path.dirname(os.path.dirname(os.path.abspath(BOT)))
    for p in (os.path.join(root, 'Cache', name), os.path.join(root, 'Archive', 'raw', name[:2], name)):
        try:
            with open(p, 'rb') as f:
                y, m, dd = struct.unpack_from('<III', f.read(0x2C), 0x20)
            if 2015 <= y < 2100 and 1 <= m <= 12 and 1 <= dd <= 31:
                return y * 10000 + m * 100 + dd
        except (OSError, struct.error):
            pass
    return 0


def days(ymd):
    return (ymd // 10000) * 365.25 + ((ymd // 100) % 100) * 30.44 + ymd % 100


seg_weight = [1.0] * len(segs)
if RECENCY > 0:
    dates = [match_date(name) for (_, _, _, _, name, _) in segs]
    known = [d for d in dates if d]
    if known:
        newest = days(max(known))
        # a replay of unknown date counts as new (as in BotRuntime's recency)
        seg_weight = [0.5 ** ((newest - days(d)) / RECENCY) if d else 1.0 for d in dates]
    print('recency: %d of %d replays dated, half weight every %g days, mean weight %.2f' % (
        len(known), len(segs), RECENCY, float(np.mean(seg_weight))), flush=True)
if SELF_W != 1.0:
    own = [k for k, (_, _, index, _, name, _) in enumerate(segs) if index < 0 and '_s' in name.split('@')[-1]]
    for k in own: seg_weight[k] *= SELF_W
    print('self-play runs: %d, weight x %g' % (len(own), SELF_W), flush=True)

for k, (fr, ext, index, mech, _, obj) in enumerate(segs):
    raw.append(raw_features(fr, ext))
    raw[-1]['mech'] = mech
    raw[-1]['objnum'] = obj_features(fr, obj) if not COMBOFEAT else np.concatenate([obj_features(fr, obj), combo_features(COMBOS[k])], axis=1)
    # held-out report only: frames where another character's move has left something on either player
    # (cursed, pulled, poisoned, slowed, frozen, magnetised), and frames with 5+ objects of one side out
    vk = VICTIMS[k]
    raw[-1]['vact'] = (vk[:, 6] != 0) | (vk[:, 26] != 0) | (vk[:, 1] > 0) | (vk[:, 21] > 0) | (vk[:, 4] > 0) | (vk[:, 24] > 0) | (vk[:, 0] > 0) | (vk[:, 20] > 0)
    raw[-1]['omany'] = (vk[:, 7] > 4) | (vk[:, 27] > 4)
    if V6:
        raw[-1]['vfix'] = victim_features(fr, VICTIMS[k])
        raw[-1]['vmm'] = VICTIMS[k][:, VICT_MM_COLS]
    raw[-1]['oa4'] = np.stack([obj['so'][:, 0]['action'], obj['so'][:, 1]['action'], obj['oo'][:, 0]['action'], obj['oo'][:, 1]['action']], axis=1)
    raw[-1]['age_w'] = seg_weight[k]
    raw[-1]['ocombo'] = fr['o']['hitstun'] > 0
    if AWR > 0:
        # each combo of his (opponent in hitstun, gaps up to 12 frames): its damage decides how much its frames teach
        ohs = fr['o']['hitstun'] > 0; ohp = fr['o']['hp'].astype(np.int64); w = np.ones(len(fr), np.float32); i = 0
        while i < len(fr):
            if ohs[i]:
                j = i; last = i
                while j < len(fr) and (ohs[j] or j - last <= 12):
                    if ohs[j]: last = j
                    j += 1
                dmg = (ohp[i - 1] if i > 0 else ohp[i]) - ohp[i:last + 1].min()
                w[max(0, i - 12):last + 1] = AWR if dmg >= 2000 else (1.0 if dmg >= 800 else (1.0 / AWR if dmg < 300 else 1.0))
                i = j
            else:
                i += 1
        raw[-1]['awr'] = w
    if k % 50 == 0:
        progress(0.04 * k / len(segs), 'reading the recordings')
held = [k for k, (_, _, index, _, _, _) in enumerate(segs) if HOLDOUT > 0 and index >= 0 and index % HOLDOUT == 0]
held_set = set(held)
fold = [k for k, (_, _, index, _, _, _) in enumerate(segs) if HOLDOUT > 0 and index >= 0 and index % HOLDOUT in HELD_ALSO]
held_set |= set(fold)
# Augmented windows ("<first 12 of the replay>@...") of a held-out replay are copies of the very
# combos the test plays: left out of training too (never tested on themselves).
held_names = {segs[k][4][:12] for k in held + fold}
leak = {k for k, (_, _, index, _, name, _) in enumerate(segs) if index < 0 and '@' in name and name.split('@')[0][:12] in held_names}
held_set |= leak
train_raw = [r for k, r in enumerate(raw) if k not in held_set]

# Starting from a base model: its moves, its scaling of the mechanics columns and its size are
# taken as they are, so its weights fit; a move of this player the base never saw counts as unknown.
base_auto_used = False
if BASE is None and BASE_AUTO:
    own = sum(1 for (_, _, index, _, _, _) in segs if index >= 0)   # his replays (augmented windows not counted)
    char = os.path.basename(os.path.normpath(BOT)).split('_')[1] if '_' in os.path.basename(os.path.normpath(BOT)) else ''
    candidate = os.path.join(BASE_AUTO, '%s.bin' % char)
    if char and own < BASE_BELOW and os.path.exists(candidate):
        BASE = candidate; base_auto_used = True
        print('starting from the character\'s base model (%d replays, under %d): %s' % (own, BASE_BELOW, candidate), flush=True)
base = None
if BASE:
    try:
        bd = open(BASE, 'rb').read()
        b_magic, b_ver, b_na, b_hid, b_num, b_nh = struct.unpack_from('<6I', bd, 0)
        if b_magic != 0x4E4E4242 or b_ver != MODEL_VER or b_num != 34 + MECH + OBJ_NUM + COMBO_NUM + VICT_NUM:
            raise ValueError('not a base model this trainer can start from')
        base = dict(hashes=[int(h) for h in np.frombuffer(bd, '<u4', b_nh, 24)],
                    low=np.frombuffer(bd, '<f4', MECH, 24 + 4 * b_nh).copy(), scale=np.frombuffer(bd, '<f4', MECH, 24 + 4 * b_nh + 4 * MECH).copy(),
                    weights=24 + 4 * b_nh + 8 * MECH + (8 * VICT_MM if V6 else 0), data=bd)
        if V6:
            base['vlow'] = np.frombuffer(bd, '<f4', VICT_MM, 24 + 4 * b_nh + 8 * MECH).copy()
            base['vscale'] = np.frombuffer(bd, '<f4', VICT_MM, 24 + 4 * b_nh + 8 * MECH + 4 * VICT_MM).copy()
        HIDDEN = b_hid
    except Exception as e:
        if not base_auto_used:
            fail('the base model could not be read: %s' % e)
        # a stale or foreign base never stops a build: the bot trains from nothing as before
        print('the base model could not be used (%s): training from nothing' % e, flush=True)
        base = None; BASE = None

# The mechanics columns as extra numeric inputs, each scaled to 0..1 over the range it has in the
# recordings (a column that never changes gets scale 0: not a mechanic of this matchup).
mech_low = np.min([r['mech'].min(0) for r in train_raw], axis=0).astype(np.float32)
mech_high = np.max([r['mech'].max(0) for r in train_raw], axis=0).astype(np.float32)
mech_scale = np.where(mech_high > mech_low, 1.0 / np.maximum(mech_high - mech_low, 1.0), 0.0).astype(np.float32)
if base:
    mech_low, mech_scale = base['low'], base['scale']
vic_low = np.zeros(VICT_MM, np.float32); vic_scale = np.zeros(VICT_MM, np.float32)
if V6:
    vic_low = np.min([r['vmm'].min(0) for r in train_raw], axis=0).astype(np.float32)
    vic_high = np.max([r['vmm'].max(0) for r in train_raw], axis=0).astype(np.float32)
    vic_scale = np.where(vic_high > vic_low, 1.0 / np.maximum(vic_high - vic_low, 1.0), 0.0).astype(np.float32)
    if base:
        vic_low, vic_scale = base['vlow'], base['vscale']
for r in raw:
    parts = [r['num'], (r['mech'].astype(np.float32) - mech_low) * mech_scale, r['objnum']]
    if V6:
        parts += [r['vfix'], (r['vmm'].astype(np.float32) - vic_low) * vic_scale]
        del r['vfix'], r['vmm']
    # kept in half precision (what the half-precision input layer reads): model version 6 has 262 numbers a
    # frame, and a 2,250-replay bot's 13.9 M frames took 13.6 GB as float32 (Jaogetsu's Nine, 2026-11-20)
    r['num'] = np.concatenate(parts, axis=1).astype(np.float16 if AMP else np.float32)
    del r['mech'], r['objnum']
if V6:
    print('model version 6: %d object slots a side, victim columns in use %d of %d (+%d fixed)' % (
        OBJ_SLOTS, int((vic_scale > 0).sum()), VICT_MM, VICT_FIXED), flush=True)
print('character mechanics in use: %d of %d columns' % (int((mech_scale > 0).sum()), MECH), flush=True)

# Action vocabulary: id 0 = none, the last id = an action never seen in training.
seen = np.unique(np.concatenate([np.concatenate([r['sa'], r['oa'], r['nxt'], r['ha'], r['oa4'].ravel()]) for r in train_raw]))
hashes = [0] + [int(h) for h in seen if int(h) != 0]
if base:
    unknown = len([h for h in hashes if h not in set(base['hashes'])])
    print('starting from the base model: %d of this player\'s %d moves are new to it' % (unknown, len(hashes) - 1), flush=True)
    hashes = base['hashes']
NA = len(hashes) + 1
lut_keys = np.array(sorted(hashes), dtype=np.uint32)
order = {h: i for i, h in enumerate(hashes)}
lut_vals = np.array([order[int(h)] for h in lut_keys])
voluntary = np.zeros(NA, bool)
for h, i in order.items():
    name = names.get(h, '')
    # Only the game's common states can be involuntary: a move's own name may contain the same words (NmlAtkGuardCrush).
    voluntary[i] = h != 0 and not (name == '_NEUTRAL' or (name.startswith('CmnAct') and any(key in name for key in INVOLUNTARY)))


def ids(a):
    pos = np.clip(np.searchsorted(lut_keys, a), 0, len(lut_keys) - 1)
    return np.where(lut_keys[pos] == a, lut_vals[pos], NA - 1).astype(np.int64)


def tensors(r):
    plan = ids(r['plan'])
    sa = ids(r['sa'])
    # the 12 frames before one of his own moves starts: where the decisions are
    change = np.zeros(len(sa), bool); change[1:] = (sa[1:] != sa[:-1]) & voluntary[sa[1:]]
    soon = np.convolve(change.astype(np.float32), np.ones(13, np.float32))[12:][:len(sa)] > 0
    return dict(weight=(np.where(soon, DECIDE, 1.0) * np.where(r['ocombo'], COMBO_W, 1.0) * r.get('awr', 1.0) * r.get('age_w', 1.0)).astype(np.float32),
                sa=sa, oa=ids(r['oa']), ha=np.concatenate([ids(r['ha'])[:, None], np.where(r['oa4'] != 0, ids(r['oa4']), 0)], axis=1),
                nxt=ids(r['nxt']), plan=np.where(voluntary[plan], plan, 0),
                dir=r['dir'], nd=r['nd'], nb=r['nb'], num=r['num'], valid=r['valid'], cont=r['cont'], vact=r['vact'], omany=r['omany'])


# (with progress: on a big bot this takes as long as reading did)
train_segs = []
for k, r in enumerate(raw):
    if k not in held_set:
        train_segs.append(tensors(r))
    if k % 20 == 0:
        progress(0.04 + 0.01 * k / len(raw), 'preparing the recordings')
test_segs = [tensors(raw[k]) for k in held]
del raw, train_raw
NUM = train_segs[0]['num'].shape[1]


def rounds(seg):
    starts = np.nonzero(~seg['cont'])[0].tolist()
    if not starts or starts[0] != 0: starts = [0] + starts
    return list(zip(starts, starts[1:] + [len(seg['cont'])]))


class Net(nn.Module):
    def __init__(self):
        super().__init__()
        self.ea = nn.Embedding(NA, 48); self.eo = nn.Embedding(NA, 48); self.eh = nn.Embedding(NA, 16); self.ed = nn.Embedding(9, 8)
        self.inp = nn.Sequential(nn.Linear(48 + 48 + 16 * 5 + 8 + NUM, HIDDEN), nn.ReLU())
        self.gru = nn.GRU(HIDDEN, HIDDEN, num_layers=2, batch_first=True)
        self.h_act = nn.Linear(HIDDEN, NA)           # the action that starts within 30 frames: training signal only
        self.h_plan = nn.Linear(HIDDEN, NA)          # the plan: the next move of his own choosing
        self.ep = nn.Embedding(NA, 16)
        self.h_dir = nn.Linear(HIDDEN + 16, 9)
        self.h_btn = nn.Linear(HIDDEN + 16 + 9, 16)  # buttons given the plan and the direction

    def trunk(self, sa, oa, ha, d, num):
        # ha: (batch, time, 5) = the opponent's nearest helper, then own objects 0-1 and the opponent's 0-1
        x = self.inp(torch.cat([self.ea(sa), self.eo(oa), self.eh(ha).flatten(-2), self.ed(d), num], -1))
        return self.gru(x)[0]

    def forward(self, sa, oa, ha, d, num, nd=None, plan=None):
        y = self.trunk(sa, oa, ha, d, num)
        lplan = self.h_plan(y)
        yp = torch.cat([y, self.ep(plan if plan is not None else lplan.argmax(-1))], -1)
        ldir = self.h_dir(yp)
        given = nn.functional.one_hot(nd if nd is not None else ldir.argmax(-1), 9).float()
        return self.h_act(y), lplan, ldir, self.h_btn(torch.cat([yp, given], -1))


net = Net().to(DEV)
PEAK = 2e-3
if base:
    # the base's weights, in the order a model file has them (the 30-frame head is not in the file: it starts fresh)
    sd0 = net.state_dict(); o = base['weights']
    for k in ('ea.weight', 'eo.weight', 'eh.weight', 'ed.weight', 'inp.0.weight', 'inp.0.bias',
              'gru.weight_ih_l0', 'gru.weight_hh_l0', 'gru.bias_ih_l0', 'gru.bias_hh_l0',
              'gru.weight_ih_l1', 'gru.weight_hh_l1', 'gru.bias_ih_l1', 'gru.bias_hh_l1',
              'h_plan.weight', 'h_plan.bias', 'ep.weight', 'h_dir.weight', 'h_dir.bias', 'h_btn.weight', 'h_btn.bias'):
        n_w = sd0[k].numel()
        sd0[k] = torch.from_numpy(np.frombuffer(base['data'], '<f4', n_w, o).copy()).reshape(sd0[k].shape); o += 4 * n_w
    if o != len(base['data']):
        fail('the base model does not fit this trainer (%d of %d bytes used)' % (o, len(base['data'])))
    net.load_state_dict(sd0)
    PEAK = 5e-4   # gentler: the player's own games adjust the base, they do not overwrite it
if LR_ARG: PEAK = LR_ARG
# fused: one kernel for the whole update, and GradScaler skips its own sync on it (2026-11-20)
opt = torch.optim.AdamW(net.parameters(), lr=PEAK, weight_decay=1e-4, fused=DEV == 'cuda')
windows = [(si, s) for si, seg in enumerate(train_segs) for a, b in rounds(seg) for s in range(a, b - WINDOW, STRIDE or WINDOW // 2)]
per_epoch = len(windows) // BATCH
if per_epoch < 1:
    fail('too little recorded fighting to train on')
steps = EPOCHS * per_epoch
sched = torch.optim.lr_scheduler.OneCycleLR(opt, max_lr=PEAK, total_steps=steps)
print('replays %d (%d held out), frames %d, actions %d, parameters %.2f M, windows %d, device %s' % (
    len(train_segs), len(test_segs), sum(len(s['sa']) for s in train_segs), NA,
    sum(p.numel() for p in net.parameters()) / 1e6, len(windows), DEV), flush=True)


class GpuFrames:
    """Every training frame on the graphics card, the windows cut out of it with one gather a batch."""
    KEYS = ('sa', 'oa', 'ha', 'plan', 'dir', 'nd', 'nb', 'nxt')

    def __init__(self, segs, windows):
        lens = [len(sg['sa']) for sg in segs]
        base = np.concatenate([[0], np.cumsum(lens)[:-1]]).astype(np.int64)
        self.t = {}
        for k in self.KEYS:
            self.t[k] = torch.from_numpy(np.concatenate([sg[k] for sg in segs]).astype(np.int16)).to(DEV)
        # filled a segment at a time: one array of every frame first would double the memory it takes
        self.t['num'] = torch.empty((int(sum(lens)), segs[0]['num'].shape[1]), dtype=torch.float16 if AMP else torch.float32, device=DEV)
        for sg, b0 in zip(segs, base):
            self.t['num'][int(b0):int(b0) + len(sg['num'])] = torch.from_numpy(np.ascontiguousarray(sg['num'])).to(DEV)
        self.t['weight'] = torch.from_numpy(np.concatenate([sg['weight'] for sg in segs])).to(DEV)
        # valid[i] is already "the next frame continues this one" (raw_features), the window's mask as batch_of builds it
        self.t['valid'] = torch.from_numpy(np.concatenate([sg['valid'] for sg in segs])).to(DEV)
        self.start = np.array([base[si] + st for si, st in windows], np.int64)
        self.jitter = np.array([st + WINDOW + WINDOW // 2 < lens[si] for si, st in windows])
        self.ar = torch.arange(WINDOW, device=DEV)

    def batch(self, pick):
        st = self.start[pick] + np.where(self.jitter[pick], np.random.randint(0, WINDOW // 2, len(pick)), 0)
        idx = torch.from_numpy(st).to(DEV)[:, None] + self.ar
        out = {k: self.t[k][idx].long() for k in self.KEYS}
        out['num'] = self.t['num'][idx]
        out['weight'] = self.t['weight'][idx]
        out['valid'] = self.t['valid'][idx]
        return out


def batch_of(items):
    offs = [(si, s + (np.random.randint(0, WINDOW // 2) if s + WINDOW + WINDOW // 2 < len(train_segs[si]['sa']) else 0)) for si, s in items]
    out = {k: torch.from_numpy(np.stack([train_segs[si][k][s:s + WINDOW] for si, s in offs])).to(DEV)
           for k in ('sa', 'oa', 'ha', 'plan', 'dir', 'nd', 'nb', 'nxt', 'num', 'weight')}
    out['valid'] = torch.from_numpy(np.stack([
        train_segs[si]['valid'][s:s + WINDOW] & train_segs[si]['cont'][s + 1:s + WINDOW + 1] if s + WINDOW < len(train_segs[si]['sa'])
        else train_segs[si]['valid'][s:s + WINDOW] for si, s in offs])).to(DEV)
    return out


ce = nn.CrossEntropyLoss(reduction='none')
AMP = AMP and DEV == 'cuda'
FUSED = FUSED and DEV == 'cuda'
def fits_on_card(segs):
    """every training frame on the card, with room left for the network and a batch (1.5 GB)"""
    frames = sum(len(sg['sa']) for sg in segs)
    need = frames * (segs[0]['num'].shape[1] * (2 if AMP else 4) + 2 * (7 + segs[0]['ha'].shape[1]) + 4 + 1)
    free, _ = torch.cuda.mem_get_info()
    ok = need + (1536 << 20) < free
    if not ok:
        print('training frames %.1f GB, the card has %.1f GB free: batches from memory instead' % (need / 2**30, free / 2**30), flush=True)
    return ok


gpu = GpuFrames(train_segs, windows) if GPU_DATA and DEV == 'cuda' and fits_on_card(train_segs) else None
order = np.arange(len(windows))
scaler = torch.amp.GradScaler('cuda', enabled=AMP)


# ---- save points (2026-12-28) --------------------------------------------------------------------
# The result of a resumed training is as good as one that ran through, not bit for bit the same: a
# training on the graphics card never is (half precision, atomic gradient sums, the batch path picked
# by the card's free memory), and the one that ran through would not be either.
CKPT = (OUT or os.path.join(BOT, 'model.bin')) + '.ckpt'
CKPT_VER = 1


def fingerprint():
    """Everything the training depends on: this script, its options, the recordings and base model it read,
    and what it made of them (replays, frames, moves, scaling, windows, passes, device)."""
    h = hashlib.sha1()
    def add(x):
        h.update(repr(x).encode('utf-8')); h.update(b'\0')
    try:
        h.update(open(os.path.abspath(__file__), 'rb').read())
    except OSError:
        add('no script')
    add(CKPT_VER); add([a for a in args[1:]])
    for path in [os.path.join(BOT, 'frames.bin'), os.path.join(BOT, 'actions.txt')] + ([BASE] if BASE else []):
        try:
            st = os.stat(path); add((os.path.basename(path), st.st_size, st.st_mtime_ns))
        except OSError:
            add((os.path.basename(path), None))
    add((MODEL_VER, NA, NUM, HIDDEN, BATCH, WINDOW, STRIDE, EPOCHS, per_epoch, steps, len(windows), PEAK, DEV, AMP, FUSED, CE16))
    add([len(sg['sa']) for sg in train_segs]); add([len(sg['sa']) for sg in test_segs])
    for a in (np.array(hashes, np.uint32), mech_low, mech_scale, vic_low, vic_scale):
        h.update(np.ascontiguousarray(a).tobytes())
    return h.hexdigest()


def drop_checkpoint():
    for p in (CKPT, CKPT + '.tmp'):
        try:
            os.remove(p)
        except OSError:
            pass


def save_checkpoint(done, losses, train_s):
    t = time.time()
    state = dict(ver=CKPT_VER, fp=FP, done=done, epochs=EPOCHS, step=step, losses=losses, train_s=train_s,
                 net=net.state_dict(), opt=opt.state_dict(), sched=sched.state_dict(), scaler=scaler.state_dict(),
                 order=order, np_rng=np.random.get_state(), torch_rng=torch.get_rng_state(),
                 cuda_rng=torch.cuda.get_rng_state_all() if DEV == 'cuda' else None)
    try:
        torch.save(state, CKPT + '.tmp')
        os.replace(CKPT + '.tmp', CKPT)   # a save cut short leaves the previous save point whole
        print('save point: pass %d of %d (%.1f MB, %.2f s)' % (done, EPOCHS, os.path.getsize(CKPT) / 2**20, time.time() - t), flush=True)
    except Exception as e:   # a save point that cannot be written never stops the training
        print('save point not written: %s' % e, flush=True)


FP = fingerprint()
start_ep = 0; step = 0; losses = []; train_before = 0.0
if os.path.exists(CKPT):
    why = ''
    try:
        st = torch.load(CKPT, map_location=DEV, weights_only=False)
        if st.get('ver') != CKPT_VER or st.get('fp') != FP:
            why = 'its replays, settings or trainer changed'
        elif not (0 < st['done'] < EPOCHS):
            why = 'it is not part way'
        else:
            net.load_state_dict(st['net']); opt.load_state_dict(st['opt']); sched.load_state_dict(st['sched'])
            scaler.load_state_dict(st['scaler'])
            order = st['order']; np.random.set_state(st['np_rng']); torch.set_rng_state(st['torch_rng'].cpu())
            if DEV == 'cuda' and st.get('cuda_rng') is not None:
                torch.cuda.set_rng_state_all([r.cpu() for r in st['cuda_rng']])
            start_ep, step, losses, train_before = st['done'], st['step'], list(st['losses']), float(st['train_s'])
    except Exception as e:
        why = 'it could not be read (%s)' % e
    if why:
        print('save point not used, %s: training from the start' % why, flush=True)
        drop_checkpoint()
    else:
        print('RESUME %d %d' % (start_ep, EPOCHS), flush=True)
        print('resuming from the save point: %d of %d passes done, losses %s' % (
            start_ep, EPOCHS, ' '.join('%.3f' % x for x in losses)), flush=True)
elif os.path.exists(CKPT + '.tmp'):
    drop_checkpoint()   # a save cut short with nothing before it
# BBCF_TRAINER_TEST_CUDA_ERROR=kernel|oom|other: a CUDA failure a few steps into training, worded as PyTorch
# words it (exception line, then its generic footer), for testing what the mod tells the player.
TEST_CUDA_ERROR = os.environ.get('BBCF_TRAINER_TEST_CUDA_ERROR', '')
def raise_test_cuda_error():
    footer = ('\nCUDA kernel errors might be asynchronously reported at some other API call, so the stacktrace below might be incorrect.'
              '\nFor debugging consider passing CUDA_LAUNCH_BLOCKING=1\nCompile with `TORCH_USE_CUDA_DSA` to enable device-side assertions.\n')
    if TEST_CUDA_ERROR == 'oom':
        raise torch.OutOfMemoryError('CUDA out of memory. Tried to allocate 512.00 MiB. GPU 0 has a total capacity of 8.00 GiB of which 120.00 MiB is free.')
    if TEST_CUDA_ERROR == 'kernel':
        raise RuntimeError('CUDA error: no kernel image is available for execution on the device' + footer)
    raise RuntimeError('CUDA error: an illegal memory access was encountered' + footer)
step0 = step; t_train = time.time()
for ep in range(start_ep, EPOCHS):
    np.random.shuffle(order); net.train(); tot = 0.0
    for k in range(0, len(windows) - BATCH + 1, BATCH):
        bt = gpu.batch(order[k:k + BATCH]) if gpu else batch_of([windows[i] for i in order[k:k + BATCH]])
        m = bt['valid'].float()
        m[:, :16] = 0          # no fight to look back on yet in the first frames of a window
        m = m * bt['weight']
        if FUSED:
            with torch.autocast('cuda', dtype=torch.float16, enabled=AMP):
                y = net.trunk(bt['sa'], bt['oa'], bt['ha'], bt['dir'], bt['num'])
                yp = torch.cat([y, net.ep(bt['plan'])], -1)
                ld = net.h_dir(yp)
                lb = net.h_btn(torch.cat([yp, nn.functional.one_hot(bt['nd'], 9).to(yp.dtype)], -1))
            # The big heads skip a window's first 16 frames (weight 0 there); every other frame has a
            # weight above 0 except round ends, which add 0. A fixed slice instead of the frames with
            # weight > 0 (torch.nonzero): same loss, no wait for the GPU to count them (2026-11-20).
            mf = m.flatten(); mr = m[:, 16:].flatten()
            yr = y[:, 16:].flatten(0, 1)
            with torch.autocast('cuda', dtype=torch.float16, enabled=AMP):
                la, lp = net.h_act(yr), net.h_plan(yr)
            if CE16:
                big = ce(la, bt['nxt'][:, 16:].flatten()).float() + ce(lp, bt['plan'][:, 16:].flatten()).float()
            else:
                big = ce(la.float(), bt['nxt'][:, 16:].flatten()) + ce(lp.float(), bt['plan'][:, 16:].flatten())
            loss = ((big * mr).sum() + ((ce(ld.float().flatten(0, 1), bt['nd'].flatten()) + ce(lb.float().flatten(0, 1), bt['nb'].flatten())) * mf).sum()) / m.sum()
        else:
            with torch.autocast('cuda', dtype=torch.float16, enabled=AMP):
                la, lp, ld, lb = net(bt['sa'], bt['oa'], bt['ha'], bt['dir'], bt['num'], nd=bt['nd'], plan=bt['plan'])
            la, lp, ld, lb = la.float(), lp.float(), ld.float(), lb.float()
            loss = ((ce(la.flatten(0, 1), bt['nxt'].flatten()) + ce(lp.flatten(0, 1), bt['plan'].flatten()) +
                     ce(ld.flatten(0, 1), bt['nd'].flatten()) + ce(lb.flatten(0, 1), bt['nb'].flatten())) * m.flatten()).sum() / m.sum()
        opt.zero_grad(); scaler.scale(loss).backward(); scaler.unscale_(opt); nn.utils.clip_grad_norm_(net.parameters(), 1.0)
        scaler.step(opt); scaler.update(); sched.step()
        tot += loss.detach(); step += 1   # (no .item() a step: it waits for the GPU)
        if TEST_CUDA_ERROR and DEV == 'cuda' and step - step0 == 5:
            raise_test_cuda_error()
        if step % 10 == 0 or step == steps:
            left = (time.time() - t_train) / max(step - step0, 1) * (steps - step)
            progress(0.05 + 0.94 * step / steps, 'training, pass %d of %d (about %d min left)' % (ep + 1, EPOCHS, int(left / 60) + 1))
    losses.append(float(tot) / per_epoch)
    print('epoch %d: loss %.3f' % (ep + 1, losses[-1]), flush=True)
    if ep + 1 < EPOCHS:
        save_checkpoint(ep + 1, losses, train_before + time.time() - t_train)
print('timing: reading and preparing %.0f s, training %.0f s (%s, batch %d, stride %d, %d steps%s%s%s)' % (
    t_train - t0, time.time() - t_train, 'half precision' if AMP else 'full precision', BATCH, STRIDE or WINDOW // 2, steps,
    ', heads on counted frames' if FUSED else '', ', frames on the card' if gpu else '',
    ', resumed at pass %d (%.0f s trained before)' % (start_ep + 1, train_before) if start_ep else ''), flush=True)

# ---- model.bin (BotNet::Load, version 4) ---------------------------------------------------------
sd = {k: v.detach().cpu().numpy().astype('<f4') for k, v in net.state_dict().items()}
path = OUT or os.path.join(BOT, 'model.bin')
with open(path + '.tmp', 'wb') as f:
    f.write(struct.pack('<6I', 0x4E4E4242, MODEL_VER, NA, HIDDEN, NUM, len(hashes)))
    f.write(np.array(hashes, dtype='<u4').tobytes())
    f.write(mech_low.astype('<f4').tobytes()); f.write(mech_scale.astype('<f4').tobytes())
    if V6:
        f.write(vic_low.astype('<f4').tobytes()); f.write(vic_scale.astype('<f4').tobytes())
    for k in ('ea.weight', 'eo.weight', 'eh.weight', 'ed.weight', 'inp.0.weight', 'inp.0.bias',
              'gru.weight_ih_l0', 'gru.weight_hh_l0', 'gru.bias_ih_l0', 'gru.bias_hh_l0',
              'gru.weight_ih_l1', 'gru.weight_hh_l1', 'gru.bias_ih_l1', 'gru.bias_hh_l1',
              'h_plan.weight', 'h_plan.bias', 'ep.weight', 'h_dir.weight', 'h_dir.bias', 'h_btn.weight', 'h_btn.bias'):
        f.write(sd[k].tobytes())
os.replace(path + '.tmp', path)
drop_checkpoint()   # the model is written: the step is done

if test_segs:
    net.eval(); right_act = right_in = count = 0
    sub = {'vact': [0, 0, 0], 'omany': [0, 0, 0]}   # right action, right input, frames
    with torch.no_grad():
        for seg in test_segs:
            for a, b in rounds(seg):
                T = lambda k: (lambda t: t.float() if k == 'num' else t)(torch.from_numpy(seg[k][a:b]).unsqueeze(0).to(DEV))
                la, lp, ld, lb = net(T('sa'), T('oa'), T('ha'), T('dir'), T('num'))
                v = seg['valid'][a:b]
                pa = la[0].argmax(-1).cpu().numpy(); pd = ld[0].argmax(-1).cpu().numpy(); pb = lb[0].argmax(-1).cpu().numpy()
                right_act += (pa[v] == seg['nxt'][a:b][v]).sum()
                ra = pa == seg['nxt'][a:b]; ri = (pd == seg['nd'][a:b]) & (pb == seg['nb'][a:b])
                right_in += ri[v].sum()
                count += v.sum()
                for key in sub:
                    m = v & seg[key][a:b]
                    sub[key][0] += ra[m].sum(); sub[key][1] += ri[m].sum(); sub[key][2] += m.sum()
    print('held-out frames %d: next action right %.1f%% | next input exactly right %.1f%%' % (
        count, 100.0 * right_act / max(count, 1), 100.0 * right_in / max(count, 1)), flush=True)
    for key, label in (('vact', 'with a victim state'), ('omany', 'with 5+ objects of a side')):
        a_, i_, n_ = sub[key]
        print('held-out frames %s %d: next action right %.1f%% | next input exactly right %.1f%%' % (
            label, n_, 100.0 * a_ / max(n_, 1), 100.0 * i_ / max(n_, 1)), flush=True)

print('DONE trained on %d replays in %d min (%s)' % (len(train_segs), int((time.time() - t0) / 60) + 1, 'graphics card' if DEV == 'cuda' else 'processor'), flush=True)
