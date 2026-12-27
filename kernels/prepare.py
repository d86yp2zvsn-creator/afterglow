"""Makes the folder of kernel sources the port's converter compiles, from this pack and a finished conversion to C.

  python prepare.py <gen folder of the conversion (made with AG_LIFT_VMOVE=1)> <output folder>

main-set and box2-k2-k3 are copied. k4 and k5 are made by their scripts from the player's own converted functions, so the
output holds converted game code: it stays on that PC."""
import os, re, runpy, shutil, sys
sys.dont_write_bytecode = True
HERE = os.path.dirname(os.path.abspath(__file__))


def bodies(gen, want):
    """{address: text} of the lifted functions, cut out of code_*.c"""
    out = {}
    for f in sorted(os.listdir(gen)):
        if not (f.startswith('code_') and f.endswith('.c')): continue
        lines = None
        with open(os.path.join(gen, f), encoding='utf-8', errors='replace', newline='') as src:
            for l in src:
                l = l.replace('\r\n', '\n')
                if lines is None:
                    if l.startswith('void f_') and l.rstrip().endswith('{') and l[7:15] in want: name, lines = l[7:15], [l]
                else:
                    lines.append(l)
                    if l == '}\n': out[name] = ''.join(lines); lines = None
    return out


def main(gen, out):
    shutil.rmtree(out, ignore_errors=True); tmp = out + '.tmp'; shutil.rmtree(tmp, ignore_errors=True); os.makedirs(out)
    for d in ('main-set', 'box2-k2-k3'):
        for f in os.listdir(os.path.join(HERE, d)):
            if f.endswith(('.c', '.h')): shutil.copy2(os.path.join(HERE, d, f), out)
    sets = {k: [l.split()[0] for l in open(os.path.join(HERE, k, k + '_set.txt')) if l.split('#')[0].strip()] for k in ('k4', 'k5')}
    found = bodies(gen, {a for s in sets.values() for a in s})
    missing = [a for s in sets.values() for a in s if a not in found]
    if missing: sys.exit('kernels: not in this conversion: ' + ' '.join(missing))
    for k, parts in (('k4', '8'), ('k5', '4')):
        w = os.path.join(tmp, k); shutil.copytree(os.path.join(HERE, k), w); os.makedirs(os.path.join(w, 'dis')); os.makedirs(os.path.join(w, 'work', 'sa', 'gen'))
        for h in ('a64.h', 'a64_fpx.h'): shutil.copy2(os.path.join(gen, h), os.path.join(w, 'work', 'sa', 'gen'))
        for a in sets[k]:
            with open(os.path.join(w, 'dis', 'f_%s.gen.c' % a), 'w', encoding='utf-8', newline='\n') as f: f.write(found[a])
        argv = sys.argv; sys.argv = ['gen_%s.py' % k, parts]
        try: runpy.run_path(os.path.join(w, 'gen_%s.py' % k), run_name='__main__')
        finally: sys.argv = argv
        made = len(re.findall(r'^    X\(', open(os.path.join(w, 'hle_native', k + '_list.h')).read(), re.M))
        print('kernels: %s: %d of %d functions' % (k, made, len(set(sets[k]))))   # (a function the script cannot rebuild stays as converted)
        for f in os.listdir(os.path.join(w, 'hle_native')): shutil.copy2(os.path.join(w, 'hle_native', f), out)
    shutil.rmtree(tmp, ignore_errors=True)
    print('kernels: %d files, %d of the player\'s own functions rebuilt' % (len(os.listdir(out)), len(found)))


if __name__ == '__main__':
    if len(sys.argv) != 3: sys.exit(__doc__)
    main(os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2]))
