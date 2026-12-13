#!/bin/sh
# Build the recomp module in the current folder into build-brick/<exec>, one executable for the Brick and the H700 handhelds.
#   sdk/tools/build-module.sh WORK   (WORK: tools/prepare-game.sh's output, never in git; TG5040_ROOT: the TrimUI toolchain)
# The module's folder: module.cfg (its exec), CMakeLists.txt (cmake/nakagawa.cmake's game), patches.toml (optional: its changes
# to the translated game, tools/patch-gen.py) and its sources. No Vulkan library is linked: the runtime opens the driver at the
# start. WORK/sample-profile.afdo, where the game's time goes on the Brick (local/dev/sample-profile.py; derived from the game,
# so never in git): the game's code optimised for it; without it, built without a profile.
SDK=$(cd "$(dirname "$0")/.." && pwd) || exit 1
WORK=$(realpath -m "${1:?usage: sdk/tools/build-module.sh WORK}")
[ -f module.cfg ] && [ -f CMakeLists.txt ] || { echo "build-module: no module.cfg and CMakeLists.txt in this folder"; exit 2; }
EXEC=$(sed -n 's/^exec = //p' module.cfg | head -1)
[ -n "$EXEC" ] || { echo "build-module: module.cfg has no exec"; exit 2; }
TC=${TG5040_ROOT:?set TG5040_ROOT to the TrimUI toolchain}
[ -f "$SDK/nakagawa-recomp/tools/codegen.py" ] || { echo "build-module: $SDK/nakagawa-recomp is empty (git -C sdk submodule update --init)"; exit 2; }
mkdir -p build-brick || exit 1
sh "$SDK/tools/prepare-nakagawa.sh" || exit 3
sh "$SDK/tools/translate-game.sh" --if-stale "$WORK" || exit 3	# a new translator: the C again
rm -f "build-brick/$EXEC"	# a failed build leaves no executable
PATCHES=none
if [ -f patches.toml ]; then
	PATCHES=patches.toml
else
	echo "build-module: no patches.toml: the game's code as translated"
fi
python3 -I "$SDK/tools/patch-gen.py" "$PATCHES" "$WORK/gen" build-brick/gen || exit 3
PROFILE=""
if [ -f "$WORK/sample-profile.afdo" ]; then
	PROFILE="$WORK/sample-profile.afdo"
	echo "build-module: sample profile $PROFILE"
else
	echo "build-module: NO sample profile ($WORK/sample-profile.afdo): the game's code is built without one"
fi
cmake -S . -B build-brick -G Ninja -DGEN="$PWD/build-brick/gen" -DCMAKE_TOOLCHAIN_FILE="$SDK/tools/toolchain/tg5040.cmake" \
	-DTG5040_ROOT="$TC" -DNK_SAMPLE_PROFILE="$PROFILE" > build-brick/configure.log || { tail -20 build-brick/configure.log; exit 3; }
ninja -C build-brick > build-brick/build.log 2>&1 || { grep -E "error|undefined" build-brick/build.log | head -20; exit 3; }
ls -la "build-brick/$EXEC"
