"""The launcher's "Convert my game" (tools/launcher/src/convert.rs) without the game and without a window on
the screen: every launcher run, and what it starts, runs on a hidden desktop of its own; the window's --test-click is
never shown either, presses its button once and logs what the window says.

Part 1, a stand-in converter (tests/win/fake_agconvert.c: scripted lines and exit codes) and a stand-in game
(tests/win/stub_game.c, GUI, no window): each exit code in plain words, the progress lines, the two steps' command
lines, the start after a conversion, --convert --simulate (one --dry-run), the window's flow.
Part 2, with --bundle, H7's real converter on fake dumps (NSO headers and dummy files, no game bytes): the refusals
(wrong build, missing files, empty folder, not a Switch executable), the dry run, the window with a refused dump, and
the launcher's own step lines accepted by it (exit 2 on a refused dump, not 64).
Also: the game's log through the launcher (gamelog.rs) and "Collect my logs" (collect.rs) from the
command line, the window and the bundle's .cmd: one zip beside the game, the logs in it with this PC's details hidden.
And "Test my controller" (padcheck.rs): "no controller found" with no controller touched (XInput not
read; SDL off, or started with every way to a controller off), a scripted pad and keys read through the game's own
controls code (host/hid_map.h), the controls of afterglow_options.ini, and the window's button.
And (launcher 0.3.5) Bot Match's one switch file (user\\beta\\botmatch.txt, the tester package's when the port sits in one;
the older <user>\\botmatch.txt still read) and a start's way online: --standin on a fake stand-in folder (a listener on
127.0.0.1 stands in for its front door): the sign-in settings, game_env.cmd with the relay, refusals (an address off this
PC, not running, together with --online-package). With --romfs <your game's romfs> that start also writes the Bot Match
text from it (into the test folder only) and the game gets HOS_DUSK_FULLMAP=2 with the stand-in's settings.

  tests\\win\\launcher_convert.cmd [--work <folder>] [--bundle <converter bundle, e.g. C:\\dusk\\afterglow-converter-b2>]
      [--romfs <romfs>] [--keep]   (the launcher from <work>\\launcher: tools\\launcher\\build_launcher.cmd)
"""
import argparse
import ctypes
import hashlib
import json
import os
import re
import shutil
import socket
import struct
import subprocess
import sys
import zipfile
from ctypes import wintypes

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(REPO, "scripts"))
import env  # noqa: E402
import win_build  # noqa: E402

KNOB_PREFIXES = ("HOS_", "AG_", "RX_", "DUSK_", "EDEN_NX2_", "AFTERGLOW_", "SDL_", "FAKE_AGCONVERT", "STUB_GAME")
SECRET = "stubpass-5c1d0e7a"
FAILS = []
NO_WINDOW = False


def skip(what):
    print("skip  %s (--no-window)" % what)


def check(ok, what, show=""):
    print("%s  %s" % ("ok  " if ok else "FAIL", what))
    if not ok:
        FAILS.append(what)
        if show:
            print("      " + show[-2500:].replace("\n", "\n      "))


# ---- runs on a hidden desktop (CreateDesktopW; never switched to): nothing reaches the owner's screen --------------

k32 = ctypes.WinDLL("kernel32", use_last_error=True)
u32 = ctypes.WinDLL("user32", use_last_error=True)


class STARTUPINFOW(ctypes.Structure):
    _fields_ = [("cb", wintypes.DWORD), ("lpReserved", wintypes.LPWSTR), ("lpDesktop", wintypes.LPWSTR),
                ("lpTitle", wintypes.LPWSTR), ("dwX", wintypes.DWORD), ("dwY", wintypes.DWORD), ("dwXSize", wintypes.DWORD),
                ("dwYSize", wintypes.DWORD), ("dwXCountChars", wintypes.DWORD), ("dwYCountChars", wintypes.DWORD),
                ("dwFillAttribute", wintypes.DWORD), ("dwFlags", wintypes.DWORD), ("wShowWindow", wintypes.WORD),
                ("cbReserved2", wintypes.WORD), ("lpReserved2", ctypes.c_void_p), ("hStdInput", wintypes.HANDLE),
                ("hStdOutput", wintypes.HANDLE), ("hStdError", wintypes.HANDLE)]


class PROCESS_INFORMATION(ctypes.Structure):
    _fields_ = [("hProcess", wintypes.HANDLE), ("hThread", wintypes.HANDLE), ("dwProcessId", wintypes.DWORD),
                ("dwThreadId", wintypes.DWORD)]


class SECURITY_ATTRIBUTES(ctypes.Structure):
    _fields_ = [("nLength", wintypes.DWORD), ("lpSecurityDescriptor", ctypes.c_void_p), ("bInheritHandle", wintypes.BOOL)]


k32.CreateFileW.restype = wintypes.HANDLE
k32.CreateFileW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, ctypes.c_void_p, wintypes.DWORD, wintypes.DWORD,
                            wintypes.HANDLE]
k32.CreateProcessW.argtypes = [wintypes.LPCWSTR, wintypes.LPWSTR, ctypes.c_void_p, ctypes.c_void_p, wintypes.BOOL, wintypes.DWORD,
                               ctypes.c_void_p, wintypes.LPCWSTR, ctypes.c_void_p, ctypes.c_void_p]
k32.WaitForSingleObject.argtypes = [wintypes.HANDLE, wintypes.DWORD]
k32.GetExitCodeProcess.argtypes = [wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD)]
k32.TerminateProcess.argtypes = [wintypes.HANDLE, wintypes.UINT]
k32.CloseHandle.argtypes = [wintypes.HANDLE]
u32.CreateDesktopW.restype = wintypes.HANDLE
u32.CreateDesktopW.argtypes = [wintypes.LPCWSTR, wintypes.LPCWSTR, ctypes.c_void_p, wintypes.DWORD, wintypes.DWORD, ctypes.c_void_p]
u32.CloseDesktop.argtypes = [wintypes.HANDLE]

DESK = "ag_launcher_convert_test"
_desk = None


def hidden_desktop():
    global _desk
    if _desk is None:
        _desk = u32.CreateDesktopW(DESK, None, None, 0, 0x10000000, None)   # (GENERIC_ALL)
        if not _desk:
            raise SystemExit("CreateDesktopW failed (%d)" % ctypes.get_last_error())
    return _desk


def run(cmd, environ, out_file, timeout=120):
    """cmd on the hidden desktop, stdout + stderr into out_file; (exit code, output); None as the code: it hung, ended"""
    hidden_desktop()
    sa = SECURITY_ATTRIBUTES(ctypes.sizeof(SECURITY_ATTRIBUTES), None, True)
    h = k32.CreateFileW(out_file, 0x40000000, 3, ctypes.byref(sa), 2, 0x80, None)   # (GENERIC_WRITE, CREATE_ALWAYS)
    if h in (None, wintypes.HANDLE(-1).value):
        raise SystemExit("cannot write %s" % out_file)
    si = STARTUPINFOW()
    si.cb = ctypes.sizeof(si)
    si.lpDesktop = DESK
    si.dwFlags = 0x100 | 0x80   # (STARTF_USESTDHANDLES, STARTF_FORCEOFFFEEDBACK: no busy cursor either)
    si.hStdOutput = si.hStdError = h
    pi = PROCESS_INFORMATION()
    block = ctypes.create_unicode_buffer("".join("%s=%s\0" % kv for kv in sorted(environ.items())) + "\0")
    line = ctypes.create_unicode_buffer(subprocess.list2cmdline(cmd))
    ok = k32.CreateProcessW(cmd[0], line, None, None, True, 0x08000000 | 0x400, block, os.path.dirname(cmd[0]),
                            ctypes.byref(si), ctypes.byref(pi))   # (CREATE_NO_WINDOW, CREATE_UNICODE_ENVIRONMENT)
    k32.CloseHandle(h)
    if not ok:
        raise SystemExit("CreateProcessW %s failed (%d)" % (cmd[0], ctypes.get_last_error()))
    k32.CloseHandle(pi.hThread)
    code = wintypes.DWORD(0)
    if k32.WaitForSingleObject(pi.hProcess, timeout * 1000) != 0:
        k32.TerminateProcess(pi.hProcess, 1)
        k32.WaitForSingleObject(pi.hProcess, 10000)
        result = None
    else:
        k32.GetExitCodeProcess(pi.hProcess, ctypes.byref(code))
        result = code.value
    k32.CloseHandle(pi.hProcess)
    with open(out_file, encoding="utf-8", errors="replace") as f:
        return result, f.read()


def base_env(extra=None):
    e = {k: v for k, v in os.environ.items() if not k.upper().startswith(KNOB_PREFIXES)}
    e["PYTHONDONTWRITEBYTECODE"] = "1"   # (the real converter's Python: nothing written into its bundle)
    e.update(extra or {})
    return e


# ---- the stand-ins ------------------------------------------------------------------------------------------------

def build_stand_ins(bin_dir):
    os.makedirs(bin_dir, exist_ok=True)
    t = win_build.target() + ["-O1", "-fuse-ld=lld"]
    for src, exe, extra in (("fake_agconvert.c", "agconvert.exe", win_build.unicode_entry()),
                            ("stub_game.c", "stub_game.exe",
                             win_build.gui_subsystem() + win_build.unicode_entry())):
        r = subprocess.run([win_build.tool("clang")] + t + [os.path.join(HERE, src)] + extra +
                           ["-o", os.path.join(bin_dir, exe)],
                           capture_output=True, text=True, errors="replace", creationflags=subprocess.CREATE_NO_WINDOW)
        if r.returncode:
            raise SystemExit("build of %s failed:\n%s" % (src, (r.stderr + r.stdout)[-3000:]))


def put(path, data=b""):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as f:
        f.write(data)


def make_bundle(base, tool, converted=False):
    """<base>\\Duskbloods PC: converter\\agconvert\\agconvert.exe = tool (None: no converter); converted: the stub game"""
    root = os.path.join(base, "Duskbloods PC")
    shutil.rmtree(root, ignore_errors=True)
    os.makedirs(os.path.join(root, "converter"))
    os.makedirs(os.path.join(root, "user"))
    if tool:
        os.makedirs(os.path.join(root, "converter", "agconvert"))
        shutil.copyfile(tool, os.path.join(root, "converter", "agconvert", "agconvert.exe"))
    return root


def stand_in_dump(base):
    d = os.path.join(base, "my dump")
    if not os.path.isdir(d):
        for n in ("main", "main.npdm", "subsdk0", "sdk"):
            put(os.path.join(d, "exefs", n), b"fake")
        put(os.path.join(d, "romfs", "msg", "dummy.txt"), b"fake")
    return d


class Fake:
    """the stand-in converter's folder: one script per step, calls.txt, stub_game.exe"""

    def __init__(self, base, bin_dir):
        self.dir = os.path.join(base, "fake")
        self.bin = bin_dir

    def set(self, check="", convert="", dry=""):
        shutil.rmtree(self.dir, ignore_errors=True)
        os.makedirs(self.dir)
        shutil.copyfile(os.path.join(self.bin, "stub_game.exe"), os.path.join(self.dir, "stub_game.exe"))
        for step, text in (("check", check), ("convert", convert), ("dry", dry)):
            with open(os.path.join(self.dir, step + ".txt"), "w", encoding="utf-8") as f:
                f.write(text.strip("\n") + "\n" if text else "")

    def calls(self):
        p = os.path.join(self.dir, "calls.txt")
        return open(p, encoding="utf-8").read().splitlines() if os.path.exists(p) else []


CHECK_OK = """Game: code in X\\exefs, data in X\\romfs (main build 0011223344556677, checked)
@gametxt
Processor: x86-64-v3; building for x86-64-v3."""
CONVERT_OK = """Lift: turning the game's code into C (the first step reads all three game modules) ...
Extras: a, b match the organiser's lift.
Compile: 3 files to compile, 0 already done, 2 at a time.
[  1/  3]  33%  code_000.c  (compiler memory 1.0 GB)
[  2/  3]  66%  code_001.c  (compiler memory 1.0 GB)
[  3/  3] 100%  code_002.c  (compiler memory 1.0 GB)
Link: 5 objects ...
@game
Successfully linked X\\duskbloods_game.exe (1.0 MB)
Start the game with: X\\Play Duskbloods PC.cmd
Done. Lift memory peak 1.0 GB, compiler memory peak 1.0 GB, output folder 1.0 GB."""
DRY_OK = """Game: code in X\\exefs, data in X\\romfs (main build 0011223344556677, checked)
Processor: x86-64-v3; building for x86-64-v3.
Dry run: nothing is written.
Lift: into X\\sa\\gen (no finished lift there).
Compile: the lift's chunk files and the game helpers, 2 at a time, for x86-64-v3; objects newer than their source are kept.
Link: X\\duskbloods_game.exe
Play: X\\Play Duskbloods PC.cmd
Disk: 4.0 GB needed, 100.0 GB free on C:\\."""


def argv_of(line):
    """a logged command line as Windows splits it (CommandLineToArgvW)"""
    n = ctypes.c_int(0)
    f = ctypes.windll.shell32.CommandLineToArgvW
    f.restype = ctypes.POINTER(ctypes.c_wchar_p)
    p = f(line, ctypes.byref(n))
    return [p[i] for i in range(n.value)]


def has(text, *parts):
    return [p for p in parts if p not in text]


# ---- part 1: the stand-in converter ---------------------------------------------------------------------------------

def default_exe(work, name):
    """(cargo's build first: MSVC release from build_launcher.cmd, or a debug/GNU build; then WORK_DIR\\launcher)"""
    p = win_build.cargo_exe(name)
    if p:
        return p
    return os.path.join(work, "launcher", name)

CLI = os.path.join("launcher", "ag_launcher.exe")     # (set in main: the launcher's exe)
GUI = os.path.join("launcher", "Duskbloods PC.exe")   # (set in main: the window's exe)

def part1(launcher_dir, base, bin_dir):
    cli = CLI
    win = GUI
    fake = Fake(base, bin_dir)
    dump = stand_in_dump(base)
    out = os.path.join(base, "out.txt")
    tool = os.path.join(bin_dir, "agconvert.exe")
    e = base_env({"FAKE_AGCONVERT_DIR": fake.dir, "HOS_NPLN_SECRET": SECRET})   # (a pass the game's log must hide)

    def log_of(root):
        p = os.path.join(root, "game", "logs", "launcher_log.txt")
        return open(p, encoding="utf-8", errors="replace").read() if os.path.exists(p) else ""

    # a whole conversion, then --play: the stub game starts with the dump's romfs
    root = make_bundle(base, tool)
    fake.set(check=CHECK_OK, convert=CONVERT_OK)
    code, o = run([cli, "--convert", "--play", "--root", root, "--dump", dump], e, out)
    calls = fake.calls()
    check(code == 0, "convert: exit 0 after a whole conversion", o)
    miss = has(o, "Step 1 of 3: turning the game's code into C.", "Step 2 of 3: compiling, 2 of 3 files (66 %).",
               "Step 3 of 3: linking the game.", "Your game is converted.", "convert: your game: %s (--dump)" % dump)
    check(not miss, "convert: the progress in plain words, the end", "missing %s\n%s" % (miss, o))
    check(o.count("Step 2 of 3: compiling, ") == 3, "convert: one progress line per compiled file", o)
    a1 = argv_of(calls[0]) if calls else []
    a2 = argv_of(calls[1]) if len(calls) > 1 else []
    game = os.path.join(root, "game")
    check(len(calls) == 2 and a1[1:] == ["--game", dump, "--check-only", "--out", game, "--game-txt",
                                         os.path.join(root, "converter", "game.txt"), "--log"],
          "convert: step 1 = the dump check, writing game.txt", "\n".join(calls))
    check(a2[1:] == ["--game", os.path.join(dump, "romfs"), "--out", game, "--user", os.path.join(root, "user"), "--play-cmd",
                     "--play-log", "--log"], "convert: step 2 = Convert.cmd's line, with the romfs game.txt names",
          "\n".join(calls))
    ran = os.path.join(game, "stub_game_ran.txt")
    r = open(ran, encoding="utf-8").read() if os.path.exists(ran) else ""
    want = subprocess.list2cmdline([os.path.join(game, "duskbloods_game.exe"), os.path.join(game, "sa", "image", "image.bin"),
                                    "--romfs", os.path.join(dump, "romfs"), "--user", os.path.join(root, "user")])
    check(("command: " + want) in r, "convert --play: then the game starts as Play does (image, romfs, user)", r + "\n" + o)
    lg = log_of(root)
    miss = has(lg, "converter: Game: ", "converter: Lift: ", "converter: Extras: ", "converter: compiled 3 files",
               "converter: Link: 5 objects", "converter: Done.", "Bot Match: on", "started, process ")
    check(not miss, "convert: the log has the converter's own lines, Bot Match and the start", "missing %s\n%s" % (miss, lg))
    check("[  2/  3]" not in lg, "convert: no line per compiled file in the log", lg)

    # the game's log (gamelog.rs): game\afterglow_log.txt through the launcher, private parts hidden
    def text_of(p):
        return open(p, encoding="utf-8", errors="replace", newline="").read() if os.path.exists(p) else ""

    glog = os.path.join(game, "logs", "afterglow_log.txt")
    gl = text_of(glog)
    profile = os.environ.get("USERPROFILE", "")
    cmd_hidden = ('"<Duskbloods PC>\\game\\duskbloods_game.exe" "<Duskbloods PC>\\game\\sa\\image\\image.bin" --romfs '
                  '"<your game>\\romfs" --user "<Duskbloods PC>\\user"')
    miss = has(gl, "[hos MainThread] command: " + cmd_hidden, "[hos MainThread] folder: <Duskbloods PC>\\game\n",
               "connect to <ip>:443, then 127.0.0.1:443; Windows 10.0.26300.1\r\n", "[hos] secret <hidden>\n",
               "-> %USERPROFILE%\\Documents\\stub\n" if profile else "afterglow stub\n")
    check(gl.startswith("afterglow game log through Duskbloods PC launcher ") and ". Hidden: " in gl.split("\n", 1)[0]
          and not miss,
          "game log: the game's lines in game\\afterglow_log.txt, folders / address / pass replaced", "missing %s\n%s" % (miss, gl))
    check(gl.endswith("the last line without its end\r\n[launcher] the game ended, exit code 0x00000000\r\n"),
          "game log: an unfinished last line kept, then the game's end and exit code", gl[-400:])
    leaked = [s for s in (root, dump, profile, "203.0.113.7", SECRET) if s and s.lower() in gl.lower()]
    check(not leaked, "game log: nothing private (bundle, dump, profile, a public address, a pass)", "%s\n%s" % (leaked, gl))
    lg = log_of(root)
    leaked = [s for s in (root, dump, profile) if s and s.lower() in lg.lower()]
    check("the game's log: " in lg and "the game ended, exit code 0x00000000" in lg and not leaked,
          "launcher log: names the game's log and its end, nothing private", "%s\n%s" % (leaked, lg))
    code, o = run([cli, "--play", "--root", root], dict(e, STUB_GAME_EXIT="C0000005"), out)
    gl2 = text_of(glog)
    check(code == 0 and "exit code 0xc0000005 (a crash: please send this file and afterglow_crash.txt beside it)" in gl2 and
          text_of(os.path.join(game, "logs", "afterglow_log.1.txt")) == gl, "game log: a crash's exit code; the run before kept as .1",
          gl2[-400:] + "\n" + o)
    os.remove(glog)
    os.remove(ran)
    code, o = run([cli, "--play", "--root", root], dict(e, AG_GAME_LOG="0"), out)
    check(code == 0 and os.path.exists(ran) and not os.path.exists(glog), "AG_GAME_LOG=0: the game starts as before, no log file",
          o)

    # each exit code in plain words (the step it comes from, the converter's own reason, what to do)
    cases = [
        ("a refused dump (wrong build)", dict(check="REFUSED: This is not the supported game version: main has build id "
                                                    "aaaa, this tool needs bbbb\n@exit 2"), 2,
         ["This game folder cannot be converted.", "This is not the supported game version", "Choose my game folder"], 1),
        ("a refused dump (missing files)", dict(check="REFUSED: X lacks subsdk0: the ExeFS dump is incomplete\n@exit 2"), 2,
         ["This game folder cannot be converted.", "the ExeFS dump is incomplete"], 1),
        ("the processor", dict(check="Game: ok\n@gametxt\nREFUSED: This processor lacks AVX2, which the default build uses."
                                     "\n@exit 5"), 5,
         ["This PC's processor needs the build for older processors.", "lacks AVX2", "Convert for an older processor"], 1),
        ("disk space", dict(check=CHECK_OK, convert="REFUSED: X has 1.0 GB free; the conversion needs 3.0 GB more.\n@exit 3"),
         3, ["Not enough free disk space for the conversion.", "has 1.0 GB free", "Free some space"], 2),
        ("the lift's extras", dict(check=CHECK_OK, convert="Lift: turning ...\nExtras: x differ from the organiser's lift\n@exit 4"),
         4, ["The conversion did not come out as expected", "converter_log.txt and converter_state.json"], 2),
        ("a failed compile", dict(check=CHECK_OK, convert="Compile: 2 files to compile, 0 already done, 2 at a time.\n"
                                                         "[  1/  2]  50%  code_000.c  (compiler memory 1.0 GB)\n"
                                                         "Compile: code_001.c failed. Start again to retry\n@exit 1"),
         1, ["The conversion stopped (code 1).", "code_001.c failed", "carries on where it stopped"], 2),
        ("a wrong command line", dict(check="usage: agconvert [-h]\nagconvert: error: unrecognized arguments: --x\n@exit 64"),
         64, ["The converter does not understand the launcher (code 64).", "unrecognized arguments",
              "must come from the same bundle"], 1),
    ]
    for name, script, want_code, words, steps in cases:
        root = make_bundle(base, tool)
        fake.set(**script)
        code, o = run([cli, "--convert", "--root", root, "--dump", dump], e, out)
        miss = has(o, *words)
        check(code == want_code and not miss and len(fake.calls()) == steps,
              "convert: %s -> exit %d, in plain words, after step %d" % (name, want_code, steps),
              "exit %s, %d calls, missing %s\n%s" % (code, len(fake.calls()), miss, o))
        check(not os.path.exists(os.path.join(root, "game", "duskbloods_game.exe")), "convert: %s -> no game" % name)

    # --march v2 on both steps
    root = make_bundle(base, tool)
    fake.set(check=CHECK_OK, convert=CONVERT_OK)
    code, o = run([cli, "--convert", "--march", "v2", "--root", root, "--dump", dump], e, out)
    c = fake.calls()
    check(code == 0 and len(c) == 2 and all(argv_of(x)[-2:] == ["--march", "v2"] or "--march v2" in x for x in c),
          "convert --march v2: both steps for older processors", "\n".join(c) + "\n" + o)

    # --convert --simulate: one --dry-run, nothing written (no log, no game.txt, no game folder)
    root = make_bundle(base, tool)
    fake.set(check="@exit 70", convert="@exit 71", dry=DRY_OK)
    code, o = run([cli, "--convert", "--simulate", "--root", root, "--dump", dump], e, out)
    c = fake.calls()
    a = argv_of(c[0]) if c else []
    check(code == 0 and len(c) == 1 and a[1:] == ["--game", dump, "--dry-run", "--out", os.path.join(root, "game"), "--user",
                                                   os.path.join(root, "user"), "--play-cmd"],
          "convert --simulate: one --dry-run (no --check-only, --log or --game-txt)", "\n".join(c) + "\n" + o)
    miss = has(o, "converter: Dry run: nothing is written.", "converter: Lift: into ", "converter: Compile: ", "converter: Link: ",
               "converter: Play: ", "converter: Disk: 4.0 GB needed", "Your game passes the check (simulate")
    check(not miss, "convert --simulate: the converter's steps printed", "missing %s\n%s" % (miss, o))
    check(not os.path.exists(os.path.join(root, "game", "logs", "launcher_log.txt")) and
          not os.path.exists(os.path.join(root, "converter", "game.txt")) and not os.path.exists(os.path.join(root, "game")),
          "convert --simulate: nothing written")
    fake.set(dry="Dry run: nothing is written.\nREFUSED: X has 1.0 GB free; the conversion needs 3.0 GB more.\n@exit 3")
    code, o = run([cli, "--convert", "--simulate", "--root", root, "--dump", dump], e, out)
    check(code == 3 and "Not enough free disk space" in o, "convert --simulate: a dry run's disk refusal (exit 3)", o)

    # where the game comes from: converter\game.txt, the Network Test folder beside, none
    root = make_bundle(base, tool)
    put(os.path.join(root, "converter", "game.txt"), (dump + "\r\n").encode("utf-8"))
    fake.set(dry=DRY_OK)
    code, o = run([cli, "--convert", "--simulate", "--root", root], e, out)
    check(code == 0 and "convert: your game: %s (converter\\game.txt)" % dump in o, "convert: the game from converter\\game.txt", o)
    nest = os.path.join(base, "beside")
    root = make_bundle(nest, tool)
    nt = os.path.join(nest, "THE DUSKBLOODS NETWORK TEST VER")
    put(os.path.join(nt, "base", "exefs", "main"), b"fake")
    code, o = run([cli, "--convert", "--simulate", "--root", root], e, out)
    check(code == 0 and "convert: your game: %s (the folder beside the launcher's)" % nt in o,
          "convert: the game from the Network Test folder beside", o)
    shutil.rmtree(nest, ignore_errors=True)
    root = make_bundle(base, tool)
    fake.set()
    code, o = run([cli, "--convert", "--root", root], e, out)
    check(code == 1 and "your game was not found: give --dump" in o and not fake.calls(), "convert: no game found -> exit 1", o)
    code, o = run([cli, "--convert", "--root", root, "--dump", dump, "--converter", os.path.join(base, "none.exe")], e, out)
    check(code == 1 and "The converter is missing." in o, "convert: no converter -> exit 1, said so", o)
    code, o = run([cli, "--march", "v4"], e, out)
    check(code == 2 and "--march takes v2 or v3" in o, "a wrong --march is refused", o)

    # the window (never shown; --test-click presses its button once)
    if NO_WINDOW:
        for what in (
            "window: Convert my game -> progress -> the game starts",
            "window: a refused dump in plain words, the button offers another folder",
            "window: the processor -> the older build's button",
            "window: no game found -> asks for the folder (no picker in a test)",
            "window --simulate: the dry run only",
            "window: a converted game -> Play starts it, no conversion",
            "window: no converter and no game -> the old advice, Play disabled",
        ):
            skip(what)
    else:
        def window(root, args, script):
            fake.set(**script)
            p = os.path.join(root, "game", "logs", "launcher_log.txt")
            if os.path.exists(p):
                os.remove(p)
            code, o = run([win, "--test-click", "--root", root] + args, e, out, timeout=120)
            return code, log_of(root), o

        root = make_bundle(base, tool)
        code, lg, o = window(root, ["--dump", dump], dict(check=CHECK_OK, convert=CONVERT_OK))
        ran = os.path.join(root, "game", "stub_game_ran.txt")
        miss = has(lg, "(window test: --test-click)", "window: Your game is not converted yet.", "window button: Convert my game",
                   "window: Converting your game.", "Step 2 of 3: compiling, 3 of 3 files (100 %).", "Your game is converted. Starting "
                   "the game...", "Bot Match: on", "started, process ")
        check(code == 0 and not miss and os.path.exists(ran), "window: Convert my game -> progress -> the game starts",
              "exit %s, missing %s\n%s" % (code, miss, lg))

        root = make_bundle(base, tool)
        code, lg, o = window(root, ["--dump", dump], dict(check="REFUSED: This is not the supported game version: main has build "
                                                                "id aaaa\n@exit 2"))
        miss = has(lg, "window: This game folder cannot be converted. |  | This is not the supported game version",
                   "window button: Choose my game folder...")
        check(code == 0 and not miss, "window: a refused dump in plain words, the button offers another folder",
              "exit %s, missing %s\n%s" % (code, miss, lg))

        root = make_bundle(base, tool)
        code, lg, o = window(root, ["--dump", dump], dict(check="Game: ok\n@gametxt\nREFUSED: This processor lacks AVX2\n@exit 5"))
        check(code == 0 and "window button: Convert for an older processor" in lg, "window: the processor -> the older build's button",
              lg)

        root = make_bundle(base, tool)
        code, lg, o = window(root, [], dict())
        miss = has(lg, "You will be asked for your game", "window: Your game was not found.", "window button: Choose my game folder...")
        check(code == 0 and not miss and not fake.calls(), "window: no game found -> asks for the folder (no picker in a test)",
              "exit %s, missing %s\n%s" % (code, miss, lg))

        root = make_bundle(base, tool)
        code, lg, o = window(root, ["--dump", dump, "--simulate"], dict(dry=DRY_OK))
        check(code == 0 and "window: Your game passes the check (simulate" in lg and len(fake.calls()) == 1 and
              not os.path.exists(os.path.join(root, "game")), "window --simulate: the dry run only", lg)

        root = make_bundle(base, tool)   # (a converted game: Play, as before)
        fake.set(check=CHECK_OK, convert=CONVERT_OK)
        run([cli, "--convert", "--root", root, "--dump", dump], e, out)
        code, lg, o = window(root, [], dict())
        check(code == 0 and "window button: Play" in lg and os.path.exists(os.path.join(root, "game", "stub_game_ran.txt")) and
              not fake.calls(), "window: a converted game -> Play starts it, no conversion", lg)

        root = make_bundle(base, None)   # (no converter in the bundle: the old text, Play disabled)
        code, lg, o = window(root, [], dict())
        check(code == 0 and "Convert Duskbloods (your own game).cmd" in lg and "window button: Play (disabled)" in lg,
              "window: no converter and no game -> the old advice, Play disabled", lg)

# ---- "Collect my logs" (collect.rs): one zip beside the game, this PC's details hidden -----------------------------

def part_collect(launcher_dir, base):
    cli = CLI
    out = os.path.join(base, "out.txt")
    e = base_env()
    pkg = os.path.join(base, "tester package")   # (the bundle inside a tester package: the package's pass is hidden too)
    shutil.rmtree(pkg, ignore_errors=True)
    root = make_bundle(pkg, None)
    game, user = os.path.join(root, "game"), os.path.join(root, "user")
    dump = stand_in_dump(base)
    put(os.path.join(root, "converter", "game.txt"), (dump + "\r\n").encode())
    profile = os.environ.get("USERPROFILE", "")
    username = os.environ.get("USERNAME", "")
    pas, ticket = "collectpass-8d2f61a0b3", "0123456789abcdef0123456789abcdef"
    put(os.path.join(pkg, "user", "beta", "pass.txt"), (pas + "\r\n").encode())
    put(os.path.join(pkg, "user", "beta", "console.txt"), (ticket + "\n").encode())
    big = "".join("line %06d of a long log\r\n" % i for i in range(120000))   # (3 MB: with AG_COLLECT_FILE_MB=1 its end)
    state = json.dumps({"done": {"exe": os.path.join(game, "duskbloods_game.exe")}})
    logs = {"game/logs/afterglow_log.txt": "afterglow\r\n[hos MainThread] folder: %s\r\n[hos] romfs %s\\romfs\r\nconnect 198.51.100.23:443 "
                                      "and 127.0.0.1:443\r\npass %s ticket %s\r\nthe last line" % (game, dump, pas, ticket),
            "game/logs/afterglow_log.1.txt": "the run before, %s\\Documents\r\n" % profile,
            "game/logs/afterglow_log.3.txt": big,
            "game/logs/afterglow_crash.txt": "crash at %s\\game\\duskbloods_game.exe\r\n" % root,
            "game/converter_log.txt": "Game: %s\r\n" % dump,
            "game/converter_state.json": state,
            "game/converter_link.log": "lld: 5 objects\n",
            "game/logs/launcher_log.txt": "2026-01-01 00:00:00 started from %s\r\n" % root}
    for name, text in logs.items():
        put(os.path.join(root, *name.split("/")), text.encode("utf-8"))
    for other in ("game/code_000.c", "game/afterglow_log_notes.md", "user/save.dat"):   # (never in the zip)
        put(os.path.join(root, *other.split("/")), b"not a log")
    zpath = os.path.join(game, "logs", "Duskbloods PC logs.zip")
    names = ["about these logs.txt", "logs/afterglow_log.txt", "logs/afterglow_log.1.txt", "logs/afterglow_log.3.txt",
             "logs/afterglow_crash.txt", "game/converter_log.txt", "game/converter_state.json", "game/converter_link.log",
             "logs/launcher_log.txt"]

    def zip_of():
        if not os.path.isfile(zpath):
            return None, {}
        with zipfile.ZipFile(zpath) as z:
            return z.testzip(), {n: z.read(n).decode("utf-8", errors="replace") for n in z.namelist()}

    code, o = run([cli, "--collect-logs", "--root", root], dict(e, AG_COLLECT_FILE_MB="1"), out)
    bad, got = zip_of()
    check(code == 0 and "Your logs are in %s (8 files)" % zpath in o and bad is None and list(got) == names,
          "collect --collect-logs: one zip beside the game, the logs only, the current log first", "%s\n%s" % (list(got), o))
    text = "\n".join(got.values())
    leaked = [s for s in (root, dump, profile, "\\%s\\" % username if username else "", "198.51.100.23", pas, ticket,
                          json.dumps(game)[1:-1]) if s and s.lower() in text.lower()]
    check(got and not leaked, "collect: nothing private in the zip (folders, profile, user name, address, pass, ticket)",
          "%s\n%s" % (leaked, text[:3000]))
    g = got.get("logs/afterglow_log.txt", "")
    miss = has(g, "folder: <Duskbloods PC>\\game\r\n", "[hos] romfs <your game>\\romfs\r\n", "connect <ip>:443 and 127.0.0.1:443",
               "pass <hidden> ticket <hidden>\r\n")
    check(not miss and g.endswith("the last line\r\n"), "collect: the game's log hidden as the launcher's game log is",
          "missing %s\n%s" % (miss, g))
    check(not profile or "%USERPROFILE%\\Documents" in got.get("logs/afterglow_log.1.txt", ""), "collect: the runs before too",
          got.get("logs/afterglow_log.1.txt", ""))
    b = got.get("logs/afterglow_log.3.txt", "").split("\r\n")
    check(len(b) > 3 and b[0] == "[launcher] this file has 3 MB: only its last 1 MB are here" and
          re.fullmatch(r"line \d{6} of a long log", b[1]) and b[-2] == "line 119999 of a long log" and b[-1] == "",
          "collect: a file over AG_COLLECT_FILE_MB keeps its end from a whole line, with a note", "\r\n".join(b[:3] + b[-3:]))
    check('"<Duskbloods PC>\\\\game\\\\duskbloods_game.exe"' in got.get("game/converter_state.json", ""),
          "collect: a folder in JSON (\\\\) hidden too", got.get("game/converter_state.json", ""))
    about = got.get("about these logs.txt", "")
    check(re.match(r"Logs of Duskbloods PC, collected by its launcher [0-9.]+\. Nothing was uploaded", about) and
          "  logs/afterglow_log.3.txt  %d bytes" % len(big) in about, "collect: about these logs.txt names the files", about)
    check("collecting the logs into <Duskbloods PC>\\game\\logs\\Duskbloods PC logs.zip" in got.get("logs/launcher_log.txt", "") and
          not os.path.exists(zpath + ".part"), "collect: the launcher's log in it, no .part left", got.get("logs/launcher_log.txt", ""))

    lg = os.path.join(root, "game", "logs", "launcher_log.txt")
    if NO_WINDOW:
        skip("collect: the window's Collect my logs button")
    else:
        if os.path.exists(zpath):
            os.remove(zpath)
        before = len(open(lg, encoding="utf-8", errors="replace").read())
        code, o = run([GUI, "--test-collect", "--root", root], e, out)
        log = open(lg, encoding="utf-8", errors="replace").read()[before:]
        check(code == 0 and zip_of()[0] is None and re.search(r"window: .*Your logs are in <Duskbloods PC>\\game\\logs\\Duskbloods PC logs\.zip "
                                                             r"\(8 files\)", log), "collect: the window's Collect my logs button",
              log + "\n" + o)

    # (as make_bundle.py puts them at the bundle's top: the window keeps that name)
    if NO_WINDOW:
        skip("collect: the bundle's Collect my logs.cmd (the launcher beside it)")
    else:
        for src, name in ((GUI, "Duskbloods PC.exe"), (os.path.join(launcher_dir, "Collect my logs.cmd"), "Collect my logs.cmd")):
            shutil.copyfile(src, os.path.join(root, name))
        if os.path.exists(zpath):
            os.remove(zpath)
        before = len(open(lg, encoding="utf-8", errors="replace").read())
        cmd_exe = os.path.join(os.environ.get("SystemRoot", "C:\\Windows"), "System32", "cmd.exe")
        code, o = run([cmd_exe, "/d", "/c", os.path.join(root, "Collect my logs.cmd"), "--no-pause"], e, out)
        log = open(lg, encoding="utf-8", errors="replace").read()[before:]
        bad, got = zip_of()
        check(code == 0 and bad is None and list(got) == names and "logs collected: logs/afterglow_log.txt, " in log,
              "collect: the bundle's Collect my logs.cmd (the launcher beside it)", "%s\n%s\n%s" % (list(got), log, o))

    if os.path.exists(zpath):
        os.remove(zpath)
    os.makedirs(zpath)   # (a folder where the zip goes: the zip cannot be written)
    code, o = run([cli, "--collect-logs", "--root", root], e, out)
    check(code == 1 and "Your logs could not be collected: the zip could not be written" in o and
          not os.path.exists(zpath + ".part"), "collect: a zip that cannot be written -> exit 1, said so, nothing left", o)
    os.rmdir(zpath)
    shutil.rmtree(pkg, ignore_errors=True)


# ---- "Test my controller" (padcheck.rs): no controller touched; scripted pad and keys ----------------------------

# (SDL with every way to a controller off: SDL3 starts, finds nothing and opens nothing)
SDL_NONE = {"SDL_JOYSTICK_HIDAPI": "0", "SDL_JOYSTICK_RAWINPUT": "0", "SDL_JOYSTICK_WGI": "0", "SDL_XINPUT_ENABLED": "0",
            "SDL_JOYSTICK_DIRECTINPUT": "0", "SDL_JOYSTICK_GAMEINPUT": "0"}


def part_pads(launcher_dir, base, work):
    cli = CLI
    out = os.path.join(base, "out.txt")
    root = make_bundle(os.path.join(base, "pads"), None)
    game, lg = os.path.join(root, "game"), os.path.join(root, "game", "logs", "launcher_log.txt")
    os.makedirs(game)
    none = base_env({"HOS_NO_SDL": "1", "AG_PADTEST_XINPUT": "off"})

    def check_run(args, environ, what, *want, absent=(), exe=cli):
        before = len(open(lg, encoding="utf-8", errors="replace").read()) if os.path.exists(lg) else 0
        code, o = run([exe] + args + ["--root", root], environ, out, timeout=60)
        log = open(lg, encoding="utf-8", errors="replace").read()[before:] if os.path.exists(lg) else ""
        miss = has(log, *want) + [a for a in absent if a in log]
        check(code == 0 and not miss, what, "exit %s, missing or unwanted %s\n%s\n%s" % (code, miss, log, o))
        return log

    check_run(["--test-controller", "--test-click", "--seconds", "1"], none,
              "pads: no controller -> \"no controller found\", closed cleanly",
              " (controller check)",
              "pad check: controls the defaults; XInput not read (AG_PADTEST_XINPUT=off)",
              "pad check: no controller found (XInput: none, SDL: off (HOS_NO_SDL))", "pad check: closed; 0 press(es) seen")
    sdl = os.path.join(work, "SDL3.dll")
    if os.path.isfile(sdl):
        shutil.copyfile(sdl, os.path.join(game, "SDL3.dll"))
        check_run(["--test-controller", "--test-click", "--seconds", "1"], base_env(dict(SDL_NONE, AG_PADTEST_XINPUT="off")),
                  "pads: the game folder's SDL3 started through the game's pad_sdl.c, no controller -> \"no controller found\"",
                  "pad check: sdl: SDL3", "pad check: hid: SDL controller support ready",
                  "pad check: no controller found (XInput: none, SDL: 0 controller(s))", "pad check: closed; 0 press(es) seen")
        os.remove(os.path.join(game, "SDL3.dll"))
    else:
        print("(no %s: SDL in the check not run)" % sdl)
    # (a scripted pad 0: the Xbox A button = the Switch's B by position, the left stick; scripted keys, default controls)
    pad = base_env({"HOS_NO_SDL": "1", "AG_PADTEST_XINPUT": "1000,20000,0,0,0", "AG_PADTEST_KEYS": "E,1"})
    check_run(["--test-controller", "--test-click", "--seconds", "1"], pad, "pads: a pad and keys read as the game reads them",
              "pad check: XInput 0 connected, SDL: off (HOS_NO_SDL)", "pad check: press B (XInput 0: bottom button)",
              "pad check: left stick moved (XInput 0)", "pad check: press A (key E)", "pad check: press D-pad left (key 1)",
              "pad check: closed; 3 press(es) seen")
    # (the player's controls from afterglow_options.ini: G is A, E nothing, A / B by label; Enter with Alt is no Plus, Tab is)
    put(os.path.join(game, "config", "afterglow_options.ini"), b"options_version=3\nkey_a=71,0\npad_a=0\npad_b=1\n")
    opts = base_env({"HOS_NO_SDL": "1", "AG_PADTEST_XINPUT": "2000", "AG_PADTEST_KEYS": "G,E,0x0D,0x12"})
    check_run(["--test-controller", "--test-click", "--seconds", "1"], opts, "pads: the controls of afterglow_options.ini",
              "pad check: controls from afterglow_options.ini", "pad check: press A (key G)",
              "pad check: press B (XInput 0: right button)", "pad check: closed; 2 press(es) seen",
              absent=("press A (key E)", "press Plus"))
    opts["AG_PADTEST_KEYS"] = "0x09"
    check_run(["--test-controller", "--test-click", "--seconds", "1"], opts, "pads: Tab is Plus", "pad check: press Plus (key Tab)")
    os.remove(os.path.join(game, "config", "afterglow_options.ini"))
    # (the window's "Test my controller" button: the check in a process of its own)
    if NO_WINDOW:
        skip("pads: the window's Test my controller button starts the check")
        skip("pads: the window says it started the check")
    else:
        log = check_run(["--test-pads"], none, "pads: the window's Test my controller button starts the check",
                        "pad check: no controller found (XInput: none, SDL: off (HOS_NO_SDL))", "pad check: closed; 0 press(es) seen",
                        exe=GUI)
        check(re.search(r"controller check started, process \d+", log) is not None, "pads: the window says it started the check", log)
    code, o = run([cli, "--test-controller", "--seconds", "soon"], none, out)
    check(code == 2 and "--seconds takes a number of seconds" in o, "pads: --seconds needs a number", o)
    shutil.rmtree(os.path.join(base, "pads"), ignore_errors=True)


# ---- Bot Match's switch (user\beta\botmatch.txt) and a start's way online (--standin; launcher 0.3.5) ------------------

def converted(parent, bin_dir, base):
    """<parent>\\Duskbloods PC with the stub game as the converted game and converter\\game.txt naming the fake dump"""
    root = make_bundle(parent, None)
    os.makedirs(os.path.join(root, "game"))
    shutil.copyfile(os.path.join(bin_dir, "stub_game.exe"), os.path.join(root, "game", "duskbloods_game.exe"))
    put(os.path.join(root, "game", "sa", "image", "image.bin"), b"not an image")
    put(os.path.join(root, "converter", "game.txt"), (stand_in_dump(base) + "\r\n").encode())
    return root


def standin_folder(base, port, game_env=None, fd_pid=None):
    """a stand-in folder as scripts/online_standin.py leaves it while it runs (standin.json; with the relay game_env.cmd)"""
    d = os.path.join(base, "stand-in")
    shutil.rmtree(d, ignore_errors=True)
    ca = os.path.join(d, "pki", "ca.der")
    put(ca, b"not a CA")
    state = {"pids": {"npln_stub": os.getpid(), "frontdoor": fd_pid or os.getpid()}, "python": sys.executable, "port": port,
             "upstream": 18444, "stub_host": "127.0.0.1", "web": 19443, "run": os.path.join(d, "runs", "1"), "ca": ca}
    if game_env is not None:
        state["relay"] = {"port": 27030, "room": "standin", "passes": os.path.join(d, "relay", "passes.json")}
    with open(os.path.join(d, "standin.json"), "w") as f:
        json.dump(state, f, indent=1)
    if game_env is not None:
        with open(os.path.join(d, "game_env.cmd"), "w", newline="\r\n") as f:
            f.write("\n".join(line.replace("{ca}", ca).replace("{port}", str(port)) for line in game_env) + "\n")
    return d, ca


GAME_ENV = ["@rem the port's settings for the stand-in in this folder (test pass standin1); call it before the game",
            "@rem plus the plugin itself: H8's loader setting naming the dusk_plugin DLL",
            "set HOS_FORCE_ONLINE=1", "set HOS_NPLN_CA={ca}", "set EDEN_NX2_DUSK_SHARE=net://127.0.0.1:27030/standin",
            "set EDEN_NX2_DUSK_TOKEN=standintoken-7f3a91c2e8", "set EDEN_NX2_DUSK_SELF_KEY=standin1",
            "set EDEN_NX2_DUSK_PEER_RELAY=1", "set EDEN_NX2_ONLINE_SERVER=127.0.0.1:{port}", "set HOS_FRONTDOOR_PORT={port}",
            'set "EDEN_NX2_DUSK_SERVER_ID="', "set EDEN_NX2_BIND_IP=127.0.0.1", 'set "AG_PLUGIN_NET="']


def fake_package(base, name, fd_host, root):
    """a tester package as PLAY-BETA.cmd leaves it after a sign-in (front door fd_host), the plugin and bridge beside root's game"""
    p = os.path.join(base, name)
    shutil.rmtree(p, ignore_errors=True)
    put(os.path.join(p, "beta", "ca.der"), b"\x30\x82\x01\x00" + bytes(range(252)))
    put(os.path.join(p, "user", "beta", "pass.txt"), b"fakepasswindow0123456789\n")
    put(os.path.join(p, "user", "beta", "name.txt"), b"FakeTesterW\n")
    put(os.path.join(p, "user", "beta", "frontdoor.txt"), ("%s 28443\n" % fd_host).encode())
    put(os.path.join(root, "game", "online", "dusk_plugin.dll"), b"not a plugin")
    put(os.path.join(root, "game", "online", "ag_bridge.exe"), b"not a bridge")
    return p


def part_online(launcher_dir, base, bin_dir, romfs):
    cli = CLI
    win = GUI
    out = os.path.join(base, "out.txt")
    e = base_env()

    def text(p):
        return open(p, encoding="utf-8", errors="replace").read() if os.path.exists(p) else None

    def ran_of(root):
        r = text(os.path.join(root, "game", "stub_game_ran.txt")) or ""
        return dict(line.split("=", 1) for line in r.splitlines() if "=" in line and not line.startswith(("command:", "folder:")))

    def fresh_log(root):
        for f in (os.path.join(root, "game", "logs", "launcher_log.txt"), os.path.join(root, "game", "stub_game_ran.txt")):
            if os.path.exists(f):
                os.remove(f)

    # the switch: one file, user\beta\botmatch.txt (the tester launcher's); <user>\botmatch.txt still read
    root = converted(base, bin_dir, base)
    user = os.path.join(root, "user")
    new, old = os.path.join(user, "beta", "botmatch.txt"), os.path.join(user, "botmatch.txt")
    code, o = run([cli, "--botmatch", "off", "--root", root], e, out)
    check(code == 0 and text(new) == "off\n" and not os.path.exists(old) and "Bot Match off (%s)" % new in o,
          "switch: --botmatch off writes user\\beta\\botmatch.txt (the tester launcher's place)", "%r\n%s" % (text(new), o))
    code, o = run([cli, "--simulate", "--root", root], e, out)
    check(code == 0 and "Bot Match: off (%s)" % new in o, "switch: a start reads it", o)
    os.remove(new)
    put(old, b"off\r\n")
    code, o = run([cli, "--simulate", "--root", root], e, out)
    check(code == 0 and "Bot Match: off (%s; the switch is now %s)" % (old, new) in o,
          "switch: an older launcher's <user>\\botmatch.txt is still read", o)
    code, o = run([cli, "--botmatch", "on", "--root", root], e, out)
    check(code == 0 and text(new) == "on\n" and not os.path.exists(old), "switch: setting it leaves one file (the older one goes)",
          "%r %s\n%s" % (text(new), os.path.exists(old), o))
    os.remove(new)
    code, o = run([cli, "--simulate", "--root", root], e, out)
    check(code == 0 and "Bot Match: on (%s, not there: on)" % new in o, "switch: none there -> on, as the tester launcher", o)

    pkg = os.path.join(base, "tester package")   # (the port inside a tester package: the package's box drives both)
    shutil.rmtree(pkg, ignore_errors=True)
    proot = converted(pkg, bin_dir, base)
    pbox = os.path.join(pkg, "user", "beta", "botmatch.txt")
    os.makedirs(os.path.dirname(pbox))   # (a tester package: its user\beta, no switch file yet)
    put(os.path.join(proot, "user", "botmatch.txt"), b"off\r\n")
    put(os.path.join(proot, "user", "beta", "botmatch.txt"), b"off\r\n")
    code, o = run([cli, "--botmatch", "on", "--root", proot], e, out)
    check(code == 0 and text(pbox) == "on\n" and not os.path.exists(os.path.join(proot, "user", "botmatch.txt")) and
          not os.path.exists(os.path.join(proot, "user", "beta", "botmatch.txt")),
          "switch in a tester package: the package's user\\beta\\botmatch.txt, the port's own files go", o)
    put(pbox, b"off\r\n")   # (as the emulator launcher's box writes it)
    code, o = run([cli, "--simulate", "--root", proot], e, out)
    check(code == 0 and "Bot Match: off (%s)" % pbox in o, "switch in a tester package: the emulator launcher's box turns it off", o)
    shutil.rmtree(pkg, ignore_errors=True)

    # no way online given: said, and the start goes on (the caller's own settings may hold one)
    code, o = run([cli, "--simulate", "--root", root], e, out)
    check(code == 0 and "note: the game signs in before the hub, and Bot Match comes with the regulation it reads online: start "
          "with --online-package <tester package>" in o and "our servers" not in o.lower(),
          "online: none given -> the note names --online-package", o)

    # --standin, sign-in only (the stand-in without its relay): a listener on 127.0.0.1 stands in for its front door
    srv = socket.socket()
    srv.bind(("127.0.0.1", 0))
    srv.listen(1)
    port = srv.getsockname()[1]
    try:
        d, ca = standin_folder(base, port)
        fresh_log(root)
        args = [cli, "--play", "--root", root, "--standin", d] + (["--romfs", romfs] if romfs else [])
        code, o = run(args, e, out)
        g, lg = ran_of(root), text(os.path.join(root, "game", "logs", "launcher_log.txt")) or ""
        check(code == 0 and g.get("HOS_FORCE_ONLINE") == "1" and g.get("HOS_NPLN_CA") == ca and
              g.get("HOS_FRONTDOOR_PORT") == str(port) and not g.get("EDEN_NX2_DUSK_SHARE"),
              "standin: the game gets the sign-in settings (HOS_FORCE_ONLINE=1, the stand-in's CA, its front door port)",
              "%s\n%s" % (g, o))
        miss = has(lg, "stand-in: <stand-in> (--standin)", "stand-in: front door on 127.0.0.1:%d, sign-in only (no relay)" % port,
                   "stand-in: the game gets HOS_FORCE_ONLINE HOS_NPLN_CA HOS_FRONTDOOR_PORT (values not shown)",
                   "HOS_FORCE_ONLINE=1")
        check(not miss and "note: the game signs in" not in lg and d not in lg, "standin: the log names it, its folder hidden",
              "missing %s\n%s" % (miss, lg))
        if romfs:
            check(g.get("HOS_DUSK_FULLMAP") == "2" and ("Bot Match text up to date" in lg or "Bot Match text built" in lg),
                  "standin + Bot Match (your romfs): HOS_DUSK_FULLMAP=2 and the stand-in's settings in one start", "%s\n%s" % (g, lg))
        else:
            check("Bot Match could not be added this time" in lg and "started, process " in lg,
                  "standin + Bot Match on a fake romfs: no text, the start goes on (--romfs <yours> checks HOS_DUSK_FULLMAP=2)", lg)

        put(os.path.join(root, "game", "config", "launcher_env.txt"), ("AG_STANDIN_DIR=%s\r\n" % d).encode())
        code, o = run([cli, "--simulate", "--root", root], e, out)
        check(code == 0 and "stand-in: %s (AG_STANDIN_DIR)" % d in o and "the game gets HOS_FORCE_ONLINE" in o,
              "standin: AG_STANDIN_DIR in launcher_env.txt does the same", o)
        os.remove(os.path.join(root, "game", "config", "launcher_env.txt"))

        # with the relay: game_env.cmd whole, the plugin beside the game, the test pass hidden in the logs
        d, ca = standin_folder(base, port, GAME_ENV)
        put(os.path.join(root, "game", "online", "dusk_plugin.dll"), b"not a plugin")
        fresh_log(root)
        code, o = run([cli, "--play", "--root", root, "--standin", d], e, out)
        g, lg = ran_of(root), text(os.path.join(root, "game", "logs", "launcher_log.txt")) or ""
        gl = text(os.path.join(root, "game", "logs", "afterglow_log.txt")) or ""
        check(code == 0 and g.get("EDEN_NX2_DUSK_SHARE") == "net://127.0.0.1:27030/standin" and
              g.get("EDEN_NX2_DUSK_TOKEN") == "standintoken-7f3a91c2e8" and g.get("HOS_NPLN_CA") == ca and
              g.get("HOS_FRONTDOOR_PORT") == str(port) and
              g.get("EDEN_NX2_PLUGIN") == os.path.join(root, "game", "online", "dusk_plugin.dll"),
              "standin with its relay: game_env.cmd's settings and the plugin beside the game", "%s\n%s" % (g, o))
        check("with the relay; the settings of game_env.cmd" in lg and " EDEN_NX2_PLUGIN (values not shown)" in lg and
              "standintoken" not in lg + gl and "[hos] token <hidden>" in gl,
              "standin with its relay: names only in the launcher's log, the pass hidden in the game's", lg + "\n" + gl)

        for bad, what in (("set EDEN_NX2_ONLINE_SERVER=198.51.100.5:18443", "EDEN_NX2_ONLINE_SERVER"),
                          ("set EDEN_NX2_DUSK_SHARE=net://relay.example.net:27030/standin", "EDEN_NX2_DUSK_SHARE"),
                          ("set AG_BRIDGE_FRONTDOOR=127.0.0.1 18443", "AG_BRIDGE_FRONTDOOR")):
            d, ca = standin_folder(base, port, GAME_ENV + [bad])
            fresh_log(root)
            code, o = run([cli, "--play", "--root", root, "--standin", d], e, out)
            check(code == 1 and "sends %s off this PC" % what in o and "G-real" in o and not ran_of(root),
                  "standin: a setting off this PC (%s) is refused, nothing started" % what, o)

        # the window's way online (0.3.6): what it offers, the choice kept as AG_ONLINE, G-real off
        d, ca = standin_folder(base, port)
        env_file = os.path.join(root, "game", "config", "launcher_env.txt")

        def window(*args):
            fresh_log(root)
            code, o = run([win, "--test-click", "--simulate", "--root", root] + list(args), e, out)
            return code, text(os.path.join(root, "game", "logs", "launcher_log.txt")) or ""

        pkg_on = fake_package(base, "pkg here", "127.0.0.1", root)
        if NO_WINDOW:
            skip("window: a running stand-in -> the start stays offline (simulate: nothing started)")
            skip("window: both ways -> the package row's choice kept as AG_ONLINE=package, the start takes it")
            # (the skipped window test would write this choice; give the CLI check below the same state)
            put(env_file, b"AG_ONLINE=package\r\n")
        else:
            code, lg = window("--standin", d)
            miss = has(lg, "stand-in: <stand-in> (--standin)", "HOS_FORCE_ONLINE=(unset)",
                       "note: the game signs in before the hub, and Bot Match comes with the regulation it reads online: start with "
                       "--online-package <tester package>")
            check(code == 0 and not miss and d not in lg and not ran_of(root),
                  "window: a running stand-in -> the start stays offline (simulate: nothing started)",
                  "missing %s\n%s" % (miss, lg))

            code, lg = window("--standin", d, "--online-package", pkg_on, "--test-online", "package")
            miss = has(lg, "online way: the window's choice",
                       "online: the stand-in is left out (the start signs in with --online-package)",
                       "online package: would run its sign-in first", "online package: servers on this PC (127.x: a test)",
                       "HOS_FORCE_ONLINE=1 (with the online package's settings at the start)")
            check(code == 0 and not miss and "AG_ONLINE=package" in (text(env_file) or "") and not ran_of(root) and
                  pkg_on not in lg and "fakepasswindow" not in lg,
                  "window: both ways -> the package row's choice kept as AG_ONLINE=package, the start takes it",
                  "missing %s\n%s" % (miss, lg))

        code, o = run([cli, "--simulate", "--root", root, "--standin", d, "--online-package", pkg_on], e, out)
        check(code == 0 and "online way: AG_ONLINE" in o and "HOS_FORCE_ONLINE=1 (with the online package's" in o,
              "online: the kept AG_ONLINE=package decides a start without the window", o)
        if NO_WINDOW:
            skip("window: it opens with the kept choice")
        else:
            code, lg = window("--standin", d, "--online-package", pkg_on)
            check(code == 0 and "online way: AG_ONLINE" in lg,
                  "window: it opens with the kept choice", lg)

        if os.path.exists(env_file):
            os.remove(env_file)
        code, o = run([cli, "--simulate", "--root", root, "--standin", d, "--online-package", pkg_on], e, out)
        check(code == 1 and "Two ways online were given (--standin and --online-package): choose one, in the window or with "
              "AG_ONLINE=standin or AG_ONLINE=package" in o, "online: --standin and --online-package, no choice -> refused", o)
        put(env_file, ("AG_STANDIN_DIR=%s\r\n" % d).encode())
        code, o = run([cli, "--simulate", "--root", root, "--online-package", pkg_on], e, out)
        check(code == 0 and "online way: --online-package (AG_STANDIN_DIR left out)" in o,
              "online: AG_STANDIN_DIR and --online-package, no choice -> the package", o)
        os.remove(env_file)

        pkg_off = fake_package(base, "pkg away", "198.51.100.7", root)
        if NO_WINDOW:
            skip("window: a package with servers off this PC -> refused (G-real), nothing started")
            skip("window: --test-online standin -> AG_ONLINE=standin kept, the stand-in takes the start")
        else:
            code, lg = window("--standin", d, "--online-package", pkg_off, "--test-online", "package")
            miss = has(lg, "online way: the window's choice",
                       "Online: the package's servers are not on this PC. Playing the PC port against servers that are not on this PC is not open yet "
                       "(owner gate G-real); --online-real allows it.")
            check(code == 0 and not miss and not ran_of(root) and "198.51.100.7" not in lg,
                  "window: a package with servers off this PC -> refused (G-real), nothing started",
                  "missing %s\n%s" % (miss, lg))
            code, lg = window("--standin", d, "--online-package", pkg_off, "--online-real", "--test-online", "standin")
            miss = has(lg, "online way: the window's choice",
                       "online package: left out (the start goes to the stand-in on this PC)")
            check(code == 0 and not miss and "AG_ONLINE=standin" in (text(env_file) or ""),
                  "window: --test-online standin -> AG_ONLINE=standin kept, the stand-in takes the start",
                  "missing %s\n%s" % (miss, lg))
        if os.path.exists(env_file):
            os.remove(env_file)
        for q in (pkg_on, pkg_off):
            shutil.rmtree(q, ignore_errors=True)
        shutil.rmtree(os.path.join(root, "game", "online"), ignore_errors=True)

        ended = subprocess.Popen([sys.executable, "-c", "pass"], creationflags=subprocess.CREATE_NO_WINDOW)
        ended.wait()
        d, ca = standin_folder(base, port, fd_pid=ended.pid)
        code, o = run([cli, "--play", "--root", root, "--standin", d], e, out)
        check(code == 1 and "are not running (its front door has ended)" in o, "standin: its front door ended -> refused", o)
    finally:
        srv.close()
    d, ca = standin_folder(base, port)
    fresh_log(root)
    code, o = run([cli, "--play", "--root", root, "--standin", d], e, out)
    check(code == 1 and "are not running (nothing listens on 127.0.0.1:%d)" % port in o and not ran_of(root),
          "standin: nothing listening -> refused, nothing started", o)
    fresh_log(root)
    if NO_WINDOW:
        skip("window: a stand-in that is not running -> not used, nothing started")
    else:
        code, o = run([win, "--test-click", "--simulate", "--root", root, "--standin", d], e, out)
        lg = text(os.path.join(root, "game", "logs", "launcher_log.txt")) or ""
        check(code == 0 and "stand-in: " not in lg and not ran_of(root),
              "window: a stand-in that is not running -> not used, nothing started", lg)
    os.remove(os.path.join(d, "standin.json"))
    code, o = run([cli, "--simulate", "--root", root, "--standin", d], e, out)
    check(code == 1 and "are not running (no standin.json there)" in o, "standin: stopped (no standin.json) -> refused", o)
    code, o = run([cli, "--simulate", "--root", root, "--standin", d, "--test-online", "online"], e, out)
    check(code == 2 and "--test-online takes standin or package" in o, "a wrong --test-online is refused", o)

    shutil.rmtree(os.path.join(base, "stand-in"), ignore_errors=True)


# ---- part 2: H7's real converter on fake dumps ----------------------------------------------------------------------

def game_build(bundle):
    src = os.path.join(bundle, "converter", "src", "scripts", "converter", "agconvert.py")
    m = re.search(r'^GAME_BUILD = "([0-9a-f]+)"', open(src, encoding="utf-8").read(), re.M)
    if not m:
        raise SystemExit("no GAME_BUILD in %s" % src)
    return m.group(1)


def nso(build):
    """an NSO header, three small uncompressed segments and their hashes (as H7's test_dump_layouts.py)"""
    segs = [b"\x01" * 0x40, b"\x02" * 0x20, b"\x03" * 0x10]
    head = bytearray(0x100)
    head[0:4] = b"NSO0"
    struct.pack_into("<I", head, 0xC, 0x38)
    off = 0x100
    for i, s in enumerate(segs):
        struct.pack_into("<III", head, 0x10 + 0x10 * i, off, 0x1000 * i, len(s))
        struct.pack_into("<I", head, 0x60 + 4 * i, len(s))
        head[0xA0 + 0x20 * i:0xC0 + 0x20 * i] = hashlib.sha256(s).digest()
        off += len(s)
    head[0x40:0x60] = bytes.fromhex(build + "5a" * (32 - len(build) // 2))
    return bytes(head) + b"".join(segs)


def fake_dump(d, build, names=("main", "main.npdm", "subsdk0", "sdk", "rtld", "subsdk1"), main=None):
    for n in names:
        put(os.path.join(d, "exefs", n), b"META" + b"\0" * 0x7C if n == "main.npdm" else
            (main if main is not None and n == "main" else nso(build)))
    put(os.path.join(d, "romfs", "msg", "dummy.txt"), b"fake")
    return d


def part2(launcher_dir, base, bundle):
    cli = CLI
    win = GUI
    tool = os.path.join(bundle, "converter", "agconvert", "agconvert.exe")
    if not os.path.isfile(tool):
        nf = os.path.join(bundle, "converter", "agconvert.py")
        why = ("a --no-freeze bundle has converter/agconvert.py, not the frozen converter/agconvert/agconvert.exe"
               if os.path.isfile(nf) else "no converter/agconvert/agconvert.exe in the bundle")
        check(False, "real converter: --bundle needs a frozen converter bundle (agconvert.exe)", why)
        return
    out = os.path.join(base, "out.txt")
    e = base_env()
    code, o = run([tool, "--help"], e, out, timeout=300)
    if code != 0 or "--dry-run" not in o:
        check(False, "real converter: --help lists --dry-run (a bundle of dusk-win-h7 1d2bc53 or later)", o)
        return
    build = game_build(bundle)
    dumps = os.path.join(base, "dumps")
    shutil.rmtree(dumps, ignore_errors=True)
    good = fake_dump(os.path.join(dumps, "good"), build)
    wrong = fake_dump(os.path.join(dumps, "wrong build"), "00" * 8)
    short = fake_dump(os.path.join(dumps, "missing files"), build, names=("main", "main.npdm"))
    os.makedirs(os.path.join(dumps, "empty"))
    junk = fake_dump(os.path.join(dumps, "not nso"), build, main=b"not a program" * 20)

    root = make_bundle(base, None)
    game = os.path.join(root, "game")

    def sim(dump):
        return run([cli, "--convert", "--simulate", "--root", root, "--converter", tool, "--dump", dump], e, out, timeout=300)

    code, o = sim(good)
    if code == 3:
        check("Not enough free disk space" in o, "real converter, dry run: this drive is short of space, said in plain words", o)
    else:
        miss = has(o, "converter: Game: ", "converter: Processor: ", "converter: Dry run: nothing is written.",
                   "converter: Lift: into ", "converter: Link: ", "converter: Play: ", "converter: Disk: ",
                   "Your game passes the check (simulate")
        check(code == 0 and not miss, "real converter, dry run of a passing fake dump: the steps printed",
              "exit %s, missing %s\n%s" % (code, miss, o))
    check(not os.path.exists(game) and not os.path.exists(os.path.join(root, "converter", "game.txt")),
          "real converter, dry run: nothing written")
    for name, dump, words in (("wrong build", wrong, ["not the supported game version"]),
                              ("missing files", short, ["the ExeFS dump is incomplete"]),
                              ("an empty folder", os.path.join(dumps, "empty"), ["No game dump found"]),
                              ("not a Switch executable", junk, ["is not a Switch executable"])):
        code, o = sim(dump)
        miss = has(o, "This game folder cannot be converted.", *words)
        check(code == 2 and not miss, "real converter: %s -> exit 2, its reason shown" % name,
              "exit %s, missing %s\n%s" % (code, miss, o))

    # the launcher's own step lines (taken from a stand-in run) are accepted: a refused dump ends with 2, not 64
    lines = []
    fake_dir = os.path.join(base, "fake2")
    shutil.rmtree(fake_dir, ignore_errors=True)
    os.makedirs(fake_dir)
    shutil.copyfile(os.path.join(base, "bin", "stub_game.exe"), os.path.join(fake_dir, "stub_game.exe"))
    for step, text in (("check", CHECK_OK), ("convert", "@exit 1")):
        with open(os.path.join(fake_dir, step + ".txt"), "w", encoding="utf-8") as f:
            f.write(text + "\n")
    r2 = make_bundle(os.path.join(base, "lines"), os.path.join(base, "bin", "agconvert.exe"))
    for march in ([], ["--march", "v2"]):
        if os.path.exists(os.path.join(fake_dir, "calls.txt")):
            os.remove(os.path.join(fake_dir, "calls.txt"))
        run([cli, "--convert", "--root", r2, "--dump", wrong] + march, base_env({"FAKE_AGCONVERT_DIR": fake_dir}), out)
        lines += open(os.path.join(fake_dir, "calls.txt"), encoding="utf-8").read().splitlines()
    for line in lines:
        a = argv_of(line)
        a = [tool] + [os.path.join(base, "lines_out") if x == os.path.join(r2, "game") else
                      wrong if x == os.path.join(wrong, "romfs") else x for x in a[1:]]
        a = [os.path.join(base, "lines_game.txt") if i and a[i - 1] == "--game-txt" else x for i, x in enumerate(a)]
        code, o = run(a, e, out, timeout=300)
        check(code == 2 and "REFUSED: " in o, "real converter takes the launcher's line: %s" % " ".join(a[1:]),
              "exit %s\n%s" % (code, o))
    shutil.rmtree(os.path.join(base, "lines"), ignore_errors=True)

    # the window with the real converter: a refused dump (the real check step), then the dry run of a passing one
    p = os.path.join(root, "game", "logs", "launcher_log.txt")
    if os.path.exists(p):
        os.remove(p)
    if NO_WINDOW:
        skip("real converter, window: a refused dump in plain words")
        skip("real converter, window: no game.txt for a refused dump")
    else:
        code, o = run([win, "--test-click", "--root", root, "--converter", tool, "--dump", wrong], e, out, timeout=300)
        lg = open(p, encoding="utf-8", errors="replace").read() if os.path.exists(p) else ""
        miss = has(lg, "window: This game folder cannot be converted. |  | This is not the supported game version",
                   "window button: Choose my game folder...")
        check(code == 0 and not miss, "real converter, window: a refused dump in plain words", "exit %s, missing %s\n%s" % (code, miss, lg))
        check(not os.path.exists(os.path.join(root, "converter", "game.txt")), "real converter, window: no game.txt for a refused dump")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--work", default=env.WORK_DIR, help="work folder (its launcher\\ from build_launcher.cmd)")
    ap.add_argument("--bundle", help="a converter bundle (dusk-win-h7 1d2bc53 or later) for part 2")
    ap.add_argument("--keep", action="store_true", help="keep the test folder")
    ap.add_argument("--romfs", help="your game's romfs: the Bot Match start with real menu text (read only)")
    ap.add_argument("--no-window", action="store_true", help="skip the window tests (which run afterglow-launcher.exe) and print each")
    a = ap.parse_args()
    global CLI, GUI, NO_WINDOW
    NO_WINDOW = a.no_window
    launcher_dir = os.path.join(a.work, "launcher")
    CLI = default_exe(a.work, "ag_launcher.exe")
    GUI = default_exe(a.work, "afterglow-launcher.exe")
    if not os.path.isfile(GUI):
        GUI = default_exe(a.work, "Duskbloods PC.exe")
    for exe in (CLI,) if a.no_window else (CLI, GUI):
        if not os.path.isfile(exe):
            raise SystemExit("no %s: build it (tools\\launcher\\build_launcher.cmd: cargo build --release --target "
                             "x86_64-pc-windows-msvc, or cargo build --target x86_64-pc-windows-gnu)" % exe)
    base = os.path.join(a.work, "launcher_convert_test")
    shutil.rmtree(base, ignore_errors=True)
    bin_dir = os.path.join(base, "bin")
    build_stand_ins(bin_dir)
    try:
        part1(launcher_dir, base, bin_dir)
        part_collect(launcher_dir, base)
        part_pads(launcher_dir, base, a.work)
        part_online(launcher_dir, base, bin_dir, a.romfs)
        if a.bundle:
            part2(launcher_dir, base, a.bundle)
        else:
            print("(no --bundle: the real converter not checked)")
    finally:
        if _desk:
            u32.CloseDesktop(_desk)
        if not a.keep:
            shutil.rmtree(base, ignore_errors=True)
    print("launcher convert: " + ("all passed" if not FAILS else "%d FAILED" % len(FAILS)))
    return 1 if FAILS else 0


if __name__ == "__main__":
    sys.exit(main())
