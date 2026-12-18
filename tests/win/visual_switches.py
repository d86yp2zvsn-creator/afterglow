"""The two visual-bug switches of notes/afterglow/THREADS.md (dusk-recomp), "Wall stripes and ghost letters", without the game:

- RX_VK_INVARIANT=1 (gpu/vk/vk_coopmat.cpp, mma_layout.h position_invariant_wanted): the choice from the card's vendor id and
  the two variables, NVIDIA off unless the switch is on, every other card as before; and the program cache keeps the two
  arms apart (scripts/check_translation_env.py lists it as a hashed mode, not under "NOT IN THE STAMP").
- RX_VK_WRITE_TEXELS_FLUSH=1 / RX_VK_LOG_WRITE_TEXELS=1 (gpu/vk/vk_replay.cpp write_texels, vk_texture.cpp
  texture_flush_for_cpu_write): no desk test of the effect (it needs the renderer, a device and the game's text cache);
  the three changed renderer files are compiled here with afterglow_vk.dll's flags (-fsyntax-only), so a build slot is not
  spent on a typo.

  tests\\win\\visual_switches.cmd [--work <folder>] [--no-compile]   (default WORK_DIR\\tests\\visual_switches)
Exit 0: passed; 1: a check failed.
"""
import argparse
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(REPO, "scripts"))
import win_build  # noqa: E402
VK = os.path.join(REPO, "gpu", "vk")

fails = []


def check(what, ok, detail=""):
    print("  %-4s %s%s" % ("ok" if ok else "FAIL", what, (": " + detail) if detail and not ok else ""))
    if not ok:
        fails.append(what)


def run(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace", **kw)


def dll_flags():
    spirv, headers, vma = (os.environ[k] for k in ("SPIRV_HEADERS_DIR", "VULKAN_HEADERS_DIR", "VMA_DIR"))
    inc = [os.path.join(VK, "compat"), os.path.join(REPO, "gpu", "compat"), os.path.join(VK, "eden"),
           os.path.join(REPO, "gpu", "third_party", "suyu"), os.path.join(VK, "sirit", "include"), os.path.join(VK, "sirit", "src"),
           os.path.join(spirv, "include"), os.path.join(spirv, "include", "spirv", "unified1"), os.path.join(headers, "include"),
           os.path.join(vma, "include"), VK, os.path.join(REPO, "third_party", "stb")]
    return ([win_build.tool("clang++")] + win_build.target() + win_build.runtime_flags() +
            ["-std=c++20", "-O0", "-DVK_NO_PROTOTYPES", "-DAGVK_BUILDING", "-DAGVK_INCLUDES=2", "-DNDEBUG",
             "-Wno-everything", "-Wformat"] + ["-I" + i for i in inc])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--work", default=os.path.join(os.environ.get("WORK_DIR", r"C:\dusk\afterglow-work"), "tests", "visual_switches"))
    ap.add_argument("--no-compile", action="store_true", help="skip the -fsyntax-only compiles of the renderer files")
    a = ap.parse_args()
    os.makedirs(a.work, exist_ok=True)

    print("RX_VK_INVARIANT: the choice per card")
    exe = os.path.join(a.work, "visual_switches_test.exe")
    r = run([win_build.tool("clang++")] + win_build.target() + win_build.runtime_flags() +
            ["-std=c++20", "-O1", "-Wall", "-I" + os.path.join(VK, "eden"),
             os.path.join(HERE, "visual_switches_test.cpp"), "-o", exe, "-fuse-ld=lld"])
    check("build of visual_switches_test.cpp", r.returncode == 0, (r.stderr + r.stdout)[-2000:])
    if r.returncode == 0:
        r = run([exe])
        for line in r.stdout.splitlines():
            print("  " + line)
        check("the truth table", r.returncode == 0)

    print("RX_VK_INVARIANT: the program cache keeps the two arms apart")
    r = run([sys.executable, os.path.join(REPO, "scripts", "check_translation_env.py"), "--verbose"])
    out = r.stdout + r.stderr
    cut = out.find("NOT IN THE STAMP")
    listed = re.search(r"^\s+RX_VK_INVARIANT\s+mode:", out, re.M)
    check("check_translation_env.py lists RX_VK_INVARIANT as a hashed mode", listed is not None)
    check("RX_VK_INVARIANT is not under NOT IN THE STAMP", cut < 0 or "RX_VK_INVARIANT " not in out[cut:])
    if cut >= 0:   # (the checker's other findings: reported, not this test's)
        others = [l.split()[0] for l in out[cut:].splitlines()[1:] if l.startswith("  ") and l.split()]
        print("  note: check_translation_env.py also reports %s (not this change's)" % ", ".join(others))

    if not a.no_compile:
        print("the changed renderer files compile (afterglow_vk.dll's flags, -fsyntax-only)")
        flags = dll_flags()
        for f in ("vk_coopmat.cpp", "vk_texture.cpp", "vk_replay.cpp"):
            r = run(flags + ["-fsyntax-only", os.path.join(VK, f)])
            err = (r.stderr + r.stdout).strip()
            check("%s: no error and no format warning" % f, r.returncode == 0 and "warning" not in err, err[-3000:])

    print("passed" if not fails else "FAILED: " + "; ".join(fails))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
