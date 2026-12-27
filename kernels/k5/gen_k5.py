"""gen_k5.py: the k5 pack from the lifted C of the functions in k5_set.txt (dis/f_<addr>.gen.c, cut out of work/sa/gen by
prof/body.py). Writes hle_native/k5_on_<n>.c, k5_chk_<n>.c, k5_list.h and k5_hooks.c; the hand-written parts are
hle_native/k5_fp.h (the operations) and m1_kernels4.c (knob, time and check modes).

Each function keeps its text; what changes is the model under it: `c` is a local copy of the registers (the compiler keeps
them in host registers; vector registers stay in memory in the lifted code), read at the entry and after a call, written
back before a call and at the exit; the arithmetic helpers are k5_fp.h's."""
import re, sys, os
here = os.path.dirname(os.path.abspath(__file__)); out = os.path.join(here, 'hle_native')
names = [l.split('#')[0].split()[0] for l in open(os.path.join(here, 'k5_set.txt')) if l.split('#')[0].strip()]
NAN = {l.split()[0] for l in open(os.path.join(here, 'k5_set.txt')) if 'nan' in l.split('#')[0].split()[1:]}
assert len(set(names)) == len(names)
V = r'c->vreg\[(\d+)\]'; UNR = r'_Pragma\("clang loop unroll\(full\)"\) '
def both(fast):           # native: the vector form; the reference keeps the lifted text
    return lambda m: 'K5_FAST(%s) K5_REF(%s)' % (fast(m), m[0])
IDIOMS = [
    (re.compile(r'\{ uint32_t _a\[([24])\],_r\[[24]\]; memcpy\(_a,' + V + r',(8|16)\); ' + UNR + r'for\(unsigned _i=0;_i<([24]);\+\+_i\) _r\[_i\]=\(uint32_t\)recomp_fp_estimate_(rsqrt|recip)32\(c,_a\[_i\]\); (?:a64_vset_lo\(' + V + r',_r,8\);|memset\(' + V + r',0,16\); a64_vst16\(' + V + r',_r\);) \}'),
     lambda m: 'k5_est_%s(rc,c->vreg[%s],c->vreg[%s],%s);' % (m[5], m[6] or m[8], m[2], m[4])),
    (re.compile(r'\{ uint32_t _n\[4\],_m\[4\],_r\[4\]=\{0\};memcpy\(_n,' + V + r',16\);memcpy\(_m,' + V + r',16\);' + UNR + r'for\(unsigned _l=0;_l<([124]);\+\+_l\)\{uint64_t _aa=_n\[_l\],_bb=_m\[_l\];uint64_t _v=0;_v=a64_fpx_(?:hot_)?(rsqrts|recps)32_\w+\(c,_aa,_bb\);_r\[_l\]=\(uint32_t\)_v;\}a64_vst16\(' + V + r',_r\);\}'),
     lambda m: 'k5_%s(c->vreg[%s],c->vreg[%s],c->vreg[%s],%s);' % (m[4], m[5], m[1], m[2], m[3])),
    (re.compile(r'\{ uint32_t _a\[4\],_r\[4\]=\{0\}; memcpy\(_a,' + V + r',16\); ' + UNR + r'for\(int _i=0;_i<([24]);_i\+\+\) _r\[_i\]=\(uint32_t\)recomp_fixed_to_fp\(_a\[_i\],32,32,0,([01]),c->fpcr,&c->fpsr\); a64_vst16\(' + V + r',_r\); \}'),
     lambda m: 'k5_itof4(c->vreg[%s],c->vreg[%s],%s,%s);' % (m[4], m[1], m[2], m[3])),
    (re.compile(r'\{ uint32_t _a\[4\],_r\[4\]=\{0\}; memcpy\(_a,' + V + r',16\); ' + UNR + r'for\(int _i=0;_i<([24]);_i\+\+\) _r\[_i\]=\(uint32_t\)recomp_fp_to_int\(_a\[_i\],32,32,1,3,c->fpcr,&c->fpsr\); a64_vst16\(' + V + r',_r\); \}'),
     lambda m: 'k5_ftoi4(c->fpcr,c->vreg[%s],c->vreg[%s],%s);' % (m[3], m[1], m[2])),
]
# by-element forms left scalar by the lifter: one vector operation
BYEL = re.compile(r'\{ uint32_t _a\[4\],_r\[4\],_m; memcpy\(_a,' + V + r',16\); memcpy\(&_m,\(const uint8_t\*\)' + V + r'\+(\d+),4\); memcpy\(_r,' + V + r',16\);' + UNR + r'for\(int _i=0;_i<4;\+\+_i\)\{uint64_t _n=_a\[_i\],_z0=_r\[_i\];\{uint64_t _a=_n,_b=_m,_z=_z0,_v;_a\^=0x80000000ULL;_v=a64_fpx_(?:hot_)?fma32_fma32\(c,_a,_b,_z\);_r\[_i\]=\(uint32_t\)_v;\}\}a64_vset64\(' + V + r',0\); a64_vst16\(' + V + r',_r\); \}')
KNOWN = {'__atomic_load_n', 'if', 'for', 'while', 'switch', 'sizeof', 'memcpy', 'memset', '_Pragma', 'unroll', 'UINT64_C', '__builtin_expect', '__atomic_signal_fence'}
pre = ''.join(open(os.path.join(out, x)).read() for x in ('k5_fp.h', 'k5_model.h', 'k5_ops.h'))
DEFINED = set(re.findall(r'#define (\w+)\(', pre)) | set(re.findall(r'#define (\w+)\(', open(os.path.join(here, 'work/sa/gen/a64.h')).read()))
A64H = open(os.path.join(here, 'work/sa/gen/a64.h')).read() + open(os.path.join(here, 'work/sa/gen/a64_fpx.h')).read()
PURE = set(re.findall(r'(?:A64_INLINE|always_inline\)\)) \w+(?: \*)? ?\*?(\w+)\(', A64H))
SLOW = re.compile(r'a64_vfpx_\w+_slow\d(max)?$')          # behind `if (!fast)`: gone in the native builds, whose fast form always answers
stat = {}
def build(n):
    t = open(os.path.join(here, 'dis', 'f_%s.gen.c' % n)).read().strip()
    m = re.match(r'void f_%s\(Ctx \*__restrict A64_NOESC c\) \{\n(.*)\n\}$' % n, t, re.S); assert m, n
    b = m[1]; cnt = {}
    if 'a64_ffp_b_' in b: print('skip', n, 'already fastfp'); return None
    for bad in ('excl_', 'recomp_sj', 'recomp_ldxr', 'recomp_stxr', 'a64_svc', 'c->pc', 'c->fpcr =', 'c->fpcr=', 'a64_poll', 'c->tpidr_el0 =', 'a64_cas', 'a64_ld', 'A64_PTR', '__atomic_store'):
        if bad in re.sub(r'__atomic_load_n\(\([\w ]+\*\)A64_PTR\(', '', b): print('skip', n, 'uses', bad); return None
    vr = sorted({int(x) for x in re.findall(r'c->vreg\[(\d+)\]', b)}); xr = {int(x) for x in re.findall(r'c->x\[(\d+)\]', b)}
    if len(re.findall(r'c->vreg\[', b)) != len(re.findall(r'c->vreg\[\d+\]', b)) or len(re.findall(r'c->x\[', b)) != len(re.findall(r'c->x\[\d+\]', b)): print('skip', n, 'computed register'); return None
    if 'A64_PLT_X16_X17' in b: xr |= {16, 17}
    xr = sorted(xr)
    for r, f in IDIOMS:
        b, k = r.subn(both(f), b); cnt[f.__code__.co_firstlineno] = k
    b, k = BYEL.subn(lambda m: 'K5_FAST(k5_fmls_lane(c->vreg[%s],c->vreg[%s],(const uint8_t*)c->vreg[%s]+%s,K5_NX);) K5_REF(%s)' % (m[6], m[1], m[2], m[3], m[0]) if m[4] == m[5] == m[6] else m[0], b)
    decl = set(re.findall(r'\b(f_[0-9a-f]{8})\b', b)); imps = set(re.findall(r'\b(imp_\w+)', b))
    out_l = []; calls = 0
    for i, l in enumerate(b.split('\n')):
        def call(stmt, target='0'):
            nonlocal calls; calls += 1
            return 'K5_CALL(%d, %s, %s);' % (i + 2, target, stmt)
        l = re.sub(r'if \(__builtin_expect\(hos_plt_trace_on, 0\)\) (f_[0-9a-f]{8})\(c\); else (imp_\w+)\(c\);', lambda m: call('if (__builtin_expect(hos_plt_trace_on, 0)) %s(rc); else %s(rc);' % (m[1], m[2])), l)
        l = re.sub(r'A64_ICALL\(c, (\w+)\);', lambda m: call('A64_ICALL(rc, %s);' % m[1], m[1]), l)
        l = re.sub(r'A64_IJUMP\(c, (\w+|c->x\[\d+\])\); return;', lambda m: 'K5_TAIL(%d, %s, A64_IJUMP(rc, %s););' % (i + 2, m[1], m[1]), l)
        l = re.sub(r'a64_trap\(c, (\w+), (\w+)\); return;', lambda m: 'K5_TAIL(%d, 0, a64_trap(rc, %s, %s););' % (i + 2, m[1], m[2]), l)
        l = re.sub(r'TAILCALL\((f_[0-9a-f]{8})\);', lambda m: 'K5_TAIL(%d, 0, %s(rc););' % (i + 2, m[1]), l)
        l = re.sub(r'\b(f_[0-9a-f]{8}|imp_\w+)\(c\);', lambda m: call('%s(rc);' % m[1]), l)
        l = re.sub(r'\breturn;', 'K5_RET;', l)
        out_l.append(l)
    b = '\n'.join(out_l)
    odd = [l for l in b.split('\n') if 'return' in l or re.search(r'\b(f_[0-9a-f]{8}|imp_\w+|A64_I\w+|a64_trap)\(c\b', l)]
    if odd: print('skip', n, 'form:', odd[0].strip()[-200:]); return None
    for h in set(re.findall(r'\b([A-Za-z_]\w*)\(', re.sub(r'\b(f_[0-9a-f]{8}|imp_\w+|a64_trap)\(rc\b', '', b))):
        if SLOW.match(h): continue
        if re.match(r'(a64_v?fpx|a64_v?fcmp|recomp_fp|recomp_fixed)', h) and h not in DEFINED: print('skip', n, 'no native form', h); return None
        if h not in KNOWN and h not in DEFINED and h not in PURE and not h.startswith(('_mm_', 'K5_', 'k5_', 'A64_VM', '__builtin')): print('skip', n, 'unknown helper', h); return None
    s = 'NK void k5_in_%s(Ctx *d, const Ctx *s) { %s %s }\n' % (n, ' '.join('d->x[%d] = s->x[%d];' % (i, i) for i in xr), ' '.join('a64_vm_st(d->vreg[%d], A64_VM_LD(s->vreg[%d]));' % (i, i) for i in vr))
    fall = '' if re.search(r'(K5_RET;|goto \w+;|K5_TAIL\(.*\)|\})\s*$', b) else '\n'
    f = 'K5_FN(%s) {\n    K5_ENTER(%s)\n%s\n    K5_RET;\n}\n' % (n, n, b)
    f = '#define K5_SYNC k5_in_%s\n#define K5_NX %d\n' % (n, n in NAN) + f + '#undef K5_SYNC\n#undef K5_NX\n'
    stat[n] = dict(lines=b.count('\n'), calls=calls, tails=b.count('K5_TAIL('), fast=b.count('K5_FAST('), est_left=b.count('recomp_fp_estimate') - b.count('K5_REF({ uint32_t _a[2],_r[2]; memcpy') , size=len(b))
    return decl | {'f_' + n}, imps, s, f
B = [(n, r) for n in names for r in [build(n)] if r]
for f in os.listdir(out):
    if re.match(r'k5_(on|chk)_\d+\.c$', f): os.remove(os.path.join(out, f))
# about equal pieces, so the compiles run side by side
parts = []; order = sorted(B, key=lambda z: -len(z[1][3])); k = int(sys.argv[1]) if len(sys.argv) > 1 else 6
parts = [[] for _ in range(k)]
for z in order: min(parts, key=lambda p: sum(len(y[1][3]) for y in p)).append(z)
for i, p in enumerate(parts):
    p.sort(key=lambda z: z[0])
    d = sorted(set().union(*(z[1][0] for z in p))); im = sorted(set().union(*(z[1][1] for z in p)))
    body = '#include "k5_model.h"\n' + ''.join('void %s(Ctx *A64_NOESC);\n' % x for x in d) + ''.join('void %s(Ctx *A64_NOESC);\n' % x for x in im) + ''.join(z[1][2] for z in p)
    for v, defs in (('on', [('K5_V_ON', 'k5_ops.h')]), ('chk', [('K5_V_REF', 'k5_ops.h'), ('K5_V_NAT', 'k5_ops.h')])):
        t = '/* generated by gen_k5.py: %s */\n' % ' '.join(z[0] for z in p)
        open(os.path.join(out, 'k5_body_%d.h' % i), 'w', newline='\n').write(t + ''.join(z[1][3] for z in p))
        s = t + '#if defined(__clang__)\n#pragma clang attribute push(__attribute__((target("avx2,fma"))), apply_to = function)\n#endif\n' + body
        for dd, h in defs: s += '#define %s\n#include "%s"\n#include "k5_body_%d.h"\n#include "k5_ops_end.h"\n#undef %s\n' % (dd, h, i, dd)
        open(os.path.join(out, 'k5_%s_%d.c' % (v, i)), 'w', newline='\n').write(s + '#if defined(__clang__)\n#pragma clang attribute pop\n#endif\n')
for i in range(k, 20):
    try: os.remove(os.path.join(out, 'k5_body_%d.h' % i))
    except OSError: pass
L = [z[0] for z in B]
open(os.path.join(out, 'k5_list.h'), 'w', newline='\n').write('/* generated by gen_k5.py */\n#define K5_EACH(X) \\\n' + ' \\\n'.join('    X(%s)' % n for n in L) + '\n')
open(os.path.join(out, 'k5_hooks.c'), 'w', newline='\n').write('/* generated by gen_k5.py: the entry of every k5 function */\n#include "k5_model.h"\n#include "hos.h"\n#include "k5_list.h"\n#include "k5_entry.h"\n' + ''.join('ENTRY_HOOK(0x%s) { return K5_ENTRY(%s); }\n' % (n, n) for n in L))
for n in L: print(n, stat[n])
print(len(L), 'functions')
