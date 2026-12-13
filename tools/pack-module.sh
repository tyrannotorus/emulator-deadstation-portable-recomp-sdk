#!/bin/sh
# Pack the module in the current folder (built by build-module.sh) for Deadstation Portable's Recomp Store:
# build-brick/package/recomp-<id>-<version>.tar.gz (module.cfg, the executable stripped, store.json) and catalog.cfg, its entry
# for the store's list (the archive at URL; by default the release of the version in store.json's repo).
#   sdk/tools/pack-module.sh [URL]   (TG5040_ROOT: the TrimUI toolchain)
cfg() { sed -n "s/^$1 = //p" module.cfg | head -1; }
[ -f module.cfg ] && [ -f store.json ] || { echo "pack-module: no module.cfg and store.json in this folder"; exit 2; }
ID=$(cfg id); NAME=$(cfg name); TITLE=$(cfg title); VER=$(cfg version); EXEC=$(cfg exec); NEEDS=$(cfg needs); DISC=$(cfg disc); PLATFORM=$(cfg platform)
[ -n "$ID" ] && [ -n "$EXEC" ] && [ -n "$VER" ] || { echo "pack-module: module.cfg has no id, exec or version"; exit 2; }
[ -f "build-brick/$EXEC" ] || { echo "pack-module: build-brick/$EXEC is not built (sdk/tools/build-module.sh)"; exit 2; }
TC=${TG5040_ROOT:?set TG5040_ROOT to the TrimUI toolchain}
ARCHIVE=recomp-$ID-$VER.tar.gz
if [ -n "$1" ]; then
	URL=$1
else
	REPO=$(python3 -I -c 'import json,sys; print(json.load(open(sys.argv[1])).get("repo", ""))' store.json) || exit 3
	[ -n "$REPO" ] || { echo "pack-module: store.json has no repo: give the archive's URL"; exit 2; }
	URL=$REPO/releases/download/$VER
fi
OUT=build-brick/package
rm -rf "$OUT" && mkdir -p "$OUT/root" || exit 3
cp module.cfg store.json "$OUT/root/" || exit 3
"$TC/bin/aarch64-nextui-linux-gnu-strip" -o "$OUT/root/$EXEC" "build-brick/$EXEC" || { echo "pack-module: strip failed"; exit 3; }
chmod +x "$OUT/root/$EXEC"
tar -C "$OUT/root" -czf "$OUT/$ARCHIVE" module.cfg "$EXEC" store.json || exit 3
SHA=$(sha256sum "$OUT/$ARCHIVE" | cut -d' ' -f1)
SIZE=$(stat -c %s "$OUT/$ARCHIVE")
INFO=$(python3 -I -c 'import json,sys; print(json.dumps(json.load(open(sys.argv[1])), separators=(",", ":")))' store.json) || exit 3
cat > "$OUT/catalog.cfg" <<EOM
store = 1
module = $ID
name = $NAME
title = $TITLE
version = $VER
url = $URL/$ARCHIVE
size = $SIZE
sha256 = $SHA
needs = $NEEDS
info = $INFO
disc = $DISC
EOM
[ -n "$PLATFORM" ] && echo "platform = $PLATFORM" >> "$OUT/catalog.cfg"
echo "pack-module: $OUT/$ARCHIVE ($SIZE bytes, sha256 $SHA)"
