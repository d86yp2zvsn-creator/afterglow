//! (afterglow) The small things every part of the launcher needs: the files it reads and writes, and the paths it prints.
//! Shared filesystem, string trimming, and environment helpers.
use std::fs;
use std::io::Read;
use std::path::{Component, Path, PathBuf};

pub fn is_file(p: &Path) -> bool {
    p.is_file()
}

pub fn is_dir(p: &Path) -> bool {
    p.is_dir()
}

/// The last write time in nanoseconds (0 = no file): of two builds, the newer one is the one to start.
pub fn written(p: &Path) -> u128 {
    fs::metadata(p)
        .and_then(|m| m.modified())
        .ok()
        .and_then(|t| t.duration_since(std::time::UNIX_EPOCH).ok())
        .map(|d| d.as_nanos())
        .unwrap_or(0)
}

/// The folder a path is in ("" for a path with no folder above it).
pub fn parent(p: &Path) -> PathBuf {
    p.parent().map(Path::to_path_buf).unwrap_or_default()
}

/// The path absolute, without a trailing separator (it is quoted on a command line).
pub fn full<P: AsRef<Path>>(p: P) -> PathBuf {
    let p = p.as_ref();
    let joined = if p.is_absolute() {
        p.to_path_buf()
    } else {
        std::env::current_dir().unwrap_or_default().join(p)
    };
    normalize(&joined)
}

fn normalize(p: &Path) -> PathBuf {
    let mut out = PathBuf::new();
    for c in p.components() {
        match c {
            Component::CurDir => {}
            Component::ParentDir => {
                out.pop();
            }
            other => out.push(other.as_os_str()),
        }
    }
    out
}

/// A text file, at most 64 KiB of it, without a byte order mark (UTF-16LE as PowerShell and Notepad's "Unicode" write it).
pub fn read_text(p: &Path) -> Option<String> {
    let mut f = fs::File::open(p).ok()?;
    let mut buf = vec![0u8; 65536];
    let n = f.read(&mut buf).ok()?;
    buf.truncate(n);
    if buf.starts_with(&[0xEF, 0xBB, 0xBF]) {
        return Some(String::from_utf8_lossy(&buf[3..]).into_owned());
    }
    if buf.starts_with(&[0xFF, 0xFE]) {
        let units: Vec<u16> = buf[2..].chunks_exact(2).map(|c| u16::from_le_bytes([c[0], c[1]])).collect();
        return Some(String::from_utf16_lossy(&units));
    }
    Some(String::from_utf8_lossy(&buf).into_owned())
}

/// Creates a directory and any missing parent directories.
pub fn make_dirs(dir: &Path) {
    if dir.as_os_str().is_empty() || is_dir(dir) {
        return;
    }
    make_dirs(&parent(dir));
    let _ = fs::create_dir(dir);
}

pub fn write_text(p: &Path, text: &str) -> bool {
    make_dirs(&parent(p));
    fs::write(p, text.as_bytes()).is_ok()
}

/// Trims spaces, tabs, line endings, and surrounding quotes.
pub fn trim(s: &str) -> String {
    s.trim_matches(|c| matches!(c, ' ' | '\t' | '\r' | '\n' | '"')).to_string()
}

/// A setting of the launcher's own environment ("" = not set).
pub fn env(name: &str) -> String {
    std::env::var(name).unwrap_or_default()
}

/// p is root or inside it.
pub fn under(p: &Path, root: &Path) -> bool {
    !root.as_os_str().is_empty() && p.starts_with(root)
}

/// The path as the log and the messages write it.
pub fn show(p: &Path) -> String {
    p.to_string_lossy().into_owned()
}

pub fn executable_file(p: &Path) -> bool {
    if !is_file(p) { return false; }
    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;
        fs::metadata(p).map(|m| m.permissions().mode() & 0o111 != 0).unwrap_or(false)
    }
    #[cfg(not(unix))]
    { true }
}

fn find_in_path(name: &str) -> Option<PathBuf> {
    if name.contains('/') || name.contains('\\') {
        let p = PathBuf::from(name);
        return if executable_file(&p) { Some(p) } else { None };
    }
    let path = std::env::var_os("PATH")?;
    for dir in std::env::split_paths(&path) {
        let cand = dir.join(name);
        if executable_file(&cand) { return Some(cand); }
    }
    None
}

fn python_path_candidates(windows: bool) -> &'static [&'static str] {
    if windows { &["python3.exe", "python.exe"] } else { &["python3"] }
}

/// Resolve the Python used by Lift and Build: the root's bundled toolchain/python (or sibling
/// `<root>/../toolchain/python` when `root` is `<bundle>/converter`) first, then AG_PYTHON, then
/// python3 on PATH (with a python.exe fallback on Windows).
/// `prefix` is the caller's message label, such as "afterglow:" or "Lift:".
pub fn resolve_python(root: &Path, prefix: &str) -> Result<PathBuf, String> {
    let exe = if cfg!(windows) { "python.exe" } else { "python" };
    let expected = root.join("toolchain").join("python").join(exe);
    if is_file(&expected) { return Ok(expected); }
    let sibling = root.parent().map(|p| p.join("toolchain").join("python").join(exe));
    if let Some(ref s) = sibling {
        if is_file(s) { return Ok(s.clone()); }
    }
    let expected_desc = match sibling {
        Some(ref s) => format!("{} or {}", show(&expected), show(s)),
        None => show(&expected),
    };
    if let Ok(ag) = std::env::var("AG_PYTHON") {
        let ag = ag.trim();
        if !ag.is_empty() {
            let p = PathBuf::from(ag);
            if is_file(&p) { return Ok(p); }
            if let Some(found) = find_in_path(ag) { return Ok(found); }
            return Err(format!(
                "{prefix} Python was not found: AG_PYTHON is {} but is not executable; expected {}",
                show(&p), expected_desc
            ));
        }
    }
    if let Some(found) = python_path_candidates(cfg!(windows)).iter().find_map(|name| find_in_path(name)) {
        return Ok(found);
    }
    Err(format!(
        "{prefix} Python was not found: expected {} (or set AG_PYTHON or put python3 on PATH).",
        expected_desc
    ))
}

#[cfg(test)]
mod python_resolve_tests {
    use super::*;

    #[test]
    fn windows_path_falls_back_from_python3_to_python_exe() {
        assert_eq!(python_path_candidates(true), &["python3.exe", "python.exe"]);
        assert_eq!(python_path_candidates(false), &["python3"]);
    }

    #[test]
    fn bundled_python_wins_before_ag_python() {
        let d = TestDir::new("python_resolve");
        let exe = if cfg!(windows) { "python.exe" } else { "python" };
        let expected = d.join("toolchain").join("python").join(exe);
        fs::create_dir_all(expected.parent().unwrap()).unwrap();
        fs::write(&expected, b"placeholder").unwrap();
        assert_eq!(resolve_python(&d, "afterglow:"), Ok(expected.clone()));
        // Converter passes <bundle>/converter while make_bundle.py places toolchain/python at <bundle>/toolchain/python.
        let conv = d.join("converter");
        fs::create_dir_all(&conv).unwrap();
        assert_eq!(resolve_python(&conv, "Lift:"), Ok(expected));
    }
}

/// A folder of the test's own under the build's target dir: tests write there, never /tmp (a machine's /tmp may be small
/// or shared), and it goes when it is dropped.
pub struct TestDir(PathBuf);

impl TestDir {
    pub fn new(name: &str) -> TestDir {
        let base = std::env::var_os("CARGO_TARGET_DIR")
            .map(PathBuf::from)
            .unwrap_or_else(|| PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("target"));
        let dir = base.join("ag-tests").join(format!("{}-{}", name, std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        let _ = fs::create_dir_all(&dir);
        TestDir(dir)
    }
    pub fn path(&self) -> &Path {
        &self.0
    }
}

impl Drop for TestDir {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.0);
    }
}

impl std::ops::Deref for TestDir {
    type Target = Path;
    fn deref(&self) -> &Path {
        &self.0
    }
}
