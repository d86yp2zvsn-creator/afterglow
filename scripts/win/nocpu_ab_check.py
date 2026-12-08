"""RX_VK_NOCPU_DEVICE A/B check (H1's memory runs): with it on the game must look as with it off. Compares the mean red, green
and blue of the frames/vk_<present>.png shots of both runs at the same presents (default 3300 = hub, 7500 9000 10500 12000 =
phase I), then reads the on run's game.log for the RX_VK_NOCPU_DEVICE lines: textures uploaded from a pool's buffer or from
guest memory, bindings over the edge of a pool in VRAM, pools found committed, the last "pools in VRAM" line.

  python scripts/win/nocpu_ab_check.py <off run folder> <on run folder> [--presents 3300,7500,...] [--tol 8] [--pct 12]
                                       [--phase-start LO:HI]

Phase I's look is set once at its start (H4's reading): a run that left draws out as not ready ("a frame: N draws left out
(not ready)" above 0.0) in a stats window holding any present of LO..HI (default: after the first shot up to the second) has
a void brightness sample for the shots after LO: neither a pass nor a fail. PASS: every shot not void has its channel means
within max(tol levels, pct %) of the off run's, and no texture of a pool in VRAM was taken from guest memory. Exit 0 on PASS,
1 on FAIL, 2 when shots or the log are missing, 3 when every shot after LO is void (VOID). Reads PNGs with Pillow when it is
there, else with the small decoder below (8-bit RGB / RGBA, not interlaced; slower).
"""
import argparse
import os
import re
import struct
import sys
import zlib


def png_means(path):
    """Mean of each of R, G, B over the whole image"""
    try:
        from PIL import Image, ImageStat
        with Image.open(path) as im:
            return tuple(ImageStat.Stat(im.convert("RGB")).mean)
    except ImportError:
        pass
    with open(path, "rb") as f:
        data = f.read()
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError("not a PNG: " + path)
    at, idat, w = 8, [], 0
    while at < len(data):
        n, kind = struct.unpack(">I4s", data[at:at + 8])
        body = data[at + 8:at + 8 + n]
        if kind == b"IHDR":
            w, h, depth, ctype, _, _, inter = struct.unpack(">IIBBBBB", body)
            if depth != 8 or ctype not in (2, 6) or inter:
                raise ValueError("%s: only 8-bit RGB / RGBA, not interlaced" % path)
            bpp = 3 if ctype == 2 else 4
        elif kind == b"IDAT":
            idat.append(body)
        at += 12 + n
    raw, stride = zlib.decompress(b"".join(idat)), w * bpp
    prev, sums, pos = bytearray(stride), [0, 0, 0], 0
    for _ in range(h):
        ft, row = raw[pos], bytearray(raw[pos + 1:pos + 1 + stride])
        pos += 1 + stride
        for i in range(stride):
            a = row[i - bpp] if i >= bpp else 0
            b, c = prev[i], prev[i - bpp] if i >= bpp else 0
            if ft == 1: row[i] = (row[i] + a) & 255
            elif ft == 2: row[i] = (row[i] + b) & 255
            elif ft == 3: row[i] = (row[i] + ((a + b) >> 1)) & 255
            elif ft == 4:
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                row[i] = (row[i] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 255
        for k in range(3):
            sums[k] += sum(row[k::bpp])
        prev = row
    return tuple(s / (w * h) for s in sums)


def log_lines(path):
    """The RX_VK_NOCPU_DEVICE facts of a game.log, read line by line"""
    out = {"from_buffer": 0, "from_guest": 0, "nonzero": [], "unbound_lines": 0, "committed": [], "refused": [], "last_pools": "",
           "moved": 0, "io": ""}
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            if "in a pool held in VRAM" in line and "uploaded on the CPU" in line:
                if "from the pool's buffer" in line:
                    out["from_buffer"] += 1
                    m = re.search(r"\((\d+) of (\d+) bytes not zero\)", line)
                    if m: out["nonzero"].append((int(m.group(1)), int(m.group(2))))
                else:
                    out["from_guest"] += 1
            elif "reaches over the edge of a pool held in VRAM" in line:
                out["unbound_lines"] += 1
            elif "CPU_NO_ACCESS:" in line and "committed in" in line:
                out["committed"].append(line.split("vk: ", 1)[-1].strip())
            elif "CPU_NO_ACCESS" in line and "imported as before" in line:
                out["refused"].append(line.split("vk: ", 1)[-1].strip())
            elif "CPU_NO_ACCESS" in line and ": in VRAM, zeroed" in line:
                out["moved"] += 1
            elif "vk: pools in VRAM:" in line and "staging buffer" in line:
                out["io"] = line.split("vk: ", 1)[-1].strip()
            elif "vk: pools in VRAM:" in line:
                out["last_pools"] = line.split("vk: ", 1)[-1].strip()
    return out


def skips(path):
    """The stats windows of a game.log: (first present, last present, draws left out as not ready a frame)"""
    out, prev_end, value = [], 0, None
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            m = re.search(r"vk: a frame: ([\d.]+) draws left out \(not ready\)", line)
            if m:
                value = float(m.group(1))
                continue
            m = re.search(r"vk: (\d+) presents, ", line)
            if m:
                end = int(m.group(1))
                if value is not None:
                    out.append((prev_end + 1, end, value))
                prev_end, value = end, None
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("off")
    ap.add_argument("on")
    ap.add_argument("--presents", default="3300,7500,9000,10500,12000")
    ap.add_argument("--tol", type=float, default=8.0, help="levels (0-255) a channel mean may differ by")
    ap.add_argument("--pct", type=float, default=12.0, help="or this share of the off run's mean, whichever is larger")
    ap.add_argument("--phase-start", default="", help="LO:HI presents of phase I's start (default: the first shot + 1 to the second)")
    a = ap.parse_args()
    presents = [int(x) for x in a.presents.split(",") if x.strip()]
    if a.phase_start:
        lo, hi = (int(x) for x in a.phase_start.split(":"))
    else:
        lo, hi = (presents[0] + 1, presents[1]) if len(presents) > 1 else (1, presents[0] if presents else 1)
    void = {}
    for name, run in (("off", a.off), ("on", a.on)):
        log = os.path.join(run, "game.log")
        bad = [w for w in (skips(log) if os.path.exists(log) else []) if w[2] > 0 and w[0] <= hi and w[1] >= lo]
        for first, last, v in bad:
            print("%s run: %.1f draws a frame left out as not ready in presents %d-%d, at phase I's start (%d-%d): its phase I "
                  "brightness is void" % (name, v, first, last, lo, hi))
        if bad:
            void[name] = bad
    fails, missing, compared, voided = 0, 0, 0, 0
    print("present  off R/G/B            on R/G/B             verdict")
    for p in presents:
        shots = [os.path.join(run, "frames", "vk_%06d.png" % p) for run in (a.off, a.on)]
        if not all(os.path.exists(s) for s in shots):
            print("%7d  shot missing: %s" % (p, " ".join(s for s in shots if not os.path.exists(s))))
            missing += 1
            continue
        off, on = png_means(shots[0]), png_means(shots[1])
        bad = [k for k in range(3) if abs(on[k] - off[k]) > max(a.tol, off[k] * a.pct / 100)]
        if p >= lo and void:
            voided += 1
            verdict = "void (%s run left draws out at phase I's start)%s" % (" and ".join(void), "; would fail" if bad else "")
        else:
            compared += p >= lo
            fails += bool(bad)
            verdict = "FAIL (%s)" % "".join("RGB"[k] for k in bad) if bad else "ok"
        print("%7d  %5.1f %5.1f %5.1f    %5.1f %5.1f %5.1f    %s" % (p, *off, *on, verdict))
    log = os.path.join(a.on, "game.log")
    if not os.path.exists(log):
        print("no game.log in " + a.on)
        return 2
    L = log_lines(log)
    print("on run: %d pool(s) moved to VRAM; textures of such pools uploaded from the pool's buffer %d, from guest memory %d"
          % (L["moved"], L["from_buffer"], L["from_guest"]))
    for nz, n in L["nonzero"][:8]:
        print("  upload from the buffer: %d of %d bytes not zero" % (nz, n))
    print("bindings over the edge of a pool in VRAM (logged lines): %d" % L["unbound_lines"])
    for line in L["committed"][:8]:
        print("committed: " + line)
    for line in L["refused"][:8]:
        print("refused: " + line)
    if L["io"]:
        print("last: " + L["io"])
    if L["last_pools"]:
        print("last: " + L["last_pools"])
        m = re.search(r"committed since: (\d+) KB(?: \((\d+) KB of it copied in)?", L["last_pools"])
        if m and int(m.group(1)) > int(m.group(2) or 0):
            print("note: %s KB of their guest memory was committed after the move: a CPU path still reads or writes it" % m.group(1))
    fails += L["from_guest"] > 0
    all_void = voided and not compared
    verdict = "FAIL" if fails else "MISSING SHOTS" if missing else "VOID (phase I brightness not comparable)" if all_void else "PASS"
    print("nocpu_ab_check: " + verdict)
    return 1 if fails else 2 if missing else 3 if all_void else 0


if __name__ == "__main__":
    sys.exit(main())
