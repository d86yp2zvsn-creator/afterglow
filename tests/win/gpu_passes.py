"""RX_VK_GPU_PASSES=<s> without the game (gpu/vk/vk_gprof.cpp; notes/afterglow/THREADS.md, "Where the GPU time goes"): builds
tests/win/gpu_passes_test.cpp and runs it on a Vulkan device without a window, with a made-up frame fed as the replay feeds
the timer (a ring of 3 slots with upload command buffers, the collect after the slot's own wait, the window present in a ring
of its own). Then scripts/win/gpu_passes_read.py reads its lines.
- Off: no query pool, no line.
- A slot read while its work still runs: the read returns at once (no wait of its own).
- On: a block every <s> seconds; every frame's spans in it (each slot's results read on its next use, none lost); the heavy
  span far above the light one; the spans in their recorded order; the window present as its own kind, placed after the
  frame; shares add up to 100 % at most; the reader groups them.

  tests\\win\\gpu_passes.cmd [--work <folder>] [--no-gpu]   (default WORK_DIR\\tests\\gpu_passes)
--no-gpu: only the build and the off step (no device needed).
Exit 0: passed; 1: a check failed; 2: no Vulkan device to test on (the GPU steps skipped, the rest passed).
"""
import argparse
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(REPO, "scripts"))
sys.path.insert(0, os.path.join(REPO, "scripts", "win"))
import gpu_passes_read  # noqa: E402
import win_build  # noqa: E402

fails = []


def check(what, ok):
    print("  %-4s %s" % ("ok" if ok else "FAIL", what))
    if not ok:
        fails.append(what)


def build(out):
    vk = os.path.join(REPO, "gpu", "vk")
    spirv, headers, vma = (os.environ[k] for k in ("SPIRV_HEADERS_DIR", "VULKAN_HEADERS_DIR", "VMA_DIR"))
    inc = [os.path.join(vk, "compat"), os.path.join(REPO, "gpu", "compat"), os.path.join(vk, "eden"),
           os.path.join(REPO, "gpu", "third_party", "suyu"), os.path.join(vk, "sirit", "include"), os.path.join(vk, "sirit", "src"),
           os.path.join(spirv, "include"), os.path.join(spirv, "include", "spirv", "unified1"), os.path.join(headers, "include"),
           os.path.join(vma, "include"), vk]
    exe = os.path.join(out, "gpu_passes_test.exe")
    cmd = ([win_build.tool("clang++")] + win_build.target() + win_build.runtime_flags() +
           ["-std=c++20", "-O1", "-DVK_NO_PROTOTYPES", "-DAGVK_BUILDING", "-DAGVK_INCLUDES=2", "-DNDEBUG",
            "-Wno-everything", "-Wformat", "-fuse-ld=lld"] + ["-I" + i for i in inc] +
           [os.path.join(HERE, "gpu_passes_test.cpp"), "-o", exe])
    r = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
    if r.returncode:
        raise SystemExit("build failed:\n" + (r.stderr + r.stdout)[-4000:])
    if r.stderr.strip():
        print(r.stderr.strip()[-2000:])
    check("build: no format warnings", "warning" not in r.stderr)
    return exe


def run(exe, args, env_extra, timeout=120):
    env = dict(os.environ)
    env.pop("RX_VK_GPU_PASSES", None), env.pop("RX_VK_PASS_TIMING", None), env.pop("RX_VK_GPU_PROFILE", None)
    env.update(env_extra)
    r = subprocess.run([exe] + args, capture_output=True, text=True, encoding="utf-8", errors="replace", env=env,
                       timeout=timeout, cwd=os.path.dirname(exe))
    for line in r.stdout.splitlines():
        if line.startswith("  ") or not line.startswith("[hos "):
            print("    " + line)
    return r.returncode, r.stdout


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--work", default=os.path.join(os.environ.get("WORK_DIR", r"C:\dusk\afterglow-work"), "tests", "gpu_passes"))
    ap.add_argument("--no-gpu", action="store_true")
    a = ap.parse_args()
    os.makedirs(a.work, exist_ok=True)
    print("build:")
    exe = build(a.work)

    print("off (RX_VK_GPU_PASSES unset):")
    rc, out = run(exe, ["off"], {})
    check("off: exit 0", rc == 0)
    check("off: no 'vk: GPU passes' line", "vk: GPU passes" not in out)
    if a.no_gpu:
        return 1 if fails else 0

    print("nowait (a slot read while its work runs):")
    rc, out = run(exe, ["nowait"], {"RX_VK_GPU_PASSES": "10"})
    if rc == 2:
        print("no Vulkan device: the GPU steps are skipped")
        return 1 if fails else 2
    check("nowait: exit 0", rc == 0)

    every = 0.3
    print("on (RX_VK_GPU_PASSES=%g, 1.6 s of frames):" % every)
    rc, out = run(exe, ["on", "1.6"], {"RX_VK_GPU_PASSES": str(every)})
    check("on: exit 0", rc == 0)
    log = os.path.join(a.work, "game.log")
    with open(log, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(l for l in out.splitlines() if l.startswith("[hos ")) + "\n")
    check("on: the switch line", "vk: GPU passes on (RX_VK_GPU_PASSES=0.3" in out)
    blocks = gpu_passes_read.parse_blocks(log)
    check("on: 3 or more blocks (one every %g s over 1.6 s): %d" % (every, len(blocks)), len(blocks) >= 3)
    if not blocks:
        return 1
    check("on: each block spans about %g s" % every, all(every * 0.9 <= b["secs"] <= every * 3 for b in blocks))
    for i, b in enumerate(blocks):
        rows = {r["label"].split(",")[0]: r for r in b["rows"]}
        heavy, light = rows.get("pass 4096x4096 rgba16f"), rows.get("pass 256x256 rgba8")
        msync = next((r for r in b["rows"] if r["label"].startswith("msync")), None)
        win = next((r for r in b["rows"] if r["kind"] == "w"), None)
        tag = "block %d (%d presents)" % (i + 1, b["presents"])
        check(tag + ": the heavy, light, msync, copy and window rows are there",
              heavy is not None and light is not None and msync is not None and win is not None and
              any(r["label"].startswith("copy buffer->buffer") for r in b["rows"]))
        if heavy is None or light is None or msync is None or win is None:
            continue
        if i:   # (the first block: the ring is filling)
            check(tag + ": every frame's spans read (heavy x%.2f, window x%.2f; at most 3 frames in flight)" % (heavy["x"], win["x"]),
                  heavy["x"] * b["presents"] >= b["presents"] - 3 and win["x"] * b["presents"] >= b["presents"] - 3)
        check(tag + ": heavy %.3f ms > 3 x light %.3f ms" % (heavy["ms"], light["ms"]), heavy["ms"] > 3 * light["ms"])
        if i:   # (the first block's x and items are under 1 a present while the ring fills: their printed ratio is rounded)
            check(tag + ": heavy span's items = its 6 clears", abs(heavy["items"] / max(heavy["x"], 1e-9) - 6) < 0.06)
        check(tag + ": places in recorded order (msync @%s < heavy @%s < light @%s; window at the end)" % (
            msync["pos"], heavy["pos"], light["pos"]),
              msync["pos"] is not None and heavy["pos"] is not None and light["pos"] is not None and
              msync["pos"] < heavy["pos"] < light["pos"] and win["pos"] is None)
        check(tag + ": kinds m, u, w", {k["kind"] for k in b["kinds"]} == {"m", "u", "w"})
        check(tag + ": the shares add up to 100 %% at most (%.1f)" % sum(r["pct"] for r in b["rows"]),
              sum(r["pct"] for r in b["rows"]) <= 100.5)
        check(tag + ": the frame's timed total = m + u + w", abs(b["frame"] - (b["m"] + b["u"] + b["w"])) <= 0.02)
        if i:
            check(tag + ": msync carries its 16 MB a run (%.2f MB, x%.2f)" % (msync["mb"], msync["x"]),
                  abs(msync["mb"] / max(msync["x"], 1e-9) - 16) < 0.16)
    agg = gpu_passes_read.aggregate(blocks)
    g = agg["groups"]
    check("reader: groups window present / uploads / scene pass / memory sync",
          all(k in g for k in ("window present", "uploads", "scene pass", "memory sync / buffers")))
    print("reader:")
    r = subprocess.run([sys.executable, os.path.join(REPO, "scripts", "win", "gpu_passes_read.py"), log, "--order", "--blocks",
                        "--top", "8"], capture_output=True, text=True, encoding="utf-8", errors="replace")
    print("\n".join("    " + l for l in r.stdout.splitlines()))
    check("reader: exit 0, the heavy pass first in its top list", r.returncode == 0 and
          "pass 4096x4096 rgba16f" in (r.stdout.split("labels that took the most", 1) + [""])[1].splitlines()[1])
    print("%s: %d failed" % ("FAILED" if fails else "passed", len(fails)))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
