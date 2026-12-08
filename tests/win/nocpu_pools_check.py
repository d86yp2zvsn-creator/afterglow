"""RX_VK_NOCPU_DEVICE's bookkeeping without the game or a GPU (gpu/vk/nocpu_pools.h): builds and runs
tests/win/nocpu_pools_test.cpp, then a syntax check, with the DLL build's flags, of the sources the switch touches
(vk_memory.cpp, vk_texture.cpp, vk_xfer.cpp, vk_replay.cpp). No objects of the DLL are written.

  tests\\win\\nocpu_pools_check.cmd [--work <folder>] [--no-syntax]   (default WORK_DIR; its nocpu_pools folder)
"""
import argparse
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(REPO, "scripts"))
import env  # noqa: E402
from guest_page_windows_check import BASE, VK, includes  # noqa: E402


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--work", default=env.WORK_DIR)
    ap.add_argument("--no-syntax", action="store_true", help="skip the syntax check of the sources the switch touches")
    a = ap.parse_args()
    out = os.path.join(a.work, "nocpu_pools")
    os.makedirs(out, exist_ok=True)
    exe = os.path.join(out, "nocpu_pools_test.exe")
    r = subprocess.run(BASE + ["-O1", "-Wall", "-Wextra", "-I" + VK, os.path.join(HERE, "nocpu_pools_test.cpp"), "-o", exe])
    if r.returncode:
        print("FAIL: the test did not build")
        return 1
    p = subprocess.run([exe], capture_output=True, text=True)
    print(p.stdout.strip())
    fails = 1 if p.returncode else 0
    if not a.no_syntax:
        flags = BASE + ["-DVK_NO_PROTOTYPES", "-DAGVK_BUILDING", "-DAGVK_INCLUDES=2", "-DNDEBUG", "-DAFTERGLOW_SHADER_STAMP=0x0ull",
                        "-Wno-everything", "-fsyntax-only"] + includes()
        for name in ("vk_memory.cpp", "vk_texture.cpp", "vk_xfer.cpp", "vk_replay.cpp"):
            r = subprocess.run(flags + [os.path.join(VK, name)])
            print("syntax gpu/vk/%s: %s" % (name, "ok" if r.returncode == 0 else "FAIL"))
            fails += r.returncode != 0
    print("nocpu_pools_check: %s" % ("ok" if not fails else "%d FAILED" % fails))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
