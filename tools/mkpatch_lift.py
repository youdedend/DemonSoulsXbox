"""Write a lifted-code patch as the unified diff of an unpatched lift and its edited copy (recompiled/ and spu/),
line endings normalised to LF (the setup applies patches to LF files).
    mkpatch.py <unpatched port> <edited port> <out.patch> [header line]"""
import difflib, os, sys
base, edit, out = sys.argv[1:4]
header = sys.argv[4] if len(sys.argv) > 4 else None
def lines(p):
    if not os.path.isfile(p): return []
    return open(p, encoding='utf-8', errors='surrogateescape', newline='').read().replace('\r\n', '\n') \
        .splitlines(True)
n = 0
with open(out, 'w', encoding='utf-8', errors='surrogateescape', newline='\n') as o:
    if header: o.write(header.rstrip('\n') + '\n')
    for sub in ('recompiled', 'spu'):
        rels = set()
        for root in (base, edit):
            for d, _, fs in os.walk(os.path.join(root, sub)):
                for f in fs:
                    if f.endswith(('.c', '.cpp', '.h')):
                        rels.add(os.path.relpath(os.path.join(d, f), root).replace(os.sep, '/'))
        for rel in sorted(rels):
            a, b = lines(os.path.join(base, rel)), lines(os.path.join(edit, rel))
            if a == b: continue
            n += 1
            o.write(f'diff -ruN a/{rel} b/{rel}\n')
            for d in difflib.unified_diff(a, b, f'a/{rel}', f'b/{rel}', n=3):
                o.write(d if d.endswith('\n') else d + '\n\\ No newline at end of file\n')
print(f'{n} files differ -> {out}')
