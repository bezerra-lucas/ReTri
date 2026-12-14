#!/usr/bin/env python3
"""Check the --hot-regs register cache (docs/hot-registers.md) against the same generator without it.

`check OLD NEW` reads two generated directories (same module, same build) and proves, function by function, that the
cache is the only difference: the new body must be exactly the old one with a declaration and a load per kept
register, a store before each call, return and tail branch, a reload after each call, and `c->x[N]` written `c_xN`
for the kept registers and nothing else. It also fails if a transformed function has anything the pass is not safe
with: inline asm, a hook, a patch, a trap (rt_udf / rt_brk) or a br (the label dispatcher).

`run LASGEN GAME [--limit N] [--python PY]` generates main and sdk both ways in a temporary folder and checks them,
then compares the C++ generator's cache output with gen.py's (the two must stay byte-identical, as for the rest of
the C).

Exit status 0 only when every function matches.
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile

TOOLS = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(TOOLS)

FUNC = re.compile(r'^(?:__attribute__\(\(optnone\)\) )?void (f_[0-9a-f]+)\(Cpu \*c\) \{$')
DECL = re.compile(r'^    uint64_t c_x(\d+) = c->x\[\1\];$')
STORE = re.compile(r'^    c->x\[(\d+)\] = c_x\1;$')
RELOAD = re.compile(r'^    c_x(\d+) = c->x\[\1\];$')
X = re.compile(r'c->x\[(\d+)\]')

DIED = re.compile(r'rt_udf\(c|rt_brk\(c')          # a trap (noreturn): the context is never written back
ASM = re.compile(r'__asm|asm volatile')
HOOK = re.compile(r'rt_hook\(c')
PATCH = re.compile(r'/\* 0x[0-9a-f]+: ')
DISPATCH = re.compile(r'switch \(|goto L_dispatch')
CALL = re.compile(
    r'^    (?:c->x\[30\] = 0x[0-9a-f]+ull; f_[0-9a-f]+\(c\);'
    r'|c->x\[30\] = 0x[0-9a-f]+ull; c->pc = 0x[0-9a-f]+ull; rt_dispatch\(c\);'
    r'|c->pc = .*; c->x\[30\] = 0x[0-9a-f]+ull; rt_dispatch\(c\);'
    r'|rt_svc\(c, \d+, 0x[0-9a-f]+ull\);)$')
TAIL = re.compile(
    r'^    (?:if \(.*\) \{ )?(?:__attribute__\(\(musttail\)\) return (?:f_[0-9a-f]+|rt_dispatch)\(c\);'
    r'|c->pc = .*; __attribute__\(\(musttail\)\) return (?:f_[0-9a-f]+|rt_dispatch)\(c\);)(?: \})?$')
RET = re.compile(r'^    return;$')


def functions(path):
    """The C lines of every function in one generated file, in file order, as (name, lines)."""
    cur, body = None, None
    for line in open(path):
        line = line.rstrip('\n')
        m = FUNC.match(line)
        if m:
            cur, body = m.group(1), [line]
            continue
        if body is None:
            continue
        body.append(line)
        if line == '}':
            yield cur, body
            body = None


def iter_functions(d):
    names = [n for n in os.listdir(d) if n.endswith('.c')]
    names.sort(key=lambda n: int(re.search(r'_(\d+)\.c$', n).group(1)) if re.search(r'_(\d+)\.c$', n) else -1)
    for name in names:
        for fname, lines in functions(os.path.join(d, name)):
            yield fname, lines


def role(line):
    if CALL.match(line):
        return 'call'
    if TAIL.match(line):
        return 'tail'
    if RET.match(line):
        return 'ret'
    return None


def check(old, new, stats):
    if old == new:
        stats['same'] += 1
        return []
    stats['changed'] += 1
    problems = []
    name = stats['name']
    if old[0].startswith('__attribute__((optnone))'):
        return [f'{name}: optnone function transformed']
    if new[0] != old[0] or new[1] != old[1] or new[-1] != '}' or old[-1] != '}':
        return [f'{name}: signature, FN_ENTER or closing brace differs']
    # the pass is only safe where the lines are the only writer of c->x
    for l in old[2:-1]:
        if DIED.search(l):
            problems.append(f'{name}: transformed with a trap: {l.strip()[:80]}')
        if ASM.search(l):
            problems.append(f'{name}: transformed with inline asm')
        if HOOK.search(l) or PATCH.search(l) or DISPATCH.search(l):
            problems.append(f'{name}: transformed with a hook, patch or br: {l.strip()[:80]}')
        if 'rt_dispatch(c);' in l and not role(l) and not TAIL.match(l):
            problems.append(f'{name}: transformed with a dispatch line the pass does not sync: {l.strip()[:80]}')
    if problems:
        return problems
    # the declarations, in register order
    keep, i = [], 2
    while i < len(new) - 1 and DECL.match(new[i]):
        keep.append(int(DECL.match(new[i]).group(1)))
        i += 1
    if not keep:
        return [f'{name}: changed without a register cache']
    if keep != sorted(set(keep)) or len(keep) > 8 or keep[-1] > 28:
        return [f'{name}: registers {keep} are not 1..8 distinct x0-x28 in order']
    decl = new[2:i]
    # rebuild what the new body must be from the old one
    sub = {r: f'c_x{r}' for r in keep}
    store = [f'    c->x[{r}] = c_x{r};' for r in keep]
    reload = [f'    c_x{r} = c->x[{r}];' for r in keep]
    want = list(new[:2]) + list(decl)
    for l in old[2:-1]:
        r = role(l)
        if r:
            want += store
        rewritten = X.sub(lambda m: sub.get(int(m.group(1)), m.group(0)), l)
        want.append(rewritten)
        if r == 'call':
            want += reload
    want.append(new[-1])
    if want != new:
        for j in range(min(len(want), len(new))):
            if want[j] != new[j]:
                return [f'{name}: line {j + 3} of the new body is not the cache of the old one',
                        f'  old->new expected: {want[j][:160]}', f'  found:            {new[j][:160]}']
        return [f'{name}: new body is {len(new)} lines, the cache of the old one is {len(want)}']
    stats['regs'] += len(keep)
    return []


def compare(old_dir, new_dir, stats):
    problems = []
    old = iter_functions(old_dir)
    new = iter_functions(new_dir)
    for a, b in zip(old, new):
        if a[0] != b[0]:
            problems.append(f'function order differs: {a[0]} vs {b[0]}')
            return problems
        stats['name'] = a[0]
        problems += check(a[1], b[1], stats)
    if next(old, None) is not None or next(new, None) is not None:
        problems.append('one output has more functions')
    return problems


def run(cmd, cwd, log):
    with open(log, 'w') as f:
        r = subprocess.run(cmd, cwd=cwd, stdout=f, stderr=subprocess.STDOUT)
    if r.returncode:
        sys.exit(f'failed ({r.returncode}): {" ".join(cmd)}; see {log}')


def main():
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest='cmd', required=True)
    c = sub.add_parser('check')
    c.add_argument('old')
    c.add_argument('new')
    r = sub.add_parser('run')
    r.add_argument('lasgen')
    r.add_argument('game', help='the extracted game folder (exefs/main, exefs/sdk)')
    r.add_argument('--limit', type=int, default=4000)
    r.add_argument('--python', default=sys.executable, help='the Python gen.py runs with (needs unicorn)')
    r.add_argument('--modules', default='main,sdk')
    r.add_argument('--keep', help='keep the generated folders here')
    args = ap.parse_args()

    stats = {'same': 0, 'changed': 0, 'regs': 0, 'name': ''}
    if args.cmd == 'check':
        problems = compare(args.old, args.new, stats)
        report(stats, problems)
        return
    work = args.keep or tempfile.mkdtemp(prefix='hotregs-')
    hot = os.path.join(TOOLS, 'hot_functions_eow_v1_0_1.txt')
    base = {'main': '0x7000000000', 'sdk': '0x7008000000'}
    failed = 0
    for module in args.modules.split(','):
        st = {'same': 0, 'changed': 0, 'regs': 0, 'name': ''}
        nso = os.path.join(args.game, 'exefs', module)
        common = [module, nso, base[module], '', '--game', 'eow', '--simd', 'c', '--limit', str(args.limit)]
        if module == 'sdk':
            common += ['--hle', os.path.join(ROOT, 'runtime/hle/hle_symbols.txt')]
        old, new, py = (os.path.join(work, f'{module}-{k}') for k in ('old', 'new', 'py'))
        run([os.path.abspath(args.lasgen)] + common[:3] + [old] + common[4:], ROOT, old + '.log')
        run([os.path.abspath(args.lasgen)] + common[:3] + [new] + common[4:] + ['--hot-regs', hot], ROOT, new + '.log')
        run([args.python, 'gen.py'] + common[:3] + [py] + common[4:] + ['--hot-regs', hot], TOOLS, py + '.log')
        problems = compare(old, new, st)
        # gen.py and lasgen must write the same C (the rest of it is compared by tools/test_gen_cpp.py)
        cpy = compare(new, py, {'same': 0, 'changed': 0, 'regs': 0, 'name': ''})
        if problems or cpy:
            failed += 1
            print(f'FAIL {module}')
            print('\n'.join((problems + cpy)[:15]))
        else:
            print(f'ok {module}: {st["changed"]} functions cached, {st["regs"]} registers, '
                  f'{st["same"]} untouched, gen.py identical')
    if not args.keep:
        shutil.rmtree(work, ignore_errors=True)
    sys.exit(1 if failed else 0)


def report(stats, problems):
    print(f'{stats["changed"]} functions with a register cache ({stats["regs"]} registers), '
          f'{stats["same"]} unchanged')
    if problems:
        print('\n'.join(problems[:20]))
        print(f'{len(problems)} problem(s)')
    else:
        print('every cached function is exactly the old one, changed only by the cache')
    sys.exit(1 if problems else 0)


if __name__ == '__main__':
    main()
