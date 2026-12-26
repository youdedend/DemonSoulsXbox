"""Print the lines of two lifted functions that differ (zip by line), optionally only lines matching a regex.
fdiff.py US_PORT FUNC TARGET_PORT FUNC [regex]"""
import os, re, sys
FDEF = re.compile(r'^void (func_[0-9A-F]{8})\(ppu_context\* ctx\) \{')
def body(port, name):
    rec = os.path.join(port, 'recompiled')
    for f in sorted(os.listdir(rec)):
        if not f.endswith('.cpp'): continue
        lines = open(os.path.join(rec, f), encoding='utf-8', errors='replace').read().split('\n')
        for i, l in enumerate(lines):
            m = FDEF.match(l)
            if m and m.group(1) == name:
                j = i + 1
                while j < len(lines) and not FDEF.match(lines[j]): j += 1
                return lines[i:j]
a = body(sys.argv[1], sys.argv[2]); b = body(sys.argv[3], sys.argv[4])
rx = re.compile(sys.argv[5]) if len(sys.argv) > 5 else None
print(len(a), len(b))
for i, (x, y) in enumerate(zip(a, b)):
    if x != y and (rx is None or rx.search(x) or rx.search(y)):
        print(f'{i:5} US {x.strip()}\n      TG {y.strip()}')
