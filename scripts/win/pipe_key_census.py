"""How many of a run's graphics pipelines differ only in one part of the pipeline key (desk tool, no game run).

Reads a work folder's afterglow_pipelines.bin (PipeNote) and afterglow_pipeline_states.bin (StateRec). Rebuilds each
note's key as gpu/vk/vk_draw.cpp pipeline_key() does on a GPU with EDS3 (the vertex stage's loaded attributes are found
by matching the stored key), then counts the distinct keys with each part left out.
NvnState offsets are those of sizeof(PipeNote) 27120; a note whose key is not rebuilt is reported, not guessed.
Usage: python scripts/win/pipe_key_census.py <folder> [--states]   (--states: the state list alone, keys approximated)
"""
import struct
import sys
from collections import Counter, defaultdict

M64 = (1 << 64) - 1


def mix(h, v):
    h ^= (v + 0x9E3779B97F4A7C15 + ((h << 6) & M64) + (h >> 2)) & M64
    return (h * 0xFF51AFD7ED558CCD) & M64


NOTE = 27120
S0 = 80  # NvnState inside PipeNote
OFF_VATTR, OFF_NVATTR, OFF_VSTREAM, OFF_PATCH = 24792, 24856, 24860, 25984
OFF_BLEND, OFF_COLOR, OFF_CHMASK, OFF_MS, OFF_POLY, OFF_DS = 24696, 24760, 24764, 24768, 24780, 24784
OFF_CLAMP = 25972
PATCH_LIST = 10


def topo_class(t):
    if t == 0:
        return 0
    if t in (1, 2, 6, 7):
        return 1
    if t == PATCH_LIST:
        return 3
    return 2


def read_notes(path):
    d = open(path, "rb").read()
    stamp, size = struct.unpack_from("<QQ", d, 0)
    assert size == NOTE, size
    out = []
    for at in range(16, len(d) - NOTE + 1, NOTE):
        key, prog, variant = struct.unpack_from("<QQQ", d, at)
        topo, n, samples, depth_format, has_depth = struct.unpack_from("<5I", d, at + 24)
        cf = struct.unpack_from("<8I", d, at + 44)
        s = at + S0
        vattr = struct.unpack_from("<16I", d, s + OFF_VATTR)
        nvattr = struct.unpack_from("<i", d, s + OFF_NVATTR)[0]
        vs = struct.unpack_from("<32I", d, s + OFF_VSTREAM)
        stride, div = vs[0::2], vs[1::2]
        patch = struct.unpack_from("<i", d, s + OFF_PATCH)[0]
        blend = struct.unpack_from("<8Q", d, s + OFF_BLEND)
        color = struct.unpack_from("<I", d, s + OFF_COLOR)[0]
        chmask = struct.unpack_from("<I", d, s + OFF_CHMASK)[0]
        a2c = d[s + OFF_MS + 2]
        poly = struct.unpack_from("<I", d, s + OFF_POLY)[0]
        ds = struct.unpack_from("<Q", d, s + OFF_DS)[0]
        clamp = d[s + OFF_CLAMP]
        out.append(dict(key=key, prog=prog, variant=variant, topo=topo, n=n, samples=samples, depth_format=depth_format,
                        has_depth=has_depth, cf=cf[:n], vattr=vattr, nvattr=nvattr, stride=stride, div=div, patch=patch,
                        blend_en=color & 0xFF, blend=blend, chmask=chmask, a2c=a2c, poly_mode=(poly >> 3) & 3,
                        cull=poly & 3, front=(poly >> 2) & 1, ds=ds, clamp=clamp))
    return stamp, out


def read_states(path):
    d = open(path, "rb").read()
    assert d[:8] == b"HKSTATE1", d[:8]
    size = struct.unpack_from("<I", d, 8)[0]
    assert size == 528, size
    out = []
    for at in range(12, len(d) - 528 + 1, 528):
        code = struct.unpack_from("<4Q", d, at)
        variant = struct.unpack_from("<Q", d, at + 32)[0]
        mesh, topo, n, samples, depth_format, has_depth = struct.unpack_from("<6I", d, at + 40)
        cf = struct.unpack_from("<8I", d, at + 64)
        ctypes = d[at + 96:at + 104]
        vattr = struct.unpack_from("<16I", d, at + 168)
        div = struct.unpack_from("<16I", d, at + 300)
        nvattr = struct.unpack_from("<I", d, at + 232)[0]
        nanswers, nquestions = struct.unpack_from("<2I", d, at + 388)
        out.append(dict(code=code, variant=variant, mesh=mesh, topo=topo, n=n, samples=samples, depth_format=depth_format,
                        cf=cf[:n], ctypes=bytes(ctypes), vattr=vattr, nvattr=nvattr, div=div, nanswers=nanswers,
                        nquestions=nquestions))
    return out


def key_of(nt, mask, mesh):
    k = mix(mix(nt["prog"], nt["variant"]), (topo_class(nt["topo"]) << 8) | nt["samples"])
    if nt["topo"] == PATCH_LIST:
        k = mix(k, nt["patch"] & M64)
    if not mesh:
        for i in range(16):
            if mask >> i & 1:
                k = mix(k, (nt["vattr"][i] << 8) | (1 if i < nt["nvattr"] else 0))
        for i in range(16):
            k = mix(k, nt["div"][i])
    for f in nt["cf"]:
        k = mix(k, f)
    return mix(k, nt["depth_format"])


def find_mask(nt, cache):
    for cand in cache.get(nt["prog"], []):
        if key_of(nt, cand[0], cand[1]) == nt["key"]:
            return cand
    if key_of(nt, 0, True) == nt["key"]:
        return (0, True)
    slots = [i for i in range(16) if i < nt["nvattr"] or nt["vattr"][i]]
    if len(slots) > 16:
        return None
    for sub in range(1 << len(slots)):
        mask = 0
        for j, i in enumerate(slots):
            if sub >> j & 1:
                mask |= 1 << i
        if key_of(nt, mask, False) == nt["key"]:
            return (mask, False)
    return None


def main():
    folder = sys.argv[1]
    stamp, notes = read_notes(folder + "/afterglow_pipelines.bin")
    states = read_states(folder + "/afterglow_pipeline_states.bin")
    print(f"notes {len(notes)} (stamp {stamp}), state records {len(states)}")
    cache = defaultdict(list)
    bad = 0
    for nt in notes:
        r = find_mask(nt, cache)
        if r is None:
            bad += 1
            nt["mask"], nt["mesh"] = None, None
            continue
        if r not in cache[nt["prog"]]:
            cache[nt["prog"]].append(r)
        nt["mask"], nt["mesh"] = r
    print(f"keys rebuilt: {len(notes) - bad} of {len(notes)}; mesh-or-fallback {sum(1 for n in notes if n['mesh'])}")
    notes = [n for n in notes if n["mask"] is not None]

    # join with the state list (written in the same call, same order) to get the stage codes and colour types
    same_order = len(states) == len(notes) and all(
        s["topo"] == n["topo"] and s["n"] == n["n"] and s["samples"] == n["samples"] and s["depth_format"] == n["depth_format"]
        and tuple(s["cf"]) == tuple(n["cf"]) and s["variant"] == n["variant"] and s["vattr"] == n["vattr"]
        for s, n in zip(states, notes))
    print(f"state list joins the notes record by record: {same_order}")

    def part(n, name):
        if name == "prog":
            return (n["prog"], n["variant"])
        if name == "topo":
            return (topo_class(n["topo"]), n["patch"] if n["topo"] == PATCH_LIST else None)
        if name == "samples":
            return n["samples"]
        if name == "vfmt":
            return None if n["mesh"] else tuple((n["vattr"][i], i < n["nvattr"]) for i in range(16) if n["mask"] >> i & 1)
        if name == "div":
            return None if n["mesh"] else tuple(n["div"])
        if name == "cfmt":
            return tuple(n["cf"])
        if name == "dfmt":
            return n["depth_format"]
        raise KeyError(name)

    parts = ["prog", "topo", "samples", "vfmt", "div", "cfmt", "dfmt"]
    total = len(notes)
    print(f"\npipelines {total}")
    print(f"distinct programs (p.key) {len({n['prog'] for n in notes})}, program variants (p.key, variant) "
          f"{len({(n['prog'], n['variant']) for n in notes})}")
    if same_order:
        for s, n in zip(states, notes):
            n["code"], n["ctypes"], n["smesh"] = s["code"], s["ctypes"], s["mesh"]
        print(f"distinct stage-code sets (code[4]) {len({n['code'] for n in notes})}; "
              f"(code[4], variant) {len({(n['code'], n['variant']) for n in notes})}")
        codes = {n["code"] for n in notes}
        print(f"distinct stages among them: vertex / mesh {len({c[0] for c in codes})}, fragment {len({c[1] for c in codes if c[1]})}")
        # programs from the same stage code that differ in what they were translated for (input types / output types)
        by_code = defaultdict(set)
        for n in notes:
            by_code[n["code"]].add(n["prog"])
        multi = {c: v for c, v in by_code.items() if len(v) > 1}
        print(f"stage-code sets translated as more than one program (input / output types): {len(multi)} sets, "
              f"{sum(len(v) for v in multi.values())} programs")
        by_prog = defaultdict(set)
        for n in notes:
            by_prog[n["prog"]].add(n["variant"])
        mv = {p: v for p, v in by_prog.items() if len(v) > 1}
        print(f"programs with more than one texture-answer variant: {len(mv)}, variants {sum(len(v) for v in mv.values())}")
        print(f"notes with variant != 0: {sum(1 for n in notes if n['variant'])}")

    print("\nleft out of the key -> distinct pipelines (saved)")
    groups = [["topo"], ["samples"], ["vfmt"], ["div"], ["vfmt", "div"], ["cfmt"], ["dfmt"], ["cfmt", "dfmt"],
              ["vfmt", "div", "topo"], ["vfmt", "div", "topo", "samples"], ["vfmt", "div", "topo", "samples", "cfmt", "dfmt"]]
    for g in groups:
        rest = [p for p in parts if p not in g]
        k = {tuple(part(n, p) for p in rest) for n in notes}
        print(f"  {'+'.join(g):40s} {len(k):4d}  (-{total - len(k)})")
    # pipelines that differ ONLY in one part from at least one other pipeline
    print("\npipelines that share every other part with another pipeline (differ only in this part)")
    for p in parts[1:]:
        rest = [q for q in parts if q != p]
        c = Counter(tuple(part(n, q) for q in rest) for n in notes)
        print(f"  {p:10s} {sum(v for v in c.values() if v > 1):4d} pipelines in {sum(1 for v in c.values() if v > 1)} groups")
    if same_order:
        rest = [q for q in parts if q != "prog"]
        c = Counter((n["code"],) + tuple(part(n, q) for q in rest) for n in notes)
        print(f"  {'program (same code, other types or answers)':10s} {sum(v for v in c.values() if v > 1)} pipelines in "
              f"{sum(1 for v in c.values() if v > 1)} groups")

    # what is dynamic already: how many values each takes (each would be a pipeline without EDS3 / core dynamic state)
    print("\nvalues of state that is dynamic already (EDS1/2/3), across the notes")
    for name in ["blend_en", "chmask", "poly_mode", "a2c", "clamp", "cull", "front", "ds"]:
        print(f"  {name:10s} {len({n[name] for n in notes})} values")
    print(f"  stride     {len({n['stride'] for n in notes})} values")
    print("\nkey parts: values")
    for p in parts:
        print(f"  {p:10s} {len({part(n, p) for n in notes})}")
    print(f"  samples: {Counter(n['samples'] for n in notes)}")
    print(f"  topology class: {Counter(topo_class(n['topo']) for n in notes)}; topologies {Counter(n['topo'] for n in notes)}")
    print(f"  divisors nonzero in {sum(1 for n in notes if any(n['div']))} notes; values {Counter(d for n in notes for d in n['div'] if d)}")
    print(f"  colour target counts {Counter(n['n'] for n in notes)}; depth formats {Counter(n['depth_format'] for n in notes)}")


if __name__ == "__main__" and len(sys.argv) == 2:
    main()


def states_only(path):
    """A state list alone (no matching notes): keys approximated with every attribute slot (the loaded mask is not in it)"""
    st = read_states(path)
    def parts(r):
        return dict(prog=(r["code"], r["ctypes"], r["mesh"], r["variant"]), topo=topo_class(r["topo"]), samples=r["samples"],
                    vfmt=None if r["mesh"] else tuple((r["vattr"][i], i < r["nvattr"]) for i in range(16)) + r["div"],
                    cfmt=tuple(r["cf"]), dfmt=r["depth_format"])
    ps = [parts(r) for r in st]
    names = ["prog", "topo", "samples", "vfmt", "cfmt", "dfmt"]
    keys = {tuple(p[n] for n in names) for p in ps}
    print(f"state records {len(st)}; pipelines (approximate keys) {len(keys)}; stage-code sets {len({r['code'] for r in st})}; "
          f"programs incl. variants {len({p['prog'] for p in ps})}")
    uniq = [dict(zip(names, k)) for k in keys]
    for g in [["topo"], ["samples"], ["vfmt"], ["vfmt", "topo", "samples"], ["cfmt"], ["dfmt"], ["cfmt", "dfmt"]]:
        rest = [n for n in names if n not in g]
        k = {tuple(u[n] for n in rest) for u in uniq}
        print(f"  {'+'.join(g):30s} {len(k):4d}  (-{len(uniq) - len(k)})")
    by_code = defaultdict(set)
    for p in ps:
        by_code[p["prog"][0]].add(p["prog"])
    print(f"  stage-code sets translated as more than one program (types / answers): "
          f"{sum(1 for v in by_code.values() if len(v) > 1)} sets, {sum(len(v) for v in by_code.values() if len(v) > 1)} programs")


if __name__ == "__main__" and len(sys.argv) > 2 and sys.argv[2] == "--states":
    states_only(sys.argv[1] + "/afterglow_pipeline_states.bin")
