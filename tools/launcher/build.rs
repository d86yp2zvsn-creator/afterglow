// Native C/C++ FFI pieces linked into the Rust launcher: ooz's Kraken decoder, botmatch_text.cpp (with zlib), and host SDL pad reading.
use std::path::{Path, PathBuf};

// zlib.h: libz-sys prints its include dir (DEP_Z_INCLUDE); when it does not, the source beside its own build script
fn zlib_include() -> Option<PathBuf> {
    if let Ok(d) = std::env::var("DEP_Z_INCLUDE") {
        let p = PathBuf::from(d);
        if p.join("zlib.h").is_file() {
            return Some(p);
        }
    }
    let home = std::env::var("CARGO_HOME")
        .ok()
        .map(PathBuf::from)
        .or_else(|| std::env::var_os("HOME").map(|h| PathBuf::from(h).join(".cargo")))?;
    for registry in std::fs::read_dir(home.join("registry").join("src")).ok()? {
        let dirs = std::fs::read_dir(registry.ok()?.path()).ok()?;
        for d in dirs.flatten() {
            let d = d.path();
            if !d.file_name()?.to_string_lossy().starts_with("libz-sys-") {
                continue;
            }
            for c in ["src/zlib/zlib.h", "src/zlib-ng/zlib.h"] {
                let p = d.join(c);
                if p.is_file() {
                    return p.parent().map(PathBuf::from);
                }
            }
        }
    }
    None
}

// Windows: the launcher's icon and its manifest (launcher.rc: the sigil, per-monitor-v2 DPI, common controls 6) become the
// exe's .rsrc. windres comes with the mingw toolchain; when it is not there the build goes on and says so.
fn run_windres(w: &Path, rc: &Path, here: &Path, repo: &Path, out: &Path) -> bool {
    std::process::Command::new(w)
        .arg("-I")
        .arg(here)
        .arg("-I")
        .arg(repo.join("branding"))
        .arg("-O")
        .arg("coff")
        .arg("-o")
        .arg(out)
        .arg(rc)
        .status()
        .map(|s| s.success())
        .unwrap_or(false)
}

// llvm-rc is the other resource compiler (MSVC targets do not ship windres). It
// takes the same includes and writes a COFF object link.exe/lld-link accept.
fn run_llvm_rc(w: &Path, rc: &Path, here: &Path, repo: &Path, out: &Path) -> bool {
    std::process::Command::new(w)
        .arg("/nologo")
        // launcher.rc has no preprocessor directives; this also keeps llvm-rc
        // from invoking a wrapped clang with host-only flags in nix.
        .arg("/no-preprocess")
        .arg(format!("/I{}", here.display()))
        .arg(format!("/I{}", repo.join("branding").display()))
        .arg("/fo")
        .arg(out)
        .arg(rc)
        .status()
        .map(|s| s.success())
        .unwrap_or(false)
}

fn compiler() -> Option<PathBuf> {
    let target = std::env::var("TARGET").ok()?;
    for name in [format!("CC_{}", target), format!("CC_{}", target.replace('-', "_")), "CC".to_string()] {
        if let Ok(cc) = std::env::var(&name) {
            if !cc.trim().is_empty() {
                return Some(PathBuf::from(cc));
            }
        }
    }
    None
}

fn resource_object(rc: &Path, out: &Path, here: &Path, repo: &Path) -> Option<PathBuf> {
    let mut windres: Vec<PathBuf> = Vec::new();
    if let Ok(w) = std::env::var("WINDRES") {
        windres.push(PathBuf::from(w));
    }
    if let Some(cc) = compiler() {
        // (the compiler's own windres: x86_64-w64-mingw32-gcc -> x86_64-w64-mingw32-windres)
        if let Some(prefix) = cc.file_name().and_then(|n| n.to_str()).and_then(|n| n.strip_suffix("gcc")) {
            windres.push(cc.with_file_name(format!("{}windres", prefix)));
        }
    }
    windres.push(PathBuf::from("windres")); // (one on PATH)
    let mut llvm_rc: Vec<PathBuf> = Vec::new();
    if let Ok(w) = std::env::var("LLVM_RC") {
        llvm_rc.push(PathBuf::from(w));
    }
    llvm_rc.push(PathBuf::from("llvm-rc")); // (the MSVC path, and a fallback where windres is absent)
    let wind = windres.iter().find(|w| run_windres(w, rc, here, repo, out));
    let llvm = if wind.is_none() { llvm_rc.iter().find(|w| run_llvm_rc(w, rc, here, repo, out)) } else { None };
    match (wind, llvm) {
        (Some(w), _) | (_, Some(w)) => {
            println!("cargo:warning=resources from {}: {}", rc.display(), w.display());
            Some(out.to_path_buf())
        }
        (None, None) => {
            println!(
                "cargo:warning=no resource compiler (windres: {windres:?}; llvm-rc: {llvm_rc:?}): {} gets no resources",
                rc.display()
            );
            None
        }
    }
}

fn windows_resources(here: &Path, repo: &Path) {
    let rc = here.join("launcher.rc");
    let ico = repo.join("branding").join("afterglow.ico");
    let man = here.join("app.manifest");
    for f in [&rc, &ico, &man] {
        println!("cargo:rerun-if-changed={}", f.display());
    }
    let out_dir = PathBuf::from(std::env::var("OUT_DIR").unwrap());

    // The full resource script carries the icon and a non-default manifest. gpui.lib
    // already carries the default manifest in every bin, so only the two CLI
    // executables get this object; afterglow-launcher gets the icon alone.
    let launcher_res = out_dir.join("launcher_res.o");
    if let Some(obj) = resource_object(&rc, &launcher_res, here, repo) {
        println!("cargo:rustc-link-arg-bin=ag_launcher={}", obj.display());
        println!("cargo:rustc-link-arg-bin=online_package_test={}", obj.display());
    }

    // afterglow-launcher gets the icon alone: a second manifest would make
    // ld report `.rsrc merge failure: multiple non-default manifests`.
    let icon_rc = out_dir.join("icon_only.rc");
    std::fs::write(&icon_rc, "1 ICON \"afterglow.ico\"\n").unwrap();
    let icon_res = out_dir.join("icon_only.o");
    if let Some(obj) = resource_object(&icon_rc, &icon_res, here, repo) {
        println!("cargo:rustc-link-arg-bin=afterglow-launcher={}", obj.display());
    }
}

// The commit a binary was built from: AFTERGLOW_GIT_COMMIT (CI/Nix) first, else `git rev-parse HEAD` of the repo above
// tools/launcher (+ "-dirty" when the work tree has changes); no `.git` (Nix lib.fileset) is "unknown", never a failure.
fn git_commit(repo: &Path) -> String {
    println!("cargo:rerun-if-env-changed=AFTERGLOW_GIT_COMMIT");
    if let Ok(c) = std::env::var("AFTERGLOW_GIT_COMMIT") {
        let c = c.trim();
        if !c.is_empty() {
            return c.to_string();
        }
    }
    let git = repo.join(".git");
    if !git.exists() {
        return "unknown".to_string();
    }
    println!("cargo:rerun-if-changed={}", git.join("HEAD").display());
    if let Ok(head) = std::fs::read_to_string(git.join("HEAD")) {
        if let Some(r) = head.trim().strip_prefix("ref: ") {
            println!("cargo:rerun-if-changed={}", git.join(r).display());
        }
    }
    let run = |args: &[&str]| std::process::Command::new("git").arg("-C").arg(repo).args(args).output().ok();
    let sha = match run(&["rev-parse", "HEAD"]) {
        Some(o) if o.status.success() => String::from_utf8_lossy(&o.stdout).trim().to_string(),
        _ => return "unknown".to_string(),
    };
    if sha.is_empty() {
        return "unknown".to_string();
    }
    let dirty = run(&["status", "--porcelain"]).is_some_and(|o| o.status.success() && !o.stdout.is_empty());
    if dirty {
        format!("{}-dirty", sha)
    } else {
        sha
    }
}

// Unix time of the release commit: AFTERGLOW_GIT_COMMIT_TIME (CI) first, else `git log -1 --format=%ct`; unknown stays unset.
fn git_commit_time(repo: &Path) -> Option<u64> {
    println!("cargo:rerun-if-env-changed=AFTERGLOW_GIT_COMMIT_TIME");
    if let Ok(t) = std::env::var("AFTERGLOW_GIT_COMMIT_TIME") {
        let t = t.trim();
        if !t.is_empty() {
            return Some(t.parse().unwrap_or_else(|_| panic!("AFTERGLOW_GIT_COMMIT_TIME is not unix seconds: {t}")));
        }
    }
    if !repo.join(".git").exists() {
        return None;
    }
    let out = std::process::Command::new("git").arg("-C").arg(repo).args(["log", "-1", "--format=%ct"]).output().ok()?;
    if !out.status.success() {
        return None;
    }
    String::from_utf8_lossy(&out.stdout).trim().parse().ok()
}

fn main() {
    let here = PathBuf::from(std::env::var("CARGO_MANIFEST_DIR").unwrap()); // <repo>/tools/launcher
    let repo = here.parent().unwrap().parent().unwrap().to_path_buf();
    println!("cargo:rustc-env=AG_GIT_SHA={}", git_commit(&repo));
    if let Some(t) = git_commit_time(&repo) {
        println!("cargo:rustc-env=AG_GIT_COMMIT_TIME={}", t);
    }
    let ooz = repo.join("third_party").join("ooz");
    for f in [here.join("botmatch_text.cpp"), ooz.join("kraken.cpp"), ooz.join("stdafx.h")] {
        println!("cargo:rerun-if-changed={}", f.display());
    }

    // ooz: suppress upstream warnings in vendored sources.
    cc::Build::new()
        .cpp(true)
        .warnings(false)
        .flag("-w")
        .include(&ooz)
        .file(ooz.join("bitknit.cpp"))
        .file(ooz.join("lzna.cpp"))
        .compile("ooz");

    // Bot Match text mod (botmatch_text.cpp includes kraken.cpp)
    let zinc = zlib_include().unwrap_or_else(|| panic!("zlib.h was not found: libz-sys should have brought it"));
    let mut b = cc::Build::new();
    b.cpp(true)
        .std("c++17")
        .warnings(true)
        .flag("-Wall")
        .flag_if_supported("-Wextra")
        .include(&ooz)
        .include(&zinc)
        .file(here.join("botmatch_text.cpp"));
    b.compile("ag_botmatch");

    // The C++ above needs zlib (uncompress, compress2, compressBound). libz-sys links it in one of two ways: when it
    // builds zlib from source (the static feature; no system zlib found, or a Windows target) it sets DEP_Z_ROOT and
    // ships libz.a under <root>/lib; when nixpkgs' crate override points it at the system zlib via pkg-config, DEP_Z_ROOT
    // is unset and only the shared libz is on the link line. Follow whichever libz-sys chose: static from its build dir,
    // else the system -lz.
    match std::env::var("DEP_Z_ROOT") {
        Ok(root) => {
            let lib = PathBuf::from(root).join("lib");
            if lib.is_dir() {
                println!("cargo:rustc-link-search=native={}", lib.display());
            }
            println!("cargo:rustc-link-lib=static=z");
        }
        Err(_) => println!("cargo:rustc-link-lib=z"),
    }

    // "Test my controller": the game's own controller reading (host/hos_sdl.c, host/pad_sdl.c) and hid_map.h's rules, with
    // hid_ffi.c answering what they take from the game's host. On Linux they are built against host/posix (windows.h,
    // xinput.h, win32_posix.c); the Windows target uses the real headers and links no SDL (both load it at run time).
    let windows = std::env::var("TARGET").map(|t| t.contains("windows")).unwrap_or(false);
    let shim = here.join("pad_shim.h");
    let mut pads = cc::Build::new();
    pads.warnings(true)
        .flag("-Wall")
        .flag_if_supported("-Wextra")
        .flag_if_supported("-Wno-cpp") // (nix gcc defines _FORTIFY_SOURCE, and the shim is force-included before any -O)
        .define("HOS_H", None) // Omit game-runtime parts of hos.h
        .include(&here)
        .include(repo.join("host"))
        .file(here.join("hid_ffi.c"))
        .file(repo.join("host").join("hos_sdl.c"))
        .file(repo.join("host").join("pad_sdl.c"));
    if !windows {
        // POSIX Win32-API shims and signal guards for host SDL sources.
        pads.include(repo.join("host").join("posix")).file(here.join("posix_shims.c"));
    }
    if pads.get_compiler().is_like_msvc() {
        pads.flag("/std:c17").flag(format!("/FI{}", shim.display()));
    } else {
        pads.flag("-include").flag(shim.to_str().unwrap());
    }
    for f in [here.join("hid_ffi.c"), here.join("pad_shim.h"), here.join("posix_shims.c")] {
        println!("cargo:rerun-if-changed={}", f.display());
    }
    for f in [repo.join("host/hid_map.h"), repo.join("host/hos_sdl.c"), repo.join("host/pad_sdl.c")] {
        println!("cargo:rerun-if-changed={}", f.display());
    }
    pads.compile("ag_pad");

    if windows {
        windows_resources(&here, &repo);
    }
}
