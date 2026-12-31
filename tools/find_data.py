"""Where a US data word lives in a target EBOOT: the US bytes around it searched in the target's same section.
find_data.py US.elf TARGET.elf 0xADDR [radius]"""
import struct, sys
def load(p):
    d = open(p, 'rb').read()
    phoff, = struct.unpack_from('>Q', d, 0x20); phentsize, phnum = struct.unpack_from('>HH', d, 0x36)
    segs = []
    for i in range(phnum):
        t, fl, off, va, pa, fsz, msz, al = struct.unpack_from('>IIQQQQQQ', d, phoff + i * phentsize)
        if t == 1: segs.append((va, off, fsz))
    return d, segs
def at(d, segs, va, n):
    for v, o, sz in segs:
        if v <= va < v + sz: return d[o + va - v:o + va - v + n]
    return None
U, us = load(sys.argv[1]); T, ts = load(sys.argv[2])
addr = int(sys.argv[3], 16); r = int(sys.argv[4]) if len(sys.argv) > 4 else 64
print('US word', at(U, us, addr, 4).hex())
for left, right in ((r, r), (r, 0), (0, r), (16, 16), (8, 8)):
    pat = at(U, us, addr - left, left + 4 + right)
    hits = []
    for v, o, sz in ts:
        blob = T[o:o + sz]; i = blob.find(pat)
        while i >= 0:
            hits.append(v + i + left); i = blob.find(pat, i + 1)
    print(f'-{left}/+{right}: {[hex(h) for h in hits[:6]]}{" ..." if len(hits) > 6 else ""}')
