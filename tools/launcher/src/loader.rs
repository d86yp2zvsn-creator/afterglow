//! `afterglow --play <game args>`: load <game>/afterglow_game.*, call its C entry point and return its code.
use std::ffi::CString;
use std::path::{Path, PathBuf};

/// Whether argv (without the program) asks for loader mode; bare launcher `--play` is not.
pub fn is_play_loader(args: &[String]) -> bool {
    args.first().map(String::as_str) == Some("--play")
        && args.get(1).is_some_and(|a| a == "--check-online" || !a.starts_with('-'))
}

/// The game library for a loader start: image-derived game dir, then the layout's library.
pub fn resolve_game_lib(_program: &Path, cwd: &Path, args: &[String]) -> Option<PathBuf> {
    let name = crate::layout::game_lib_name();
    let l = crate::layout::find_layout(&crate::cli::Args::default());
    let mut candidates = Vec::new();
    if let Some(img) = args.first().filter(|a| !a.starts_with('-')) {
        if let Some(game) = Path::new(img).parent().and_then(Path::parent).and_then(Path::parent) {
            // A bare name makes dlopen search the library path, not cwd.
            candidates.push(cwd.join(game).join(name));
        }
    }
    candidates.push(l.game_lib());
    candidates.into_iter().find(|p| p.is_file())
}

/// Strip `--console` from the game arguments; true if it was present.
fn take_console(args: &[String]) -> (Vec<String>, bool) {
    let mut want = false;
    let mut out = Vec::new();
    for a in args {
        if a == "--console" {
            want = true;
        } else {
            out.push(a.clone());
        }
    }
    (out, want)
}

fn c_args(program: &Path, args: &[String]) -> Result<Vec<CString>, String> {
    let mut all = vec![program.to_string_lossy().into_owned()];
    all.extend(args.iter().cloned());
    all.into_iter()
        .map(|a| CString::new(a).map_err(|_| "an argument contains a NUL byte".to_string()))
        .collect()
}

/// Run the game library; returns its entry point's code, or 1 with a printed error.
pub fn run_loader(program: &Path, args: &[String]) -> i32 {
    let (game_args, console) = take_console(args);
    crate::console::setup_game(console);
    let cwd = std::env::current_dir().unwrap_or_default();
    let Some(lib) = resolve_game_lib(program, &cwd, &game_args) else {
        eprintln!(
            "afterglow: no {} in {} (convert the game first)",
            crate::layout::game_lib_name(),
            crate::util::show(&cwd)
        );
        return 1;
    };
    // The game library receives the old game exe's argv[0] (<game>/afterglow[.exe]).
    let game_exe = lib.with_file_name(crate::layout::con_name());
    let argv = match c_args(&game_exe, &game_args) {
        Ok(v) => v,
        Err(e) => {
            eprintln!("afterglow: {}", e);
            return 1;
        }
    };
    match call_library(&lib, argv) {
        Ok(code) => code,
        Err(e) => {
            eprintln!("afterglow: {}: {}", crate::util::show(&lib), e);
            1
        }
    }
}

#[cfg(unix)]
fn call_library(lib: &Path, mut argv: Vec<CString>) -> Result<i32, String> {
    use std::os::unix::ffi::OsStrExt;
    let path = CString::new(lib.as_os_str().as_bytes()).map_err(|_| "path contains a NUL byte")?;
    let dl = crate::sys::LoadedLib::open(&path).ok_or_else(crate::sys::dl_error)?;
    let fun = dl.sym(c"afterglow_game_main");
    if fun.is_null() {
        return Err(crate::sys::dl_error());
    }
    // SAFETY: afterglow_game_main is the game library's C entry point; the C string path is valid.
    let entry: unsafe extern "C" fn(std::os::raw::c_int, *mut *mut std::os::raw::c_char) -> std::os::raw::c_int =
        unsafe { std::mem::transmute(fun) };
    // Keep the library mapped: game threads may still be running as the process exits.
    std::mem::forget(dl);
    let mut ptrs: Vec<*mut std::os::raw::c_char> = argv.iter_mut().map(|a| a.as_ptr() as *mut _).collect();
    ptrs.push(std::ptr::null_mut());
    // SAFETY: `entry` is the loaded game's main and `ptrs` is a NUL-terminated argv for this call.
    let code = unsafe { entry((ptrs.len() - 1) as std::os::raw::c_int, ptrs.as_mut_ptr()) };
    Ok(code)
}

#[cfg(windows)]
fn call_library(lib: &Path, mut argv: Vec<CString>) -> Result<i32, String> {
    let Some(dl) = crate::sys::LoadedLib::open_path(lib) else {
        return Err(format!("LoadLibraryW failed ({})", std::io::Error::last_os_error()));
    };
    let fun = dl.sym(c"afterglow_game_main");
    if fun.is_null() {
        return Err("afterglow_game_main is not exported".to_string());
    }
    // SAFETY: afterglow_game_main is the game DLL's exported C entry point.
    let entry: unsafe extern "C" fn(std::os::raw::c_int, *mut *mut std::os::raw::c_char) -> std::os::raw::c_int =
        unsafe { std::mem::transmute(fun) };
    // Keep the library mapped: game threads may still be running as the process exits.
    std::mem::forget(dl);
    let mut ptrs: Vec<*mut std::os::raw::c_char> = argv.iter_mut().map(|a| a.as_ptr() as *mut _).collect();
    ptrs.push(std::ptr::null_mut());
    // SAFETY: `entry` is the loaded game's main and `ptrs` is a NUL-terminated argv for this call.
    let code = unsafe { entry((ptrs.len() - 1) as std::os::raw::c_int, ptrs.as_mut_ptr()) };
    Ok(code)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn loader_args_are_distinct_from_launcher_play() {
        let v = |s: &[&str]| s.iter().map(|x| x.to_string()).collect::<Vec<_>>();
        assert!(is_play_loader(&v(&["--play", "/g/sa/image/image.bin"])));
        assert!(is_play_loader(&v(&["--play", "--check-online", "--user", "u"])));
        assert!(!is_play_loader(&v(&["--play"])));
        assert!(!is_play_loader(&v(&["--play", "--game", "g"])));
        assert!(!is_play_loader(&v(&["--simulate"])));
    }

    #[test]
    fn library_resolution_uses_the_image_game_dir() {
        let d = crate::util::TestDir::new("loader_resolve");
        let game = d.path().join("game");
        let img = game.join("sa/image/image.bin");
        std::fs::create_dir_all(img.parent().unwrap()).unwrap();
        let lib = game.join(crate::layout::game_lib_name());
        std::fs::write(&lib, b"x").unwrap();
        let args = vec![img.to_string_lossy().into_owned(), "--romfs".into(), "r".into()];
        assert_eq!(resolve_game_lib(Path::new("/nonexistent/afterglow"), d.path(), &args), Some(lib));
    }

    #[test]
    fn library_resolution_joins_a_relative_image_to_cwd() {
        let d = crate::util::TestDir::new("loader_relative");
        let lib = d.path().join(crate::layout::game_lib_name());
        std::fs::write(&lib, b"x").unwrap();
        let args = vec!["sa/image/image.bin".to_string(), "--romfs".into(), "r".into()];
        let got = resolve_game_lib(Path::new("/nonexistent/afterglow"), d.path(), &args);
        assert!(got.as_deref().is_some_and(Path::is_absolute), "{got:?}");
        assert_eq!(got, Some(lib));
    }

    #[test]
    fn non_ascii_args_round_trip_as_utf8() {
        let arg = "C:\\Users\\Ελένη\\game".to_string();
        let v = c_args(Path::new("C:/game/afterglow.exe"), std::slice::from_ref(&arg)).unwrap();
        assert_eq!(v[1].to_str().unwrap(), arg);
    }

    #[test]
    fn console_flag_is_stripped_before_the_call() {
        let (a, want) = take_console(&["img".into(), "--console".into(), "--romfs".into()]);
        assert_eq!(a, vec!["img".to_string(), "--romfs".to_string()]);
        assert!(want);
        let (a, want) = take_console(&["img".into()]);
        assert_eq!(a, vec!["img".to_string()]);
        assert!(!want);
    }
}
