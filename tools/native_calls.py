#!/usr/bin/env python3
"""Guest calls and tail transfers as native C calls where the guest's control flow allows: the translator's last step
(tools/translate-game.sh).

Every guest call the translator emits pushes a return-boundary record (sr_aot_return_boundary_begin), and every `jr $ra`
writes the return target into the innermost record (SR_AOT_RETURN_CAPTURE), which the call site's end compares with its
resume address: that is how a guest return to anywhere but the caller (a longjmp, an unwind) is found. A function that makes
no call, no tail transfer and no syscall and never writes $ra can only return to the $ra it was entered with, so a direct
call to it (a jal, which sets $ra to the resume address) needs none of it. About half of a game's calls are of that kind.

This pass, over the generated C (GEN_DIR/game_*.c):
  - finds those leaves;
  - takes the return capture out of each leaf's body;
  - turns each direct call to a leaf into a plain C call and a check of a fatal flow (what the record's end checked);
  - gives every other way into a leaf (the dispatch table, a static tail transfer) a wrapper f_XXXXXXXX_cap that runs the body
    and then captures $ra as it was on entry: the leaf's return target, captured at the body's end as before.
A leaf without loops (no backward goto) gives up its entry yield: it runs a bounded few instructions, and its callers' yields
(at their entry and their loops) bound a slice as before. GEN_DIR/leaf_registers.txt lists each leaf's guest registers read
and written (promote_registers.py's numbering, hex masks; all of them when it hands `s` to a helper that may touch any): around
a call to a leaf, the register promotion stores and reloads only those.

A static tail transfer (a `j` to another body, a fall-through into one) is recorded and returned from, and the caller's drain
runs the target (no host stack growth for a guest loop of transfers). The pass makes each one SR_TAIL_CALL (recomp.h): a
native tail call (clang musttail) when the body hands on no guest frame ($sp back at its entry value), the record otherwise.

A loop's yield (SR_YIELD before a backward goto) becomes SR_LOOP_YIELD (recomp.h): a countdown in a C local of the function
(declared on its first line, SR_LOOP_BATCH_DECL) that reaches the slice counter once every SR_LOOP_BATCH back-edges and charges it
that many, instead of a load and a store of the counter at every iteration (a chain through memory in a tight loop).

Each chunk keeps its line count (sample profiles are keyed on lines): the wrappers go after its last line. Every pattern is
checked; anything unexpected stops the pass with the file unchanged.

    python3 -I native_calls.py GEN_DIR
"""
import glob
import os
import re
import sys

FUNC = re.compile(r'^void (f_[0-9a-f]{8})\(CpuState \*s\) \{\n(.*?)^\}\n', re.S | re.M)
CAPTURE = 'SR_AOT_RETURN_CAPTURE(s, _sr_return_target);'
TARGET = 'uint32_t _sr_return_target = s->r[31];'
CALL = re.compile(r'\{ SrAotReturnBoundary _nk_rb; if \(sr_aot_return_boundary_begin\(&_nk_rb, s, 0x[0-9a-f]+u, 0x[0-9a-f]+u, 1u\)\) '
                  r'return; (f_[0-9a-f]{8})\(s\); SR_TAIL_DRAIN\(s\); if \(sr_aot_return_boundary_end\(&_nk_rb, s\)\) return; \}')
TAIL = re.compile(r'sr_tail_record\(s, (0x[0-9a-f]+u), ([fr]_[0-9a-f]{8}(?:_cap)?), _sp_entry, 1u\); return;')
OTHER_FUNCTION = re.compile(r'\b[fr]_[0-9a-f]{8}\b')
WRITES_RA = re.compile(r's->r\[31\]\s*(?:[-+*/%&|^]|<<|>>)?=(?!=)|s->r\[31\]\s*(?:\+\+|--)|(?:\+\+|--)\s*s->r\[31\]')
REF = re.compile(r's->(?:(r|f|fi|v|vi)\[(\d+)u?\]|vfpuCtrl\[([0-3])u?\](?!\d)|(hi|lo|fpcond|fcr31)\b)')
WRITE_AFTER = re.compile(r'\s*(?:(?:[-+*/%&|^]|<<|>>)?=(?!=)|\+\+|--)')
SCALARS = {'hi': 64, 'lo': 65, 'fpcond': 66, 'fcr31': 67}
# promote_registers.py's numbering: 0-31 GPR, 32-63 FPR, 64-67 hi/lo/fpcond/fcr31, 68-195 VFPU, 196-199 VFPU control 0-3
VFPU, VFPU_CONTROL = 68, 196
ALL_REGISTERS = (1 << 200) - 1
# helpers a leaf hands `s` to that touch no guest register (the rest may touch any)
PLAIN_HELPERS = {'SR_YIELD', 'SR_LOOP_YIELD', 'SR_CODE_POINTER', 'sr_begin', 'sr_end', 'SR_AOT_RETURN_CAPTURE'}
YIELD_LINE = re.compile(r'^    SR_YIELD\(s, 0x[0-9a-f]+u\);$', re.M)
LOOP_YIELD = re.compile(r'\bSR_YIELD\(s, (0x[0-9a-f]+u)\); goto ')
HEADER = re.compile(r'^(void f_[0-9a-f]{8}\(CpuState \*s\) \{)\n')
NOT_IN_A_LEAF = ('_nk_rb', 'SrAotReturnBoundary', 'dispatch_', 'sr_tail_record', 'SR_TAIL', 'sr_syscall', 'sr_break', 'sr_call_body')


def is_leaf(body):
    if any(x in body for x in NOT_IN_A_LEAF) or OTHER_FUNCTION.search(body) or WRITES_RA.search(body):
        return False
    captures = body.count('SR_AOT_RETURN_CAPTURE')
    if captures == 0 or captures != body.count(CAPTURE) or captures != body.count(TARGET):
        return False
    # every exit is a `jr $ra` (one return in each capture's block) or follows sr_unimplemented (which aborts)
    unimplemented = sum(1 for line in body.split('\n') if 'sr_unimplemented(' in line and 'return;' in line)
    return body.count('return;') == captures + unimplemented


def registers(body):
    """(read, written) masks of the guest registers a leaf's body touches"""
    if re.search(r's->(?:r|f|fi|v|vi|vfpuCtrl)\[(?!\d)', body) or re.search(r'&\s*s->', body):
        return ALL_REGISTERS, ALL_REGISTERS
    for m in re.finditer(r'\b([A-Za-z_]\w*)\(\s*s\s*[,)]', body):
        if m.group(1) not in PLAIN_HELPERS:
            return ALL_REGISTERS, ALL_REGISTERS
    read = written = 0
    for m in REF.finditer(body):
        if m.group(4):
            reg = SCALARS[m.group(4)]
        elif m.group(3):
            reg = VFPU_CONTROL + int(m.group(3))
        else:
            reg = int(m.group(2)) + {'r': 0, 'f': 32, 'fi': 32, 'v': VFPU, 'vi': VFPU}[m.group(1)]
        read |= 1 << reg   # a write counts as a read too: stored first, in case the leaf writes it on some paths only
        if WRITE_AFTER.match(body, m.end()) or body[max(0, m.start() - 2):m.start()] in ('++', '--'):
            written |= 1 << reg
    return read, written


def loop_free(body):
    if re.search(r'\b(?:for|while|do)\b', body):
        return False
    labels = {m.group(1): m.start() for m in re.finditer(r'\b([A-Za-z_]\w*):\s*;', body)}
    return all(labels.get(m.group(1), -1) < 0 or labels[m.group(1)] > m.start() for m in re.finditer(r'\bgoto (\w+);', body))


def main(gen):
    paths = sorted(p for p in glob.glob(os.path.join(gen, 'game_*.c')) if os.path.basename(p)[5:-2].isdigit())
    if not paths:
        sys.exit(f'native_calls: no game_N.c in {gen}')
    texts = {p: open(p).read() for p in paths}
    if any('_cap(CpuState *s)' in t for t in texts.values()):
        sys.exit(f'native_calls: {gen} has been through this pass already')
    leaves, home, masks, no_yield = set(), {}, {}, set()
    functions = 0
    for p, t in texts.items():
        for m in FUNC.finditer(t):
            functions += 1
            if is_leaf(m.group(2)):
                leaves.add(m.group(1))
                home[m.group(1)] = p
                masks[m.group(1)] = registers(m.group(2))
                if loop_free(m.group(2)) and YIELD_LINE.search(m.group(2)):
                    no_yield.add(m.group(1))
    calls = pointers = tails = loops = 0
    for p, t in texts.items():
        lines = t.count('\n')
        # the leaves' bodies: no capture (one statement for another on its line)
        def body(m):
            nonlocal loops
            text = m.group(0)
            if m.group(1) in leaves:
                text = text.replace(CAPTURE, '(void)_sr_return_target;')
                if m.group(1) in no_yield:   # its first line: the entry yield
                    text = YIELD_LINE.sub('    /* a leaf without loops: no yield */', text, count=1)
            text, n = LOOP_YIELD.subn(r'SR_LOOP_YIELD(s, \1); goto ', text)
            if n:   # the loops' countdown, on the first line
                loops += n
                text = HEADER.sub(r'\1 SR_LOOP_BATCH_DECL\n', text, count=1)
                if 'SR_LOOP_BATCH_DECL' not in text:
                    sys.exit(f'native_calls: {m.group(1)}: no header line for the loops\' countdown')
            return text
        t = FUNC.sub(body, t)
        # direct calls to a leaf
        def call(m):
            nonlocal calls
            if m.group(1) not in leaves:
                return m.group(0)
            calls += 1
            return '{ ' + m.group(1) + '(s); if (sr_flow_fatal(s)) return; }'
        t = CALL.sub(call, t)
        # every other use of a leaf's address: its wrapper
        def pointer(m):
            nonlocal pointers
            if m.group(1) not in leaves:
                return m.group(0)
            pointers += 1
            return m.group(1) + '_cap'
        t = re.sub(r'\b(f_[0-9a-f]{8})\b(?!\()', pointer, t)
        # static tail transfers (their targets' addresses already the wrappers' for leaves)
        def tail(m):
            nonlocal tails
            tails += 1
            return f'SR_TAIL_CALL(s, {m.group(1)}, {m.group(2)}, _sp_entry);'
        t = TAIL.sub(tail, t)
        mine = sorted(f for f in leaves if home[f] == p)
        if mine:
            if not t.endswith('\n'):
                sys.exit(f'native_calls: {p} does not end with a newline')
            t += ''.join(f'void {f}_cap(CpuState *s) {{ const uint32_t _sr_return_target = s->r[31]; {f}(s); {CAPTURE} }}\n'
                         for f in mine)
        if t.count('\n') - len(mine) != lines:
            sys.exit(f'native_calls: {p}: the line count changed')
        texts[p] = t
    left = sum(len(re.findall(r'\b(f_[0-9a-f]{8})\(s\); SR_TAIL_DRAIN', t)) for t in texts.values())
    for p, t in texts.items():
        open(p, 'w').write(t)
    with open(os.path.join(gen, 'leaf_registers.txt'), 'w') as f:
        f.write('# leaf, guest registers read, written (promote_registers.py numbering: 0-31 GPR, 32-63 FPR, 64 hi, 65 lo, 66 fpcond, '
                '67 fcr31, 68-195 VFPU, 196-199 VFPU control 0-3)\n')
        for name in sorted(leaves):
            f.write(f'{name} {masks[name][0]:x} {masks[name][1]:x}\n')
    computed = sum(t.count('sr_tail_record(s, _t, NULL') for t in texts.values())
    full = sum(1 for r, w in masks.values() if r == ALL_REGISTERS)
    print(f'native_calls: {len(leaves)} of {functions} functions are leaves ({len(no_yield)} without loops, their entry yield '
          f'dropped; {full} touch any register); {calls} direct calls to them made plain, '
          f'{pointers} other uses of their addresses through a wrapper; {left} calls keep a record; {tails} static tail '
          f'transfers made tail calls ({computed} computed ones left to the dispatcher); {loops} loop yields counted down in a local')


if __name__ == '__main__':
    main(sys.argv[1] if len(sys.argv) > 1 else sys.exit(__doc__))
