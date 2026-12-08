"""The guest page table's windows without the game or a GPU (gpu/vk/guest_page_windows.h, notes/afterglow/VK_IMPORTS.md):
builds tests/win/guest_page_windows_test.cpp and runs it with RX_VK_GP_WINDOW_GB unset, 12, 32 and a bad value; then a
syntax check, with the DLL build's flags, of the two sources that read the layout (vk_memory.cpp: the table;
spirv_emit_context.cpp: the shaders' lookup). No objects of the DLL are written.

  tests\\win\\guest_page_windows_check.cmd [--work <folder>] [--no-syntax]   (default WORK_DIR; its guest_page_windows folder)
"""
import argparse
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(REPO, "scripts"))
import env  # noqa: E402

VK = os.path.join(REPO, "gpu", "vk")
BASE = ["clang++", "--target=x86_64-pc-windows-msvc", "-fms-extensions", "-fms-runtime-lib=static", "-std=c++20",
        "-D_CRT_SECURE_NO_WARNINGS"]


def includes():
    spirv, headers, vma = (os.environ[k] for k in ("SPIRV_HEADERS_DIR", "VULKAN_HEADERS_DIR", "VMA_DIR"))
    return ["-I" + p for p in (os.path.join(VK, "compat"), os.path.join(REPO, "gpu", "compat"), os.path.join(VK, "eden"),
                               os.path.join(REPO, "gpu", "third_party", "suyu"), os.path.join(VK, "sirit", "include"),
                               os.path.join(VK, "sirit", "src"), os.path.join(spirv, "include"),
                               os.path.join(spirv, "include", "spirv", "unified1"), os.path.join(headers, "include"),
                               os.path.join(vma, "include"), VK, os.path.join(REPO, "third_party", "stb"))]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--work", default=env.WORK_DIR)
    ap.add_argument("--no-syntax", action="store_true", help="skip the syntax check of vk_memory.cpp / spirv_emit_context.cpp")
    a = ap.parse_args()
    out = os.path.join(a.work, "guest_page_windows")
    os.makedirs(out, exist_ok=True)
    exe = os.path.join(out, "guest_page_windows_test.exe")
    src = os.path.join(HERE, "guest_page_windows_test.cpp")
    r = subprocess.run(BASE + ["-O1", "-Wall", "-Wextra", "-I" + VK, src, "-o", exe])
    if r.returncode:
        print("FAIL: the test did not build")
        return 1
    fails = 0
    for value, want in ((None, 16), ("12", 12), ("32", 32), ("12GB", 16), ("64", 16)):
        e = dict(os.environ)
        e.pop("RX_VK_GP_WINDOW_GB", None)
        if value is not None:
            e["RX_VK_GP_WINDOW_GB"] = value
        p = subprocess.run([exe, str(want)], env=e, capture_output=True, text=True)
        tail = p.stdout.strip().splitlines()[-1] if p.stdout.strip() else "(no output)"
        print("RX_VK_GP_WINDOW_GB=%s (expect %d GB): %s" % (value if value is not None else "(unset)", want, tail))
        if p.returncode:
            print(p.stdout)
            fails += 1
    if not a.no_syntax:
        flags = BASE + ["-DVK_NO_PROTOTYPES", "-DAGVK_BUILDING", "-DAGVK_INCLUDES=2", "-DNDEBUG", "-DAFTERGLOW_SHADER_STAMP=0x0ull",
                        "-Wno-everything", "-fsyntax-only"] + includes()
        for f in (os.path.join(VK, "vk_memory.cpp"),
                  os.path.join(VK, "eden", "shader_recompiler", "backend", "spirv", "spirv_emit_context.cpp")):
            r = subprocess.run(flags + [f])
            print("syntax %s: %s" % (os.path.relpath(f, REPO).replace(os.sep, "/"), "ok" if r.returncode == 0 else "FAIL"))
            fails += r.returncode != 0
    print("guest_page_windows_check: %s" % ("ok" if not fails else "%d FAILED" % fails))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
