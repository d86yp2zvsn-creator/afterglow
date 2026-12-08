import os
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(REPO, "scripts"))
import build_speed

fails = 0
def expect(what, ok):
    global fails
    print(("ok   " if ok else "FAIL ") + what)
    fails += 0 if ok else 1

fd, order = tempfile.mkstemp(suffix=".order")
os.close(fd)
base = {
    "AFTERGLOW_LTO": "thin", "AFTERGLOW_LTO_TOP": "1", "AFTERGLOW_LINK_ORDER": order,
}
os.environ.update(base)
os.environ["AFTERGLOW_HOT_O3"] = "1"
s = build_speed.Speed("O2")
hot = s.chunk_flags_for_chunk(["-O2", "-march=x86-64-v3"], True)
cold = s.chunk_flags_for_chunk(["-O2", "-march=x86-64-v3"], False)
expect("hot chunk is -O3", "-O3" in hot and "-O2" not in hot)
expect("hot chunk is ThinLTO", "-flto=thin" in hot)
expect("cold chunk stays -O2", "-O2" in cold and "-O3" not in cold)
expect("cold chunk is native", not any(f.startswith("-flto") for f in cold))
expect("object tag marks hot O3", "_ho3" in s.chunk_tag())

del os.environ["AFTERGLOW_HOT_O3"]
s = build_speed.Speed("O2")
selected = s.chunk_flags_for_chunk(["-O2"], True)
expect("hot O3 off: selected stays -O2", "-O2" in selected and "-O3" not in selected)
expect("hot O3 off: tag has no _ho3", "_ho3" not in s.chunk_tag())

os.environ["AFTERGLOW_HOT_O3"] = "1"
del os.environ["AFTERGLOW_LTO"]
try:
    build_speed.Speed("O2")
    expect("hot O3 requires selective LTO", False)
except SystemExit:
    expect("hot O3 requires selective LTO", True)
finally:
    os.unlink(order)

print("ALL PASSED" if not fails else "%d FAILED" % fails)
sys.exit(1 if fails else 0)
