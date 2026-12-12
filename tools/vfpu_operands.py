#!/usr/bin/env python3
"""VFPU operands as constant register references: a translator step before native_calls.py (tools/translate-game.sh).

Nakagawa's generated C reads a VFPU instruction's operands with sr_vread(r, s, (const uint8_t[]){lanes}, n, prefix) and writes its
result with sr_vwrite(s, (const uint8_t[]){lanes}, d, n, prefix): the register file is indexed through a list at run time, so
neither the compiler nor the register promotion (promote_registers.py) sees which registers an instruction touches. This step
writes each one out lane by lane, as references to s->v[N] (s->vi[N]) with constant N, so the VFPU registers are registers like
the others: promoted to C locals, and named in a leaf's register sets (native_calls.py).

  - sr_vread: each lane read, then SR_VPREFIX (recomp.h): the source prefix on the values read, inline where the compiler knows
    the prefix (the prefix registers are C locals too: after any VFPU instruction they are the constants it reset them to), a
    call where it does not and it is not the identity;
  - sr_vwrite: each lane written when the destination prefix is 0; otherwise saturated (sr_vsat) and written under its mask;
  - vf2i's masked loop over a lane list (s->vi[_di[_i]]): unrolled;
  - lv.q and sv.q: an aligned quad in main RAM read or written as one 16-byte copy (SR_QUAD_IN_RAM, SR_QUAD_LOAD,
    SR_QUAD_WRITE); any other address as before (the word accessors after the span check, else the VFPU interpreter).

Each rewrite stays on its line (sample profiles are keyed on lines). Every form is checked: a list whose length is not its
lane count, or any sr_vread, sr_vwrite or computed VFPU index left, stops the step with the files unchanged.

    python3 -I vfpu_operands.py GEN_DIR
"""
import glob
import os
import re
import sys

VREAD = re.compile(r'sr_vread\(\s*([^,;]+?)\s*,\s*s\s*,\s*\(const uint8_t\[\]\)\{([0-9, ]+)\}\s*,\s*([1-4])\s*,\s*([^;]+?)\);')
VWRITE = re.compile(r'sr_vwrite\(\s*s\s*,\s*\(const uint8_t\[\]\)\{([0-9, ]+)\}\s*,\s*([^,;]+?)\s*,\s*([1-4])\s*,\s*([^;]+?)\);')
# vf2i: const uint8_t _di[N]={...}; ... for (int _i = 0; _i < N; _i++) if (!((P >> (8 + _i)) & 1u)) s->vi[_di[_i]] = _d[_i];
DI_LIST = re.compile(r'const uint8_t _di\[([1-4])\]=\{([0-9, ]+)\};')
DI_LOOP = re.compile(r'for \(int _i = 0; _i < ([1-4]); _i\+\+\) if \(!\(\((s->vfpuCtrl\[2\]) >> \(8 \+ _i\)\) & 1u\)\) '
                     r's->vi\[_di\[_i\]\] = _d\[_i\];')
LVQ = re.compile(r'if\(\(_a&15u\)==0 && sr_guest_span_readable\(_a,16u\)\)\{ '
                 r's->vi\[(\d+)\] = MEM_R32\(_a \+ 0\); s->vi\[(\d+)\] = MEM_R32\(_a \+ 4\); '
                 r's->vi\[(\d+)\] = MEM_R32\(_a \+ 8\); s->vi\[(\d+)\] = MEM_R32\(_a \+ 12\); \}')
SVQ = re.compile(r'if\(\(_a&15u\)==0 && sr_guest_span_writable\(_a,16u\)\)\{ '
                 r'MEM_W32_PC\(_a \+ 0, s->vi\[(\d+)\], (0x[0-9a-f]+u)\); MEM_W32_PC\(_a \+ 4, s->vi\[(\d+)\], \2\); '
                 r'MEM_W32_PC\(_a \+ 8, s->vi\[(\d+)\], \2\); MEM_W32_PC\(_a \+ 12, s->vi\[(\d+)\], \2\); \}')
LEFT = re.compile(r'\bsr_vread\(|\bsr_vwrite\(|s->vi?\[(?!\d)|s->vfpuCtrl\[(?!\d)')


def lanes(text, n, where):
    out = [int(x) for x in text.replace(' ', '').split(',') if x]
    if len(out) != int(n) or any(x > 127 for x in out):
        sys.exit(f'vfpu_operands: {where}: a lane list {text!r} for {n} lanes')
    return out


def rewrite(t, where, counts):
    def vread(m):
        r, idx, n, p = m.group(1), lanes(m.group(2), m.group(3), where), int(m.group(3)), m.group(4)
        counts['reads'] += 1
        return '{ ' + ' '.join(f'({r})[{i}] = s->v[{x}];' for i, x in enumerate(idx)) + f' SR_VPREFIX(({r}), {n}, ({p})); }}'

    def vwrite(m):
        idx, d, n, p = lanes(m.group(1), m.group(3), where), m.group(2), int(m.group(3)), m.group(4)
        counts['writes'] += 1
        plain = ' '.join(f's->v[{x}] = ({d})[{i}];' for i, x in enumerate(idx))
        masked = ' '.join(f'if (!(_sr_dp & 0x{0x100 << i:x}u)) s->v[{x}] = ({d})[{i}];' for i, x in enumerate(idx))
        return (f'{{ const uint32_t _sr_dp = ({p}); if (__builtin_expect(_sr_dp == 0u, 1)) {{ {plain} }} '
                f'else {{ sr_vsat(({d}), {n}, _sr_dp); {masked} }} }}')

    def lvq(m):
        counts['quads'] += 1
        r = m.groups()
        return ('if(SR_QUAD_IN_RAM(_a)){ const sr_u32x4 _q = SR_QUAD_LOAD(_a); '
                + ' '.join(f's->vi[{x}] = _q[{i}];' for i, x in enumerate(r)) + ' }else ' + m.group(0))

    def svq(m):
        counts['quads'] += 1
        r = (m.group(1), m.group(3), m.group(4), m.group(5))
        return ('if(SR_QUAD_IN_RAM(_a)){ SR_QUAD_WRITE(_a, ' + ', '.join(f's->vi[{x}]' for x in r) + '); }else ' + m.group(0))

    t = VREAD.sub(vread, t)
    t = VWRITE.sub(vwrite, t)
    t = LVQ.sub(lvq, t)
    t = SVQ.sub(svq, t)
    if '_di[_i]' in t:   # vf2i: the loop's list is declared on its line
        lines = t.split('\n')
        for k, line in enumerate(lines):
            if '_di[_i]' not in line:
                continue
            lists = DI_LIST.findall(line)
            loops = DI_LOOP.findall(line)
            if len(lists) != 1 or len(loops) != 1 or lists[0][0] != loops[0][0]:
                sys.exit(f'vfpu_operands: {where}: line {k + 1}: an unexpected lane list loop')
            idx = lanes(lists[0][1], lists[0][0], where)
            p = loops[0][1]
            body = ' '.join(f'if (!(({p} >> {8 + i}) & 1u)) s->vi[{x}] = _d[{i}];' for i, x in enumerate(idx))
            lines[k] = DI_LOOP.sub(lambda _: body, line)
            counts['loops'] += 1
        t = '\n'.join(lines)
    return t


def main(gen):
    paths = sorted(p for p in glob.glob(os.path.join(gen, 'game_*.c')) if os.path.basename(p)[5:-2].isdigit())
    if not paths:
        sys.exit(f'vfpu_operands: no game_N.c in {gen}')
    counts = {'reads': 0, 'writes': 0, 'loops': 0, 'quads': 0}
    out = {}
    for p in paths:
        t = open(p).read()
        if 'SR_VPREFIX(' in t or 'SR_QUAD_IN_RAM(' in t:
            sys.exit(f'vfpu_operands: {gen} has been through this step already')
        u = rewrite(t, p, counts)
        if u.count('\n') != t.count('\n'):
            sys.exit(f'vfpu_operands: {p}: the line count changed')
        m = LEFT.search(u)
        if m:
            line = u[:m.start()].count('\n') + 1
            sys.exit(f'vfpu_operands: {p}: line {line}: a VFPU register access left as it was: {u[m.start():m.start() + 60]!r}')
        out[p] = u
    for p, u in out.items():
        open(p, 'w').write(u)
    print(f"vfpu_operands: {counts['reads']} operand reads and {counts['writes']} result writes lane by lane, {counts['loops']} "
          f"lane-list loops unrolled, {counts['quads']} quad loads and stores with a 16-byte main RAM path")


if __name__ == '__main__':
    main(sys.argv[1] if len(sys.argv) > 1 else sys.exit(__doc__))
