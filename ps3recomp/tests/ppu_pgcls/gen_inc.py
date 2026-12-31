#!/usr/bin/env python3
"""Write the lift_opt.py texts the host test compiles (the production memory model and VBYTE helpers).

usage: gen_inc.py <out_dir>
"""
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.normpath(os.path.join(HERE, '..', '..', '..', 'tools')))
import lift_opt as L  # noqa: E402


def main():
    out = sys.argv[1]
    os.makedirs(out, exist_ok=True)
    with open(os.path.join(out, 'lift_opt_mem_v2.inc'), 'w', encoding='utf-8', newline='\n') as f:
        f.write(L.MEM_V2)
    with open(os.path.join(out, 'lift_opt_vbyte.inc'), 'w', encoding='utf-8', newline='\n') as f:
        f.write(L.VBYTE_HELPERS)


if __name__ == '__main__':
    main()
