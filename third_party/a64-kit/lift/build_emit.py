"""Build a64emit (suyu's AArch64 -> C instruction translator) as a shared library for a64_lift.py.

Usage:  python build_emit.py      -> a64emit.dll (Windows) / liba64emit.so (elsewhere), next to this file
Rebuilds only when a64emit.cpp or suyu/arm64_to_c.h changed.

A packaged copy (AppImage, read-only share) can ship the prebuilt library instead:
AFTERGLOW_A64EMIT points at a liba64emit.so to load directly, and a liba64emit.so
sitting next to this file in a folder that is not writable is used as shipped
instead of rebuilding there. A writable checkout always rebuilds when the .sha1
stamp is missing or stale, so an interrupted build cannot leave a stale library.
"""
import hashlib, os, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "tools"))
import toolchain

SRC = [os.path.join(HERE, "a64emit.cpp"), os.path.join(HERE, "suyu", "arm64_to_c.h")]
OUT = os.path.join(HERE, "a64emit.dll" if os.name == "nt" else "liba64emit.so")


def _writable(path):
    return os.path.exists(path) and os.access(path, os.W_OK)


def build(force=False):
    override = os.environ.get("AFTERGLOW_A64EMIT", "").strip()
    if override and os.path.isfile(override):
        return override
    key = hashlib.sha1(b"".join(open(f, "rb").read() for f in SRC)).hexdigest()
    stamp = OUT + ".sha1"
    has_out = os.path.isfile(OUT)
    stamped = has_out and os.path.exists(stamp)
    try:
        current = stamped and open(stamp).read().strip() == key
    except OSError:
        current = False
    if not force and current:
        return OUT
    # Prebuilt library in a packaged tree (read-only mount): use it as shipped rather than
    # fail to rebuild. A writable folder without a stamp means the build was interrupted.
    if has_out and not force and not _writable(HERE):
        return OUT
    cmd = [toolchain.need(toolchain.find("clang++", host=True)), "-std=c++20", "-O2", "-shared", "-o", OUT, SRC[0],
           "-Wno-everything"] + toolchain.native_target(host=True) + toolchain.native_link(host=True)
    if os.name != "nt":
        cmd += ["-fPIC"]
    print("building", os.path.basename(OUT))
    subprocess.run(cmd, check=True)
    try:
        open(stamp, "w").write(key)
    except OSError as e:
        print("warning: no %s (%s), rebuilding next time" % (stamp, e), file=sys.stderr)
    return OUT


if __name__ == "__main__":
    print(build(force="--force" in sys.argv))
