"""G4 cross-play (OWNER_GATES.md G4): the PC port and the installed v4.6 emulator client in ONE local match on the
stand-in, run by the owner from the kit "CROSSPLAY 2 - play.cmd" (one click). This file is the kit's checker: what
must be in place before the run (preflight) and what the run showed (check). It starts no game; the dry run starts a
stand-in on loopback test ports for a few seconds. Stdlib only (runs under `python -I`).

    python tools/bridge/crossplay_check.py preflight [--dry-run] [--out FILE] [--set NAME=VALUE ...]
    python tools/bridge/crossplay_check.py check --results DIR [--out FILE] [--set NAME=VALUE ...]
    python tools/bridge/crossplay_check.py --selftest

Paths are the kit's _paths.cmd names, read from the environment (the kit's .cmd files call _paths.cmd first) or given
with --set NAME=VALUE: XP (the test folder), PKG (the installed v4.6 package: only read), CLIENT (v4600), EMU (the
emulator test copy), SD (the stand-in dir), STANDIN_SRC, RELAY_EXE, PORT_WORK (the port build, build_a72e430 since
2026-12-05), PORT_GAME (the kit's game folder: hard links of PORT_WORK, its own caches), PORT_NOCPU / PORT_FILEVIEW (the
memory cuts RX_VK_NOCPU_DEVICE / HOS_IMAGE_FILEVIEW, 0 until H1's readings pass), PLUGIN_SRC (the
dusk_plugin DLL), GAMEDIR, HOST_RULES (the relay Host module's rules: the live rules copy by default since 2026-12-05,
std.rules as an option); the dry run uses PRE_PORT (default 38443), PRE_RELAY_PORT (27060) and PRE_STUB (127.0.0.11),
never 18443.

preflight = everything the cross-play run needs that is NOT owner-gated (no emulator starts):
- machine: no emulator / PC port running; 127.0.0.1:18443 free (the launcher sends the emulator to <join>:18443, so
  this stand-in must hold 18443: one stand-in at a time); the RAM gate (FAIL): available physical memory >= port
  peak + emulator peak + 3 GB guard (figures and their sources at PORT_RAM_GB below: 21.5 GB with PORT_NOCPU=0); the
  VRAM row (INFO, nvidia-smi): the two games' need against a process's share of the card less what others use.
- the port build (PORT_WORK): the plugin guard (its own sockets on 127.0.0.1), HOS_FRONTDOOR_PORT, AG_PLUGIN_SWITCHES,
  RX_VK_NOCPU_DEVICE in afterglow_vk.dll when PORT_NOCPU=1, HOS_IMAGE_FILEVIEW in a -DA64_WRITE_TRACK build when
  PORT_FILEVIEW=1, PORT_GAME's exe = PORT_WORK's (a hard link),
  sa\\image\\image.bin, a lift with dusk_plugin's hook sites; the plugin DLL.
- switches: the v4600 channel's nx2_switches.txt (names and values of the movement / voice switches only) and the
  hook count the port must then arm (10 with DELAY_MS=auto + REPLICA_REALTIME=3, + 1 for the echo log the kit's port
  start turns on for the after-run reader = 11); the port reads the emulator copy's file through AG_PLUGIN_SWITCHES,
  so both clients run the same switches.
- the after-run reader (INFO): the reference log PARITY_REF (the owner's v4600 log; its path only, in _paths.cmd):
  its realtime / delay modes and hold %, or why it is not usable.
- the bridge: none on loopback. The plugin sends the DUSKC1 console preface itself on the port's front door connection
  (EDEN_NX2_ONLINE_SERVER = the stand-in, EDEN_NX2_DUSK_CONSOLE = its test ticket), the emulator does the same in its
  own network code; ag_bridge is the G-real part (a remote front door).
- the stand-in: the relay copy has the Host module, the rules file exists, the source has console identity
  (DUSK_CONSOLE_IDENT, consoles.json) and host match files (DUSK_HOST_MATCHES_DIR).
- the package (only read) and the game folder; the test copies when step 1 has made them: the emulator copy equals the
  package's v4600 client and switches, holds no user\\beta (the owner's pass / ticket / relay), and the port's plugin
  copy equals PLUGIN_SRC.
- --dry-run: a stand-in in <XP>\\preflight_standin with the run's source, relay and rules on the PRE_* ports; two test
  consoles carrying that stand-in's console tickets search from 127.0.0.1 (pass standin1 = the port's) and 127.0.0.2
  (standin2 = the emulator's); then: matched with each other's relay address, the front door names each console by
  its pass, the Host module is on and the match file lists both passes. Stopped right after.

check (after the run; reads <results>\\paths.json written by the kit's collect, else looks for the files):
- front door: a session from 127.0.0.1 (port) and 127.0.0.2 (emulator), one match with both, a MATCHED reply to each;
  with the Host module: each console named by its pass (standin1 / standin2), no console / ticket refusal.
- NPLN: the port's user (code 100000000001) and a second, different user (the emulator's).
- relay: standin1 bind=127.0.0.1 and standin2 bind=127.0.0.2 linked, distinct virtual addresses, peer datagrams both
  ways (pair counters).
- PC port: tests/plugin_test/plugin_log_check.py on its log (--ip 127.0.0.1, --match when matched, --hooks from the
  switches file, + 1 when the port ran with the echo log: the kit's first line in the port log says so); its full
  output is saved as <results>\\plugin_log_check.txt.
- emulator: its instance address 127.0.0.2, its redirect to 127.0.0.1:18443 with loopback only, its relay link asking
  for the address by pass (with the Host module), the pass set.
- Host (when the stand-in ran with --host): tools/bridge/host_run_check.py on the stand-in run and both logs (port =
  A, emulator = B; saved as <results>\\host_run_check.txt): match file -> Host module -> 0x33 / 0x04 / 0x73 / c1 05 /
  0x56 / c2 00 / 0x51 / 0x47 per console ("both consoles got to the go" fails when a game ended before it), then the
  match itself per console (rows "match: ...": phase ends 0x76 23, results 0x50, 0x56 / 0x6b / 0x5e, the final, 0xbd,
  back to the hub with 0xd5; a step the run's end cut off is INFO "not reached"), and one INFO "in the match" per
  console: how many of them passed and where it stopped; host_run_check's rows of both consoles ("host: both: one
  match", "... start list 0x51 names every player", "... every game got its phase I go 0x47", "... every game stays in
  its session").
- parity (tools/bridge/parity_after.py: H8's scripts/win/parity_read.py on both logs with --ref PARITY_REF; its output
  saved as <results>\\parity_read.txt): per side PASS, FAIL (parity_read CHECK, with why) or INFO (not proven: no
  remote peer, no delay lines, no reference); INFO rows with the v4600 side's replica hold % in the windows where the
  port ran under 30 fps (and had a frame over 100 ms, with fps10 lines), against the rest of the match and the
  reference.
- netstat (netstat_games.txt of the kit's watch): no TCP connection of either game outside loopback, every port socket
  on 127.0.0.1, emulator sockets on 127.0.0.2; the emulator's sockets on all addresses (e.g. its relay link) are INFO.

Output (same agreement as plugin_log_check / host_run_check): `PASS <what> -- <detail>`, `FAIL ...`, `INFO ...`, then
`crossplay_check: N PASS, M FAIL, K INFO; first FAIL: <what>`. Exit 0 = all passed, 1 = a FAIL, 2 = could not check.
Pass tokens, tickets and secrets are never printed (compared or hashed only)."""
import argparse
import hashlib
import importlib.util
import json
import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
STANDIN = os.path.join(REPO, "scripts", "online_standin.py")
HOST_CHECK = os.path.join(HERE, "host_run_check.py")
PLUGIN_CHECK = os.path.join(REPO, "tests", "plugin_test", "plugin_log_check.py")
TWO_PORT = os.path.join(HERE, "two_port.py")
PARITY_AFTER = os.path.join(HERE, "parity_after.py")   # (the after-run reader: H8's parity_read.py + the slow windows)
NOWIN = getattr(subprocess, "CREATE_NO_WINDOW", 0)

PORT_IP, EMU_IP = "127.0.0.1", "127.0.0.2"
PORT_EXE, EMU_EXE = "duskbloods_game.exe", "eglantine-netpatch.exe"
PORT_PASS, EMU_PASS = "standin1", "standin2"
PORT_NPLN = "u-%016x" % 100000000001          # the port's default NPLN code (game_env.cmd sets none)
FRONT_DOOR = 18443                              # the launcher sends the emulator to <join>:18443
NAMES = ("XP", "PKG", "CLIENT", "EMU", "SD", "STANDIN_SRC", "RELAY_EXE", "PORT_WORK", "PORT_GAME", "PLUGIN_SRC",
         "GAMEDIR", "HOST_RULES", "PRE_PORT", "PRE_RELAY_PORT", "PRE_STUB", "PORT_NOCPU", "PORT_FILEVIEW", "PARITY_REF")
OPTIONAL = ("PARITY_REF",)   # (the after-run reader's reference: no verdicts without it, the run is not held)
DEFAULTS = {"CLIENT": "v4600", "PRE_PORT": "38443", "PRE_RELAY_PORT": "27060", "PRE_STUB": "127.0.0.11",
            "PORT_NOCPU": "0", "PORT_FILEVIEW": "0"}
HOST_MARK = b"no match of the front door lists this pass"   # the relay Host module's log text (online_standin.py)
RUNNING = ("eglantine", "lichii", "duskbloods_game")
MOVE = ("EDEN_NX2_DUSK_REPLICA_DELAY_MS", "EDEN_NX2_DUSK_REPLICA_REALTIME", "EDEN_NX2_DUSK_VOICE")
ECHO = "EDEN_NX2_DUSK_ECHO_LOG"
SRC_NEEDS = ((os.path.join("npln_server", "npln_stub.py"), None), (os.path.join("npln_server", "make_pki.py"), None),
             (os.path.join("dusk_server", "frontdoor.py"), b"DUSKC1"),
             (os.path.join("dusk_server", "beta_access.py"), b"DUSK_CONSOLE_IDENT"),
             (os.path.join("dusk_server", "frontend_api.py"), b"DUSK_HOST_MATCHES_DIR"))
REFUSALS = ("console_refused", "ticket_refused", "gate_refused")


class Rows:
    def __init__(self):
        self.rows = []

    def add(self, ok, what, detail="", info=False):
        self.rows.append(("INFO" if info else "PASS" if ok else "FAIL", what, str(detail)))
        return ok

    def info(self, what, detail=""):
        self.rows.append(("INFO", what, str(detail)))

    def fails(self):
        return [w for v, w, _ in self.rows if v == "FAIL"]


def params(sets=()):
    p = {n: os.environ.get(n) or DEFAULTS.get(n) for n in NAMES}
    for kv in sets:
        name, _, value = kv.partition("=")
        if name not in NAMES:
            raise SystemExit("crossplay_check: --set %s: not one of %s" % (name, ", ".join(NAMES)))
        p[name] = value
    return p


def two_port():
    spec = importlib.util.spec_from_file_location("two_port", TWO_PORT)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def parity_after():
    spec = importlib.util.spec_from_file_location("parity_after", PARITY_AFTER)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def find_bytes(path, needles):
    found = {n: False for n in needles}
    tail = b""
    with open(path, "rb") as f:
        while not all(found.values()):
            chunk = f.read(1 << 24)
            if not chunk:
                break
            buf = tail + chunk
            for n in needles:
                found[n] = found[n] or n in buf
            tail = buf[-64:]
    return found


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def same_file(a, b):
    return os.path.isfile(a) and os.path.isfile(b) and os.path.getsize(a) == os.path.getsize(b) and sha256(a) == sha256(b)


def task_names():
    try:
        out = subprocess.run(["tasklist", "/FO", "CSV", "/NH"], capture_output=True, text=True, timeout=60,
                             creationflags=NOWIN).stdout
    except (OSError, subprocess.SubprocessError):
        return None
    return [line.split('","')[0].strip('"') for line in out.splitlines() if line.startswith('"')]


# ---- the RAM gate and the VRAM row (H3 2026-12-05; GB = GiB, as the logs count). Each figure says where it is from.
# Port, READ: one game's peak working set at the match load, 7.25-7.5 GB (H1's runs 20261205_164921Z, 170250Z, 172313Z;
# 10.2-12.1 GB committed).
PORT_RAM_GB = 7.5
# Port with RX_VK_NOCPU_DEVICE=1, ESTIMATE: MEMORY_DIET.md cut 1 (the ~1.4 GB CPU_NO_ACCESS pools move to VRAM); H1's
# readings on build a72e430 pending. Counted only when the VRAM row says the pools fit (vram_room below): past 90 % of
# its VRAM budget the port imports them as before (gpu/vk/vk_memory.cpp nocpu_make), and saves nothing.
PORT_RAM_NOCPU_GB = 5.9
# Emulator (v4.6, v4600), BOUND from real logs, not a resident reading (no log has one): its own commit at the first
# frame is 2.4-2.6 GB (Nx2Boot commit_mib, owner v4600 logs of 12-04 / 12-05 on this PC), and the system's commit left
# (its Nx2Summary "commit left" = GlobalMemoryStatusEx ullAvailPageFile) then fell by 6.5-8.4 GB over four owner v4600
# sessions (25-43 min): at most 2.6 + 8.4 = 11.0 GB, if all of that fall was the emulator's. Resident is likely lower
# (three emulators shared one match on this 31.1 GB PC, MT-R1 2026-12-03: ~9 GB each at most).
EMU_RAM_GB = 11.0
GUARD_GB = 3.0   # what must stay available at the peak (headless_run's and the rehearsal's RAM floor)
# FILEVIEW (HOS_IMAGE_FILEVIEW=1, cut 3) saves 0.08-0.15 GB a game (MEMORY_DIET estimate): not counted, inside the guard.
# VRAM. Port, READ: its `vk: VRAM ... used` peak, 4.4 GB in the whole offline match 170250Z (2.8 in online phase I,
# 172313Z). NOCPU adds the pools' ~1.4 GB (ESTIMATE, cut 1). Emulator, READ as a cap, not a use: "VRAM for the caches:
# 7168 MiB of a 11175 MiB budget" (its log on this PC's RTX 5070, 12227 MiB); its whole use is not logged.
PORT_VRAM_GB, NOCPU_VRAM_GB, EMU_VRAM_GB = 4.4, 1.4, 7.0
BUDGET_SHARE = 11175.0 / 12227.0   # (a process's budget / the card, from that log line: Windows keeps the rest back)


def vram_mib():
    """(total, used) MiB of the first GPU, from nvidia-smi's read-only query; None when it is not there (other cards)"""
    exe = shutil.which("nvidia-smi")
    if not exe:
        return None
    try:
        out = subprocess.run([exe, "--query-gpu=memory.total,memory.used", "--format=csv,noheader,nounits"],
                             capture_output=True, text=True, timeout=30, creationflags=NOWIN).stdout
        total, used = (int(x) for x in out.strip().splitlines()[0].split(","))
        return total, used
    except (OSError, subprocess.SubprocessError, ValueError, IndexError):
        return None


def vram_need(nocpu):
    return PORT_VRAM_GB + (NOCPU_VRAM_GB if nocpu else 0.0) + EMU_VRAM_GB


def vram_room(vram):
    """GB the two games can have: a process's budget share of the card less what other programs use now"""
    if not vram:
        return None
    total, used = vram
    return (total * BUDGET_SHARE - used) / 1024.0


def vram_text(vram, nocpu):
    need = vram_need(nocpu)
    parts = "port %.1f (READ, 170250Z)%s + emulator %.1f (the cap of its caches, READ from its log)" % (
        PORT_VRAM_GB, " + NOCPU pools %.1f (ESTIMATE)" % NOCPU_VRAM_GB if nocpu else "", EMU_VRAM_GB)
    if not vram:
        return "not read (no nvidia-smi); the two games need about %.1f GB: %s" % (need, parts)
    total, used = vram
    room = vram_room(vram)
    text = ("card %.1f GB, a process's budget about %.1f GB, %.1f GB used by other programs now: room %.1f GB; the two "
            "games need about %.1f GB = %s" % (total / 1024.0, total * BUDGET_SHARE / 1024.0, used / 1024.0, room, need,
                                              parts))
    if room >= need:
        return text + ": fits"
    return text + (" - short by about %.1f GB: not a stop (the emulator's figure is its caches' cap, not a reading; the "
                   "port imports its NOCPU pools as before past 90 %% of its budget); what the driver does past the "
                   "budget (VRAM paged out: slower frames) is not measured: compare the frame times" % (need - room))


def port_ram(nocpu, vram):
    """(GB, why) the port counts in the RAM gate"""
    if not nocpu:
        return PORT_RAM_GB, "port %.1f (READ: peak working set, H1's runs 164921Z / 170250Z / 172313Z)" % PORT_RAM_GB
    room = vram_room(vram)
    if room is not None and room >= vram_need(True):
        return PORT_RAM_NOCPU_GB, ("port %.1f with RX_VK_NOCPU_DEVICE (ESTIMATE, MEMORY_DIET cut 1; its pools fit in "
                                   "VRAM beside the emulator)" % PORT_RAM_NOCPU_GB)
    return PORT_RAM_GB, ("port %.1f: RX_VK_NOCPU_DEVICE is on, but its pools %s in VRAM beside the emulator, and then "
                         "the port imports them as before (no RAM saved)" % (
                             PORT_RAM_GB, "would not fit" if room is not None else "may not fit (VRAM not read)"))


def memory_gate(mem, nocpu=False, vram=None):
    """(ok, text): available physical memory against port + emulator + the guard"""
    port, why = port_ram(nocpu, vram)
    need = port + EMU_RAM_GB + GUARD_GB
    parts = "%s + emulator %.1f (BOUND from its logs: first-frame commit + the fall of commit left) + %.1f guard" % (
        why, EMU_RAM_GB, GUARD_GB)
    if mem is None:
        return False, "not read: a start needs %.1f GB available = %s" % (need, parts)
    total, avail = mem
    text = "%.1f GB available of %.1f GB; a start needs %.1f GB = %s" % (avail, total, need, parts)
    if avail < need:
        text += " - short by %.1f GB: close programs first (OWNER_MORNING, G4: the cross-play run)" % (need - avail)
    return avail >= need, text


def on(value):
    return str(value or "").strip() == "1"


def memory_gb():
    """(total, available) physical memory in GB, or None (GlobalMemoryStatusEx; Windows only)"""
    try:
        import ctypes

        class MemoryStatus(ctypes.Structure):
            _fields_ = [("dwLength", ctypes.c_ulong), ("dwMemoryLoad", ctypes.c_ulong),
                        ("ullTotalPhys", ctypes.c_ulonglong), ("ullAvailPhys", ctypes.c_ulonglong),
                        ("ullTotalPageFile", ctypes.c_ulonglong), ("ullAvailPageFile", ctypes.c_ulonglong),
                        ("ullTotalVirtual", ctypes.c_ulonglong), ("ullAvailVirtual", ctypes.c_ulonglong),
                        ("ullAvailExtendedVirtual", ctypes.c_ulonglong)]
        m = MemoryStatus()
        m.dwLength = ctypes.sizeof(MemoryStatus)
        if not ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(m)):
            return None
        return m.ullTotalPhys / 2.0 ** 30, m.ullAvailPhys / 2.0 ** 30
    except (AttributeError, ImportError, OSError):
        return None


def port_busy(port, host="127.0.0.1"):
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.settimeout(0.5)
    try:
        return s.connect_ex((host, port)) == 0
    finally:
        s.close()


def read_switches(path):
    """NAME -> VALUE of a nx2_switches.txt (blank / # lines skipped); only names and values, never printed whole"""
    out = {}
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            line = line.strip()
            if line and not line.startswith(("#", ";", "rem ", "@")) and "=" in line:
                name, _, value = line.partition("=")
                out[name.strip()] = value.strip()
    return out


def hooks_for(sw, echo=False):
    """the hook count dusk_plugin registers with these switches (tests/plugin_test/plugin_log_check.py --hooks):
    5 with no movement switches, 8 with REPLICA_DELAY_MS alone, 10 with DELAY_MS + REPLICA_REALTIME=3; else None.
    + 1 with the echo log (echo, or EDEN_NX2_DUSK_ECHO_LOG=1 in the file): the 0x03 callback hook 0x179e400
    (dusk_client.cpp CbHookOn); the kit's port start turns it on for the after-run reader (H8, 2026-12-05)"""
    delay = sw.get(MOVE[0], "") not in ("", "0")
    real = sw.get(MOVE[1], "") not in ("", "0")
    if not delay and not real:
        n = 5
    elif delay and not real:
        n = 8
    elif delay and sw.get(MOVE[1]) == "3":
        n = 10
    else:
        return None
    return n + (1 if echo or sw.get(ECHO) == "1" else 0)


def channel_switches(p):
    """the file the emulator copy gets: the channel's own nx2_switches.txt, else the package's (step 1's copy order)"""
    for path in (os.path.join(p["PKG"] or "", p["CLIENT"] or "", "nx2_switches.txt"),
                 os.path.join(p["PKG"] or "", "nx2_switches.txt")):
        if p["PKG"] and os.path.isfile(path):
            return path
    return None


# ---- preflight ----

def preflight(p, rows, machine=True, dry=False):
    missing = [n for n in NAMES if not p.get(n) and n not in OPTIONAL]
    if missing:
        rows.add(False, "kit: every path is set", "missing: %s (the kit's _paths.cmd sets them)" % ", ".join(missing))
        return
    nocpu = on(p.get("PORT_NOCPU"))
    if machine:
        names = task_names()
        run = sorted({n for n in names or [] if n.lower().startswith(RUNNING)})
        rows.add(names is not None and not run, "machine: no emulator or PC port running",
                 "tasklist failed" if names is None else ", ".join(run) or "none")
        rows.add(not port_busy(FRONT_DOOR), "machine: 127.0.0.1:%d free for the stand-in" % FRONT_DOOR,
                 "taken (another stand-in? Claude's runner?)" if port_busy(FRONT_DOOR) else "free")
        vram = vram_mib()
        rows.info("machine: VRAM for the two games", vram_text(vram, nocpu))
        ok, text = memory_gate(memory_gb(), nocpu, vram)
        rows.add(ok, "machine: available RAM for the port + the emulator + the 3 GB guard", text)
    rows.info("port switches", "RX_VK_NOCPU_DEVICE=%d, HOS_IMAGE_FILEVIEW=%d (PORT_NOCPU / PORT_FILEVIEW in _paths.cmd; "
              "off until H1's memory readings on build a72e430 pass)" % (nocpu, on(p.get("PORT_FILEVIEW"))))
    # the port build and the plugin
    exe = os.path.join(p["PORT_WORK"], PORT_EXE)
    if rows.add(os.path.isfile(exe), "port build: %s" % PORT_EXE, exe):
        got = find_bytes(exe, (b"Plugin guard:", b"HOS_FRONTDOOR_PORT", b"AG_PLUGIN_SWITCHES", b"HOS_IMAGE_FILEVIEW"))
        rows.add(got[b"Plugin guard:"], "port build: the plugin guard (its own sockets kept on 127.0.0.1)")
        rows.add(got[b"HOS_FRONTDOOR_PORT"], "port build: HOS_FRONTDOOR_PORT (443 -> the stand-in's front door)")
        rows.add(got[b"AG_PLUGIN_SWITCHES"], "port build: AG_PLUGIN_SWITCHES (reads the emulator's switches file)")
        rows.info("port build: file time", time.strftime("%Y-%m-%d %H:%M", time.localtime(os.path.getmtime(exe))))
        if on(p.get("PORT_FILEVIEW")):   # (cut 3: in the exe, and only in a soft write watch build)
            bj = os.path.join(p["PORT_WORK"], "duskbloods_game.build.json")
            wt = os.path.isfile(bj) and b"-DA64_WRITE_TRACK" in open(bj, "rb").read()
            rows.add(got[b"HOS_IMAGE_FILEVIEW"] and wt, "port build: HOS_IMAGE_FILEVIEW (PORT_FILEVIEW=1) in a soft "
                     "write watch build (A64_WRITE_TRACK)", "" if got[b"HOS_IMAGE_FILEVIEW"] and wt else
                     "the exe has no HOS_IMAGE_FILEVIEW" if not got[b"HOS_IMAGE_FILEVIEW"] else
                     "build.json has no -DA64_WRITE_TRACK")
    if nocpu:   # (cut 1: in the renderer DLL)
        dll = os.path.join(p["PORT_WORK"], "afterglow_vk.dll")
        rows.add(os.path.isfile(dll) and find_bytes(dll, (b"RX_VK_NOCPU_DEVICE",))[b"RX_VK_NOCPU_DEVICE"],
                 "port build: RX_VK_NOCPU_DEVICE (PORT_NOCPU=1) in afterglow_vk.dll", dll)
    game_exe = os.path.join(p["PORT_GAME"], PORT_EXE)
    if not os.path.isfile(game_exe):
        rows.info("test copies: the port's game folder is not made yet", "step 1 makes it: hard links of PORT_WORK")
    else:
        try:
            linked = os.path.samefile(game_exe, exe)
        except OSError:
            linked = False
        rows.add(linked, "test copies: the port's game folder links this build (%s)" % PORT_EXE,
                 "" if linked else "it is another file: run step 1 again")
    rows.add(os.path.isfile(os.path.join(p["PORT_WORK"], "sa", "image", "image.bin")), "port build: sa\\image\\image.bin")
    lift = os.path.join(p["PORT_WORK"], "sa", "gen", "a64_plugin.c")
    if os.path.isfile(lift):
        rows.add(not find_bytes(lift, (b"hos_site_count = 0;",))[b"hos_site_count = 0;"],
                 "port build: lifted with dusk_plugin's hook sites", "sa\\gen\\a64_plugin.c")
    else:
        rows.info("port build: hook sites not checked", "no sa\\gen\\a64_plugin.c")
    if rows.add(os.path.isfile(p["PLUGIN_SRC"]), "plugin: the dusk_plugin DLL", p["PLUGIN_SRC"]):
        rows.add(find_bytes(p["PLUGIN_SRC"], (b"instruction hook(s) registered",))[b"instruction hook(s) registered"],
                 "plugin: it is dusk_plugin (registers instruction hooks)")
    # switches
    sw_path = channel_switches(p)
    if rows.add(bool(sw_path), "switches: the %s channel's nx2_switches.txt in the package" % p["CLIENT"],
                sw_path or "none in %s\\%s or %s" % (p["PKG"], p["CLIENT"], p["PKG"])):
        sw = read_switches(sw_path)
        n = hooks_for(sw, echo=True)
        rows.info("switches: movement / voice", ", ".join("%s=%s" % (k.replace("EDEN_NX2_DUSK_", ""), sw.get(k, "(unset)"))
                                                      for k in MOVE))
        rows.add(n is not None, "switches: the port must arm %s hooks with them (both clients run the same file; + 1: "
                 "the echo log the kit turns on in the port)" % n,
                 "a combination plugin_log_check does not know" if n is None else "")
    pa = parity_after()
    if not os.path.isfile(pa.PARITY):
        rows.info("after-run reader: scripts/win/parity_read.py", "not in this tree: the run gets no parity reading")
    elif p.get("PARITY_REF"):
        rows.info("after-run reader: the reference (PARITY_REF)", pa.ref_info(p["PARITY_REF"]))
    else:
        rows.info("after-run reader: no reference", "PARITY_REF is not set (_paths.cmd): numbers, no verdicts")
    rows.info("bridge: none on loopback", "the plugin sends the DUSKC1 preface itself (EDEN_NX2_ONLINE_SERVER = the "
              "stand-in); ag_bridge is for a remote front door (G-real)")
    # the stand-in: relay with the Host module, rules, source
    if rows.add(os.path.isfile(p["RELAY_EXE"]), "stand-in: the relay exe", p["RELAY_EXE"]):
        rows.add(find_bytes(p["RELAY_EXE"], (HOST_MARK,))[HOST_MARK], "stand-in: the relay has the Host module")
        rows.info("stand-in: relay build", "%s, %d bytes, sha256 %s..." % (
            time.strftime("%Y-%m-%d %H:%M", time.localtime(os.path.getmtime(p["RELAY_EXE"]))),
            os.path.getsize(p["RELAY_EXE"]), sha256(p["RELAY_EXE"])[:12]))
    rows.add(os.path.isfile(p["HOST_RULES"]), "stand-in: the Host rules file (G3)", os.path.basename(p["HOST_RULES"]))
    bad = []
    for rel, mark in SRC_NEEDS:
        path = os.path.join(p["STANDIN_SRC"], rel)
        if not os.path.isfile(path) or (mark and not find_bytes(path, (mark,))[mark]):
            bad.append(rel + ("" if os.path.isfile(path) else " (missing)"))
    rows.add(not bad, "stand-in: source with console identity and host match files", "; ".join(bad) or p["STANDIN_SRC"])
    rows.add(os.path.isfile(STANDIN), "stand-in: scripts\\online_standin.py (start --host)", STANDIN)
    # the package (only read) and the game folder
    pkg_exe = os.path.join(p["PKG"], p["CLIENT"], EMU_EXE)
    rows.add(os.path.isfile(pkg_exe), "package: the %s client" % p["CLIENT"], pkg_exe)
    rows.add(os.path.isfile(os.path.join(p["PKG"], "Duskbloods.exe")), "package: its launcher Duskbloods.exe")
    rows.add(os.path.isfile(os.path.join(p["GAMEDIR"], "base", "exefs", "main")) and
             os.path.isdir(os.path.join(p["GAMEDIR"], "base", "romfs")), "game folder: base\\exefs\\main and base\\romfs",
             p["GAMEDIR"])
    # the test copies (step 1)
    emu_exe = os.path.join(p["EMU"], EMU_EXE)
    if not os.path.isfile(emu_exe):
        rows.info("test copies: not made yet", "step 1 makes them (step 2 runs it first)")
    else:
        rows.add(same_file(emu_exe, pkg_exe), "test copies: the emulator copy is the package's %s client" % p["CLIENT"],
                 "" if same_file(emu_exe, pkg_exe) else "it differs: run step 1 again")
        emu_sw = os.path.join(p["EMU"], "nx2_switches.txt")
        rows.add(bool(sw_path) and same_file(emu_sw, sw_path), "test copies: the emulator copy has the channel's switches",
                 emu_sw)
        rows.add(not os.path.exists(os.path.join(p["EMU"], "user", "beta")),
                 "test copies: no user\\beta in the emulator copy (the owner's pass / ticket / relay stay in the package)")
        plug = os.path.join(p["XP"], "port", "dusk_plugin.dll")
        rows.add(same_file(plug, p["PLUGIN_SRC"]), "test copies: the port's plugin copy is PLUGIN_SRC", plug)
    if dry:
        dry_run(p, rows)


def standin_cmd(args, timeout=180):
    try:
        r = subprocess.run([sys.executable, "-I", STANDIN] + args, capture_output=True, text=True, timeout=timeout,
                           creationflags=NOWIN)
        return r.returncode, r.stdout + r.stderr
    except subprocess.TimeoutExpired:
        return -1, "timed out after %d s" % timeout


def dry_run(p, rows):
    """the run's stand-in inputs on test ports: tickets -> passes -> match file, without a game"""
    d = os.path.join(p["XP"], "preflight_standin")
    for port in (p["PRE_PORT"],):
        if port_busy(int(port)):
            rows.add(False, "dry run: 127.0.0.1:%s free" % port, "taken: give PRE_PORT another port")
            return
    code, out = standin_cmd(["start", "--dir", d, "--src", p["STANDIN_SRC"], "--relay", p["RELAY_EXE"], "--refresh",
                             "--host", p["HOST_RULES"], "--passes", "2", "--port", p["PRE_PORT"], "--relay-port",
                             p["PRE_RELAY_PORT"], "--stub-host", p["PRE_STUB"], "--wait", "60"])
    if not rows.add("READY" in out, "dry run: the stand-in starts with the Host module on test port %s" % p["PRE_PORT"],
                    "" if "READY" in out else out.strip()[-400:].replace("\n", " | ")):
        standin_cmd(["stop", "--dir", d])
        return
    try:
        with open(os.path.join(d, "standin.json")) as f:
            state = json.load(f)
        run = state["run"]
        code, out = standin_cmd(["check", "--dir", d, "--match"])
        said = [ln[len("standin: "):] for ln in out.splitlines() if ln.startswith("standin: match")]
        rows.add(code == 0, "dry run: test consoles with the run's tickets (127.0.0.1 = %s, 127.0.0.2 = %s) matched, "
                 "each given the other's relay address" % (PORT_PASS, EMU_PASS), " | ".join(said)[:400])
        time.sleep(1)
        tp = two_port()
        for _area, what, ok, det in tp.check_frontdoor(run):
            rows.add(ok, "dry run: front door: " + relabel(what), det)
        ev = tp.jlines(os.path.join(run, "frontdoor.log"))
        for ip, name in ((PORT_IP, PORT_PASS), (EMU_IP, EMU_PASS)):
            rows.add(any(e.get("event") == "online_player" and e.get("ip") == ip and e.get("who") == "pass" and
                         e.get("console") == name for e in ev),
                     "dry run: the front door names %s by its ticket as pass %s" % (ip, name))
        for _area, what, ok, det in tp.selftest_host_standin(None, state):
            rows.add(ok, "dry run: " + what, det)
    finally:
        standin_cmd(["stop", "--dir", d])


# ---- check (after the run) ----

def relabel(what):
    return what.replace("game A", "PC port").replace("game B", "emulator")


def newest(paths):
    paths = [x for x in paths if os.path.isfile(x)]
    return max(paths, key=os.path.getmtime) if paths else None


def has_text(path, text):
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            return any(text in line for line in f)
    except OSError:
        return False


def find_inputs(results, p):
    """the stand-in run, the port log, the emulator log, the switches file and the netstat samples of one run"""
    paths = {}
    try:
        with open(os.path.join(results, "paths.json")) as f:
            paths = json.load(f)
    except (OSError, ValueError):
        pass
    sr = paths.get("standin_run")
    if not sr or not os.path.isdir(sr):
        runs = os.path.join(p.get("SD") or "", "runs")
        cands = [os.path.join(runs, n) for n in os.listdir(runs)] if p.get("SD") and os.path.isdir(runs) else []
        cands = [c for c in cands if os.path.isfile(os.path.join(c, "relay.log"))]
        sr = max(cands, key=os.path.getmtime) if cands else (
            os.path.join(results, "standin") if os.path.isfile(os.path.join(results, "standin", "relay.log")) else None)
    port_log = paths.get("port_log") if paths.get("port_log") and os.path.isfile(paths["port_log"]) else None
    if not port_log:
        pd = os.path.join(results, "port")
        port_log = newest([os.path.join(pd, n) for n in os.listdir(pd) if n.lower().endswith(".log")]
                          if os.path.isdir(pd) else [])
    emu_log = paths.get("emu_log") if paths.get("emu_log") and os.path.isfile(paths["emu_log"]) else None
    if not emu_log:
        cands = []
        for sub in ("emulator_log", "emulator_run", os.path.join("emulator_run", "P1")):
            d = os.path.join(results, sub)
            if os.path.isdir(d):
                cands += [os.path.join(d, n) for n in sorted(os.listdir(d)) if n.lower().endswith((".txt", ".log"))]
        emu_log = next((c for c in cands if has_text(c, "Instance bind address (EDEN_NX2_BIND_IP): " + EMU_IP)),
                       next((c for c in cands if has_text(c, "Dusk host")), None))
    sw = paths.get("switches") or (os.path.join(p["EMU"], "nx2_switches.txt") if p.get("EMU") else None)
    return {"standin_run": sr, "port_log": port_log, "emu_log": emu_log,
            "switches": sw if sw and os.path.isfile(sw) else None,
            "netstat": os.path.join(results, "netstat_games.txt")}


def run_tool(rows, prefix, argv, save=None, names=None):
    """a checker with the plugin_log_check output agreement: its PASS / FAIL / INFO lines become rows (with prefix,
    and its "A: " / "B: " renamed by names); exit other than 0 / 1, or one that does not match its lines, is a FAIL"""
    try:
        r = subprocess.run([sys.executable, "-I"] + argv, capture_output=True, text=True, timeout=300, cwd=REPO,
                           creationflags=NOWIN)
        code, out, err = r.returncode, r.stdout, r.stderr
    except subprocess.TimeoutExpired:
        code, out, err = -1, "", "timed out after 300 s"
    if save:
        with open(save, "w", encoding="utf-8") as f:
            f.write(out + (("\n--- stderr\n" + err) if err.strip() else ""))
    n = {"PASS": 0, "FAIL": 0}
    for line in out.splitlines():
        m = re.match(r"^(PASS|FAIL|INFO) (.+)$", line.rstrip())
        if not m:
            continue
        what, _, detail = m.group(2).partition(" -- ")
        for old, new in (names or {}).items():
            if what.startswith(old):
                what = new + what[len(old):]
        if m.group(1) == "INFO":
            rows.info(prefix + what.strip(), detail.strip())
        else:
            n[m.group(1)] += 1
            rows.add(m.group(1) == "PASS", prefix + what.strip(), detail.strip())
    if code not in (0, 1) or not (n["PASS"] + n["FAIL"]) or (code == 1) != (n["FAIL"] > 0):
        rows.add(False, prefix + "%s ran" % os.path.basename(argv[0]), "exit %d with %d PASS / %d FAIL lines: %s" % (
            code, n["PASS"], n["FAIL"], (err or out).strip()[-300:].replace("\n", " | ")))


def check_frontdoor_ident(rows, ev, host):
    refused = [e for e in ev if e.get("event") in REFUSALS]
    rows.add(not refused, "front door: no connection refused (console ticket / gate)",
             "; ".join("%s %s %s" % (e.get("event"), e.get("ip"), e.get("why") or e.get("host") or "")
                       for e in refused[:4]))
    if not host:
        if any(e.get("event") == "console_preface_ignored" for e in ev):
            rows.info("front door: console prefaces ignored", "the stand-in ran without --host (identity by address)")
        return
    for ip, name, who in ((PORT_IP, PORT_PASS, "PC port"), (EMU_IP, EMU_PASS, "emulator")):
        got = sorted({str(e.get("console")) for e in ev if e.get("event") == "online_player" and e.get("ip") == ip})
        rows.add(name in got, "front door: the %s (%s) named by its console ticket as pass %s" % (who, ip, name),
                 "passes seen: %s" % (", ".join(got) or "none"))


def check_npln(rows, run):
    users = []
    path = os.path.join(run, "npln_users.txt")
    if os.path.isfile(path):
        with open(path, encoding="utf-8", errors="replace") as f:
            users = [ln.split()[1] for ln in f if len(ln.split()) == 2]
    distinct = set(users)
    rows.add(PORT_NPLN in distinct, "NPLN: the PC port signed in (code 100000000001)", "%d sign-in(s)" % len(users))
    others = distinct - {PORT_NPLN}
    rows.add(bool(others), "NPLN: the emulator signed in as a different user",
             "%d other user(s)" % len(others) if others else
             "only the port's user (if both games use one NPLN code, the stub sees one player)")


def check_emulator(rows, log, host):
    text = ""
    if log:
        with open(log, encoding="utf-8", errors="replace") as f:
            text = f.read()
    if not rows.add(bool(text), "emulator: its log", log or "none found (emulator_log, emulator_run)"):
        return
    m = re.search(r"Instance bind address \(EDEN_NX2_BIND_IP\): (\S+)", text)
    rows.add(bool(m) and m.group(1) == EMU_IP, "emulator: instance address %s (DUSK_ZT_IP -> EDEN_NX2_BIND_IP)" % EMU_IP,
             m.group(1) if m else "no line")
    m = re.search(r"Host redirect on: .*TCP 127\.0\.0\.1:443 -> (\S+); loopback only (\w+)", text)
    rows.add(bool(m) and m.group(1) == "%s:%d" % (PORT_IP, FRONT_DOOR) and m.group(2) in ("true", "1"),
             "emulator: its front door redirect to %s:%d, loopback only" % (PORT_IP, FRONT_DOOR),
             "-> %s, loopback only %s" % m.groups() if m else "no `Host redirect on` line")
    rows.add("EDEN_NX2_DUSK_TOKEN is not set" not in text, "emulator: its test pass set (EDEN_NX2_DUSK_TOKEN)")
    asked = "virtual address by pass asked for" in text
    if host:
        rows.add(asked, "emulator: its relay link asks for its address by pass (console ticket set)")
    else:
        rows.info("emulator: relay address by pass", "asked" if asked else "not asked")


def sock_host(addr):
    return addr.rsplit(":", 1)[0] if addr not in ("*:*",) else "*"


def is_loop(h):
    return h.startswith("127.") or h == "[::1]"


def check_netstat(rows, path):
    rows_by = {PORT_EXE: [], EMU_EXE: []}
    samples = 0
    if os.path.isfile(path):
        with open(path, encoding="utf-8", errors="replace") as f:
            for line in f:
                if line.startswith("=="):
                    samples += 1
                    continue
                parts = line.split()
                if len(parts) >= 4 and parts[-1].lower() in rows_by and parts[0] in ("TCP", "UDP"):
                    rows_by[parts[-1].lower()].append(parts)
    if not rows.add(samples > 0, "netstat: samples of the games' sockets", "%d sample(s)" % samples):
        return
    rows.add(bool(rows_by[PORT_EXE]) and bool(rows_by[EMU_EXE]), "netstat: both games seen",
             "port %d, emulator %d socket line(s)" % (len(rows_by[PORT_EXE]), len(rows_by[EMU_EXE])))
    out = [" ".join(r) for exe in rows_by for r in rows_by[exe]
           if sock_host(r[2]) not in ("*", "0.0.0.0", "[::]") and not is_loop(sock_host(r[2]))]
    rows.add(not out, "netstat: no game socket talks to an address outside loopback", "; ".join(out[:4]))
    off = [" ".join(r) for r in rows_by[PORT_EXE] if not sock_host(r[1]).startswith("127.0.0.1")]
    rows.add(not off, "netstat: every PC port socket on 127.0.0.1 (the guard)", "; ".join(off[:4]))
    on2 = [r for r in rows_by[EMU_EXE] if sock_host(r[1]) == EMU_IP]
    rows.add(bool(on2), "netstat: emulator sockets on %s" % EMU_IP, "%d line(s)" % len(on2))
    wild = sorted({"%s %s" % (r[0], r[1]) for r in rows_by[EMU_EXE] if sock_host(r[1]) in ("0.0.0.0", "[::]")})
    if wild:
        rows.info("netstat: emulator sockets on all addresses (the client's own, e.g. its relay link)", "; ".join(wild[:6]))


def check(results, p, rows, plugin_check=PLUGIN_CHECK, host_check=HOST_CHECK):
    f = find_inputs(results, p)
    sr = f["standin_run"]
    rows.info("inputs", "stand-in run %s; port log %s; emulator log %s" % (sr, f["port_log"], f["emu_log"]))
    if not sr:
        rows.add(False, "stand-in: its run folder", "none (paths.json, SD\\runs, results\\standin)")
        return
    tp = two_port()
    ev = tp.jlines(os.path.join(sr, "frontdoor.log"))
    host = os.path.isdir(os.path.join(sr, "host_matches"))
    rows.info("stand-in: Host module", "on (--host): the match is handed to the relay's Host module" if host else
              "off: the stand-in ran without --host (the games stop at the load)")
    for _area, what, ok, det in tp.check_frontdoor(sr):
        rows.add(ok, "front door: " + relabel(what), det)
    check_frontdoor_ident(rows, ev, host)
    check_npln(rows, sr)
    for _area, what, ok, det in tp.check_relay(os.path.join(sr, "relay.log")):
        rows.add(ok, "relay: " + what, det)
    matched = tp.matched_addresses(sr)
    # the PC port: the plugin's lines
    if rows.add(bool(f["port_log"]), "PC port: its log", f["port_log"] or "none in results\\port"):
        argv = [plugin_check, f["port_log"], "--ip", PORT_IP] + (["--match"] if PORT_IP in matched else [])
        n = hooks_for(read_switches(f["switches"]), echo=parity_after().kit_line_echo(f["port_log"])) \
            if f["switches"] else None
        argv += ["--hooks", str(n)] if n else []
        if os.path.isfile(plugin_check):
            run_tool(rows, "PC port: ", argv, os.path.join(results, "plugin_log_check.txt"))
        else:
            rows.add(False, "PC port: plugin_log_check.py", "not in this tree: %s" % plugin_check)
    check_emulator(rows, f["emu_log"], host)
    if host and f["port_log"] and f["emu_log"]:
        run_tool(rows, "host: ", [host_check, "--standin", sr, "--game", f["port_log"], "--game", f["emu_log"]],
                 os.path.join(results, "host_run_check.txt"), {"A: ": "PC port: ", "B: ": "emulator: "})
        nr = ["%s (%s)" % (w[len("host: "):], d.split(";")[0][len("not reached: "):]) for v, w, d in rows.rows
              if v == "INFO" and w.startswith("host: ") and d.startswith("not reached") and ": match: " not in w]
        rows.add(not nr, "host: both consoles got to the go (no game ended first)",
                 "not reached: " + "; ".join(nr[:6]) if nr else "")
        for who in ("PC port", "emulator"):   # the match after the go (host_run_check's "match: ..." rows)
            mine = [(v, w[len("host: %s: match: " % who):], d) for v, w, d in rows.rows
                    if w.startswith("host: %s: match: " % who)]
            done = [w for v, w, _ in mine if v == "PASS"]
            cut = next((d.split(";")[0] for v, _, d in mine if v == "INFO" and d.startswith(("not reached", "not due"))),
                       None)
            if mine:
                rows.info("host: %s: in the match" % who, "%d of %d step(s) passed%s%s" % (
                    len(done), len(mine), ", last: %s" % done[-1] if done else "", "; then %s" % cut if cut else ""))
    elif host:
        rows.add(False, "host: the steps per console", "needs both games' logs")
    check_voice(rows, f["port_log"])
    check_parity(rows, results, f, p)
    check_netstat(rows, f["netstat"])


VOICE_READY, VOICE_OPEN = "Dusk voice: ready", "Dusk voice: audio open"


def check_voice(rows, port_log):
    """the port's voice (PORT_VOICE=1 -> EDEN_NX2_DUSK_VOICE=1; dusk_voice_engine.cpp in the plugin): INFO only. The
    lines name a settings file (a home path), so only whether they are there is printed"""
    if not port_log:
        return
    ready = has_text(port_log, VOICE_READY)
    opened = ready and has_text(port_log, VOICE_OPEN)
    rows.info("PC port: voice", "off (PORT_VOICE unset: no microphone)" if not ready else
              "on: the plugin's voice engine started%s" % (", its audio opened" if opened else
                                                            "; NO \"audio open\" line (no microphone / output?)"))


def check_parity(rows, results, f, p):
    """the after-run reader (parity_after.py): parity_read's verdict per side and the v4600 hold in the port's slow
    windows; parity_read's output in <results>\\parity_read.txt"""
    pairs = [(f["port_log"], "PC port"), (f["emu_log"], "emulator")]
    logs, names = [x for x, _ in pairs if x], [n for x, n in pairs if x]
    if not logs:
        return
    pa = parity_after()
    _code, _out, prow = pa.read_run(logs[0], logs[1] if len(logs) > 1 else None, p.get("PARITY_REF"), names,
                                    save=os.path.join(results, "parity_read.txt"))
    for v, w, dt in prow:
        if v == "INFO":
            rows.info(w, dt)
        else:
            rows.add(v == "PASS", w, dt)


def report(rows, out=None, label="crossplay_check"):
    lines = ["%s %s%s" % (v, w, (" -- " + d) if d else "") for v, w, d in rows.rows]
    n = {k: sum(1 for v, _, _ in rows.rows if v == k) for k in ("PASS", "FAIL", "INFO")}
    fails = rows.fails()
    lines.append("%s: %d PASS, %d FAIL, %d INFO; %s" % (label, n["PASS"], n["FAIL"], n["INFO"],
                                                        "first FAIL: " + fails[0] if fails else "all passed"))
    text = "\n".join(lines) + "\n"
    sys.stdout.write(text)
    sys.stdout.flush()
    if out:
        os.makedirs(os.path.dirname(os.path.abspath(out)), exist_ok=True)
        with open(out, "w", encoding="utf-8") as f:
            f.write(text)
    return 1 if fails else 0


# ---- selftest (no game, no servers) ----

def _w(path, text, mode="w"):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, mode, encoding="utf-8") as f:
        f.write(text)


def _hrc():
    spec = importlib.util.spec_from_file_location("host_run_check", HOST_CHECK)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def _run_fixture(d, emu_refused=False, outside=False, one_way=False, welcome_b=True, host=True, crash_at=None,
                 match=None):
    """a stand-in run + results folder of a cross-play run (host_run_check's two-game fixture, plus the parts the
    cross-play check reads: pair counters, NPLN users, the emulator's own lines, netstat samples)"""
    sd = os.path.join(d, "sd")
    run, logs = _hrc()._fixture(sd, games=(PORT_IP, EMU_IP), module=host, welcome_b=welcome_b, crash_at=crash_at,
                                match=match)
    ts = "2000-01-01 00:00:10.000Z "
    pairs = [ts + "  pairs standin1 ->: standin2 20 (+20) / 75 B, last 1.0 s ago"]
    if not one_way:
        pairs.append(ts + "  pairs standin2 ->: standin1 20 (+20) / 175 B, last 1.0 s ago")
    _w(os.path.join(run, "relay.log"), "\n".join(pairs) + "\n", "a")
    _w(os.path.join(run, "npln_users.txt"), "1 %s\n2 u-%016x\n" % (PORT_NPLN, 100000000099))
    if emu_refused:   # the emulator's ticket refused at the front door: no session, no match
        ev = [json.loads(ln) for ln in open(os.path.join(run, "frontdoor.log"), encoding="utf-8")]
        ev = [e for e in ev if e.get("ip") != EMU_IP and e.get("event") != "online_match" and
              e.get("event") != "online_matched_reply"]
        ev.append({"event": "console_refused", "ip": EMU_IP, "why": "unknown"})
        _w(os.path.join(run, "frontdoor.log"), "".join(json.dumps(e) + "\n" for e in ev))
    res = os.path.join(d, "results")
    port_log = os.path.join(res, "port", "port_20000101_000000.log")
    _w(port_log, open(logs["A"], encoding="utf-8").read() + "[hos host] Plugin: loaded dusk_plugin.dll\n")
    emu_log = os.path.join(res, "emulator_log", "eden_log.txt")
    _w(emu_log, "[  1.0] Network <Info> local_redirect.cpp:Configure:185: Host redirect on: no host names -> 127.0.0.1; "
       "TCP 127.0.0.1:443 -> 127.0.0.1:18443; loopback only true; extra CA certificate 900 bytes\n"
       "[  1.1] Core_ARM <Info> net_share: peer datagrams: virtual address by pass asked for (EDEN_NX2_DUSK_CONSOLE set)\n"
       + open(logs["B"], encoding="utf-8").read())
    sw = os.path.join(d, "emu", "nx2_switches.txt")
    _w(sw, "EDEN_NX2_DUSK_REPLICA_DELAY_MS=auto\nEDEN_NX2_DUSK_REPLICA_REALTIME=3\nEDEN_NX2_DUSK_VOICE=1\n")
    ns = ["== 00:00:20  duskbloods_game.exe=100, eglantine-netpatch.exe=200",
          "  TCP    127.0.0.1:50001        127.0.0.1:18443        ESTABLISHED     100  duskbloods_game.exe",
          "  UDP    127.0.0.1:3478         *:*                                    100  duskbloods_game.exe",
          "  TCP    127.0.0.2:50002        127.0.0.1:18443        ESTABLISHED     200  eglantine-netpatch.exe",
          "  UDP    127.0.0.2:3478         *:*                                    200  eglantine-netpatch.exe",
          "  UDP    0.0.0.0:61000          *:*                                    200  eglantine-netpatch.exe"]
    if outside:
        ns.append("  TCP    192.168.1.5:50003      203.0.113.7:443        ESTABLISHED     200  eglantine-netpatch.exe")
    _w(os.path.join(res, "netstat_games.txt"), "\n".join(ns) + "\n")
    _w(os.path.join(res, "paths.json"), json.dumps({"standin_run": run, "port_log": port_log, "emu_log": emu_log,
                                                    "switches": sw}))
    return res


def _fake_plugin_check(d):
    """a stand-in for H8's plugin_log_check.py: PASS lines, and it records its arguments"""
    path = os.path.join(d, "fake_plugin_check.py")
    _w(path, "import sys\nopen(%r, 'w').write(' '.join(sys.argv[1:]))\nprint('PASS loaded -- dusk_plugin')\n"
       "print('INFO switches -- 1 file')\nprint('plugin_log_check: 1 PASS, 0 FAIL')\n" % os.path.join(d, "plugin_args.txt"))
    return path


def _fake_build(d, guard=True, host_mark=True, stale=False, nocpu_dll=True, write_track=True, game="link"):
    """a kit's paths with dummy files: build, plugin, package, relay, rules, stand-in source, game folder, test copies;
    game = "link" (PORT_GAME's exe a hard link of the build's), "copy" (another file) or None (not made yet)"""
    p = dict(DEFAULTS, XP=os.path.join(d, "xp"), PKG=os.path.join(d, "pkg"), SD=os.path.join(d, "xp", "standin"),
             STANDIN_SRC=os.path.join(d, "src"), RELAY_EXE=os.path.join(d, "relay", "dusk-relay.exe"),
             PORT_WORK=os.path.join(d, "work"), PLUGIN_SRC=os.path.join(d, "dusk_plugin.dll"),
             GAMEDIR=os.path.join(d, "game"), HOST_RULES=os.path.join(d, "std.rules"))
    p["EMU"], p["PORT_GAME"] = os.path.join(p["XP"], "emu"), os.path.join(d, "xp", "port_game")
    _w(os.path.join(p["PORT_WORK"], PORT_EXE), "x" * 100 + ("Plugin guard: bind" if guard else "") +
       " HOS_FRONTDOOR_PORT AG_PLUGIN_SWITCHES HOS_IMAGE_FILEVIEW")
    _w(os.path.join(p["PORT_WORK"], "afterglow_vk.dll"), "vk " + ("RX_VK_NOCPU_DEVICE" if nocpu_dll else ""))
    _w(os.path.join(p["PORT_WORK"], "duskbloods_game.build.json"),
       '{"chunk_cflags": ["-O2"%s]}' % (', "-DA64_WRITE_TRACK"' if write_track else ""))
    if game == "link":
        os.makedirs(p["PORT_GAME"], exist_ok=True)
        os.link(os.path.join(p["PORT_WORK"], PORT_EXE), os.path.join(p["PORT_GAME"], PORT_EXE))
    elif game == "copy":
        _w(os.path.join(p["PORT_GAME"], PORT_EXE), "another exe")
    _w(os.path.join(p["PORT_WORK"], "sa", "image", "image.bin"), "image")
    _w(os.path.join(p["PORT_WORK"], "sa", "gen", "a64_plugin.c"), "static const int hos_site_count = 10;\n")
    _w(p["PLUGIN_SRC"], "Dusk plugin: %d instruction hook(s) registered")
    _w(p["RELAY_EXE"], "relay " + (HOST_MARK.decode() if host_mark else ""))
    _w(p["HOST_RULES"], "# rules\n")
    for rel, mark in SRC_NEEDS:
        _w(os.path.join(p["STANDIN_SRC"], rel), "# " + (mark.decode() if mark else "") + "\n")
    _w(os.path.join(p["PKG"], "Duskbloods.exe"), "launcher")
    _w(os.path.join(p["PKG"], "v4600", EMU_EXE), "emulator v4600")
    sw = "EDEN_NX2_DUSK_REPLICA_DELAY_MS=auto\nEDEN_NX2_DUSK_REPLICA_REALTIME=3\nEDEN_NX2_DUSK_VOICE=1\n"
    _w(os.path.join(p["PKG"], "v4600", "nx2_switches.txt"), sw)
    _w(os.path.join(p["GAMEDIR"], "base", "exefs", "main"), "main")
    os.makedirs(os.path.join(p["GAMEDIR"], "base", "romfs"), exist_ok=True)
    _w(os.path.join(p["EMU"], EMU_EXE), "emulator v4600" + (" older" if stale else ""))
    _w(os.path.join(p["EMU"], "nx2_switches.txt"), sw)
    _w(os.path.join(p["XP"], "port", "dusk_plugin.dll"), "Dusk plugin: %d instruction hook(s) registered")
    return p


def selftest():
    bad = 0

    def expect(name, ok, detail=""):
        nonlocal bad
        bad += not ok
        print("%s %s%s" % ("ok  " if ok else "FAIL", name, "" if ok else " -- " + str(detail)[:600]))

    with tempfile.TemporaryDirectory(prefix="crossplay_selftest_") as tmp:
        fake = _fake_plugin_check(tmp)
        # check: a good host run passes every row, and the plugin check gets --match and --hooks 10
        res = _run_fixture(os.path.join(tmp, "good"))
        rows = Rows()
        check(res, {}, rows, plugin_check=fake)
        expect("check: a good cross-play run with the Host module passes every row", not rows.fails(), rows.fails())
        args = open(os.path.join(tmp, "plugin_args.txt")).read()
        expect("check: the port's plugin check runs with --ip 127.0.0.1 --match --hooks 10",
               "--ip 127.0.0.1" in args and "--match" in args and "--hooks 10" in args, args)
        whats = [w for _, w, _ in rows.rows]
        expect("check: Host rows renamed per console (PC port / emulator), up to 0x47",
               "host: PC port: 0x47 reached the game" in whats and "host: emulator: 0x47 reached the game" in whats,
               [w for w in whats if w.startswith("host: ")][:6])
        expect("check: the emulator's sockets on all addresses are INFO, not a FAIL",
               any(v == "INFO" and w.startswith("netstat: emulator sockets on all") for v, w, _ in rows.rows))
        expect("check: wrote host_run_check.txt and plugin_log_check.txt",
               os.path.isfile(os.path.join(res, "host_run_check.txt")) and
               os.path.isfile(os.path.join(res, "plugin_log_check.txt")))
        prows = {w: (v, dt) for v, w, dt in rows.rows if w.startswith("parity: ")}
        expect("check: the after-run reader ran (parity_read.txt, a row per side, no reference = no verdict)",
               os.path.isfile(os.path.join(res, "parity_read.txt")) and
               prows.get("parity: the reference", ("", ""))[1].startswith("none given") and
               prows.get("parity: PC port: remote movement smoothing like the reference", ("",))[0] == "INFO" and
               "parity: emulator: remote movement smoothing like the reference" in prows, prows)
        # check: the port ran with the echo log (the kit's first line in its log): --hooks 11
        port_log = json.load(open(os.path.join(res, "paths.json")))["port_log"]
        text = open(port_log, encoding="utf-8").read()
        _w(port_log, parity_after().KIT_LINE + ": EDEN_NX2_DUSK_ECHO_LOG=1 EDEN_NX2_DUSK_FPS_LOG=1\n" + text)
        check(res, {}, Rows(), plugin_check=fake)
        args = open(os.path.join(tmp, "plugin_args.txt")).read()
        expect("check: the port ran with the echo log: --hooks 11", "--hooks 11" in args, args)
        vrows = {w: dt for v, w, dt in rows.rows if v == "INFO"}
        expect("check: voice off in the port: INFO", vrows.get("PC port: voice", "").startswith("off"), vrows)
        _w(port_log, open(port_log, encoding="utf-8").read() + "[hos MainThread] Plugin <Info> %s (prototype, not "
           "retail): settings C:\\x\\voice.txt\n[hos MainThread] Plugin <Info> %s (mic 1, output 1, latency 480 "
           "frames)\n" % (VOICE_READY, VOICE_OPEN))
        r = Rows()
        check(res, {}, r, plugin_check=fake)
        v = {w: dt for _, w, dt in r.rows}.get("PC port: voice", "")
        expect("check: voice on in the port: INFO, no path printed", v.startswith("on: the plugin's voice engine "
               "started, its audio opened") and "voice.txt" not in v, v)
        # failures: exactly the rows that should fail
        cases = (("emulator refused at the front door", {"emu_refused": True},
                  {"front door: emulator has a session from 127.0.0.2", "front door: one match with both (online_match)",
                   "front door: no connection refused (console ticket / gate)"}),
                 ("a socket outside loopback", {"outside": True},
                  {"netstat: no game socket talks to an address outside loopback"}),
                 ("peer datagrams one way only", {"one_way": True}, {"relay: peer datagrams standin2 -> standin1"}),
                 ("the emulator without its Host welcome", {"welcome_b": False}, {"host: emulator: thin client welcome"}),
                 ("both games ended before their go", {"crash_at": "47"},
                  {"host: both consoles got to the go (no game ended first)",
                   "host: both: every game got its phase I go 0x47"}))
        for name, kw, want in cases:
            r = Rows()
            check(_run_fixture(os.path.join(tmp, name.replace(" ", "_")), **kw), {}, r, plugin_check=fake)
            got = set(r.fails())
            expect("check: %s fails %s" % (name, sorted(want)), want <= got and (
                kw.get("emu_refused") or got == want), sorted(got))
        r = Rows()
        check(_run_fixture(os.path.join(tmp, "inmatch"), match={"stop": 500}), {}, r, plugin_check=fake)
        mrow = [d for v, w, d in r.rows if w == "host: PC port: in the match"]
        expect("check: both in phase II when the run ends: no FAIL, the go row passes, `in the match` says how far",
               not r.fails() and mrow and mrow[0].startswith("7 of 27 step(s) passed, last: phase II go 0x47; then not "
                                                             "reached"), (r.fails(), mrow))
        r = Rows()
        check(_run_fixture(os.path.join(tmp, "inmatch_skip"), match={"host_skip": [(0x50, 1)], "tail": 60}), {}, r,
              plugin_check=fake)
        expect("check: the Host never sends the phase I result: both consoles' match rows FAIL",
               set(r.fails()) == {"host: PC port: match: phase I result 0x50", "host: emulator: match: phase I result 0x50"},
               r.fails())
        r = Rows()
        check(_run_fixture(os.path.join(tmp, "nohost"), host=False), {}, r, plugin_check=fake)
        expect("check: a run without --host has no host rows and says so",
               not any(w.startswith("host: ") for _, w, _ in r.rows) and
               any(w == "stand-in: Host module" and d.startswith("off") for _, w, d in r.rows), r.fails())
        r = Rows()
        check(os.path.join(tmp, "empty"), {}, r, plugin_check=fake)
        expect("check: an empty results folder fails on the missing stand-in run", r.fails() == ["stand-in: its run folder"],
               r.fails())
        # preflight (no machine checks, no dry run)
        r = Rows()
        preflight(_fake_build(os.path.join(tmp, "pf_good")), r, machine=False)
        expect("preflight: a complete kit passes", not r.fails(), r.fails())
        expect("preflight: 11 hooks from the v4600 switches + the kit's echo log",
               "switches: the port must arm 11 hooks with them (both clients run the same file; + 1: the echo log the "
               "kit turns on in the port)" in [w for _, w, _ in r.rows])
        expect("preflight: no PARITY_REF is INFO, not a FAIL", any(w == "after-run reader: no reference"
                                                                   for v, w, _ in r.rows if v == "INFO"), r.rows)
        for name, kw, want in (("a build without the guard", {"guard": False},
                                ["port build: the plugin guard (its own sockets kept on 127.0.0.1)"]),
                               ("a relay without the Host module", {"host_mark": False},
                                ["stand-in: the relay has the Host module"]),
                               ("a stale emulator copy", {"stale": True},
                                ["test copies: the emulator copy is the package's v4600 client"])):
            r = Rows()
            preflight(_fake_build(os.path.join(tmp, "pf_" + name.replace(" ", "_")), **kw), r, machine=False)
            expect("preflight: %s fails that row only" % name, r.fails() == want, r.fails())
        r = Rows()
        pb = _fake_build(os.path.join(tmp, "pf_beta"))
        _w(os.path.join(pb["EMU"], "user", "beta", "placeholder.txt"), "x")
        preflight(pb, r, machine=False)
        expect("preflight: a user\\beta folder in the emulator copy fails",
               r.fails() == ["test copies: no user\\beta in the emulator copy (the owner's pass / ticket / relay stay in "
                             "the package)"], r.fails())
        r = Rows()
        preflight(dict(_fake_build(os.path.join(tmp, "pf_unset")), HOST_RULES=None), r, machine=False)
        expect("preflight: an unset path stops at the kit row", r.fails() == ["kit: every path is set"], r.fails())
        # the memory cuts' switches and the game folder
        for name, kw, sets, want in (
                ("NOCPU on, the DLL without it", {"nocpu_dll": False}, {"PORT_NOCPU": "1"},
                 ["port build: RX_VK_NOCPU_DEVICE (PORT_NOCPU=1) in afterglow_vk.dll"]),
                ("NOCPU off, the DLL without it", {"nocpu_dll": False}, {}, []),
                ("FILEVIEW on, no write watch build", {"write_track": False}, {"PORT_FILEVIEW": "1"},
                 ["port build: HOS_IMAGE_FILEVIEW (PORT_FILEVIEW=1) in a soft write watch build (A64_WRITE_TRACK)"]),
                ("FILEVIEW and NOCPU on, a build with both", {}, {"PORT_FILEVIEW": "1", "PORT_NOCPU": "1"}, []),
                ("a game folder with another exe", {"game": "copy"}, {},
                 ["test copies: the port's game folder links this build (%s)" % PORT_EXE]),
                ("no game folder yet", {"game": None}, {}, [])):
            r = Rows()
            preflight(dict(_fake_build(os.path.join(tmp, "pf_" + name.replace(" ", "_").replace(",", "")), **kw),
                           **sets), r, machine=False)
            expect("preflight: %s fails %s" % (name, want or "nothing"), r.fails() == want, r.fails())
        # the RAM gate and the VRAM row (this PC: 31.1 GB, RTX 5070 12227 MiB: even NOCPU off does not fit beside the
        # emulator's 7 GB cache cap; a 24 GB card does)
        need_off, need_on = PORT_RAM_GB + EMU_RAM_GB + GUARD_GB, PORT_RAM_NOCPU_GB + EMU_RAM_GB + GUARD_GB
        roomy, tight = (24576, 300), (12227, 300)   # (other programs use 0.3 GB of VRAM)
        ok1, t1 = memory_gate((31.1, 20.0))
        ok2, t2 = memory_gate((31.1, 22.0))
        expect("RAM gate: %.1f GB needed with NOCPU off: 20.0 short by 1.5, 22.0 passes" % need_off,
               abs(need_off - 21.5) < 1e-9 and not ok1 and "short by 1.5 GB" in t1 and ok2 and "short" not in t2, (t1, t2))
        ok3, t3 = memory_gate((31.1, 20.0), nocpu=True, vram=roomy)
        ok4, t4 = memory_gate((31.1, 20.0), nocpu=True, vram=tight)
        ok5, t5 = memory_gate((31.1, 20.0), nocpu=True, vram=None)
        expect("RAM gate: NOCPU counts %.1f GB only when its pools fit in VRAM" % need_on,
               abs(need_on - 19.9) < 1e-9 and ok3 and "ESTIMATE" in t3 and not ok4 and "would not fit" in t4
               and not ok5 and "VRAM not read" in t5, (t3, t4, t5))
        ok6, t6 = memory_gate(None)
        expect("RAM gate: memory not read fails and says what a start needs", not ok6 and "21.5 GB" in t6, t6)
        expect("VRAM row: fits / short (not a stop) / not read",
               vram_text(roomy, False).endswith(": fits") and "short by" in vram_text(tight, True)
               and "not a stop" in vram_text(tight, True) and vram_text(None, False).startswith("not read"),
               (vram_text(roomy, False)[-60:], vram_text(tight, True)[-200:]))
        expect("hooks: 5 / 8 / 10 / unknown", (hooks_for({}), hooks_for({MOVE[0]: "auto"}),
               hooks_for({MOVE[0]: "auto", MOVE[1]: "3"}), hooks_for({MOVE[1]: "3"})) == (5, 8, 10, None))
        expect("hooks with the echo log: 6 / 11 (switch or file) / unknown",
               (hooks_for({}, echo=True), hooks_for({MOVE[0]: "auto", MOVE[1]: "3"}, echo=True),
                hooks_for({MOVE[0]: "auto", MOVE[1]: "3", ECHO: "1"}), hooks_for({MOVE[1]: "3"}, echo=True)) ==
               (6, 11, 11, None))
    print("crossplay_check selftest: %s" % ("ALL OK" if not bad else "%d FAILED" % bad))
    return 1 if bad else 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("command", nargs="?", choices=("preflight", "check"))
    ap.add_argument("--results", help="check: the run's results folder (the kit's collect)")
    ap.add_argument("--out", help="also write the lines to this file (default: <XP>\\preflight.txt / <results>\\check.txt)")
    ap.add_argument("--dry-run", action="store_true", help="preflight: start a stand-in on the PRE_* test ports, let "
                    "two test consoles with its tickets search, stop it")
    ap.add_argument("--set", action="append", default=[], metavar="NAME=VALUE", help="a kit path (else the environment)")
    ap.add_argument("--plugin-check", default=PLUGIN_CHECK, help=argparse.SUPPRESS)
    ap.add_argument("--selftest", action="store_true")
    a = ap.parse_args()
    if a.selftest:
        return selftest()
    p = params(a.set)
    rows = Rows()
    if a.command == "preflight":
        preflight(p, rows, dry=a.dry_run)
        return report(rows, a.out or (os.path.join(p["XP"], "preflight.txt") if p.get("XP") else None),
                      "crossplay_check preflight")
    if a.command == "check":
        if not a.results or not os.path.isdir(a.results):
            print("crossplay_check: --results <folder> is needed (the folder step 2 printed)")
            return 2
        check(a.results, p, rows, plugin_check=a.plugin_check)
        return report(rows, a.out or os.path.join(a.results, "check.txt"), "crossplay_check")
    ap.error("preflight, check or --selftest")


if __name__ == "__main__":
    sys.exit(main())
