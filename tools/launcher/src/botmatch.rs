//! Bot Match menu text mod FFI (botmatch_text.cpp): writes mission text into a RomFS mod and removes it cleanly.
use std::path::Path;

mod ffi {
    use std::os::raw::{c_char, c_int};
    extern "C" {
        pub fn ag_botmatch_install(romfs: *const u32, mods: *const u32, msg: *mut c_char, n: usize) -> c_int;
        pub fn ag_botmatch_remove(mods: *const u32, why: *mut c_char, n: usize) -> c_int;
    }
}

/// Converts a path to null-terminated UTF-32 code points for the C++ helper.
fn code_points(p: &Path) -> Vec<u32> {
    let mut v: Vec<u32> = p.to_string_lossy().chars().map(|c| c as u32).collect();
    v.push(0);
    v
}

fn message(buf: &[std::os::raw::c_char]) -> String {
    let bytes: Vec<u8> = buf.iter().take_while(|c| **c != 0).map(|c| *c as u8).collect();
    String::from_utf8_lossy(&bytes).into_owned()
}

/// Writes `<mods>/romfs/msg/<lang>/menu_nt.msgbnd.dcx` for languages containing mission tables.
pub fn install(romfs: &Path, mods: &Path) -> (bool, String) {
    let (r, m) = (code_points(romfs), code_points(mods));
    let mut buf = [0 as std::os::raw::c_char; 512];
    let ok = unsafe { ffi::ag_botmatch_install(r.as_ptr(), m.as_ptr(), buf.as_mut_ptr(), buf.len()) } != 0;
    (ok, message(&buf))
}

/// Removes `<mods>` (and staging directories) only when it contains `botmatch.stamp`.
pub fn remove(mods: &Path) -> (bool, String) {
    let m = code_points(mods);
    let mut buf = [0 as std::os::raw::c_char; 512];
    let ok = unsafe { ffi::ag_botmatch_remove(m.as_ptr(), buf.as_mut_ptr(), buf.len()) } != 0;
    (ok, message(&buf))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn install_and_remove_guard_missing_or_unstamped_dirs() {
        let dir = crate::util::TestDir::new("botmatch");
        let (ok, msg) = install(&dir.path().join("missing_romfs"), &dir.path().join("mods"));
        assert!(!ok);
        assert!(!msg.is_empty(), "{msg}");

        let foreign = dir.path().join("user_mod");
        std::fs::create_dir_all(&foreign).unwrap();
        let (rm_ok, rm_msg) = remove(&foreign);
        assert!(!rm_ok, "must refuse removing a dir without botmatch.stamp");
        assert!(!rm_msg.is_empty(), "{rm_msg}");
        assert!(foreign.exists());
    }
}
