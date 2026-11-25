#!/bin/sh
# Builds beelzebubs_better_hud.dll: the mod (source/*.c) and the shared runtime it links (source/rt) with Zig's
# clang for x86_64 Windows (-O2, -Wall -Wextra -Werror).
# Usage: ./build.sh [HellForge mod SDK folder]
set -e
cd "$(dirname "$0")"
SDK=${1:-/c/Games/HellForge/app/sdk}
OUT=${OUT:-build/beelzebubs_better_hud.dll}
mkdir -p build/win
CC="python -m ziglang cc -std=gnu11 -target x86_64-windows-gnu -O2 -Isource -Isource/rt -I$SDK"
WARN="-Wall -Wextra -Werror -Wno-unused-parameter"
# the shared runtime (source/rt_glue.c provides the two variables tm_val.c reads for error positions)
RT="source/rt/tm_val.c source/rt/tm_str.c source/rt/tm_gc.c source/rt/tm_rt.c source/rt/tm_os.c source/rt/tm_engine.c source/rt/tm_tick.c"
objs=""
for f in $RT source/*.c; do
  o=build/win/$(basename "$f" .c).o
  $CC $WARN -c "$f" -o "$o"
  objs="$objs $o"
done
$CC -shared -s $objs -o "$OUT" -lkernel32 -luser32
rm -f "${OUT%.dll}.lib" "${OUT%.dll}.pdb"
ls -l "$OUT"
