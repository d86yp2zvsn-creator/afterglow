//! (afterglow) Console windows for the launcher's messages on Windows: the GUI-subsystem binary attaches to
//! the caller's console when there is one, or opens one for `--console` / the Advanced switch.
use crate::layout::Layout;

/// `--console` or AG_LAUNCHER_CONSOLE=1: the launcher opens a console for its own messages (Windows only).
pub fn launcher_console_wanted(l: &Layout, flag: bool) -> bool {
    flag || crate::envfile::setting(l, "AG_LAUNCHER_CONSOLE").trim() == "1"
}

/// AG_GAME_CONSOLE=1: the game is started with `--console` so it opens its own console (Windows only).
pub fn game_console_on(l: &Layout) -> bool {
    crate::envfile::setting(l, "AG_GAME_CONSOLE").trim() == "1"
}

/// The loader mode's console setup (Windows only): `--console` opens one, else attach to the parent.
pub fn setup_game(want: bool) {
    #[cfg(windows)]
    win_console(want);
    #[cfg(not(windows))]
    let _ = want;
}

/// Called once at startup, before any command runs.
pub fn setup(a: &crate::cli::Args) {
    #[cfg(windows)]
    {
        let l = crate::layout::find_layout(a);
        win_console(launcher_console_wanted(&l, a.console));
    }
    #[cfg(not(windows))]
    let _ = a;
}

#[cfg(windows)]
fn win_console(want: bool) {
    use std::ffi::c_void;

    #[link(name = "kernel32")]
    extern "system" {
        fn GetStdHandle(n: u32) -> *mut c_void;
        fn SetStdHandle(n: u32, h: *mut c_void) -> i32;
        fn GetFileType(h: *mut c_void) -> u32;
        fn AllocConsole() -> i32;
        fn AttachConsole(pid: u32) -> i32;
        fn CreateFileW(
            name: *const u16,
            access: u32,
            share: u32,
            sec: *mut c_void,
            disp: u32,
            flags: u32,
            tmpl: *mut c_void,
        ) -> *mut c_void;
    }

    const STD_INPUT_HANDLE: u32 = -10i32 as u32;
    const STD_OUTPUT_HANDLE: u32 = -11i32 as u32;
    const STD_ERROR_HANDLE: u32 = -12i32 as u32;
    const INVALID_HANDLE_VALUE: *mut c_void = -1isize as *mut c_void;
    const ATTACH_PARENT_PROCESS: u32 = -1i32 as u32;
    const FILE_TYPE_UNKNOWN: u32 = 0;
    const GENERIC_READ: u32 = 0x8000_0000;
    const GENERIC_WRITE: u32 = 0x4000_0000;
    const OPEN_EXISTING: u32 = 3;

    // Redirected or inherited handles (a pipe, a file, a console) are left alone.
    let valid = |n: u32| {
        // SAFETY: GetStdHandle is called with a standard-handle constant.
        let h = unsafe { GetStdHandle(n) };
        !h.is_null()
            && h != INVALID_HANDLE_VALUE
            // SAFETY: GetFileType accepts any handle value and never dereferences it.
            && unsafe { GetFileType(h) } != FILE_TYPE_UNKNOWN
    };
    if valid(STD_INPUT_HANDLE) || valid(STD_OUTPUT_HANDLE) || valid(STD_ERROR_HANDLE) {
        return;
    }
    // SAFETY: both calls take no pointers and attach/allocate the process console.
    let ok = if want { unsafe { AllocConsole() } } else { unsafe { AttachConsole(ATTACH_PARENT_PROCESS) } };
    if ok == 0 {
        return;
    }
    let wide = |s: &str| -> Vec<u16> { s.encode_utf16().chain(Some(0)).collect() };
    let open = |name: &str| {
        let w = wide(name);
        // SAFETY: `w` is a NUL-terminated UTF-16 path for this call.
        unsafe { CreateFileW(w.as_ptr(), GENERIC_READ | GENERIC_WRITE, 3, std::ptr::null_mut(), OPEN_EXISTING, 0, std::ptr::null_mut()) }
    };
    let out = open("CONOUT$");
    if out != INVALID_HANDLE_VALUE {
        // SAFETY: standard-handle constants with a freshly opened CONOUT$ handle.
        unsafe { SetStdHandle(STD_OUTPUT_HANDLE, out) };
        // SAFETY: as above, for the error stream.
        unsafe { SetStdHandle(STD_ERROR_HANDLE, out) };
    }
    let input = open("CONIN$");
    if input != INVALID_HANDLE_VALUE {
        // SAFETY: standard-handle constant with a freshly opened CONIN$ handle.
        unsafe { SetStdHandle(STD_INPUT_HANDLE, input) };
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn settings_turn_the_consoles_on() {
        let d = crate::util::TestDir::new("console_settings");
        let mut l = Layout::default();
        l.config_dir = d.path().to_path_buf();
        l.env_file = l.config_dir.join("launcher_env.txt");
        assert!(!launcher_console_wanted(&l, false));
        assert!(launcher_console_wanted(&l, true));
        assert!(!game_console_on(&l));
        std::fs::write(&l.env_file, "AG_LAUNCHER_CONSOLE=1\nAG_GAME_CONSOLE=1\n").unwrap();
        assert!(launcher_console_wanted(&l, false));
        assert!(game_console_on(&l));
    }
}
