#!/usr/bin/env python3
# A module's translated game as it builds: prepare-game.sh's C (SRC) copied to DST with the module's changes applied (PATCHES, its
# patches.toml, or none), then each function's guest registers in C locals (promote_registers.py). A change names the translated
# instruction it replaces by its exact text; one that doesn't match exactly once stops the build. Files are rewritten only when
# they differ, so only those compile again.
#   python3 -I sdk/tools/patch-gen.py PATCHES|none SRC DST   (tools/build-module.sh runs it)
# PATCHES, a TOML file:
#   declarations = '''...'''   the module's functions the changes call, put after the first #include of each file changed
#   [[patch]]                  a change: name, old (the translated text, exactly), new
import os, shutil, sys, tomllib
if len(sys.argv) != 4:
    sys.exit('usage: patch-gen.py PATCHES|none SRC DST')
patches_file, src, dst = sys.argv[1:4]
changes, decl = [], ''
if patches_file != 'none':
    with open(patches_file, 'rb') as f:
        patches = tomllib.load(f)
    decl = patches.get('declarations', '')
    for p in patches.get('patch', []):
        if not all(isinstance(p.get(k), str) and p.get(k) for k in ('name', 'old', 'new')):
            sys.exit(f'patch-gen: {patches_file}: a [[patch]] without name, old and new: {p}')
        changes.append((p['name'], p['old'], p['new']))
os.makedirs(dst, exist_ok=True)
texts = {}
for name in sorted(os.listdir(src)):
    path = os.path.join(src, name)
    if name.endswith('.c'):
        texts[name] = open(path).read()
    elif os.path.isfile(path):
        out = os.path.join(dst, name)
        if not os.path.exists(out) or open(path, 'rb').read() != open(out, 'rb').read():
            shutil.copyfile(path, out)
for what, old, new in changes:
    hits = [n for n, t in texts.items() if old in t]
    count = sum(texts[n].count(old) for n in hits)
    if count != 1:
        sys.exit(f'patch-gen: "{what}": the instruction is found {count} times, not once: {old}')
    n = hits[0]
    texts[n] = texts[n].replace(old, new)
    if decl and decl not in texts[n]:
        i = texts[n].index('\n', texts[n].index('#include')) + 1
        texts[n] = texts[n][:i] + decl + texts[n][i:]
    print(f'patch-gen: {what}: {n}')
# the register promotion (promote_registers.py, beside this): each translated function's guest registers in C locals
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import promote_registers
import multiprocessing
chunks = sorted(n for n in texts if n.startswith('game_') and n[5:-2].isdigit())
if os.environ.get('DSP_NO_PROMOTE') == '1':   # the code as generated (a check)
    chunks = []
# the leaves' registers (native_calls.py): only those synced around a call to a leaf
leaf_file = os.path.join(src, 'leaf_registers.txt')
if os.path.exists(leaf_file):
    print(f'patch-gen: {promote_registers.load_leaves(leaf_file)} leaves\' registers ({leaf_file})')
else:
    print(f'patch-gen: NO {leaf_file}: every call to a leaf syncs all registers (translate again: sdk/tools/translate-game.sh)')
with multiprocessing.get_context('fork').Pool() as pool:   # fork: the workers don't run this script again
    results = pool.map(promote_registers.promote_job, [texts[n] for n in chunks])
total, reasons = {}, {}
for n, (text, stats, why) in zip(chunks, results):
    texts[n] = text
    for k, v in stats.items():
        total[k] = total.get(k, 0) + v
    for k, v in why.items():
        reasons[k] = reasons.get(k, 0) + v
if chunks: print(f"promote: {total['promoted']} of {total['functions']} functions; {total['syncs']} calls ({total.get('leaf_calls', 0)} to leaves), "
      f"{total['yields']} yields, {total['returns']} returns; kept as they were: " + (", ".join(f"{k} {v}" for k, v in sorted(reasons.items(), key=lambda kv: -kv[1])) or "none"))
for n, t in texts.items():
    out = os.path.join(dst, n)
    if not os.path.exists(out) or open(out).read() != t:
        open(out, 'w').write(t)
