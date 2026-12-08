"""RX_VK_GPU_PASSES=<s> lines of a run, read from game.log (no game run): where the GPU time of a frame goes. The vk DLL
(gpu/vk/vk_gprof.cpp) logs every <s> seconds a block of "vk: GPU passes:" lines (per frame: each span's GPU ms, its share of
the frame's timed total, how often it ran, its mean place in the frame, its shape). This reads the blocks in a stretch of the
log, averages them over the presents, and prints the kinds, heuristic groups (window present, upscale, shadow maps, post
chains, clears, copies and conversions, uploads, barriers, memory sync, compute) and the labels that took the most.

    python scripts/win/gpu_passes_read.py <run folder | game.log> [--from REGEX|LINE] [--to REGEX|LINE] [--skip N]
                                          [--count N] [--top 25] [--order] [--blocks] [--base <run | game.log>]
                                          [--base-from ...] [--base-to ...]

--from / --to: as gx_frame_read.py (a game.log line number, e.g. a route step's line from `ab_run.py route FILE --scan`,
or a regex); only the blocks that begin after --from and end before --to count. --skip N / --count N: of those blocks,
leave out the first N / take N. A block's lines come at the end of the <s> seconds it covers: with RX_VK_GPU_PASSES=10,
`--from <go line> --skip 4 --count 9` starts 30-40 s after go and takes 90 s (ab_run's `--from r_go --skip 30 --window
90`, to within a block). --order: the frame's spans in their order (labels that ran at least every other frame).
--blocks: one line per block. --base: a second run's means beside these (e.g. online against offline; the same --skip /
--count), with the labels and groups that changed most.

Line formats read (afterglow_vk.dll, a block every <s> seconds; ms are per present, % of the frame's timed total):
  vk: GPU passes: over S s, N presents: a frame F ms timed (m M in C command buffers, u U in C2, w W), X ms of it in named spans; ...
  vk: GPU passes: kind <m|u|w> <first word of the label> MS ms P% N spans I items B MB
  vk: GPU passes: #<rank> <m|u|w> MS ms P% xN @<place|end> US us I items B MB | <label>
  vk: GPU passes: the other N labels MS ms P%
  vk: GPU passes: prog MS ms N runs D draws prog <key>           (RX_VK_PASS_TIMING=2 as well)
  vk: GPU passes: N spans not timed ...
  vk: GPU passes: end
Kinds: m = the recordings' command buffers (the game's frame), u = their upload command buffers (texture uploads, mirror
syncs), w = the window present (scale pass and blit into the swapchain). The timer records the replay serially and each
timestamp waits for the work before it: compare shares and ms between spans, not with an untimed run's fps.
Only the top 40 labels of a block are logged: a label missing from a block counts 0 there (the means are lower bounds for
labels near the cut; "the other labels" says how much was cut).
"""
import argparse
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from gx_frame_read import log_path, start_of  # noqa: E402

P = "vk: GPU passes: "
HEAD = re.compile(r"over ([0-9.]+) s, ([0-9]+) presents: a frame ([0-9.]+) ms timed \(m ([0-9.]+) in ([0-9.]+) command buffers, "
                  r"u ([0-9.]+) in ([0-9.]+), w ([0-9.]+)\), ([0-9.]+) ms of it in named spans")
KIND = re.compile(r"kind ([muw]) (\S+) ([0-9.]+) ms ([0-9.]+)% ([0-9.]+) spans ([0-9.]+) items ([0-9.]+) MB")
ROW = re.compile(r"#([0-9]+) ([muw]) ([0-9.]+) ms ([0-9.]+)% x([0-9.]+) @(\S+) ([0-9.]+) us ([0-9.]+) items ([0-9.]+) MB \| (.*)$")
OTHER = re.compile(r"the other ([0-9]+) labels ([0-9.]+) ms ([0-9.]+)%")
PROG = re.compile(r"prog ([0-9.]+) ms ([0-9.]+) runs ([0-9.]+) draws (prog \S+)")
DROP = re.compile(r"([0-9]+) spans not timed")
KINDS = {"m": "game frame (recordings)", "u": "uploads (upload command buffers)", "w": "window present"}
SHAPE = re.compile(r"^pass ([0-9]+)x([0-9]+)((?: [^,]*)?), (0|1-4|5-32|33-256|>256) draws, (no clear|1 clear|2\+ clears)"
                   r"(?:, viewport ([0-9]+)% x ([0-9]+)%)?")
SYNC = ("msync", "wb", "ptable", "ubupd", "rbrefresh", "mmake", "event", "copy", "clear")


def parse_blocks(path, start=None, stop=None):
    """[{line, secs, presents, frame, m, mcb, u, ucb, w, named, kinds: [...], rows: [...], other, progs, dropped}] of the
    blocks that begin after start (start_of) and end before stop"""
    blocks, cur = [], None
    started = start is None
    with open(path, encoding="utf-8", errors="replace") as f:
        for no, line in enumerate(f, 1):
            if not started:
                started = no >= start if isinstance(start, int) else start.search(line) is not None
                if not started:
                    continue
            if stop is not None and (no >= stop if isinstance(stop, int) else stop.search(line) is not None):
                break
            at = line.find(P)
            if at < 0:
                continue
            body = line[at + len(P):].rstrip("\r\n")
            m = HEAD.match(body)
            if m:
                v = [float(x) for x in m.groups()]
                cur = {"line": no, "secs": v[0], "presents": int(v[1]), "frame": v[2], "m": v[3], "mcb": v[4], "u": v[5],
                       "ucb": v[6], "w": v[7], "named": v[8], "kinds": [], "rows": [], "other": None, "progs": [], "dropped": 0}
                continue
            if cur is None:
                continue
            if body == "end":
                blocks.append(cur)
                cur = None
                continue
            m = ROW.match(body)
            if m:
                g = m.groups()
                cur["rows"].append({"kind": g[1], "ms": float(g[2]), "pct": float(g[3]), "x": float(g[4]),
                                    "pos": None if g[5] == "end" else float(g[5]), "us": float(g[6]), "items": float(g[7]),
                                    "mb": float(g[8]), "label": g[9]})
                continue
            m = KIND.match(body)
            if m:
                g = m.groups()
                cur["kinds"].append({"kind": g[0], "name": g[1], "ms": float(g[2]), "pct": float(g[3]), "spans": float(g[4]),
                                     "items": float(g[5]), "mb": float(g[6])})
                continue
            m = OTHER.match(body)
            if m:
                cur["other"] = (int(m.group(1)), float(m.group(2)), float(m.group(3)))
                continue
            m = PROG.match(body)
            if m:
                cur["progs"].append({"ms": float(m.group(1)), "runs": float(m.group(2)), "draws": float(m.group(3)),
                                     "label": m.group(4)})
                continue
            m = DROP.match(body)
            if m:
                cur["dropped"] = int(m.group(1))
    return blocks


def shape(label):
    """a pass label's shape: {w, h, colors: [formats], depth, draws, clears, vp: (w%, h%) or None, mip, layer}, or None"""
    m = SHAPE.match(label)
    if not m:
        return None
    rest = m.group(3).strip()
    depth, mip, layer, samples = None, 0, 0, 1
    words = rest.split() if rest else []
    colors = []
    i = 0
    while i < len(words):
        wd = words[i]
        if wd == "depth" and i + 1 < len(words):
            depth = words[i + 1]
            i += 2
            continue
        if re.fullmatch(r"x[0-9]+", wd):
            samples = int(wd[1:])
        elif wd.startswith("mip") and wd[3:].isdigit():
            mip = int(wd[3:])
        elif wd.startswith("layer") and wd[5:].isdigit():
            layer = int(wd[5:])
        else:
            colors = [c for c in wd.split("+") if c]
        i += 1
    vp = (int(m.group(6)), int(m.group(7))) if m.group(6) else None
    return {"w": int(m.group(1)), "h": int(m.group(2)), "colors": colors, "depth": depth, "samples": samples, "mip": mip,
            "layer": layer, "draws": m.group(4), "clears": m.group(5), "vp": vp}


def group_of(kind, label, biggest=0):
    """the heuristic group of a span (the reading guide in notes/afterglow/THREADS.md says what each points to); biggest: the
    largest pass area of the run (a pass far smaller is a reduced-size pass)"""
    if kind == "w":
        return "window present"
    if "upscale stand-in" in label or "DLSS stand-in" in label:
        return "upscale stand-in"
    if kind == "u":
        return "uploads"
    if label.startswith("pass "):
        s = shape(label)
        if not s:
            return "pass (other)"
        if s["draws"] == "0":
            return "clear-only pass" if s["clears"] != "no clear" else "empty pass"
        if not s["colors"] and s["depth"]:
            if s["w"] == s["h"] and s["w"] >= 512:
                return "shadow map?"
            return "depth-only pass" if s["draws"] in ("0", "1-4") else "depth prepass?"
        if s["mip"]:
            return "mip chain / downsample?"
        if s["draws"] == "1-4" and not s["depth"]:
            return "post / full-screen pass?"
        if biggest and s["w"] * s["h"] * 3 < biggest:
            return "reduced-size pass"
        return "scene pass"
    if label.startswith("xfer clear texture"):
        return "clear (texture)"
    if label.startswith("xfer copy buffer->texture") or label.startswith("xfer copy texture->buffer"):
        return "copy buffer / texture"
    if label.startswith("xfer "):
        return "copy / convert / resolve"
    if label.startswith("dispatch"):
        return "compute"
    if label.startswith("barrier"):
        return "barriers"
    if label.split(" ", 1)[0] in SYNC:
        return "memory sync / buffers"
    return "other"


def aggregate(blocks):
    """the means over the blocks, weighted by their presents: {presents, secs, frame, m, u, w, named, rows: {(kind, label):
    {...}}, kinds: {(kind, name): ms}, other, dropped, progs: {label: ms}}"""
    n = sum(b["presents"] for b in blocks) or 1
    a = {"blocks": len(blocks), "presents": sum(b["presents"] for b in blocks), "secs": sum(b["secs"] for b in blocks),
         "rows": {}, "kinds": {}, "progs": {}, "dropped": sum(b["dropped"] for b in blocks)}
    for k in ("frame", "m", "u", "w", "named", "mcb", "ucb"):
        a[k] = sum(b[k] * b["presents"] for b in blocks) / n
    a["other"] = sum((b["other"][1] if b["other"] else 0) * b["presents"] for b in blocks) / n
    for b in blocks:
        p = b["presents"]
        for r in b["rows"]:
            e = a["rows"].setdefault((r["kind"], r["label"]), {"ms": 0.0, "pct": 0.0, "x": 0.0, "posx": 0.0, "items": 0.0,
                                                               "mb": 0.0, "blocks": 0})
            e["ms"] += r["ms"] * p / n
            e["pct"] += r["pct"] * p / n
            e["x"] += r["x"] * p / n
            e["items"] += r["items"] * p / n
            e["mb"] += r["mb"] * p / n
            e["posx"] += (r["pos"] if r["pos"] is not None else 1e9) * r["x"] * p / n
            e["blocks"] += 1
        for k in b["kinds"]:
            key = (k["kind"], k["name"])
            a["kinds"][key] = a["kinds"].get(key, 0.0) + k["ms"] * p / n
        for g in b["progs"]:
            a["progs"][g["label"]] = a["progs"].get(g["label"], 0.0) + g["ms"] * p / n
    for e in a["rows"].values():
        e["us"] = e["ms"] * 1000 / e["x"] if e["x"] else 0.0
        e["pos"] = e["posx"] / e["x"] if e["x"] else None
        if e["pos"] is not None and e["pos"] >= 1e8:
            e["pos"] = None   # (the window present: after the frame)
    biggest = 0
    for (kind, label) in a["rows"]:
        s = shape(label) if kind == "m" else None
        if s:
            biggest = max(biggest, s["w"] * s["h"])
    a["groups"] = {}
    for (kind, label), e in a["rows"].items():
        g = group_of(kind, label, biggest)
        e["group"] = g
        x = a["groups"].setdefault(g, {"ms": 0.0, "pct": 0.0, "labels": 0})
        x["ms"] += e["ms"]
        x["pct"] += e["pct"]
        x["labels"] += 1
    return a


def at_text(e):
    return "end" if e["pos"] is None else "%.0f" % e["pos"]


def show(name, a, top, order):
    print("%s: %d blocks, %d presents over %.1f s; a frame %.2f ms timed (game frame m %.2f in %.1f command buffers, uploads u "
          "%.2f in %.1f, window present w %.2f); %.2f ms in named spans, %.2f ms in labels past the top 40%s" % (
              name, a["blocks"], a["presents"], a["secs"], a["frame"], a["m"], a["mcb"], a["u"], a["ucb"], a["w"], a["named"],
              a["other"], "; %d spans not timed" % a["dropped"] if a["dropped"] else ""))
    print("%s: by kind (ms a frame, share of the timed frame):" % name)
    frame = a["frame"] or 1
    for (kind, nm), ms in sorted(a["kinds"].items(), key=lambda kv: -kv[1]):
        print("  %s %-12s %8.3f ms %5.1f%%" % (kind, nm, ms, 100 * ms / frame))
    print("%s: by group (heuristic; ms a frame, share, labels):" % name)
    for g, x in sorted(a["groups"].items(), key=lambda kv: -kv[1]["ms"]):
        print("  %-26s %8.3f ms %5.1f%% %4d" % (g, x["ms"], x["pct"], x["labels"]))
    rows = sorted(a["rows"].items(), key=lambda kv: -kv[1]["ms"])
    print("%s: the %d labels that took the most (ms a frame, share, runs a frame, place in the frame, us a run, items a frame):"
          % (name, min(top, len(rows))))
    for (kind, label), e in rows[:top]:
        print("  %s %8.3f ms %5.1f%% x%5.2f @%-4s %8.1f us %8.1f items  %-26s %s" % (
            kind, e["ms"], e["pct"], e["x"], at_text(e), e["us"], e["items"], "[" + e["group"] + "]", label))
    if a["progs"]:
        print("%s: programs (RX_VK_PASS_TIMING=2):" % name)
        for label, ms in sorted(a["progs"].items(), key=lambda kv: -kv[1])[:10]:
            print("  %8.3f ms  %s" % (ms, label))
    if order:
        print("%s: the frame in order (labels that ran at least every other frame; @ = mean place among the frame's spans):"
              % name)
        seq = [(e["pos"] if e["pos"] is not None else 1e9, kind, label, e) for (kind, label), e in a["rows"].items()
               if e["x"] >= 0.5]
        for pos, kind, label, e in sorted(seq, key=lambda t: t[0]):
            print("  @%-4s %s %8.3f ms x%5.2f  %-26s %s" % (at_text(e), kind, e["ms"], e["x"], "[" + e["group"] + "]", label))


def show_blocks(blocks):
    print("blocks (game.log line, presents, seconds, frame ms timed, m / u / w, top 3 labels):")
    for b in blocks:
        top = sorted(b["rows"], key=lambda r: -r["ms"])[:3]
        print("  %7d %5d %5.1f s %7.2f ms  m %.2f u %.2f w %.2f  %s" % (
            b["line"], b["presents"], b["secs"], b["frame"], b["m"], b["u"], b["w"],
            "; ".join("%.2f %s" % (r["ms"], r["label"][:60]) for r in top)))


def compare(a, b, top):
    print("run against base (ms a frame; groups, then the labels that changed most):")
    gs = set(a["groups"]) | set(b["groups"])
    for g in sorted(gs, key=lambda g: -abs(a["groups"].get(g, {"ms": 0})["ms"] - b["groups"].get(g, {"ms": 0})["ms"])):
        x, y = a["groups"].get(g, {"ms": 0.0})["ms"], b["groups"].get(g, {"ms": 0.0})["ms"]
        print("  %-26s %8.3f %8.3f  %+8.3f" % (g, x, y, x - y))
    print("  %-26s %8.3f %8.3f  %+8.3f" % ("(the timed frame)", a["frame"], b["frame"], a["frame"] - b["frame"]))
    keys = set(a["rows"]) | set(b["rows"])
    zero = {"ms": 0.0}
    for k in sorted(keys, key=lambda k: -abs(a["rows"].get(k, zero)["ms"] - b["rows"].get(k, zero)["ms"]))[:top]:
        x, y = a["rows"].get(k, zero)["ms"], b["rows"].get(k, zero)["ms"]
        print("  %s %8.3f %8.3f  %+8.3f  %s" % (k[0], x, y, x - y, k[1]))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("run")
    ap.add_argument("--from", dest="start", help="only blocks after this game.log line (a number) or the first line matching "
                                                 "this regex")
    ap.add_argument("--to", help="none from this game.log line (a number) or the first line matching this regex after --from")
    ap.add_argument("--skip", type=int, default=0, help="leave out the first N blocks of the stretch")
    ap.add_argument("--count", type=int, default=0, help="take N blocks (0: all)")
    ap.add_argument("--top", type=int, default=25)
    ap.add_argument("--order", action="store_true", help="the frame's spans in their order")
    ap.add_argument("--blocks", action="store_true", help="one line per block")
    ap.add_argument("--base", help="a run to compare with")
    ap.add_argument("--base-from", help="the same as --from for --base (default: --from when it is a regex)")
    ap.add_argument("--base-to", help="the same as --to for --base (default: --to when it is a regex)")
    a = ap.parse_args()
    start, stop = start_of(a.start), start_of(a.to)
    cut = (lambda b: b[a.skip:a.skip + a.count] if a.count else b[a.skip:])
    blocks = cut(parse_blocks(log_path(a.run), start, stop))
    if not blocks:
        sys.exit("no complete 'vk: GPU passes:' blocks in %s%s (RX_VK_GPU_PASSES=<s> on, and a stretch longer than <s>?)" % (
            log_path(a.run), " in the stretch given" if a.start or a.to else ""))
    if a.blocks:
        show_blocks(blocks)
    run = aggregate(blocks)
    show("run", run, a.top, a.order)
    if a.base:
        bstart = start_of(a.base_from) if a.base_from else (start if not isinstance(start, int) else None)
        bstop = start_of(a.base_to) if a.base_to else (stop if not isinstance(stop, int) else None)
        bblocks = cut(parse_blocks(log_path(a.base), bstart, bstop))
        if not bblocks:
            sys.exit("no complete 'vk: GPU passes:' blocks in the base %s" % log_path(a.base))
        base = aggregate(bblocks)
        show("base", base, a.top, a.order)
        compare(run, base, a.top)
    return 0


if __name__ == "__main__":
    sys.exit(main())
