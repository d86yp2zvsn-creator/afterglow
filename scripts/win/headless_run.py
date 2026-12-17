"""Windows: an unattended run of duskbloods_game on a private desktop that is never shown (boot checks).

    python scripts/win/headless_run.py [--budget 300] [--windowed] [--shot-every 300] [--env NAME=VALUE ...]
    python scripts/win/headless_run.py --check      (only the start conditions)
    python scripts/win/headless_run.py --selftest   (Python itself on the private desktop: the runner without the game)

The game gets a desktop of its own (CreateDesktopW; SwitchDesktop is never called), no console window, no sound
(HOS_AUDIO=0), no network (HOS_FORCE_ONLINE unset), no controllers (HOS_NO_SDL=1), no Vulkan overlay layers, a fresh
--user dir, and HOS_HEADLESS=1 (no window; --windowed makes one on the private desktop, for the swapchain). It runs in a
job object that ends it when this script ends and keeps it from switching desktops or changing display settings.
Everything lands in <WORK_DIR>/runs/<UTC time>/: game.log (its stdout and stderr), frames/ (the renderer's own
RX_VK_SHOTS pictures), runner.log, summary.json and SUMMARY.txt (written last). Presses: --script, or lines appended to
<run>/live_input.txt while it runs; a file <run>/STOP ends the run early; --audio-check plays sound at volume 0 into
audio.wav.

It starts only when the user has been idle --min-idle seconds and no emulator runs, and it ends the game (its own job
only) at once on any keyboard or mouse input, an emulator starting, the memory or disk limits, or the time budget.
--no-input-guard drops only the keyboard / mouse stop (the converter warm-up on a tester's PC runs while the tester
uses it); every other guard stays. On the owner's PC that guard protects the session: our runners never pass it.
"""
import argparse
import ctypes
import ctypes.wintypes as wt
import datetime
import fnmatch
import glob
import json
import os
import shutil
import subprocess
import sys
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
import env  # noqa: E402
import audio_summary  # noqa: E402  (scripts/win: the run's sound from nn_audio.c's lines)

STANDIN = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "online_standin.py")

EMULATORS = ("lichii*.exe", "eglantine*.exe", "eden*.exe", "yuzu*.exe")
GAME_EXE = "duskbloods_game.exe"

k32 = ctypes.WinDLL("kernel32", use_last_error=True)
u32 = ctypes.WinDLL("user32", use_last_error=True)

INVALID_HANDLE = ctypes.c_void_p(-1).value
GENERIC_READ, GENERIC_WRITE, GENERIC_ALL = 0x80000000, 0x40000000, 0x10000000
CREATE_SUSPENDED, CREATE_UNICODE_ENVIRONMENT, CREATE_NO_WINDOW = 0x4, 0x400, 0x08000000
STARTF_USESTDHANDLES = 0x100
SEM_FAILCRITICALERRORS, SEM_NOGPFAULTERRORBOX, SEM_NOOPENFILEERRORBOX = 0x1, 0x2, 0x8000
JOB_LIMIT_JOB_MEMORY, JOB_LIMIT_DIE_ON_UNHANDLED_EXCEPTION, JOB_LIMIT_KILL_ON_JOB_CLOSE = 0x200, 0x400, 0x2000
UILIMIT_HANDLES, UILIMIT_READCLIPBOARD, UILIMIT_WRITECLIPBOARD = 0x1, 0x2, 0x4
UILIMIT_SYSTEMPARAMETERS, UILIMIT_DISPLAYSETTINGS, UILIMIT_DESKTOP, UILIMIT_EXITWINDOWS = 0x8, 0x10, 0x40, 0x80
WAIT_OBJECT_0 = 0
STILL_ACTIVE = 259
STOPPED_CODE = 0xDEAD   # (the exit code our own stop gives the game)


class SECURITY_ATTRIBUTES(ctypes.Structure):
    _fields_ = [("nLength", wt.DWORD), ("lpSecurityDescriptor", ctypes.c_void_p), ("bInheritHandle", wt.BOOL)]


class STARTUPINFOW(ctypes.Structure):
    _fields_ = [("cb", wt.DWORD), ("lpReserved", wt.LPWSTR), ("lpDesktop", wt.LPWSTR), ("lpTitle", wt.LPWSTR),
                ("dwX", wt.DWORD), ("dwY", wt.DWORD), ("dwXSize", wt.DWORD), ("dwYSize", wt.DWORD),
                ("dwXCountChars", wt.DWORD), ("dwYCountChars", wt.DWORD), ("dwFillAttribute", wt.DWORD),
                ("dwFlags", wt.DWORD), ("wShowWindow", wt.WORD), ("cbReserved2", wt.WORD),
                ("lpReserved2", ctypes.c_void_p), ("hStdInput", wt.HANDLE), ("hStdOutput", wt.HANDLE),
                ("hStdError", wt.HANDLE)]


class PROCESS_INFORMATION(ctypes.Structure):
    _fields_ = [("hProcess", wt.HANDLE), ("hThread", wt.HANDLE), ("dwProcessId", wt.DWORD), ("dwThreadId", wt.DWORD)]


class LASTINPUTINFO(ctypes.Structure):
    _fields_ = [("cbSize", wt.UINT), ("dwTime", wt.DWORD)]


class PROCESSENTRY32W(ctypes.Structure):
    _fields_ = [("dwSize", wt.DWORD), ("cntUsage", wt.DWORD), ("th32ProcessID", wt.DWORD),
                ("th32DefaultHeapID", ctypes.c_size_t), ("th32ModuleID", wt.DWORD), ("cntThreads", wt.DWORD),
                ("th32ParentProcessID", wt.DWORD), ("pcPriClassBase", ctypes.c_long), ("dwFlags", wt.DWORD),
                ("szExeFile", ctypes.c_wchar * 260)]


class JOBOBJECT_BASIC_LIMIT_INFORMATION(ctypes.Structure):
    _fields_ = [("PerProcessUserTimeLimit", ctypes.c_int64), ("PerJobUserTimeLimit", ctypes.c_int64),
                ("LimitFlags", wt.DWORD), ("MinimumWorkingSetSize", ctypes.c_size_t),
                ("MaximumWorkingSetSize", ctypes.c_size_t), ("ActiveProcessLimit", wt.DWORD),
                ("Affinity", ctypes.c_size_t), ("PriorityClass", wt.DWORD), ("SchedulingClass", wt.DWORD)]


class JOBOBJECT_EXTENDED_LIMIT_INFORMATION(ctypes.Structure):
    _fields_ = [("BasicLimitInformation", JOBOBJECT_BASIC_LIMIT_INFORMATION), ("IoInfo", ctypes.c_uint64 * 6),
                ("ProcessMemoryLimit", ctypes.c_size_t), ("JobMemoryLimit", ctypes.c_size_t),
                ("PeakProcessMemoryUsed", ctypes.c_size_t), ("PeakJobMemoryUsed", ctypes.c_size_t)]


class PROCESS_MEMORY_COUNTERS_EX(ctypes.Structure):
    _fields_ = [("cb", wt.DWORD), ("PageFaultCount", wt.DWORD)] + [
        (n, ctypes.c_size_t) for n in ("PeakWorkingSetSize", "WorkingSetSize", "QuotaPeakPagedPoolUsage",
                                       "QuotaPagedPoolUsage", "QuotaPeakNonPagedPoolUsage", "QuotaNonPagedPoolUsage",
                                       "PagefileUsage", "PeakPagefileUsage", "PrivateUsage")]


class MEMORY_BASIC_INFORMATION(ctypes.Structure):
    _fields_ = [("BaseAddress", ctypes.c_void_p), ("AllocationBase", ctypes.c_void_p), ("AllocationProtect", wt.DWORD),
                ("PartitionId", wt.WORD), ("RegionSize", ctypes.c_size_t), ("State", wt.DWORD), ("Protect", wt.DWORD),
                ("Type", wt.DWORD)]


class MEMORYSTATUSEX(ctypes.Structure):
    _fields_ = [("dwLength", wt.DWORD), ("dwMemoryLoad", wt.DWORD)] + [
        (n, ctypes.c_uint64) for n in ("ullTotalPhys", "ullAvailPhys", "ullTotalPageFile", "ullAvailPageFile",
                                       "ullTotalVirtual", "ullAvailVirtual", "ullAvailExtendedVirtual")]


def _proto(dll, name, restype, *argtypes):
    f = getattr(dll, name)
    f.restype, f.argtypes = restype, list(argtypes)
    return f


CreateDesktopW = _proto(u32, "CreateDesktopW", wt.HANDLE, wt.LPCWSTR, wt.LPCWSTR, ctypes.c_void_p, wt.DWORD,
                        wt.DWORD, ctypes.c_void_p)
CloseDesktop = _proto(u32, "CloseDesktop", wt.BOOL, wt.HANDLE)
GetProcessWindowStation = _proto(u32, "GetProcessWindowStation", wt.HANDLE)
GetUserObjectInformationW = _proto(u32, "GetUserObjectInformationW", wt.BOOL, wt.HANDLE, ctypes.c_int,
                                   ctypes.c_void_p, wt.DWORD, ctypes.POINTER(wt.DWORD))
GetLastInputInfo = _proto(u32, "GetLastInputInfo", wt.BOOL, ctypes.POINTER(LASTINPUTINFO))
GetTickCount = _proto(k32, "GetTickCount", wt.DWORD)
CreateFileW = _proto(k32, "CreateFileW", wt.HANDLE, wt.LPCWSTR, wt.DWORD, wt.DWORD, ctypes.POINTER(SECURITY_ATTRIBUTES),
                     wt.DWORD, wt.DWORD, wt.HANDLE)
CloseHandle = _proto(k32, "CloseHandle", wt.BOOL, wt.HANDLE)
CreateProcessW = _proto(k32, "CreateProcessW", wt.BOOL, wt.LPCWSTR, wt.LPWSTR, ctypes.c_void_p, ctypes.c_void_p,
                        wt.BOOL, wt.DWORD, ctypes.c_void_p, wt.LPCWSTR, ctypes.POINTER(STARTUPINFOW),
                        ctypes.POINTER(PROCESS_INFORMATION))
ResumeThread = _proto(k32, "ResumeThread", wt.DWORD, wt.HANDLE)
TerminateProcess = _proto(k32, "TerminateProcess", wt.BOOL, wt.HANDLE, wt.UINT)
WaitForSingleObject = _proto(k32, "WaitForSingleObject", wt.DWORD, wt.HANDLE, wt.DWORD)
GetExitCodeProcess = _proto(k32, "GetExitCodeProcess", wt.BOOL, wt.HANDLE, ctypes.POINTER(wt.DWORD))
SetErrorMode = _proto(k32, "SetErrorMode", wt.UINT, wt.UINT)
CreateJobObjectW = _proto(k32, "CreateJobObjectW", wt.HANDLE, ctypes.c_void_p, wt.LPCWSTR)
SetInformationJobObject = _proto(k32, "SetInformationJobObject", wt.BOOL, wt.HANDLE, ctypes.c_int, ctypes.c_void_p,
                                 wt.DWORD)
AssignProcessToJobObject = _proto(k32, "AssignProcessToJobObject", wt.BOOL, wt.HANDLE, wt.HANDLE)
TerminateJobObject = _proto(k32, "TerminateJobObject", wt.BOOL, wt.HANDLE, wt.UINT)
QueryInformationJobObject = _proto(k32, "QueryInformationJobObject", wt.BOOL, wt.HANDLE, ctypes.c_int, ctypes.c_void_p,
                                   wt.DWORD, ctypes.POINTER(wt.DWORD))
OpenProcess = _proto(k32, "OpenProcess", wt.HANDLE, wt.DWORD, wt.BOOL, wt.DWORD)
CreateToolhelp32Snapshot = _proto(k32, "CreateToolhelp32Snapshot", wt.HANDLE, wt.DWORD, wt.DWORD)
Process32FirstW = _proto(k32, "Process32FirstW", wt.BOOL, wt.HANDLE, ctypes.POINTER(PROCESSENTRY32W))
Process32NextW = _proto(k32, "Process32NextW", wt.BOOL, wt.HANDLE, ctypes.POINTER(PROCESSENTRY32W))
GetProcessMemoryInfo = _proto(k32, "K32GetProcessMemoryInfo", wt.BOOL, wt.HANDLE,
                              ctypes.POINTER(PROCESS_MEMORY_COUNTERS_EX), wt.DWORD)
GlobalMemoryStatusEx = _proto(k32, "GlobalMemoryStatusEx", wt.BOOL, ctypes.POINTER(MEMORYSTATUSEX))
ProcessIdToSessionId = _proto(k32, "ProcessIdToSessionId", wt.BOOL, wt.DWORD, ctypes.POINTER(wt.DWORD))
VirtualQueryEx = _proto(k32, "VirtualQueryEx", ctypes.c_size_t, wt.HANDLE, ctypes.c_void_p,
                        ctypes.POINTER(MEMORY_BASIC_INFORMATION), ctypes.c_size_t)
GUEST_HOST_BASE, GUEST_WINDOW = 0x100000000000, 1 << 39   # (a64.h A64_HOST_BASE, hos.h HOS_GUEST_SPACE)


def commit_map(h):
    """where a process's committed memory is: runs in the guest window (by guest address), the rest by allocation"""
    MEM_COMMIT, MEM_PRIVATE = 0x1000, 0x20000
    mbi = MEMORY_BASIC_INFORMATION()
    addr, end = 0, 0x7FFFFFFF0000
    runs, other, kinds = [], {}, {}
    while addr < end and VirtualQueryEx(h, ctypes.c_void_p(addr), ctypes.byref(mbi), ctypes.sizeof(mbi)):
        base, size = mbi.BaseAddress or 0, mbi.RegionSize
        if mbi.State == MEM_COMMIT:
            if GUEST_HOST_BASE <= base < GUEST_HOST_BASE + GUEST_WINDOW:
                g = base - GUEST_HOST_BASE
                if runs and runs[-1][1] == g:
                    runs[-1][1] = g + size
                else:
                    runs.append([g, g + size])
            else:
                kind = {MEM_PRIVATE: "private", 0x40000: "mapped", 0x1000000: "image"}.get(mbi.Type, hex(mbi.Type))
                kinds[kind] = kinds.get(kind, 0) + size
                if mbi.Type == MEM_PRIVATE:
                    other[mbi.AllocationBase or 0] = other.get(mbi.AllocationBase or 0, 0) + size
        addr = base + size
    gb = lambda n: n / 2**30
    guest = sum(b - a for a, b in runs)
    lines = ["committed in the guest window: %.2f GB in %d runs; outside: %s" % (
        gb(guest), len(runs), ", ".join("%s %.2f GB" % (k, gb(v)) for k, v in sorted(kinds.items())))]
    lines += ["  guest %#012x-%#012x %8.1f MB" % (a, b, (b - a) / 2**20) for a, b in runs if b - a >= 32 << 20]
    lines.append("largest private allocations outside the guest window:")
    lines += ["  %#014x %8.1f MB" % (k, v / 2**20) for k, v in sorted(other.items(), key=lambda kv: -kv[1])[:15]]
    return lines


def winerr(what):
    return "%s failed (Windows error %d)" % (what, ctypes.get_last_error())


def last_input_tick():
    lii = LASTINPUTINFO(ctypes.sizeof(LASTINPUTINFO), 0)
    if not GetLastInputInfo(ctypes.byref(lii)):
        raise SystemExit(winerr("GetLastInputInfo"))
    return lii.dwTime


def idle_seconds():
    return ((GetTickCount() - last_input_tick()) & 0xFFFFFFFF) / 1000.0


def processes():
    """(pid, exe name) of every process"""
    snap = CreateToolhelp32Snapshot(0x2, 0)
    if snap in (None, INVALID_HANDLE):
        raise SystemExit(winerr("CreateToolhelp32Snapshot"))
    out = []
    try:
        e = PROCESSENTRY32W()
        e.dwSize = ctypes.sizeof(e)
        ok = Process32FirstW(snap, ctypes.byref(e))
        while ok:
            out.append((e.th32ProcessID, e.szExeFile))
            ok = Process32NextW(snap, ctypes.byref(e))
    finally:
        CloseHandle(snap)
    return out


def processes_with_parent():
    """(pid, exe name, parent pid) of every process"""
    snap = CreateToolhelp32Snapshot(0x2, 0)
    if snap in (None, INVALID_HANDLE):
        return []
    out = []
    try:
        e = PROCESSENTRY32W()
        e.dwSize = ctypes.sizeof(e)
        ok = Process32FirstW(snap, ctypes.byref(e))
        while ok:
            out.append((e.th32ProcessID, e.szExeFile, e.th32ParentProcessID))
            ok = Process32NextW(snap, ctypes.byref(e))
    finally:
        CloseHandle(snap)
    return out


def emulators_running(own_pid=None):
    return sorted({name for pid, name in processes() if pid != own_pid
                   and any(fnmatch.fnmatch(name.lower(), p) for p in EMULATORS)})


def window_station_name():
    buf = ctypes.create_unicode_buffer(256)
    need = wt.DWORD(0)
    if not GetUserObjectInformationW(GetProcessWindowStation(), 2, buf, ctypes.sizeof(buf), ctypes.byref(need)):
        return None
    return buf.value


def session_id():
    s = wt.DWORD(0)
    return s.value if ProcessIdToSessionId(os.getpid(), ctypes.byref(s)) else None


def memory_status():
    m = MEMORYSTATUSEX()
    m.dwLength = ctypes.sizeof(m)
    GlobalMemoryStatusEx(ctypes.byref(m))
    return m


def avail_phys_gb():
    return memory_status().ullAvailPhys / 2**30


def avail_commit_gb():
    return memory_status().ullAvailPageFile / 2**30


def process_memory_gb(h):
    c = PROCESS_MEMORY_COUNTERS_EX()
    c.cb = ctypes.sizeof(c)
    if not GetProcessMemoryInfo(h, ctypes.byref(c), c.cb):
        return 0.0, 0.0
    return c.PrivateUsage / 2**30, c.WorkingSetSize / 2**30


def preconditions(args, own_pid=None):
    """the reasons not to start (empty: start)"""
    why = []
    if session_id() == 0:
        why.append("this runs in session 0 (no user session to guard)")
    if (window_station_name() or "").lower() != "winsta0":
        why.append("the window station is %r, not WinSta0" % window_station_name())
    idle = idle_seconds()
    if idle < args.min_idle:
        why.append("the user was active %.0f s ago (needs %d s idle)" % (idle, args.min_idle))
    emus = emulators_running(own_pid)
    if emus:
        why.append("an emulator runs: " + ", ".join(emus))
    games = [n for p, n in processes() if n.lower().startswith("duskbloods_game") and n.lower().endswith(".exe")
             and p != own_pid]
    if len(games) > (1 if args.second else 0):
        why.append("the game already runs %d time(s) (--second allows one other)" % len(games))
    free = shutil.disk_usage(args.work).free / 2**30
    if free < args.min_disk_gb + 2:
        why.append("only %.1f GB free on the work dir's drive (needs %d)" % (free, args.min_disk_gb + 2))
    return why


def tail(path, n):
    try:
        with open(path, "rb") as f:
            f.seek(0, 2)
            size = f.tell()
            f.seek(max(0, size - 256 * 1024))
            lines = f.read().decode("utf-8", "replace").splitlines()
    except OSError:
        return []
    return lines[-n:]


def log_markers(path):
    """how far the boot got, from the game's log: first line number of each step"""
    steps = [("started", "afterglow "), ("image loaded", "boot: image"),
             ("Vulkan device", "vk: device "), ("renderer up", "rx: renderer:"),
             ("swapchain", "vk: swapchain"), ("offscreen presents", "vk: no window: presents render offscreen"),
             ("first present", "vk: present texture"), ("FATAL", "FATAL"), ("renderer failed", "did not start")]
    found = {}
    try:
        with open(path, "rb") as f:
            for no, raw in enumerate(f, 1):
                line = raw.decode("utf-8", "replace")
                for name, needle in steps:
                    if name not in found and needle in line:
                        found[name] = (no, line.strip()[:200])
    except OSError:
        pass
    return found


def env_block(env_vars):
    s = "".join("%s=%s\0" % (k, v) for k, v in sorted(env_vars.items(), key=lambda kv: kv[0].upper())) + "\0"
    return ctypes.create_unicode_buffer(s, len(s))


def child_env(args, run_dir, frames_dir):
    """this environment without any HOS_ / RX_ / AFTERGLOW_ / SDL_ / VK_ switch, then ours"""
    e = {k: v for k, v in os.environ.items()
         if not k.upper().startswith(("HOS_", "RX_", "AFTERGLOW_", "SDL_", "VK_"))}
    e.update({
        "HOS_AUDIO": "0",                        # no sound device opened
        "HOS_NO_SDL": "1",                       # no controllers: no rumble, no pad lights
        "HOS_WINDOW_MODE": "0",                  # windowed, never exclusive fullscreen
        "HOS_ENV_FILE": os.path.join(run_dir, "no_afterglow_env.txt"),   # (absent: the player's file is not read)
        "AFTERGLOW_NO_AV1_NOTICE": "1",          # no message box about the AV1 codec
        "RX_VK_NO_MESH_WARNING": "1",            # no message box about mesh shaders
        "SDL_VIDEO_ALLOW_SCREENSAVER": "1",      # the user's screen keeps its own power settings
        "VK_LOADER_LAYERS_DISABLE": "~implicit~",   # no overlay layers (Steam, Epic, OBS ...)
        "HOS_INPUT_BACKGROUND": "0",             # the user's pads never reach it (no window of it is in front)
        "HOS_INPUT_LIVE": os.path.join(run_dir, "live_input.txt"),   # presses appended there while it runs
        "RX_VK_SHOTS": frames_dir,
        "RX_VK_SHOT_EVERY": str(args.shot_every),
        "RX_VK_SHOT_W": str(args.shot_size[0]),
        "RX_VK_SHOT_H": str(args.shot_size[1]),
    })
    if args.script:
        e["HOS_INPUT_SCRIPT"] = args.script
    if args.audio_check:   # the device opened as for a player but at volume 0; what it plays goes to audio.wav
        e.pop("HOS_AUDIO", None)
        e["HOS_AUDIO_MUTE"] = "1"
        e["HOS_AUDIO_DUMP"] = os.path.join(run_dir, "audio.wav")
    if not args.windowed:
        e["HOS_HEADLESS"] = "1"
    e.update(getattr(args, "standin_env", {}))
    for kv in args.env:
        k, _, v = kv.partition("=")
        if v == "":
            e.pop(k, None)
        else:
            e[k] = v
    if e.get("HOS_WINDOW_MODE", "0") not in ("0", "1"):   # (exclusive fullscreen would change the owner's real monitor)
        raise RuntimeError("HOS_WINDOW_MODE=%s refused: windowed or borderless only" % e["HOS_WINDOW_MODE"])
    return e


def account_names(user):
    """the account name a copied save holds (S______0000_userdata0010 +0x164, UTF-16): blanked in what is relayed"""
    names = []
    for d in glob.glob(os.path.join(user, "save", "*", "S______0000_userdata0010")):
        try:
            with open(d, "rb") as f:
                raw = f.read(0x164 + 128)[0x164:]
        except OSError:
            continue
        text = raw.decode("utf-16-le", "replace").split(chr(0))[0]
        if 2 <= len(text) <= 32 and text.isprintable() and text not in names:
            names.append(text)
    return names


def blank(text, names):
    for n in names:
        text = text.replace(n, "<owner>")
    return text


class Run:
    def __init__(self, args):
        self.args = args
        stamp = datetime.datetime.now(datetime.timezone.utc).strftime("%Y%m%d_%H%M%SZ")
        self.dir = os.path.join(args.work, "runs", stamp + ("_selftest" if args.selftest else ""))
        self.frames = os.path.join(self.dir, "frames")
        self.user = os.path.join(self.dir, "user")
        os.makedirs(self.frames)
        if args.user_from:   # (a fresh copy each run: the source folder stays as it is)
            shutil.copytree(args.user_from, self.user, ignore=shutil.ignore_patterns("README*"))
        else:
            os.makedirs(self.user)
        self.secrets = account_names(self.user)
        open(os.path.join(self.dir, "live_input.txt"), "w").close()
        self.game_log = os.path.join(self.dir, "game.log")
        if args.no_std:   # (the game's own log file; copied into the run as game.log at the end)
            self.game_log = os.path.join(args.work, "logs", "afterglow_log.txt")
        self.runner_log = open(os.path.join(self.dir, "runner.log"), "a", encoding="utf-8")
        self.desk = self.job = self.out = self.nul = None
        self.pi = PROCESS_INFORMATION()
        self.reason, self.exit_code = None, None
        self.peak_private = self.peak_ws = 0.0
        self.t0 = None
        self.standin_env, self.standin_logs = {}, None
        self.window_line = None

    def standin_start(self):
        """H3's stand-in servers (scripts/online_standin.py, 127.0.0.1 only): their env lines go to the game"""
        a = self.args
        cmd = [sys.executable, "-I", STANDIN, "start", "--dir", a.standin] + (["--solo"] if a.solo else [])
        for kv in a.standin_env_kv:   # (front door settings, e.g. DUSK_ONLINE=1)
            cmd += ["--env", kv]
        out = subprocess.run(cmd, capture_output=True, text=True, timeout=300, creationflags=CREATE_NO_WINDOW).stdout
        self.log("stand-in: " + " | ".join(l for l in out.splitlines() if l.strip())[:600])
        if "READY" not in out:
            raise RuntimeError("the stand-in did not say READY")
        for line in out.splitlines():
            if line.startswith("set ") and "=" in line:
                k, _, v = line[4:].strip().partition("=")
                if k in ("HOS_FORCE_ONLINE", "HOS_NPLN_CA"):
                    self.standin_env[k] = v
            if "READY" in line and "logs " in line:
                self.standin_logs = line.split("logs ", 1)[1].strip()
        if set(self.standin_env) != {"HOS_FORCE_ONLINE", "HOS_NPLN_CA"}:
            raise RuntimeError("the stand-in gave no HOS_FORCE_ONLINE / HOS_NPLN_CA")

    def standin_stop(self):
        try:
            out = subprocess.run([sys.executable, "-I", STANDIN, "stop", "--dir", self.args.standin], capture_output=True,
                                 text=True, timeout=120, creationflags=CREATE_NO_WINDOW).stdout
            self.log("stand-in stop: " + " | ".join(l for l in out.splitlines() if l.strip())[:300])
        except Exception as e:  # noqa: BLE001
            self.log("stand-in stop failed: %s" % e)

    def log(self, msg):
        line = "%s %s" % (datetime.datetime.now(datetime.timezone.utc).strftime("%H:%M:%S"), msg)
        self.runner_log.write(line + "\n")
        self.runner_log.flush()

    def command(self):
        a = self.args
        if a.selftest:   # (Python, on the same path: it says which desktop it got)
            code = ("import ctypes,time;u=ctypes.windll.user32;b=ctypes.create_unicode_buffer(256);"
                    "u.GetUserObjectInformationW(ctypes.c_void_p(u.GetThreadDesktop(ctypes.windll.kernel32."
                    "GetCurrentThreadId())),2,b,512,None);print('selftest: desktop',b.value,flush=True);time.sleep(4)")
            return sys.executable, [sys.executable, "-I", "-c", code]
        if a.launcher:   # (the port's launcher: it picks the game exe in --work and starts it, then exits)
            return a.launcher, [a.launcher, "--play", "--game", a.work, "--romfs", a.romfs, "--user", self.user]
        exe = os.path.join(a.work, a.exe)
        argv = [exe, os.path.join(a.work, "sa", "image", "image.bin"), "--romfs", a.romfs, "--user", self.user]
        return exe, argv

    def start(self):
        a = self.args
        desk_name = "%s_%d" % (a.desktop, os.getpid())
        self.desk = CreateDesktopW(desk_name, None, None, 0, GENERIC_ALL, None)
        if not self.desk:
            raise RuntimeError(winerr("CreateDesktopW"))
        self.log("private desktop WinSta0\\%s made (never switched to)" % desk_name)
        if a.no_input_guard:
            self.log("input guard off (converter warm-up on a tester's PC)")

        self.job = CreateJobObjectW(None, None)
        if not self.job:
            raise RuntimeError(winerr("CreateJobObjectW"))
        lim = JOBOBJECT_EXTENDED_LIMIT_INFORMATION()
        lim.BasicLimitInformation.LimitFlags = (JOB_LIMIT_KILL_ON_JOB_CLOSE | JOB_LIMIT_DIE_ON_UNHANDLED_EXCEPTION |
                                                JOB_LIMIT_JOB_MEMORY)
        lim.JobMemoryLimit = int((a.max_commit_gb + 4) * 2**30)   # (a backstop; the watch stops it at --max-commit-gb)
        if not SetInformationJobObject(self.job, 9, ctypes.byref(lim), ctypes.sizeof(lim)):
            raise RuntimeError(winerr("SetInformationJobObject(limits)"))
        ui = wt.DWORD(UILIMIT_DESKTOP | UILIMIT_DISPLAYSETTINGS | UILIMIT_EXITWINDOWS | UILIMIT_SYSTEMPARAMETERS |
                      UILIMIT_READCLIPBOARD | UILIMIT_WRITECLIPBOARD | (UILIMIT_HANDLES if a.isolate_handles else 0))
        if not SetInformationJobObject(self.job, 4, ctypes.byref(ui), ctypes.sizeof(ui)):
            raise RuntimeError(winerr("SetInformationJobObject(UI)"))

        sa = SECURITY_ATTRIBUTES(ctypes.sizeof(SECURITY_ATTRIBUTES), None, True)
        self.out = CreateFileW(os.path.join(self.dir, "game.log") if a.no_std else self.game_log, GENERIC_WRITE, 3,
                               ctypes.byref(sa), 2, 0x80, None)
        self.nul = CreateFileW("NUL", GENERIC_READ, 3, ctypes.byref(sa), 3, 0, None)
        if self.out in (None, INVALID_HANDLE) or self.nul in (None, INVALID_HANDLE):
            raise RuntimeError(winerr("CreateFileW"))

        si = STARTUPINFOW()
        si.cb = ctypes.sizeof(si)
        desktop_buf = ctypes.create_unicode_buffer("WinSta0\\" + desk_name)
        si.lpDesktop = ctypes.cast(desktop_buf, wt.LPWSTR)
        si.dwFlags = STARTF_USESTDHANDLES
        si.hStdInput, si.hStdOutput, si.hStdError = (None, None, None) if a.no_std else (self.nul, self.out, self.out)
        exe, argv = self.command()
        cmdline = ctypes.create_unicode_buffer(subprocess.list2cmdline(argv))
        env_vars = child_env(a, self.dir, self.frames)
        block = env_block(env_vars)
        self.log("command: " + cmdline.value)
        self.log("switches: " + " ".join("%s=%s" % (k, env_vars[k]) for k in sorted(env_vars)
                                         if k.upper().startswith(("HOS_", "RX_", "AFTERGLOW_", "SDL_", "VK_"))))

        # (no error dialogs for the child: inherited by it, and the job's die-on-unhandled-exception repeats it)
        old_mode = SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX)
        self.input_tick = last_input_tick()
        ok = CreateProcessW(exe, cmdline, None, None, True,
                            CREATE_SUSPENDED | CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT,
                            ctypes.cast(block, ctypes.c_void_p), self.dir, ctypes.byref(si), ctypes.byref(self.pi))
        err = ctypes.get_last_error()
        SetErrorMode(old_mode)
        if not ok:
            raise RuntimeError("CreateProcessW failed (Windows error %d)" % err)
        if not AssignProcessToJobObject(self.job, self.pi.hProcess):
            e = winerr("AssignProcessToJobObject")
            TerminateProcess(self.pi.hProcess, STOPPED_CODE)
            raise RuntimeError(e + ": the suspended process was ended before it ran")
        ResumeThread(self.pi.hThread)
        self.t0 = time.monotonic()
        self.log("started pid %d, budget %d s" % (self.pi.dwProcessId, a.budget))
        if a.launcher:
            self.follow_launched_game()

    def job_pids(self):
        buf = (ctypes.c_uint64 * 66)()
        if not QueryInformationJobObject(self.job, 3, buf, ctypes.sizeof(buf), None):   # (JobObjectBasicProcessIdList)
            return []
        return [int(buf[1 + i]) for i in range(min(int(buf[0]) >> 32, 64))]

    def follow_launched_game(self):
        """the launcher exits once it has started the game: the run follows the game (it is in the same job)"""
        names = dict((pid, n) for pid, n in processes())
        deadline, launcher_code, game = time.monotonic() + 120, None, None
        while time.monotonic() < deadline and game is None:
            if launcher_code is None and WaitForSingleObject(self.pi.hProcess, 0) == WAIT_OBJECT_0:
                code = wt.DWORD(0)
                GetExitCodeProcess(self.pi.hProcess, ctypes.byref(code))
                launcher_code = code.value
                self.log("launcher exited with %d" % launcher_code)
            for pid in self.job_pids():
                if pid == self.pi.dwProcessId:
                    continue
                n = names.get(pid) or dict((q, m) for q, m in processes()).get(pid, "")
                if n.lower().startswith("duskbloods_game") and n.lower().endswith(".exe"):
                    game = (pid, n)
            if game is None:
                if launcher_code is not None and not self.job_pids():
                    raise RuntimeError("the launcher exited (%d) and started no game" % launcher_code)
                time.sleep(0.5)
        if game is None:
            raise RuntimeError("no game process in the job 120 s after the launcher started")
        h = OpenProcess(0x1FFFFF, False, game[0])
        if not h:
            raise RuntimeError(winerr("OpenProcess(the game)"))
        for old in (self.pi.hThread, self.pi.hProcess):
            if old and old != INVALID_HANDLE:
                CloseHandle(old)
        self.pi.hThread, self.pi.hProcess, self.pi.dwProcessId = None, h, game[0]
        self.log("following the game the launcher started: %s pid %d" % (game[1], game[0]))

    def watch(self):
        """every second: the game's end, the user's input, emulators, memory, disk, the budget"""
        a = self.args
        next_beat = 15
        while True:
            if WaitForSingleObject(self.pi.hProcess, 1000) == WAIT_OBJECT_0:
                code = wt.DWORD(0)
                GetExitCodeProcess(self.pi.hProcess, ctypes.byref(code))
                self.exit_code = code.value
                return "the game ended by itself"
            el = time.monotonic() - self.t0
            if not a.no_input_guard and last_input_tick() != self.input_tick:
                return "guard: keyboard or mouse input from the user"
            emus = emulators_running(self.pi.dwProcessId)
            if emus:
                return "guard: an emulator started: " + ", ".join(emus)
            priv, ws = process_memory_gb(self.pi.hProcess)
            self.peak_private, self.peak_ws = max(self.peak_private, priv), max(self.peak_ws, ws)
            # (the resident set is what costs the PC RAM, the commit its commit limit; guest memory is committed on
            # first touch since 0f01294, before that the heap and regions whole, ~20 GB)
            if ws > a.max_gb:
                return "guard: the game's working set reached %.1f GB (limit %d)" % (ws, a.max_gb)
            if priv > a.max_commit_gb:
                return "guard: the game's committed memory reached %.1f GB (limit %d)" % (priv, a.max_commit_gb)
            if avail_phys_gb() < a.min_free_ram_gb:
                return "guard: only %.1f GB of RAM left for the PC" % avail_phys_gb()
            if avail_commit_gb() < a.min_free_ram_gb * 2:
                return "guard: only %.1f GB of commit left for the PC" % avail_commit_gb()
            if shutil.disk_usage(self.dir).free / 2**30 < a.min_disk_gb:
                return "guard: under %d GB free on the disk" % a.min_disk_gb
            try:
                log_size = os.path.getsize(self.game_log)
            except OSError:
                log_size = 0
            if log_size > a.max_log_mb * 2**20:
                return "guard: game.log passed %d MB" % a.max_log_mb
            if el >= next_beat:
                next_beat += 15
                self.log("%4.0f s: committed %.2f GB, working set %.2f GB, log %.1f MB, %d frames" % (
                    el, priv, ws, log_size / 2**20, len(os.listdir(self.frames))))
            if el >= a.budget:
                return "budget: %d s are up" % a.budget
            if os.path.exists(os.path.join(self.dir, "STOP")):   # (a test that has its answer ends the run early)
                return "asked to stop (STOP file in the run folder)"

    def windows_report(self):
        """the private desktop's top-level windows (class, process) and the game's child processes"""
        found = []
        u32 = ctypes.WinDLL("user32", use_last_error=True)
        proc = ctypes.WINFUNCTYPE(wt.BOOL, wt.HWND, wt.LPARAM)

        def each(h, _):
            pid = wt.DWORD(0)
            u32.GetWindowThreadProcessId(h, ctypes.byref(pid))
            cls = ctypes.create_unicode_buffer(128)
            u32.GetClassNameW(h, cls, 128)
            found.append("%s (pid %d%s%s)" % (cls.value, pid.value, ", the game" if pid.value == self.pi.dwProcessId
                                                else "", ", visible" if u32.IsWindowVisible(h) else ""))
            return True
        cb = proc(each)
        if self.desk:
            u32.EnumDesktopWindows(self.desk, cb, 0)
        kids = [n for p, n, parent in processes_with_parent() if parent == self.pi.dwProcessId]
        consoles = [w for w in found if w.startswith(("ConsoleWindowClass", "PseudoConsoleWindow"))]
        return ("windows on the private desktop: %d (%s); console windows: %s; the game's child processes: %s" % (
            len(found), ", ".join(sorted(set(found)))[:400] or "none", ", ".join(consoles) or "none",
            ", ".join(kids) or "none"))

    def stop(self):
        if self.pi.hProcess and self.exit_code is None:
            try:
                self.window_line = self.windows_report()
                self.log(self.window_line)
            except Exception as e:  # noqa: BLE001
                self.log("windows report failed: %s" % e)
        if self.pi.hProcess and self.exit_code is None and not self.args.selftest:
            try:   # (what the game had committed, as it is stopped)
                with open(os.path.join(self.dir, "memmap.txt"), "w", encoding="utf-8") as f:
                    f.write("\n".join(commit_map(self.pi.hProcess)) + "\n")
            except Exception as e:  # noqa: BLE001
                self.log("memmap: %s" % e)
        if self.pi.hProcess and self.exit_code is None:
            TerminateJobObject(self.job, STOPPED_CODE)   # (our job: the game and its hidden console only)
            WaitForSingleObject(self.pi.hProcess, 15000)
            code = wt.DWORD(0)
            GetExitCodeProcess(self.pi.hProcess, ctypes.byref(code))
            self.exit_code = code.value
        for h in (self.pi.hThread, self.pi.hProcess, self.out, self.nul, self.job):
            if h and h != INVALID_HANDLE:
                CloseHandle(h)
        if self.desk:
            CloseDesktop(self.desk)
            self.log("private desktop closed")

    def finish(self):
        el = time.monotonic() - self.t0 if self.t0 else 0.0
        if self.args.no_std and not os.path.exists(self.game_log):
            self.game_log = os.path.join(self.args.work, "afterglow_log.txt")
        if self.args.no_std and os.path.exists(self.game_log):   # (the game's logs/afterglow_log.txt, into the run)
            shutil.copyfile(self.game_log, os.path.join(self.dir, "game.log"))
            self.game_log = os.path.join(self.dir, "game.log")
        frames = sorted(f for f in os.listdir(self.frames) if f.endswith(".png"))
        steps = log_markers(self.game_log)
        if "FATAL" in steps or (self.exit_code not in (None, STOPPED_CODE, 0)):
            stage = "crash"
        elif "first present" in steps:
            stage = "frames presented (title screen: judge from frames/)"
        elif "swapchain" in steps:
            stage = "window and swapchain, no frame yet"
        elif "renderer up" in steps or "offscreen presents" in steps:
            stage = "renderer up, no frame yet"
        elif "image loaded" in steps:
            stage = "image loaded, no renderer"
        elif "started" in steps:
            stage = "started, image not loaded"
        else:
            stage = "nothing logged"
        summary = {"run": os.path.basename(self.dir), "question": self.args.question, "seconds": round(el, 1), "budget": self.args.budget,
                   "windowed": self.args.windowed, "reason": self.reason,
                   "exit_code": None if self.exit_code is None else "%#x" % self.exit_code,
                   "stage": stage, "steps": {k: v[0] for k, v in steps.items()},
                   "frames": frames, "peak_private_gb": round(self.peak_private, 2),
                   "peak_working_set_gb": round(self.peak_ws, 2)}
        with open(os.path.join(self.dir, "stop_reason.txt"), "w", encoding="utf-8") as f:
            f.write(str(self.reason) + "\n")
        with open(os.path.join(self.dir, "summary.json"), "w", encoding="utf-8") as f:
            f.write(blank(json.dumps(summary, indent=1), self.secrets))
        self.log("stopped after %.0f s: %s; exit code %s" % (el, self.reason, summary["exit_code"]))
        self.runner_log.close()
        lines = ["question: " + (self.args.question or "-"),
                 "run %s (%s, budget %d s, %.0f s run)" % (summary["run"], "window on the private desktop"
                                                         if self.args.windowed else "HOS_HEADLESS",
                                                         self.args.budget, el),
                 "how far: " + stage,
                 "why it stopped: %s; exit code %s" % (self.reason, summary["exit_code"]),
                 "steps in game.log: " + (", ".join("%s (line %d)" % (k, v[0]) for k, v in steps.items()) or "none"),
                 "frames: %d (%s)" % (len(frames), ", ".join(frames[:3] + (["..."] + frames[-2:] if len(frames) > 5
                                                                          else frames[3:]))),
                 "peak memory: committed %.2f GB, working set %.2f GB" % (self.peak_private, self.peak_ws)]
        if self.args.audio_check:
            lines.append("audio check (muted device, audio.wav): " + audio_summary.summarize(self.game_log))
        lines += ["", "last 15 lines of game.log:"] + ["  " + l[:300] for l in tail(self.game_log, 15)]
        if self.window_line:
            lines.insert(7, self.window_line)
        if self.args.standin:
            lines.insert(7, "stand-in servers (127.0.0.1): %s; logs %s" % (
                "on" if self.standin_env else "did not start", self.standin_logs))
        with open(os.path.join(self.dir, "SUMMARY.txt"), "w", encoding="utf-8") as f:   # (the run's last file)
            f.write(blank("\n".join(lines) + "\n", self.secrets))
        return summary


def main():
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    p.add_argument("--work", default=env.WORK_DIR, help="the build (duskbloods_game.exe, sa/image/image.bin)")
    p.add_argument("--romfs", default=os.path.join(env.GAME_DIR, "romfs"))
    p.add_argument("--budget", type=int, default=300, help="seconds before the game is ended")
    p.add_argument("--windowed", action="store_true", help="a window on the private desktop (no HOS_HEADLESS)")
    p.add_argument("--shot-every", type=int, default=300, help="RX_VK_SHOT_EVERY: a frame every n presents")
    p.add_argument("--shot-size", type=lambda v: tuple(int(x) for x in v.split("x")), default=(1280, 720),
                   help="RX_VK_SHOT_W x RX_VK_SHOT_H")
    p.add_argument("--script", help="HOS_INPUT_SCRIPT presses, e.g. \"40:A,45:A\" (live ones: append to live_input.txt)")
    p.add_argument("--audio-check", action="store_true", help="sound output at volume 0 (HOS_AUDIO_MUTE), dumped to audio.wav")
    p.add_argument("--launcher", help="start this launcher (ag_launcher.exe --play --game <work> ...), then follow the game")
    p.add_argument("--exe", default=GAME_EXE, help="the game's exe in --work (e.g. duskbloods_game_gui.exe)")
    p.add_argument("--no-std", action="store_true", help="no std handles: the game logs to afterglow_log.txt beside it")
    p.add_argument("--question", help="what this run is to answer (owner rule: no question, no run)")
    p.add_argument("--user-from", help="a test user folder copied fresh into the run (the source stays as it is)")
    p.add_argument("--standin", metavar="DIR", help="start H3's local stand-in servers there first (online on 127.0.0.1)")
    p.add_argument("--standin-env", dest="standin_env_kv", action="append", default=[], metavar="NAME=VALUE",
                   help="a front door setting for the stand-in (repeat)")
    p.add_argument("--solo", action="store_true", help="the stand-in's one-player matchmaking")
    p.add_argument("--second", action="store_true", help="start even with one other game running (functional checks)")
    p.add_argument("--env", action="append", default=[], help="NAME=VALUE for the game (NAME= removes it)")
    p.add_argument("--desktop", default="dusk_headless")
    p.add_argument("--min-idle", type=int, default=120, help="seconds the user must have been idle")
    p.add_argument("--no-input-guard", action="store_true",
                   help="do not end the run on the user's keyboard / mouse input (only that guard; for the converter "
                        "warm-up on a tester's PC, where input cannot reach the private desktop). Never on this PC: "
                        "ab_run, rehearsal.py and H1's scripts do not pass it")
    p.add_argument("--max-gb", type=int, default=20, help="the game's working set (resident memory) limit")
    p.add_argument("--max-commit-gb", type=int, default=48, help="the game's committed memory limit")
    p.add_argument("--min-free-ram-gb", type=float, default=3.0)
    p.add_argument("--min-disk-gb", type=int, default=15, help="free GB the drive keeps (start needs 2 more)")
    p.add_argument("--max-log-mb", type=int, default=1024)
    p.add_argument("--isolate-handles", action="store_true", help="JOB_OBJECT_UILIMIT_HANDLES as well")
    p.add_argument("--check", action="store_true", help="only say whether a run may start")
    p.add_argument("--selftest", action="store_true", help="run Python itself on the private desktop, no game")
    args = p.parse_args()
    if os.name != "nt":
        raise SystemExit("Windows only")
    why = preconditions(args)
    if args.check:
        print("idle %.0f s; emulators: %s; %s" % (idle_seconds(), ", ".join(emulators_running()) or "none",
                                                 "may start" if not why else "refused: " + "; ".join(why)))
        return 0 if not why else 1
    if why:
        print("refused: " + "; ".join(why))
        return 1
    if not args.selftest and not args.question:
        print("refused: name the run's question (--question)")
        return 1
    if not args.selftest:
        for need in (os.path.join(args.work, args.exe), os.path.join(args.work, "sa", "image", "image.bin"), args.romfs):
            if not os.path.exists(need):
                raise SystemExit("missing: " + need)
    run = Run(args)
    try:
        if args.standin:
            run.standin_start()
            args.standin_env = run.standin_env
        run.start()
        run.reason = run.watch()
    except KeyboardInterrupt:
        run.reason = "stopped by the runner's user (Ctrl+C)"
    except Exception as e:  # noqa: BLE001
        run.reason = "runner error: %s" % e
    finally:
        run.stop()
        if args.standin:
            run.standin_stop()
    s = run.finish()
    print("run folder: " + run.dir)
    print("stopped: %s (exit code %s) after %.0f s; %s; %d frames; peak committed %.2f GB" % (
        s["reason"], s["exit_code"], s["seconds"], s["stage"], len(s["frames"]), s["peak_private_gb"]))
    return 0


if __name__ == "__main__":
    sys.exit(main())
