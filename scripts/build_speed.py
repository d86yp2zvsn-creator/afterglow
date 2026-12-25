"""Speed knobs of build.py, all off by default. Objects built with a knob on go to a folder of their own (the tags below),
so objects with other flags are never linked together.

  AFTERGLOW_CHUNK_O3=1            lifted chunks at -O3 (with --chunk-opt O2)
  AFTERGLOW_HOT_O3=1              only the selective LTO chunks (AFTERGLOW_LTO_TOP) at -O3; the rest stay -O2
  AFTERGLOW_HELPERS_O2=1          gen helpers (a64_rt.c: a64_lookup, a64_icall_site ...; a64_suyu.c: the FP exact
                                  bodies and estimates) at -O2 -march=x86-64-v3 -mfma -ffp-contract=off, not -O1;
                                  default on, AFTERGLOW_HELPERS_O2=0 restores the -O1 objects
  AFTERGLOW_HOST_V3=1             host files with -march=x86-64-v3
  AFTERGLOW_LTO=thin|full         chunks and gen helpers as LTO bitcode (lld optimises them together at the link)
  AFTERGLOW_LTO_HOST=thin|full    host files as LTO bitcode
  AFTERGLOW_FUNC_SECTIONS=1       chunks one section per function (lld /OPT:ICF folds and /ORDER moves single functions)
  AFTERGLOW_PGO_GEN=1             chunks, gen helpers and host instrumented (IR-level, -fprofile-generate; the clang
                                  driver links clang_rt.profile from the toolchain); at run time HOS_PGO_WRITE=<s>
                                  writes the profile every <s> seconds (default 30, host/win/prof.c: the game never
                                  exits) to LLVM_PROFILE_FILE (relative: the run folder, headless_run's working dir)
  AFTERGLOW_PGO_USE=<.profdata>   chunks, gen helpers and host built with that profile (-fprofile-use); make it with
                                  scripts/win/pgo_merge.py, whose <.profdata>.json names the lift it was trained on:
                                  the build refuses a profile from another lift (AFTERGLOW_PGO_STALE_OK=1 builds anyway)
  AFTERGLOW_LINK_ORDER=<file>     lld /ORDER: these function symbols first, in this order (scripts/win/prof_report.py
                                  --order writes one; needs AFTERGLOW_FUNC_SECTIONS=1 to move single functions)
  AFTERGLOW_LTO_TOP=<n>           with AFTERGLOW_LTO=thin and AFTERGLOW_LINK_ORDER: only the chunks that define one of
                                  the first <n> symbols in the order file get -flto=thin; the rest stay native, so the
                                  LTO link keeps its small working set (about 3-4 GB RAM, 6-9 min). Never applied under
                                  AFTERGLOW_PGO_GEN=1 (LTO is off there). The chunk and lto_cache names carry top N and
                                  the order file's hash, so a flag change rebuilds and relinks in its own folders.
  AFTERGLOW_LINK_MAP=1            the linker's map beside the exe (afterglow.map): names the profiler's RVAs
  AFTERGLOW_CHUNK_MARCH=none|<cpu> chunks without -march=x86-64-v3 (none) or for that CPU (the gen helpers follow);
                                  with A64_FPX_FMA3=0 as well,
                                  chunks that run on x86-64 CPUs without AVX2 / FMA3 (A64_FPX_FMA3=0 is tagged too)
  AFTERGLOW_CHUNK_CAPTURE=<n>     chunks with -mllvm -capture-tracking-max-uses-to-explore=<n> (LLVM's default 100: past it
                                  a function's context pointer counts as escaped, rt/a64.h A64_NOESC; 1000 is a start)
  AFTERGLOW_FPX_PROBE=1           chunks and gen helpers with -DRECOMP_FPX_PROBE_STATS: every FPX1 gate and FP helper
                                  rejection counts why it took the exact body, and stderr gets a one-line summary every
                                  AFTERGLOW_FPX_PROBE_SECS (default 5) seconds. A diagnostic, compiled out otherwise;
                                  needs a lift made after the header change (the probe text lives in a64_suyu.h)
Every link writes afterglow.build.json beside the exe: the knobs and a stamp of the lifted C it was built from
(A/B pairs are valid only from the same lift).
  AFTERGLOW_LTO_JOBS=<n>          LTO backend threads at the link (default 4)
"""
import hashlib
import json
import os
import sys
import re

import env
sys.path.insert(0, str(env.REPO / "third_party" / "a64-kit" / "tools"))
import toolchain  # noqa: E402

WIN = os.name == "nt"
MAC = sys.platform == "darwin"   # (arm64: FMA is in the baseline; the separate roundings still must stay)

# (a lifted function's definition: "void f_%08x(Ctx ...) {" in third_party/a64-kit/lift/a64_lift.py; calls have no "void")
_FUNC_DEF = re.compile(r"\bvoid\s+f_([0-9A-Fa-f]{8})\s*\(")
# (sentinel: chunk_flags() with no lto argument uses the build's global AFTERGLOW_LTO)
_USE_LTO = object()


def _on(name):
    return os.environ.get(name, "").strip().lower() not in ("", "0", "off", "false", "no")


def _lto(name):
    v = os.environ.get(name, "").lower()
    if v in ("", "0"):
        return None
    if v not in ("thin", "full"):
        raise SystemExit("%s must be thin or full (is %r)" % (name, v))
    return v


def _file_hash(path, what):
    if not os.path.isfile(path):
        raise SystemExit("%s: no such file %r" % (what, path))
    with open(path, "rb") as f:
        return hashlib.sha1(f.read()).hexdigest()[:8]


def parse_order_symbols(path, limit=None):
    """The first <limit> symbols of an lld /ORDER file (blank lines and '#' comments skipped)."""
    out = []
    with open(path, encoding="utf-8") as f:
        for line in f:
            s = line.strip()
            if not s or s.startswith("#"):
                continue
            out.append(s)
            if limit and len(out) >= limit:
                break
    return out


def _hot_funcs(symbols):
    """The f_<8 hex> lifted-function symbols among <symbols>, normalised to lowercase 8 digits (host symbols ignored)."""
    hot = set()
    for s in symbols:
        m = re.fullmatch(r"f_([0-9A-Fa-f]{8})", s)
        if m:
            hot.add("f_%08x" % int(m.group(1), 16))
    return hot


def chunk_defines(text):
    """The lifted functions a chunk's C defines (not the ones it only calls)."""
    return {"f_%08x" % int(h, 16) for h in _FUNC_DEF.findall(text)}


def select_chunk_files(chunk_paths, symbols):
    """Chunk files that define one of the lifted functions in <symbols> (the selective ThinLTO set)."""
    hot = _hot_funcs(symbols)
    if not hot:
        return []
    selected = []
    for p in chunk_paths:
        try:
            with open(p, encoding="utf-8", errors="ignore") as f:
                text = f.read()
        except OSError:
            continue
        if chunk_defines(text) & hot:
            selected.append(p)
    return selected


def gen_stamp(gen_dir):
    """the lift's fingerprint (names, sizes and times of sa/gen): <exe>.build.json "gen" and the exe's version line"""
    h = hashlib.sha1()
    for f in sorted(os.listdir(gen_dir)):
        st = os.stat(os.path.join(gen_dir, f))
        h.update(("%s %d %d;" % (f, st.st_size, st.st_mtime_ns)).encode())
    return h.hexdigest()[:12]


class Speed:
    def __init__(self, chunk_opt):
        self.o3 = _on("AFTERGLOW_CHUNK_O3") and chunk_opt == "O2"
        self.helpers_o2 = os.environ.get("AFTERGLOW_HELPERS_O2", "1") != "0"
        self.fpx_probe = _on("AFTERGLOW_FPX_PROBE")
        self.host_v3 = _on("AFTERGLOW_HOST_V3")
        self.lto = _lto("AFTERGLOW_LTO")
        self.lto_host = _lto("AFTERGLOW_LTO_HOST")
        self.order = os.environ.get("AFTERGLOW_LINK_ORDER") or None
        self.order_hash = _file_hash(self.order, "AFTERGLOW_LINK_ORDER") if self.order else None
        top = os.environ.get("AFTERGLOW_LTO_TOP", "")
        self.lto_top = None
        if top not in ("", "0"):
            if not top.isdigit():
                raise SystemExit("AFTERGLOW_LTO_TOP must be a number (is %r)" % top)
            self.lto_top = int(top)
            if self.lto != "thin":
                raise SystemExit("AFTERGLOW_LTO_TOP needs AFTERGLOW_LTO=thin (is %r)" % self.lto)
            if not self.order:
                raise SystemExit("AFTERGLOW_LTO_TOP needs AFTERGLOW_LINK_ORDER (the order file names the hot chunks)")
        self.hot_o3 = _on("AFTERGLOW_HOT_O3")
        if self.hot_o3 and not (self.lto == "thin" and self.lto_top):
            raise SystemExit("AFTERGLOW_HOT_O3 needs AFTERGLOW_LTO=thin and AFTERGLOW_LTO_TOP")
        self.fsec = _on("AFTERGLOW_FUNC_SECTIONS")
        self.pgo_gen = _on("AFTERGLOW_PGO_GEN")
        self.pgo_use = os.environ.get("AFTERGLOW_PGO_USE") or None
        if self.pgo_gen and self.pgo_use:
            raise SystemExit("AFTERGLOW_PGO_GEN and AFTERGLOW_PGO_USE together")
        self.pgo_hash = _file_hash(self.pgo_use, "AFTERGLOW_PGO_USE") if self.pgo_use else None
        if self.pgo_gen and (self.lto or self.lto_host or self.lto_top):
            print("Build: LTO disabled under AFTERGLOW_PGO_GEN=1 (instrumented IR is not LTO)")
            self.lto = self.lto_host = self.lto_top = None
        self.map = _on("AFTERGLOW_LINK_MAP")
        self.lto_jobs = int(os.environ.get("AFTERGLOW_LTO_JOBS", "4"))
        self.march = os.environ.get("AFTERGLOW_CHUNK_MARCH") or None
        self.nofma = os.environ.get("A64_FPX_FMA3", "1") == "0"
        cap = os.environ.get("AFTERGLOW_CHUNK_CAPTURE", "")
        if cap not in ("", "0") and not cap.isdigit():
            raise SystemExit("AFTERGLOW_CHUNK_CAPTURE must be a number (is %r)" % cap)
        self.capture = int(cap) if cap.isdigit() and int(cap) else None

    def selective(self):
        """AFTERGLOW_LTO=thin + AFTERGLOW_LTO_TOP: only the hot chunks named by the order file are LTO bitcode."""
        return self.lto == "thin" and bool(self.lto_top)

    def select_chunks(self, chunk_paths):
        """Chunk files defining one of the first lto_top order symbols (the selective ThinLTO set)."""
        if not self.selective():
            return []
        return select_chunk_files(chunk_paths, parse_order_symbols(self.order, self.lto_top))

    def _pgo(self):
        if self.pgo_gen:
            return ["-fprofile-generate", "-DAFTERGLOW_PGO_GEN"]
        if self.pgo_use:   # (-fprofile-use reads the kind from the profile; hash mismatches are -Wbackend-plugin)
            return ["-fprofile-use=" + self.pgo_use, "-Wno-profile-instr-unprofiled", "-Wno-profile-instr-out-of-date",
                    "-Wno-backend-plugin"]
        return []

    # object folders: chunks (and everything else) in obj_<opt><chunk_tag>; helpers and host in a subfolder when a
    # knob of their own is on ("" = where the default build puts them)
    def chunk_tag(self):
        if self.lto:
            lto = ("_ltosel%d" % self.lto_top + ("_ord" + self.order_hash if self.order_hash else "")) \
                if self.selective() else ("_lto" + self.lto)
        else:
            lto = ""
        return ("_o3" if self.o3 else "") + ("_ho3" if self.hot_o3 else "") + lto + ("_fs" if self.fsec else "") + \
               ("_pgogen" if self.pgo_gen else "") + ("_pgo" + self.pgo_hash if self.pgo_hash else "") + \
               ("_m" + self.march if self.march else "") + ("_nofma" if self.nofma else "") + \
               ("_cap%d" % self.capture if self.capture else "") + ("_probe" if self.fpx_probe else "")

    def helper_tag(self):
        # (_o2f: -O2 with -mfma; a work dir's -O2 objects from before the FMA flag must not be reused)
        t = (("_o2f" if not self.nofma else "_o2") + ("_m" + self.march if self.march else "")) if self.helpers_o2 else ""
        return t + ("_probe" if self.fpx_probe else "")

    def host_tag(self):
        return ("_lto" + self.lto_host if self.lto_host else "") + ("_v3" if self.host_v3 else "")

    def chunk_flags(self, flags, lto=_USE_LTO):
        eff = self.lto if lto is _USE_LTO else lto
        flags = ["-O3" if f == "-O2" else f for f in flags] if self.o3 else list(flags)
        if self.march:
            flags = [f for f in flags if f != "-march=x86-64-v3"] + ([] if self.march == "none" else ["-march=" + self.march])
        return flags + (["-flto=" + eff] if eff else []) + (["-ffunction-sections"] if self.fsec else []) + \
            (["-mllvm", "-capture-tracking-max-uses-to-explore=%d" % self.capture] if self.capture else []) + \
            (["-DRECOMP_FPX_PROBE_STATS"] if self.fpx_probe else []) + self._pgo()

    def chunk_flags_for_chunk(self, flags, selected):
        """A chunk's flags: in selective mode only selected chunks get -flto=thin; otherwise the global AFTERGLOW_LTO."""
        if not self.selective():
            return self.chunk_flags(flags)
        if selected and self.hot_o3:
            flags = ["-O3" if f == "-O2" else f for f in flags]
        return self.chunk_flags(flags, lto="thin" if selected else None)

    def helper_flags(self, flags):
        if self.helpers_o2:
            flags = ["-O2" if f == "-O1" else f for f in flags]
            if MAC:
                flags = flags + ["-mcpu=apple-m1", "-ffp-contract=off"]
            elif self.march:
                flags = [f for f in flags if f != "-march=x86-64-v3"] + \
                        ([] if self.march == "none" else ["-march=" + self.march])
            else:
                flags = flags + ["-march=x86-64-v3"]
            if not MAC:   # (x86-64-v3 enables FMA; keep -ffp-contract=off even when A64_FPX_FMA3=0 drops -mfma)
                flags = flags + (["-mfma"] if not self.nofma else []) + ["-ffp-contract=off"]
        else:
            flags = list(flags)
        return flags + (["-DRECOMP_FPX_PROBE_STATS"] if self.fpx_probe else []) + \
            (["-flto=" + self.lto] if self.lto else []) + self._pgo()

    def host_flags(self):
        return (["-flto=" + self.lto_host] if self.lto_host else []) + (["-march=x86-64-v3"] if self.host_v3 else []) + \
            self._pgo()

    def link_flags(self, exe_path, cache_dir):
        f = []
        msvc = WIN and not toolchain.mingw()
        if self.lto or self.lto_host:
            lvl = "3" if self.o3 else "2"
            if msvc:
                f += ["-Wl,/opt:lldltojobs=%d" % self.lto_jobs, "-Wl,/opt:lldlto=" + lvl, "-Wl,/lldltocache:" + cache_dir,
                      "-Wl,/lldltocachepolicy:cache_size_bytes=4g"]   # (lld's default may fill 75 % of the free disk)
            else:
                f += ["-Wl,--thinlto-jobs=%d" % self.lto_jobs, "-Wl,--lto-O" + lvl, "-Wl,--thinlto-cache-dir=" + cache_dir,
                      "-Wl,--thinlto-cache-policy=cache_size_bytes=4g"]
        if self.pgo_gen:
            f += ["-fprofile-generate"]   # (the clang driver adds clang_rt.profile-x86_64.lib)
        if self.order:
            f += ["-Wl,/order:@" + self.order] if msvc else ["-Wl,--symbol-ordering-file=" + self.order]
        if self.map:
            base = os.path.splitext(exe_path)[0]
            f += ["-Wl,/MAP:" + base + ".map"] if msvc else ["-Wl,-Map=" + base + ".map"]
        return f

    def check_pgo(self, gen_dir):
        """AFTERGLOW_PGO_USE: the profile must come from this lift (its .json from scripts/win/pgo_merge.py)"""
        if not self.pgo_use:
            return
        side = self.pgo_use + ".json"
        try:
            with open(side, encoding="utf-8") as f:
                trained = json.load(f).get("gen")
        except (OSError, ValueError):
            trained = None
        now = gen_stamp(gen_dir)
        if trained != now and os.environ.get("AFTERGLOW_PGO_STALE_OK", "") in ("", "0"):
            raise SystemExit("AFTERGLOW_PGO_USE: %s was trained on lift %s, this lift is %s (%s; AFTERGLOW_PGO_STALE_OK=1 "
                             "builds anyway, hash mismatches lose those functions' counts)" % (
                                 self.pgo_use, trained, now, "no " + side if trained is None else "make a new profile"))
        print("Build: PGO profile %s, trained on lift %s%s" % (self.pgo_use, trained,
                                                                 "" if trained == now else " (STALE: this lift is %s)" % now))

    def stamp(self, gen_dir, opt_tag, chunk_cflags):
        """What an exe linked now is built from: <exe>.build.json's contents, and what build.py --check compares"""
        lk = os.path.join(gen_dir, "lift_knobs.txt")   # (scripts/lift.py: the AG_LIFT_* knobs of that lift)
        lift = open(lk, encoding="utf-8").read().strip() if os.path.isfile(lk) else None
        return {"gen": gen_stamp(gen_dir), "knobs": self.describe(), "obj": "obj_" + opt_tag,
                "chunk_cflags": " ".join(chunk_cflags),
                "helper_cflags": " ".join(self.helper_flags(["-O1", "-g0"])),
                "lift_knobs": lift}

    def write_stamp(self, exe_path, gen_dir, opt_tag, chunk_cflags):
        """<exe>.build.json: what this exe was built from (scripts/win/ab_run.py compares the gen stamps)"""
        with open(os.path.splitext(exe_path)[0] + ".build.json", "w") as f:
            json.dump(self.stamp(gen_dir, opt_tag, chunk_cflags), f, indent=1)

    def describe(self):
        helpers = "helpers -O2" + ("" if self.nofma or MAC else " -mfma") + \
                  ("" if not self.march else (" -march %s" % self.march))
        on = [n for n, v in (("chunks -O3", self.o3), ("hot selective LTO -O3", self.hot_o3), (helpers, self.helpers_o2),
                             ("host x86-64-v3", self.host_v3), ("LTO %s" % self.lto, self.lto),
                             ("selective LTO top %s" % self.lto_top, self.lto_top),
                             ("host LTO %s" % self.lto_host, self.lto_host), ("function sections", self.fsec),
                             ("PGO instrumented", self.pgo_gen), ("PGO profile %s" % self.pgo_use, self.pgo_use),
                             ("link order %s" % self.order, self.order), ("link map", self.map),
                             ("chunks -march %s" % self.march, self.march), ("no FMA3", self.nofma),
                             ("chunks capture tracking %s" % self.capture, self.capture),
                             ("FPX probe", self.fpx_probe)) if v]
        return ", ".join(on)
