#!/usr/bin/env python3
"""Start a Windows exe with popup suppression and pipes; fail on any nonzero/loader exit code."""
import ctypes
import os
import subprocess
import sys

SEM_FAILCRITICALERRORS = 0x0001
SEM_NOGPFAULTERRORBOX = 0x0002
SEM_NOOPENFILEERRORBOX = 0x8000
LOADER_CODES = {
    0xC0000135: "STATUS_DLL_NOT_FOUND",
    0xC0000139: "STATUS_ENTRYPOINT_NOT_FOUND",
    0xC0000142: "STATUS_DLL_INIT_FAILED",
}


def main(argv=None):
    argv = list(sys.argv[1:] if argv is None else argv)
    clean_path = False
    probe_arg = "--help"
    pos = []
    i = 0
    while i < len(argv):
        if argv[i] == "--clean-path":
            clean_path = True
        elif argv[i] == "--arg" and i + 1 < len(argv):
            i += 1
            probe_arg = argv[i]
        else:
            pos.append(argv[i])
        i += 1
    if len(pos) != 1:
        print("usage: win_start_check.py [--clean-path] [--arg <flag>] <exe>")
        return 2
    exe = pos[0]
    if os.name != "nt":
        print("win_start_check: Windows only")
        return 2
    env = None
    if clean_path:
        sysroot = os.environ.get("SystemRoot", r"C:\Windows")
        env = {
            "SystemRoot": sysroot,
            "SystemDrive": os.environ.get("SystemDrive", "C:"),
            "PATH": "%s\\System32;%s" % (sysroot, sysroot),
            "TEMP": os.environ.get("TEMP", sysroot + "\\Temp"),
            "TMP": os.environ.get("TMP", sysroot + "\\Temp"),
        }
    ctypes.windll.kernel32.SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX)
    try:
        p = subprocess.run([exe, probe_arg], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                           stderr=subprocess.PIPE, env=env, timeout=60)
    except (OSError, subprocess.TimeoutExpired) as e:
        print("FAIL %s %s: %s" % (exe, probe_arg, e))
        return 1
    code = p.returncode & 0xFFFFFFFF
    out = p.stdout.decode("utf-8", "replace")
    err = p.stderr.decode("utf-8", "replace")
    print("exit 0x%08X%s" % (code, " (%s)" % LOADER_CODES[code] if code in LOADER_CODES else ""))
    if out.strip():
        print(out.strip()[:400])
    if err.strip():
        print(err.strip()[:400])
    if code != 0:
        print("FAIL %s %s exited 0x%08X" % (exe, probe_arg, code))
        return 1
    print("OK %s %s" % (exe, probe_arg))
    return 0


if __name__ == "__main__":
    sys.exit(main())
