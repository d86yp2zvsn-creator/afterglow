"""The renderer's buffer names in HOS_MEM_REPORT (gpu/vk/mem_tags.h, vk_vma.cpp) without the game or a GPU: builds
tests/win/vk_mem_tags_test.cpp twice, with host/win/mem_report.c (an exe exporting hos_mem_tag / hos_mem_untag, as the
game's) and without it, and checks:
- the lookup: nothing with HOS_MEM_REPORT unset or 0, both functions (the exe's own) when set, nothing from an exe with one
  export or none;
- the names the callers give, through the report (scripts/win/mem_report_read.py): a staging arena, three buffers in one
  VMA block ("(+2)"), a capture renamed to a spare and back, the page table, a readback destroyed (untagged);
then a syntax check, with the DLL build's flags, of the sources that name buffers (vk_vma, vk_memory, vk_texture, vk_draw).

  tests\\win\\vk_mem_tags.cmd [--keep] [--no-syntax]
"""
import argparse
import os
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(REPO, "scripts"))
sys.path.insert(0, os.path.join(REPO, "scripts", "win"))
import win_build  # noqa: E402
import mem_report_read  # noqa: E402
from guest_page_windows_check import BASE, VK, includes  # noqa: E402

fails = 0


def expect(case, ok, why=""):
    global fails
    print("%-4s %s%s" % ("ok" if ok else "FAIL", case, "" if ok else ": " + why))
    fails += not ok


def run(exe, out, mode, report=None):
    e = {k: v for k, v in os.environ.items() if not k.upper().startswith("HOS_MEM_")}
    if report is not None:
        e["HOS_MEM_REPORT"] = str(report)
        e["HOS_MEM_REPORT_STEP_MB"] = "0"
    r = subprocess.run([exe, mode], cwd=out, env=e, capture_output=True, text=True, encoding="utf-8", errors="replace",
                       timeout=120, creationflags=subprocess.CREATE_NO_WINDOW)
    log = os.path.join(out, "%s_%s_%s.log" % (os.path.basename(exe)[:-4], mode, report))
    with open(log, "w", encoding="utf-8") as f:
        f.write(r.stdout)
    return r, log


def build(out):
    cc = ["clang"] + win_build.target() + ["-fms-runtime-lib=static", "-O2", "-g0", "-D_CRT_SECURE_NO_WARNINGS", "-Wall"]
    cxx = ["clang++"] + win_build.target() + ["-fms-extensions", "-fms-runtime-lib=static", "-std=c++20", "-O2", "-g0",
                                              "-D_CRT_SECURE_NO_WARNINGS", "-Wall", "-Wextra", "-fuse-ld=lld", "-I" + VK]
    obj = os.path.join(out, "mem_report.o")
    test = os.path.join(HERE, "vk_mem_tags_test.cpp")
    with_exe, without_exe = os.path.join(out, "vk_mem_tags_test.exe"), os.path.join(out, "vk_mem_tags_noexp.exe")
    for cmd in (cc + ["-c", os.path.join(REPO, "host", "win", "mem_report.c"), "-o", obj],
                cxx + [test, obj, "-o", with_exe],
                cxx + ["-DNO_EXPORTS", test, "-o", without_exe]):
        r = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
        expect("build %s" % os.path.basename(cmd[-1]), r.returncode == 0 and not r.stderr.strip(), (r.stderr + r.stdout)[-2000:])
        if r.returncode:
            raise SystemExit(1)
    return with_exe, without_exe


def check_find(with_exe, without_exe, out):
    for exe, report, want in ((with_exe, None, "tag=0 untag=0"), (with_exe, 0, "tag=0 untag=0"),
                              (with_exe, 600, "tag=1 untag=1"), (without_exe, 600, "tag=0 untag=0")):
        r, _ = run(exe, out, "find", report)
        name = "%s, HOS_MEM_REPORT=%s" % (os.path.basename(exe), "unset" if report is None else report)
        expect(name + ": " + want + ", self-checks pass",
               r.returncode == 0 and "fns: " + want in r.stdout and "FAIL" not in r.stdout, r.stdout[-800:] + r.stderr[-400:])


def check_names(with_exe, out):
    r, log = run(with_exe, out, "names", 600)
    expect("names: the test ran", r.returncode == 0 and "FAIL" not in r.stdout, r.stdout[-800:] + r.stderr[-400:])
    reports, _ = mem_report_read.read(log)
    truths = [line.split(" ", 2)[1:] for line in r.stdout.splitlines() if line.startswith("truth: ")]
    expect("names: two reports", len(reports) == 2, "%d reports" % len(reports))
    for rep, (why, body) in zip(reports, truths):
        for item in body.split(","):
            addr, want, more = item.split()
            want = "" if want == "-" else want
            p = next((q for q in rep["private"] if 0 <= int(addr, 16) - int(q[0], 16) < 0x10000), None)
            expect("%s report: block %s named %s" % (why, addr, ("%s (+%s)" % (want, more)) if want else "by no tag"),
                   p is not None and p[6] == want and p[7] == int(more), "the list has %s" % (p,))
        got = sorted(t["name"] for t in rep["tagged"] or [])
        want_names = sorted(i.split()[1] for i in body.split(",") if i.split()[1] != "-")
        expect("%s report: tagged names %s" % (why, want_names), got == want_names, str(got))


def check_syntax():
    flags = BASE + ["-DVK_NO_PROTOTYPES", "-DAGVK_BUILDING", "-DAGVK_INCLUDES=2", "-DNDEBUG", "-DAFTERGLOW_SHADER_STAMP=0x0ull",
                    "-Wno-everything", "-fsyntax-only"] + includes()
    for name in ("vk_vma.cpp", "vk_memory.cpp", "vk_texture.cpp", "vk_draw.cpp"):
        r = subprocess.run(flags + [os.path.join(VK, name)], capture_output=True, text=True, encoding="utf-8", errors="replace")
        expect("syntax gpu/vk/%s" % name, r.returncode == 0, (r.stderr + r.stdout)[-1500:])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--keep", action="store_true", help="keep the temporary build folder")
    ap.add_argument("--no-syntax", action="store_true", help="skip the syntax check of the DLL's sources")
    a = ap.parse_args()
    out = tempfile.mkdtemp(prefix="vk_mem_tags_")
    try:
        with_exe, without_exe = build(out)
        check_find(with_exe, without_exe, out)
        check_names(with_exe, out)
        if not a.no_syntax:
            check_syntax()
    finally:
        if a.keep:
            print("kept: " + out)
        else:
            shutil.rmtree(out, ignore_errors=True)
    print("vk_mem_tags: %s" % ("all passed" if not fails else "%d FAILED" % fails))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
