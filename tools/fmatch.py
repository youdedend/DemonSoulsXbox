"""Find the target-lift counterpart of US functions by their lifted C text.

    fmatch.py <US port (unpatched)> <target port (unpatched)> <map.json> func_XXXXXXXX ... [-o out.json]

Every number and every func_/loc_ name is blanked, so code that only moved (different addresses, TOC offsets,
struct offsets) compares equal. Exact normalized bodies win ('exact'); otherwise the target functions near the
address the map predicts (from the closest mappable neighbours) are scored by line-multiset similarity.
"""
import json, os, re, sys, collections
sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), 'tools'))
import us2eu_map  # noqa: E402

FDEF = re.compile(r'^void (func_[0-9A-F]{8})\(ppu_context\* ctx\) \{')
NUM = re.compile(r'\b(?:func_|loc_)[0-9A-F]{8}\b|\b0x[0-9A-Fa-f]+\b|\b\d+\b')


def bodies(port):
    out = {}
    rec = os.path.join(port, 'recompiled')
    for f in sorted(os.listdir(rec)):
        if not f.endswith('.cpp'):
            continue
        lines = open(os.path.join(rec, f), encoding='utf-8', errors='replace').read().split('\n')
        defs = [(i, m.group(1)) for i, l in enumerate(lines) for m in [FDEF.match(l)] if m]
        for k, (i, name) in enumerate(defs):
            end = defs[k + 1][0] if k + 1 < len(defs) else len(lines)
            out[name] = (f, [NUM.sub('N', l.strip()) for l in lines[i + 1:end] if l.strip()])
    return out


def sim(a, b):
    ca, cb = collections.Counter(a), collections.Counter(b)
    inter = sum((ca & cb).values())
    return 2 * inter / (len(a) + len(b)) if a or b else 1.0


def predict(amap, addr):
    for d in range(0, 0x40000, 4):
        for a in (addr - d, addr + d):
            try:
                return amap.tr(a) - a + addr
            except (KeyError, ValueError):
                pass
    return None


def main():
    us_port, tg_port, mapf = sys.argv[1:4]
    names = [a for a in sys.argv[4:] if a.startswith('func_')]
    out = sys.argv[sys.argv.index('-o') + 1] if '-o' in sys.argv else None
    amap = us2eu_map.load(mapf)
    U, T = bodies(us_port), bodies(tg_port)
    by_body = collections.defaultdict(list)
    for n, (_, b) in T.items():
        by_body['\n'.join(b)].append(n)
    taddrs = sorted(int(n[5:], 16) for n in T)
    res = {}
    for name in names:
        if name not in U:
            res[name] = {'kind': 'missing-in-us'}; continue
        ua = int(name[5:], 16)
        ub = U[name][1]
        guess = predict(amap, ua)
        exact = by_body.get('\n'.join(ub), [])
        if exact:
            best = min(exact, key=lambda n: abs(int(n[5:], 16) - (guess or ua)))
            res[name] = {'kind': 'exact' if len(exact) == 1 else f'exact-{len(exact)}', 'target': best,
                         'score': 1.0, 'guess': f'{guess:08X}' if guess else None}
            continue
        cands = [a for a in taddrs if guess is not None and abs(a - guess) < 0x60000]
        scored = sorted(((sim(ub, T['func_%08X' % a][1]), 'func_%08X' % a) for a in cands), reverse=True)[:3]
        res[name] = {'kind': 'fuzzy', 'target': scored[0][1] if scored else None,
                     'score': round(scored[0][0], 3) if scored else 0,
                     'runner_up': [(round(s, 3), n) for s, n in scored[1:]], 'guess': f'{guess:08X}' if guess else None,
                     'us_lines': len(ub)}
    for k, v in res.items():
        print(k, v)
    if out:
        json.dump(res, open(out, 'w'), indent=1)


if __name__ == '__main__':
    main()
