// Native C/C++ FFI pieces linked into the Rust launcher: the host runtime and Vulkan renderer archives,
// botmatch_text.cpp (with zlib), and the pad rules/helpers.
use std::path::{Path, PathBuf};
use std::process::Command;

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

// Windows: launcher.rc adds the icon and manifest (RT_MANIFEST ID 1, Common-Controls 6, PerMonitorV2).
// windres or llvm-rc turns it into the exe's .rsrc; when neither exists the build warns and continues.
fn run_windres(w: &Path, rc: &Path, here: &Path, repo: &Path, out: &Path) -> bool {
    Command::new(w)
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
    Command::new(w)
        .arg("/nologo")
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
        if let Some(prefix) = cc.file_name().and_then(|n| n.to_str()).and_then(|n| n.strip_suffix("gcc")) {
            windres.push(cc.with_file_name(format!("{}windres", prefix)));
        }
    }
    windres.push(PathBuf::from("windres"));
    let mut llvm_rc: Vec<PathBuf> = Vec::new();
    if let Ok(w) = std::env::var("LLVM_RC") {
        llvm_rc.push(PathBuf::from(w));
    }
    llvm_rc.push(PathBuf::from("llvm-rc"));
    let is_msvc = std::env::var("CARGO_CFG_TARGET_ENV").as_deref() == Ok("msvc");
    let wind = if is_msvc { None } else { windres.iter().find(|w| run_windres(w, rc, here, repo, out)) };
    let llvm = if wind.is_none() { llvm_rc.iter().find(|w| run_llvm_rc(w, rc, here, repo, out)) } else { None };
    match (wind, llvm) {
        (Some(_), _) | (_, Some(_)) => Some(out.to_path_buf()),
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

    // gpui_platform enables gpui's windows-manifest feature, whose build script adds a native
    // resource library (gpui.lib / libgpui.a) carrying a second RT_MANIFEST ID 1. Shadow that
    // name with an empty archive on the link search path so only our manifest links.
    let shadow = out_dir.join("no_gpui_manifest");
    let _ = std::fs::remove_dir_all(&shadow);
    std::fs::create_dir_all(&shadow).unwrap();
    let empty_c = shadow.join("gpui_manifest_shadow.c");
    std::fs::write(&empty_c, "int afterglow_gpui_manifest_shadow(void) { return 0; }\n").unwrap();
    cc::Build::new()
        .cargo_metadata(false)
        .out_dir(&shadow)
        .file(&empty_c)
        .compile("gpui");
    println!("cargo:rustc-link-search=native={}", shadow.display());

    // One resource object per bin, manifest RT_MANIFEST ID 1 plus icon; each bin links it once.
    let launcher_res = out_dir.join("launcher_res.o");
    if let Some(obj) = resource_object(&rc, &launcher_res, here, repo) {
        for bin in ["afterglow", "online_package_test"] {
            println!("cargo:rustc-link-arg-bin={bin}={}", obj.display());
        }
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
    let run = |args: &[&str]| Command::new("git").arg("-C").arg(repo).args(args).output().ok();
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
    let out = Command::new("git").arg("-C").arg(repo).args(["log", "-1", "--format=%ct"]).output().ok()?;
    if !out.status.success() {
        return None;
    }
    String::from_utf8_lossy(&out.stdout).trim().parse().ok()
}

// Release channel of a shipped build: AFTERGLOW_BUILD_CHANNEL (CI) is stable or prerelease; unset or empty emits nothing.
fn build_channel() {
    println!("cargo:rerun-if-env-changed=AFTERGLOW_BUILD_CHANNEL");
    let Ok(v) = std::env::var("AFTERGLOW_BUILD_CHANNEL") else { return };
    let v = v.trim().to_ascii_lowercase();
    match v.as_str() {
        "" => {}
        "stable" | "prerelease" => println!("cargo:rustc-env=AG_BUILD_CHANNEL={v}"),
        other => panic!("AFTERGLOW_BUILD_CHANNEL is not stable or prerelease: {other}"),
    }
}

fn require_tool(name: &str) {
    match Command::new(name).arg("--version").output() {
        Ok(o) if o.status.success() => {}
        Ok(o) => panic!(
            "afterglow launcher build: {name} did not run ({}): {}",
            o.status,
            String::from_utf8_lossy(&o.stderr).trim()
        ),
        Err(e) if e.kind() == std::io::ErrorKind::NotFound => {
            panic!("afterglow launcher build: {name} not found on PATH (needed to build the host library and renderer)")
        }
        Err(e) => panic!("afterglow launcher build: could not run {name}: {e}"),
    }
}

fn python_command() -> String {
    for name in ["python3", "python"] {
        if let Ok(o) = Command::new(name).arg("--version").output() {
            if o.status.success() {
                return name.to_string();
            }
        }
    }
    panic!("afterglow launcher build: python3 or python not found on PATH (needed to build the host library and renderer)");
}

fn run_script(py: &str, repo: &Path, script: &str, args: &[&str], label: &str) {
    let out = Command::new(py)
        .arg(script)
        .args(args)
        .current_dir(repo)
        .env("PYTHONUTF8", "1")
        .output()
        .unwrap_or_else(|e| panic!("afterglow launcher build: could not run {py} {script}: {e}"));
    if !out.status.success() {
        let mut detail = String::from_utf8_lossy(&out.stdout).into_owned();
        detail.push_str(&String::from_utf8_lossy(&out.stderr));
        let n = detail.len();
        if n > 6000 {
            let mut start = n - 6000;
            while start < n && !detail.is_char_boundary(start) {
                start += 1;
            }
            detail = detail[start..].to_string();
        }
        panic!("afterglow launcher build: {label} failed ({})\n{}", out.status, detail.trim_end());
    }
}

// pkg-config --libs for the host archive's system dependencies on Linux/macOS.
fn emit_pkg_config_libs(repo: &Path, mac: bool) {
    let mut pkgs = vec!["sdl2", "libavcodec", "libswscale", "libswresample", "libavutil", "opus", "openssl"];
    if mac {
        pkgs.remove(0);
        for keg in ["openssl@4", "openssl@3", "openssl"] {
            let pc = PathBuf::from(std::env::var("HOMEBREW_PREFIX").unwrap_or_else(|_| "/opt/homebrew".into()))
                .join("opt")
                .join(keg)
                .join("lib")
                .join("pkgconfig");
            if pc.is_dir() {
                let old = std::env::var("PKG_CONFIG_PATH").unwrap_or_default();
                let val = if old.is_empty() { pc.display().to_string() } else { format!("{}:{old}", pc.display()) };
                std::env::set_var("PKG_CONFIG_PATH", val);
                break;
            }
        }
    }
    if Command::new("pkg-config").args(["--exists", "libzstd"]).current_dir(repo).output()
        .is_ok_and(|o| o.status.success())
    {
        pkgs.push("libzstd");
    }
    let out = Command::new("pkg-config")
        .arg("--libs")
        .args(&pkgs)
        .current_dir(repo)
        .output()
        .unwrap_or_else(|e| panic!("afterglow launcher build: pkg-config not found on PATH: {e}"));
    if !out.status.success() {
        panic!(
            "afterglow launcher build: pkg-config --libs {} failed: {}",
            pkgs.join(" "),
            String::from_utf8_lossy(&out.stderr).trim()
        );
    }
    let text = String::from_utf8_lossy(&out.stdout);
    let mut searches = Vec::new();
    for tok in text.split_whitespace() {
        if let Some(dir) = tok.strip_prefix("-L") {
            println!("cargo:rustc-link-search=native={dir}");
            searches.push(dir.to_string());
        } else if let Some(lib) = tok.strip_prefix("-l") {
            println!("cargo:rustc-link-lib=dylib={lib}");
        }
    }
    for dir in searches {
        println!("cargo:rustc-link-arg=-Wl,-rpath,{dir}");
        println!("cargo:rustc-link-arg-tests=-Wl,-rpath,{dir}");
    }
    for lib in ["pthread", "dl", "m"] {
        if !mac || lib != "dl" {
            println!("cargo:rustc-link-lib=dylib={lib}");
        }
    }
    if mac {
        for fw in ["CoreFoundation", "IOKit"] {
            println!("cargo:rustc-link-lib=framework={fw}");
        }
    }
}

// A debug (-O0) C build under distro fortify flags warns that _FORTIFY_SOURCE needs optimization;
// compiling these small helpers at -O1 keeps the hardening active and the build quiet.
fn c_debug_opt(b: &mut cc::Build) {
    if std::env::var("OPT_LEVEL").as_deref() == Ok("0") {
        b.opt_level(1);
    }
}

fn main() {
    let here = PathBuf::from(std::env::var("CARGO_MANIFEST_DIR").unwrap()); // <repo>/tools/launcher
    let repo = here.parent().unwrap().parent().unwrap().to_path_buf();
    let out_dir = PathBuf::from(std::env::var("OUT_DIR").unwrap());
    let target = std::env::var("TARGET").unwrap_or_default();
    let windows = target.contains("windows");
    let mac = target.contains("apple-darwin");
    println!("cargo:rerun-if-env-changed=AG_ZSTD_SRC");

    println!("cargo:rustc-env=AG_GIT_SHA={}", git_commit(&repo));
    if let Some(t) = git_commit_time(&repo) {
        println!("cargo:rustc-env=AG_GIT_COMMIT_TIME={}", t);
    }
    build_channel();

    // Bot Match text mod (botmatch_text.cpp calls host hos_kraken_decode)
    let zinc = zlib_include().unwrap_or_else(|| panic!("zlib.h was not found: libz-sys should have brought it"));
    let mut b = cc::Build::new();
    b.cpp(true)
        .std("c++17")
        .warnings(true)
        .flag("-Wall")
        .flag_if_supported("-Wextra")
        .include(&zinc)
        .file(here.join("botmatch_text.cpp"));
    c_debug_opt(&mut b);
    b.compile("ag_botmatch");
    println!("cargo:rerun-if-changed={}", here.join("botmatch_text.cpp").display());

    // Follow whichever libz-sys chose: static from its build dir, else the system -lz.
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

    // "Test my controller": hid_map.h's rules and SDL loading helpers; host/pad_sdl.c and host/hos_sdl.c
    // come from the host archive. POSIX signal guards stay launcher-side.
    let mut pads = cc::Build::new();
    pads.warnings(true)
        .flag("-Wall")
        .flag_if_supported("-Wextra")
        .include(&here)
        .include(repo.join("host"));
    if !windows {
        pads.include(repo.join("host").join("posix")).file(here.join("posix_shims.c"));
        println!("cargo:rerun-if-changed={}", here.join("posix_shims.c").display());
    }
    pads.file(here.join("hid_ffi.c"));
    println!("cargo:rerun-if-changed={}", here.join("hid_ffi.c").display());
    if pads.get_compiler().is_like_msvc() {
        pads.flag("/std:c17");
    }
    c_debug_opt(&mut pads);
    pads.compile("ag_pad");

    // The online start's bridge (`--ag-bridge`), so that no second program has to be shipped.
    let bridge_c = repo.join("tools").join("bridge").join("ag_bridge.c");
    let mut bridge = cc::Build::new();
    bridge.define("main", "ag_bridge_main").file(&bridge_c);
    c_debug_opt(&mut bridge);
    bridge.compile("ag_bridge");
    println!("cargo:rerun-if-changed={}", bridge_c.display());
    if windows {
        println!("cargo:rustc-link-lib=dylib=ws2_32");
        windows_resources(&here, &repo);
    }

    // Refresh checks for the host/renderer inputs outside tools/launcher.
    for p in ["host", "gpu/vk", "gpu/compat", "third_party/ooz", "scripts", "lifter", "third_party/a64-kit"] {
        println!("cargo:rerun-if-changed={}", repo.join(p).display());
    }

    let py = python_command();
    require_tool("clang");
    require_tool("clang++");

    // Host archive + Vulkan renderer archive, built into OUT_DIR by the game's own scripts.
    let work = out_dir.join("host");
    std::fs::create_dir_all(&work).unwrap();
    let work_s = work.to_string_lossy().into_owned();
    run_script(
        &py,
        &repo,
        "scripts/build.py",
        &["--lib", "--runtime-only", "--work", &work_s],
        "host library build",
    );
    run_script(
        &py,
        &repo,
        "scripts/build_vk.py",
        &["--static", "--work", &work_s],
        "Vulkan renderer archive build",
    );
    let lib_dir = work.join("lib");
    let host_name = if target.contains("msvc") { "afterglow_host.lib" } else { "libafterglow_host.a" };
    let vk_name = if target.contains("msvc") { "afterglow_vk.lib" } else { "libafterglow_vk.a" };
    let host_path = lib_dir.join(host_name);
    let vk_path = lib_dir.join(vk_name);
    for (path, label) in [(&host_path, "host library"), (&vk_path, "Vulkan renderer archive")] {
        if !path.is_file() {
            panic!("afterglow launcher build: {label} was not produced at {}", path.display());
        }
    }
    println!("cargo:rustc-link-search=native={}", lib_dir.display());
    println!("cargo:rustc-link-lib=static:+whole-archive=afterglow_host");
    println!("cargo:rustc-link-lib=static=afterglow_vk");

    if target.contains("msvc") {
        // Windows MSVC: link the static dependency libraries build.py's win_build knows about.
        let query = "import sys; sys.path.insert(0, 'scripts'); import win_build; \nprint('@@LIBS'); print('\\n'.join(win_build.deps(sys.argv[1], make=False)[1])); print('@@SYS'); print('\\n'.join(win_build.SYSTEM_LIBS))";
        let out = Command::new(&py)
            .args(["-c", query, &work_s])
            .current_dir(&repo)
            .env("PYTHONUTF8", "1")
            .output()
            .unwrap_or_else(|e| panic!("afterglow launcher build: could not query win_build.deps: {e}"));
        if !out.status.success() {
            panic!(
                "afterglow launcher build: win_build.deps failed: {}",
                String::from_utf8_lossy(&out.stderr).trim()
            );
        }
        let text = String::from_utf8_lossy(&out.stdout);
        let mut section = "";
        for line in text.lines().map(str::trim).filter(|l| !l.is_empty()) {
            if line == "@@LIBS" || line == "@@SYS" {
                section = line;
            } else if section == "@@LIBS" {
                if line.ends_with(".lib") && Path::new(line).is_file() {
                    println!("cargo:rustc-link-arg={line}");
                } else if line.ends_with(".res") && Path::new(line).is_file() {
                    println!("cargo:rustc-link-arg-bin=afterglow={line}");
                }
            } else if section == "@@SYS" && line != "ntdll" {
                println!("cargo:rustc-link-lib=dylib={line}");
            }
        }
        println!("cargo:rustc-link-arg-bin=afterglow=/DEF:{}", lib_dir.join("afterglow_host.def").display());
        // ooz's C++ new[]/delete[] come from the static C++ runtime (build.py compiles it /MT).
        println!("cargo:rustc-link-arg=libcpmt.lib");
    } else if windows {
        // MinGW: static sysroot libraries, Windows import libraries and the host export list.
        let sysroot = std::env::var("RX_WIN_SYSROOT").unwrap_or_default();
        if !sysroot.is_empty() {
            println!("cargo:rustc-link-search=native={}", Path::new(&sysroot).join("lib").display());
        }
        for l in ["SDL2", "avcodec", "swscale", "swresample", "avutil", "opus", "ssl", "crypto"] {
            println!("cargo:rustc-link-lib=dylib={l}");
        }
        let zstd_dir = work.join("deps").join("zstd");
        if zstd_dir.join("libzstd.a").is_file() {
            println!("cargo:rustc-link-search=native={}", zstd_dir.display());
            println!("cargo:rustc-link-lib=static=zstd");
        } else if !sysroot.is_empty() && Path::new(&sysroot).join("lib").join("libzstd.a").is_file() {
            println!("cargo:rustc-link-lib=static=zstd");
        }
        println!("cargo:rustc-link-lib=static=pthread");
        for l in ["ws2_32", "winmm", "ole32", "avrt", "bcrypt", "psapi", "dwmapi", "shlwapi", "gdi32", "user32", "kernel32", "advapi32", "shell32", "synchronization"] {
            println!("cargo:rustc-link-lib=dylib={l}");
        }
        if target.ends_with("-gnu") {
            println!("cargo:rustc-link-arg=-static-libstdc++");
            println!("cargo:rustc-link-arg=-static-libgcc");
        }
        println!("cargo:rustc-link-arg-bin=afterglow={}", lib_dir.join("afterglow_host.def").display());
    } else {
        emit_pkg_config_libs(&repo, mac);
        if mac {
            println!("cargo:rustc-link-arg=-Wl,-U,_hos_spawn_tour_frame");
            println!(
                "cargo:rustc-link-arg-bin=afterglow=-Wl,-exported_symbols_list,{}",
                lib_dir.join("afterglow_host.exports.macos").display()
            );
        } else {
            // Game modules find host symbols in the executable (afterglow_game.so's weak stubs).
            println!(
                "cargo:rustc-link-arg-bin=afterglow=-Wl,--export-dynamic-symbol-list={}",
                lib_dir.join("afterglow_host.exports").display()
            );
        }
    }
}
