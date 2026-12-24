//! The launcher's `--online-package` code (`online.rs`) without the launcher's window and without the game:
//! `tests/win/online_package_check.py` drives it (the Rust port of `tests/win/online_package_test.cpp`). Nothing here
//! prints a value read from a package.
//!
//!   online_package_test ident <pass file A> <pass file B>
//!       {"code12": .., "secret32": .., "nsa16": .., "stable": .., "distinct": ..} for the two passes (first lines of the files)
//!   online_package_test plan  --package P --plugin X --bridge Y --user U [--real] [--client v<n>] [--switches-off]
//!                             [--roaming <folder instead of this user's roaming AppData>]
//!   online_package_test signin --package <game>/online --cmd <player name>
//!       the Online tab's sign-in as a guest (duskbluds::sign_in): installs the multiplayer, signs in, checks in.
//!   online_package_test start --package P --plugin X --bridge Y --user U [--real] --exe <program> --cwd <dir> --cmd "<line>"
//!       (start) the package's sign-in first (online::checkin, no window), plan's lines ("line: ..."), then (start)
//!       ag_bridge + the program (never the game), its process id ("game pid N"), its exit code when it ends
//!       ("game exit N"). Exit 0 = plan / start went through, 1 = a problem, 2 = usage. The plan line's switches= is
//!       AG_PLUGIN_SWITCHES with <package> and <roaming> for those folders (- = unset).
//!       --std-pipe: start_game() with the launcher's game-log handles (stdin NUL, stdout + stderr a pipe; game_log):
//!       "game output through the pipe: <1 if it holds 'fake game: started'>".

use afterglow_launcher::online::{self, Options};
use std::io::Write;
use std::path::{Path, PathBuf};

fn out(s: &str) {
    let mut o = std::io::stdout();
    let _ = o.write_all(s.as_bytes());
    let _ = o.write_all(b"\n");
    let _ = o.flush();
}

/// `first_line`: a file's first line, up to 511 bytes (as the C++ driver reads it); empty = none.
fn first_line(path: &Path) -> Option<String> {
    let data = std::fs::read(path).ok()?;
    let data = &data[..data.len().min(511)];
    let end = data.iter().position(|&b| b == b'\r' || b == b'\n').unwrap_or(data.len());
    let line = String::from_utf8_lossy(&data[..end]).into_owned();
    if line.is_empty() {
        None
    } else {
        Some(line)
    }
}

fn all_of(s: &str, ok: impl Fn(u8) -> bool) -> bool {
    !s.is_empty() && s.bytes().all(ok)
}

fn cmd_ident(a: &Path, b: &Path) -> i32 {
    let (Some(pa), Some(pb)) = (first_line(a), first_line(b)) else {
        return 2;
    };
    let a1 = online::identity(&pa);
    let a2 = online::identity(&pa);
    let b3 = online::identity(&pb);
    let ok = a1.is_some() && a2.is_some() && b3.is_some();
    let (mut code12, mut secret32, mut nsa16, mut stable, mut distinct) = (false, false, false, false, false);
    if let (Some(x), Some(y), Some(z)) = (&a1, &a2, &b3) {
        code12 = x.code.len() == 12 && all_of(&x.code, |b| b.is_ascii_digit()) && !x.code.starts_with('0') && z.code.len() == 12;
        secret32 = x.secret.len() == 32 && all_of(&x.secret, |b| matches!(b, b'0'..=b'9' | b'a'..=b'f'));
        nsa16 = x.nsa_id.len() == 16 && all_of(&x.nsa_id, |b| matches!(b, b'0'..=b'9' | b'a'..=b'f')) && x.nsa_id.starts_with("01");
        stable = x.code == y.code && x.secret == y.secret && x.nsa_id == y.nsa_id;
        distinct = x.code != z.code && x.secret != z.secret && x.nsa_id != z.nsa_id;
    }
    let t = |v: bool| if v { "true" } else { "false" };
    out(&format!(
        "{{\"code12\": {}, \"secret32\": {}, \"nsa16\": {}, \"stable\": {}, \"distinct\": {}}}",
        t(code12), t(secret32), t(nsa16), t(stable), t(distinct)
    ));
    if ok { 0 } else { 1 }
}

/// `narrow`: the C++ driver prints non-ASCII as '?'.
fn narrow(s: &str) -> String {
    s.chars().map(|c| if (c as u32) < 0x80 { c } else { '?' }).collect()
}

/// AG_PLUGIN_SWITCHES with the package and the roaming folder named, not spelled out (- = unset).
fn shown_switches(list: &str, pkg: &str, roam: &str) -> String {
    if list.is_empty() {
        return "-".to_string();
    }
    let mut out_s = String::new();
    for f in list.split(';') {
        let mut f = f.to_string();
        if !pkg.is_empty() && f.starts_with(pkg) {
            f = format!("<package>{}", &f[pkg.len()..]);
        } else if !roam.is_empty() && f.starts_with(roam) {
            f = format!("<roaming>{}", &f[roam.len()..]);
        }
        if !out_s.is_empty() {
            out_s.push(';');
        }
        out_s.push_str(&narrow(&f));
    }
    out_s
}

/// `SHGetKnownFolderPath(FOLDERID_RoamingAppData)`: this user's roaming AppData folder (`roaming_dir` there).
#[cfg(windows)]
fn roaming_dir() -> PathBuf {
    use std::ffi::c_void;
    use std::os::windows::ffi::OsStringExt;
    #[repr(C)]
    struct Guid {
        data1: u32,
        data2: u16,
        data3: u16,
        data4: [u8; 8],
    }
    const ROAMING_APPDATA: Guid =
        Guid { data1: 0x3EB6_85DB, data2: 0x65F9, data3: 0x4CF6, data4: [0xA0, 0x3A, 0xE3, 0xEF, 0x65, 0x72, 0x9F, 0x3D] };
    #[link(name = "shell32")]
    extern "system" {
        fn SHGetKnownFolderPath(rfid: *const Guid, flags: u32, token: *mut c_void, path: *mut *mut u16) -> i32;
    }
    #[link(name = "ole32")]
    extern "system" {
        fn CoTaskMemFree(p: *mut c_void);
    }
    let mut p: *mut u16 = std::ptr::null_mut();
    let hr = unsafe { SHGetKnownFolderPath(&ROAMING_APPDATA, 0, std::ptr::null_mut(), &mut p) };
    if !p.is_null() {
        let mut r = PathBuf::new();
        if hr >= 0 {
            let mut n = 0usize;
            while unsafe { *p.add(n) } != 0 {
                n += 1;
            }
            r = PathBuf::from(std::ffi::OsString::from_wide(unsafe { std::slice::from_raw_parts(p, n) }));
        }
        unsafe { CoTaskMemFree(p as *mut c_void) };
        if hr >= 0 {
            return r;
        }
    }
    PathBuf::new()
}

#[cfg(not(windows))]
fn roaming_dir() -> PathBuf {
    std::env::var_os("APPDATA").map(PathBuf::from).unwrap_or_default()
}

/// The arguments of `--cmd` without the program (`--exe` is passed to `Command::new`): the Windows command line's own
/// splitting (`CommandLineToArgvW`), as the C++ driver handed the whole line to `CreateProcessW`.
#[cfg(windows)]
fn split_cmdline(cmd: &str) -> Vec<String> {
    use std::ffi::c_void;
    #[link(name = "shell32")]
    extern "system" {
        fn CommandLineToArgvW(cmd: *const u16, argc: *mut i32) -> *mut *mut u16;
    }
    #[link(name = "kernel32")]
    extern "system" {
        fn LocalFree(p: *mut c_void) -> *mut c_void;
    }
    let wide: Vec<u16> = cmd.encode_utf16().chain(std::iter::once(0)).collect();
    let mut argc = 0i32;
    let argv = unsafe { CommandLineToArgvW(wide.as_ptr(), &mut argc) };
    if argv.is_null() {
        return Vec::new();
    }
    let mut v: Vec<String> = Vec::new();
    for k in 0..argc.max(0) as usize {
        let p = unsafe { *argv.add(k) };
        let mut n = 0usize;
        while unsafe { *p.add(n) } != 0 {
            n += 1;
        }
        v.push(String::from_utf16_lossy(unsafe { std::slice::from_raw_parts(p, n) }));
    }
    unsafe { LocalFree(argv as *mut c_void) };
    if v.is_empty() {
        v
    } else {
        v.split_off(1)
    }
}

#[cfg(not(windows))]
fn split_cmdline(cmd: &str) -> Vec<String> {
    let mut v: Vec<String> = cmd.split_whitespace().map(|s| s.to_string()).collect();
    if !v.is_empty() {
        v.remove(0);
    }
    v
}

/// The launcher's game-log handles for `--std-pipe`: stdin NUL, stdout + stderr a pipe, the read end not inherited (as
/// the C++ driver's `CreateFileW(NUL)` + `CreatePipe` + `SetHandleInformation`). Returns (read end, stdin, write end).
#[cfg(windows)]
fn pipe_and_nul() -> Option<(std::fs::File, std::fs::File, std::fs::File)> {
    use std::ffi::c_void;
    use std::os::windows::io::{FromRawHandle, RawHandle};
    #[repr(C)]
    struct SecurityAttributes {
        n_length: u32,
        lp_security_descriptor: *mut c_void,
        b_inherit_handle: i32,
    }
    #[link(name = "kernel32")]
    extern "system" {
        fn CreatePipe(read: *mut RawHandle, write: *mut RawHandle, attrs: *const SecurityAttributes, size: u32) -> i32;
        fn SetHandleInformation(h: RawHandle, mask: u32, flags: u32) -> i32;
        fn CreateFileW(
            name: *const u16,
            access: u32,
            share: u32,
            attrs: *const SecurityAttributes,
            disp: u32,
            flags: u32,
            template: RawHandle,
        ) -> RawHandle;
        fn CloseHandle(h: RawHandle) -> i32;
    }
    let sa = SecurityAttributes {
        n_length: std::mem::size_of::<SecurityAttributes>() as u32,
        lp_security_descriptor: std::ptr::null_mut(),
        b_inherit_handle: 1,
    };
    let (mut rd, mut wr): (RawHandle, RawHandle) = (std::ptr::null_mut(), std::ptr::null_mut());
    if unsafe { CreatePipe(&mut rd, &mut wr, &sa, 0) } == 0 {
        return None;
    }
    unsafe { SetHandleInformation(rd, 1, 0) };
    let nul_name: Vec<u16> = "NUL\0".encode_utf16().collect();
    const GENERIC_READ: u32 = 0x8000_0000;
    let nul = unsafe {
        CreateFileW(nul_name.as_ptr(), GENERIC_READ, 1 | 2, &sa, 3, 0, std::ptr::null_mut())
    };
    if nul as isize == -1 {
        unsafe {
            CloseHandle(rd);
            CloseHandle(wr);
        }
        return None;
    }
    Some(unsafe {
        (
            std::fs::File::from_raw_handle(rd),
            std::fs::File::from_raw_handle(nul),
            std::fs::File::from_raw_handle(wr),
        )
    })
}

#[cfg(not(windows))]
fn pipe_and_nul() -> Option<(std::fs::File, std::fs::File, std::fs::File)> {
    use std::os::fd::OwnedFd;
    let (rd, wr) = std::io::pipe().ok()?;
    Some((OwnedFd::from(rd).into(), std::fs::File::open("/dev/null").ok()?, OwnedFd::from(wr).into()))
}

fn run(argv: &[std::ffi::OsString]) -> i32 {
    if argv.len() < 2 {
        return 2;
    }
    let mode = argv[1].to_string_lossy().into_owned();
    if mode == "ident" {
        if argv.len() < 4 {
            return 2;
        }
        return cmd_ident(Path::new(&argv[2]), Path::new(&argv[3]));
    }
    let mut o = Options { switches: true, ..Default::default() };
    let mut exe = PathBuf::new();
    let mut cwd = PathBuf::new();
    let mut cmd = String::new();
    let mut std_pipe = false;
    let mut i = 2;
    while i < argv.len() {
        let a = argv[i].to_str().unwrap_or("");
        let take = |i: &mut usize| -> std::ffi::OsString {
            if *i + 1 < argv.len() {
                *i += 1;
                argv[*i].clone()
            } else {
                std::ffi::OsString::new()
            }
        };
        match a {
            "--package" => o.package = PathBuf::from(take(&mut i)),
            "--plugin" => o.plugin = PathBuf::from(take(&mut i)),
            "--bridge" => o.bridge = PathBuf::from(take(&mut i)),
            "--user" => o.user = PathBuf::from(take(&mut i)),
            "--real" => o.real = true,
            "--client" => o.client = take(&mut i).to_string_lossy().into_owned(),
            "--switches-off" => o.switches = false,
            "--roaming" => o.roaming = PathBuf::from(take(&mut i)),
            "--exe" => exe = PathBuf::from(take(&mut i)),
            "--cwd" => cwd = PathBuf::from(take(&mut i)),
            "--cmd" => cmd = take(&mut i).to_string_lossy().into_owned(),
            "--std-pipe" => std_pipe = true,
            _ => return 2,
        }
        i += 1;
    }
    // the launcher's environment plus the C++ driver's CREATE_NO_WINDOW for the sign-in and the game: the Rust port
    // reads that mode from AG_LAUNCHER_NO_CONSOLE, so this driver sets it (nothing else of this closure is changed)
    let getenv = |n: &str| match n {
        "AG_LAUNCHER_NO_CONSOLE" => Some("1".to_string()),
        _ => std::env::var(n).ok(),
    };
    let env: &dyn Fn(&str) -> Option<String> = &getenv;
    if o.roaming.as_os_str().is_empty() {
        o.roaming = roaming_dir();
    }
    let mut lines: Vec<String> = Vec::new();
    if mode == "signin" {
        let done = afterglow_launcher::duskbluds::sign_in(&o.package, "", &cmd, &mut lines);
        for s in &lines {
            out(&format!("line: {s}"));
        }
        out(&match &done {
            Ok(_) => format!("signed in, version {}", afterglow_launcher::duskbluds::installed(&o.package).unwrap_or_default()),
            Err(e) => format!("problem: {e}"),
        });
        return done.is_err() as i32;
    }
    if mode == "start" {
        let (l, problem) = online::checkin(&o, env);
        lines.extend(l);
        if let Some(problem) = problem {
            for s in &lines {
                out(&format!("line: {s}"));
            }
            out(&format!("problem: {problem}"));
            return 1;
        }
    }
    let p = online::plan(&o, env);
    lines.extend(p.lines.iter().cloned());
    for s in &lines {
        out(&format!("line: {s}"));
    }
    if !p.on {
        out(&format!("problem: {}", p.problem));
        let left = !(p.pass.is_empty() && p.name.is_empty() && p.fd_host.is_empty() && p.npln_secret.is_empty());
        out(&format!("plan: on=0 values_left={}", if left { 1 } else { 0 }));
        return 1;
    }
    out(&format!(
        "plan: on=1 off_pc={} loopback={} noself={} console={} server_id={} own_identity={} switches={}",
        p.off_pc as i32,
        p.loopback,
        p.noself as i32,
        (!p.console.is_empty()) as i32,
        (!p.server_id.is_empty()) as i32,
        (!p.npln_code.is_empty()) as i32,
        shown_switches(&p.switches, &o.package.to_string_lossy(), &o.roaming.to_string_lossy())
    ));
    if mode == "plan" {
        return 0;
    }
    if mode != "start" || exe.as_os_str().is_empty() || cwd.as_os_str().is_empty() {
        return 2;
    }
    let game_args = split_cmdline(&cmd);
    lines.clear();
    let std_handles = if std_pipe {
        match pipe_and_nul() {
            Some(h) => Some(h),
            None => return 2,
        }
    } else {
        None
    };
    let res = online::start_game(&p, &exe, &game_args, &cwd, env, std_handles.as_ref().map(|(_, nul, wr)| (nul, wr)), false);
    // (the game's copies keep the pipe open until it ends): close this driver's write end and NUL before reading
    let rd = std_handles.map(|(rd, nul, wr)| {
        drop(wr);
        drop(nul);
        rd
    });
    match res {
        Ok(mut started) => {
            for s in &started.lines {
                out(&format!("line: {s}"));
            }
            out(&format!("game pid {}", started.game_pid));
            if let Some(mut rd) = rd {
                use std::io::Read;
                let mut said: Vec<u8> = Vec::new();
                let mut b = [0u8; 4096];
                loop {
                    match rd.read(&mut b) {
                        Ok(0) | Err(_) => break,
                        Ok(n) => said.extend_from_slice(&b[..n]),
                    }
                }
                let text = String::from_utf8_lossy(&said);
                let held = text.contains("fake game: started");
                out(&format!("game output through the pipe: {}", if held { 1 } else { 0 }));
            }
            let code = started.wait().ok().and_then(|s| s.code()).unwrap_or(0);
            out(&format!("game exit {code}"));
            0
        }
        Err(problem) => {
            out(&format!("problem: {problem}"));
            1
        }
    }
}

fn main() {
    let argv: Vec<std::ffi::OsString> = std::env::args_os().collect();
    std::process::exit(run(&argv));
}
