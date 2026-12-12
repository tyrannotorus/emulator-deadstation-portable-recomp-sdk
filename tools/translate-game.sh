#!/bin/sh
# The game's code to C (WORK/gen) from WORK/EBOOT.elf, made by tools/prepare-game.sh: tools/translate-game.sh [--if-stale] WORK
# WORK/gen/translator.sha256 names the translator that wrote it (every Python file of nakagawa-recomp/tools, patches applied, and
# tools/vfpu_operands.py and tools/native_calls.py);
# --if-stale (a module's tools/build.sh) translates again only when that differs, so a new SDK never builds old C.
STALE=""
[ "$1" = "--if-stale" ] && { STALE=1; shift; }
W=$(realpath -m "${1:?usage: tools/translate-game.sh [--if-stale] WORK}")
cd "$(dirname "$0")/.." || exit 1
N=nakagawa-recomp
[ -f "$W/EBOOT.elf" ] || { echo "translate-game: no $W/EBOOT.elf (tools/prepare-game.sh DISC $W first)"; exit 2; }
tools/prepare-nakagawa.sh > /dev/null || exit 2
SUM=$( { find $N/tools -name '*.py' | LC_ALL=C sort | xargs cat; cat tools/vfpu_operands.py tools/native_calls.py; } | sha256sum | cut -c1-64)
if [ -n "$STALE" ] && [ -f "$W/gen/game_funcs.h" ] && [ "$(cat "$W/gen/translator.sha256" 2>/dev/null)" = "$SUM" ]; then
	exit 0
fi
[ -n "$STALE" ] && echo "translate-game: $W/gen was written by another translator: translating again"
mkdir -p "$W/gen" || exit 1
rm -f "$W/gen/translator.sha256" "$W"/gen/game_*.c "$W/gen/game_funcs.h"
( cd $N && python3 tools/analyze.py "$W/EBOOT.elf" --base 08804000 --toml "$W/gen/functions.toml" --cfg-report "$W/gen/cfg.json" --quiet ) > "$W/gen/analyze.log" 2>&1 || { tail -5 "$W/gen/analyze.log"; exit 7; }
( cd $N && python3 tools/codegen.py "$W/EBOOT.elf" "$W/gen/game.c" --base=08804000 ) > "$W/gen/codegen.log" 2>&1 || { tail -5 "$W/gen/codegen.log"; exit 8; }
grep CODEGEN_COVERAGE "$W/gen/codegen.log"
python3 -I tools/vfpu_operands.py "$W/gen" || exit 8
python3 -I tools/native_calls.py "$W/gen" || exit 8
# every translated function and resume entry, declared for every chunk
{ echo '#pragma once'; echo '#include "recomp.h"'; grep -h -o "^void [fr]_[0-9a-f]*\(_cap\)\?(CpuState \*s)" "$W"/gen/game_*.c | sort -u | sed 's/$/;/'; } > "$W/gen/game_funcs.h" || exit 9
echo "$SUM" > "$W/gen/translator.sha256" || exit 9
echo "translate-game: $(grep -c '^void' "$W/gen/game_funcs.h") functions in $W/gen"
