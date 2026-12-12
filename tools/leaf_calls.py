#!/usr/bin/env python3
"""Direct calls to leaf functions without a return boundary: the translator's last step (tools/translate-game.sh).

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
Each chunk keeps its line count (sample profiles are keyed on lines): the wrappers go after its last line. Every pattern is
checked; anything unexpected stops the pass with the file unchanged.

    python3 -I leaf_calls.py GEN_DIR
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
OTHER_FUNCTION = re.compile(r'\b[fr]_[0-9a-f]{8}\b')
WRITES_RA = re.compile(r's->r\[31\]\s*(?:[-+*/%&|^]|<<|>>)?=(?!=)|s->r\[31\]\s*(?:\+\+|--)|(?:\+\+|--)\s*s->r\[31\]')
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


def main(gen):
    paths = sorted(p for p in glob.glob(os.path.join(gen, 'game_*.c')) if os.path.basename(p)[5:-2].isdigit())
    if not paths:
        sys.exit(f'leaf_calls: no game_N.c in {gen}')
    texts = {p: open(p).read() for p in paths}
    if any('_cap(CpuState *s)' in t for t in texts.values()):
        sys.exit(f'leaf_calls: {gen} has been through this pass already')
    leaves, home = set(), {}
    functions = 0
    for p, t in texts.items():
        for m in FUNC.finditer(t):
            functions += 1
            if is_leaf(m.group(2)):
                leaves.add(m.group(1))
                home[m.group(1)] = p
    calls = pointers = 0
    for p, t in texts.items():
        lines = t.count('\n')
        # the leaves' bodies: no capture (one statement for another on its line)
        def body(m):
            if m.group(1) not in leaves:
                return m.group(0)
            return m.group(0).replace(CAPTURE, '(void)_sr_return_target;')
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
        mine = sorted(f for f in leaves if home[f] == p)
        if mine:
            if not t.endswith('\n'):
                sys.exit(f'leaf_calls: {p} does not end with a newline')
            t += ''.join(f'void {f}_cap(CpuState *s) {{ const uint32_t _sr_return_target = s->r[31]; {f}(s); {CAPTURE} }}\n'
                         for f in mine)
        if t.count('\n') - len(mine) != lines:
            sys.exit(f'leaf_calls: {p}: the line count changed')
        texts[p] = t
    left = sum(len(re.findall(r'\b(f_[0-9a-f]{8})\(s\); SR_TAIL_DRAIN', t)) for t in texts.values())
    for p, t in texts.items():
        open(p, 'w').write(t)
    print(f'leaf_calls: {len(leaves)} of {functions} functions are leaves; {calls} direct calls to them made plain, '
          f'{pointers} other uses of their addresses through a wrapper; {left} calls keep a record')


if __name__ == '__main__':
    main(sys.argv[1] if len(sys.argv) > 1 else sys.exit(__doc__))
