#!/bin/sh
# Build and run the ppu_pgcls / vbyte host test with ASan+UBSan (x86_64 SSSE3).
# usage: run.sh <out_dir>
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
OUT=${1:?usage: run.sh <out_dir>}
mkdir -p "$OUT"
python3 "$HERE/gen_inc.py" "$OUT/inc"
CXX=${CXX:-c++}
"$CXX" -std=gnu++17 -Wall -Wextra -Werror -O1 -g -msse4.1 \
  -fsanitize=address,undefined -fno-sanitize-recover=undefined \
  -I"$OUT/inc" -I"$HERE/../../runtime/ppu" \
  "$HERE/test_ppu_pgcls.cpp" -o "$OUT/test_ppu_pgcls" -lm
"$OUT/test_ppu_pgcls"
