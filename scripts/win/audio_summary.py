"""The run's sound, for SUMMARY.txt, from host/nn_audio.c's lines in game.log (no game run):

  audio: output on <device> (<n> devices)                                   the device opened
  audio: <n> blocks played in the first 10 s, loudest sample <p> of 32767   the device took blocks (boot only: silent)
  audio: first sound at vi present <n>, <s> s of output in (...)            the game's first nonzero frame
  audio: minute <m> of output: loudest sample <p> of 32767, <x>% of samples nonzero (vi present <n>)

The early 10 s line falls on the boot, which is silent until the title's music (~35 s in), so its "the game sent
silence" said nothing about the run. The whole-run result comes from the first-sound and minute lines: a silent-game
warning only when the whole run had none.

    python scripts/win/audio_summary.py <run folder | game.log>
"""
import os
import re
import sys

DEVICE = re.compile(r"\baudio: output on (.+?)\s*$")
EARLY = re.compile(r"\baudio: (\d+) blocks played in the first 10 s, loudest sample (\d+) of 32767")
FIRST = re.compile(r"\baudio: first sound at vi present (-?\d+), ([0-9.]+) s of output in \(loudest sample (\d+) "
                   r"of 32767")
MINUTE = re.compile(r"\baudio: minute (\d+) of output: loudest sample (\d+) of 32767, ([0-9.]+)% of samples nonzero "
                    r"\(vi present (-?\d+)\)")


def parse(lines):
    """-> {"device": str | None, "early": (blocks, peak) | None, "first": (present, seconds, peak) | None,
    "minutes": [(n, peak, nonzero %, present)]}"""
    out = {"device": None, "early": None, "first": None, "minutes": []}
    for ln in lines:
        if "audio: " not in ln:
            continue
        m = MINUTE.search(ln)
        if m:
            out["minutes"].append((int(m.group(1)), int(m.group(2)), float(m.group(3)), int(m.group(4))))
            continue
        m = FIRST.search(ln)
        if m and out["first"] is None:
            out["first"] = (int(m.group(1)), float(m.group(2)), int(m.group(3)))
            continue
        m = EARLY.search(ln)
        if m and out["early"] is None:
            out["early"] = (int(m.group(1)), int(m.group(2)))
            continue
        m = DEVICE.search(ln)
        if m and out["device"] is None:
            out["device"] = m.group(1)
    return out


def text(info):
    """one line: the device, what it took in its first 10 s, and the whole run's sound"""
    parts = ["output on " + info["device"] if info["device"] else "no output device line"]
    if info["early"]:
        blocks, _ = info["early"]
        parts.append("the device took %d blocks in the first 10 s%s" % (blocks, " (it takes nothing)" if not blocks
                                                                         else ""))
    first, minutes = info["first"], info["minutes"]
    heard = [m for m in minutes if m[1] > 0]
    if first:
        line = "sound from vi present %d (%.1f s of output in)" % (first[0], first[1])
        if minutes:
            silent = [m[0] for m in minutes if m[1] == 0 and (m[0] - 1) * 60 >= first[1]]
            line += "; sound in %d of %d minutes of output, loudest %d of 32767" % (
                len(heard), len(minutes), max(m[1] for m in minutes))
            if silent:
                line += "; silent after the first sound: minute%s %s" % (
                    "s" if len(silent) > 1 else "", ", ".join(str(n) for n in silent[:10]) +
                    (" ..." if len(silent) > 10 else ""))
        parts.append(line)
    elif minutes:
        parts.append("WARNING: no sound in the whole run (%d minutes of output, every sample 0: the game sent "
                     "silence)" % len(minutes))
    elif info["early"] and info["early"][1] > 0:
        parts.append("sound in the first 10 s (no level lines)")
    elif info["early"] or info["device"]:
        parts.append("whole run not known: no first-sound or minute line (under 60 s of output, or a build before "
                     "them); the early 10 s line covers only the silent boot")
    return "; ".join(parts)


def summarize(log):
    try:
        with open(log, "rb") as f:
            lines = [raw.decode("utf-8", "replace") for raw in f if b"audio: " in raw]
    except OSError:
        return "no game.log"
    info = parse(lines)
    if not (info["device"] or info["early"] or info["first"] or info["minutes"]):
        return "no audio line"
    return text(info)


if __name__ == "__main__":
    path = sys.argv[1]
    if os.path.isdir(path):
        path = os.path.join(path, "game.log")
    print(summarize(path))
