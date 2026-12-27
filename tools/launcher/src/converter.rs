//! (afterglow) The converter: check a game dump, lift its code to C with the bundled Python, compile the chunks with
//! the bundled clang, and link the game or the split game library. The orchestration is in Rust; the lifter stays
//! Python, run by `<bundle>/toolchain/python/python` or a dev Python.
use std::collections::{BTreeMap, HashMap, HashSet, VecDeque};
use std::fs::{self, File, OpenOptions};
use std::io::{BufRead, BufReader, Read, Write};
use std::path::{Path, PathBuf};
use std::process::{Child, Command, Stdio};
use std::sync::mpsc;
use std::time::Instant;

use serde_json::{json, Value};
use sha2::{Digest, Sha256};

use crate::convert::code;
use crate::util::{full, is_dir, is_file, resolve_python, show};

pub const GAME_BUILD: &str = "14925e87e1acd4d5";
const MODULES: [&str; 3] = ["main", "subsdk0", "sdk"];
const STATE: &str = "converter_state.json";
const GB: f64 = (1u64 << 30) as f64;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Refused(pub String);
impl std::fmt::Display for Refused {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result { f.write_str(&self.0) }
}
impl std::error::Error for Refused {}

#[derive(Debug, Clone)]
pub(crate) struct Fail {
    pub code: i32,
    pub message: Option<String>,
}
impl Fail {
    fn failed(msg: impl Into<String>) -> Fail { Fail { code: code::FAILED, message: Some(msg.into()) } }
    fn coded(code: i32, msg: impl Into<String>) -> Fail { Fail { code, message: Some(msg.into()) } }
    fn silent(code: i32) -> Fail { Fail { code, message: None } }
}

/// One converter bundle: its folder and parsed `manifest.json`.
#[derive(Debug, Clone)]
pub struct Bundle {
    pub dir: PathBuf,
    pub manifest: Value,
}

/// The closest bundle folder for a converter path: the path itself when it is a folder, its parent, or up to two
/// parents above a converter executable (e.g. `<root>/converter/manifest.json` -> `<root>/converter`).
pub fn resolve_bundle(tool: &Path) -> Option<PathBuf> {
    let t = full(tool);
    let mut dirs: Vec<PathBuf> = Vec::new();
    if t.is_dir() {
        dirs.push(t.clone());
    }
    if t.file_name().and_then(|n| n.to_str()) == Some("manifest.json") {
        if let Some(p) = t.parent() { dirs.push(p.to_path_buf()); }
    }
    if let Some(p) = t.parent() { dirs.push(p.to_path_buf()); }
    if let Some(p) = t.parent().and_then(|p| p.parent()) { dirs.push(p.to_path_buf()); }
    let mut seen = HashSet::new();
    for d in dirs {
        if !seen.insert(d.clone()) { continue; }
        if is_file(&d.join("manifest.json")) {
            return Some(full(&d));
        }
    }
    None
}

pub fn bundle_available(tool: &Path) -> bool { resolve_bundle(tool).is_some() }

impl Bundle {
    pub fn load(dir: &Path) -> Result<Bundle, String> {
        let dir = full(dir);
        let path = dir.join("manifest.json");
        let text = fs::read_to_string(&path).map_err(|e| format!("cannot read {}: {e}", show(&path)))?;
        let manifest: Value = serde_json::from_str(&text).map_err(|e| format!("{} is not valid JSON: {e}", show(&path)))?;
        let manifest = if manifest.is_object() { manifest } else { return Err(format!("{} is not a JSON object", show(&path))) };
        Ok(Bundle { dir, manifest })
    }
    pub fn is_mingw(&self) -> bool { self.manifest.get("toolchain").and_then(Value::as_str) == Some("mingw") }
    fn str_field(&self, key: &str) -> Option<String> {
        self.manifest.get(key).and_then(|v| v.as_str()).map(str::to_string)
    }
    fn array_field(&self, key: &str) -> Vec<String> {
        self.manifest.get(key).and_then(Value::as_array).map(|a| a.iter().filter_map(|v| match v {
            Value::String(s) => Some(s.clone()),
            Value::Number(n) => Some(n.to_string()),
            _ => None,
        }).collect()).unwrap_or_default()
    }
    fn num_field(&self, key: &str, default: f64) -> f64 {
        self.manifest.get(key).and_then(|v| v.as_f64()).unwrap_or(default)
    }
    fn flags(&self, which: &str) -> Vec<String> {
        self.manifest.get("flags").and_then(|f| f.get(which)).and_then(Value::as_array).map(|a| {
            a.iter().filter_map(|v| v.as_str().map(str::to_string)).collect()
        }).unwrap_or_default()
    }
    /// A bundled tool path (`bin/<tools[name]>`; `lld`/`cxxfilt` defaults and `tool_suffix` from the manifest).
    pub fn tool(&self, name: &str) -> PathBuf {
        let from_map = self.manifest.get("tools").and_then(|t| t.get(name)).and_then(Value::as_str)
            .filter(|s| !s.is_empty()).map(str::to_string);
        let file = from_map.unwrap_or_else(|| {
            let base = match name {
                "lld" => "lld-link",
                "cxxfilt" => "llvm-cxxfilt",
                _ => name,
            };
            let suffix = self.manifest.get("tool_suffix").and_then(Value::as_str).unwrap_or(".exe");
            format!("{base}{suffix}")
        });
        self.dir.join("bin").join(file)
    }
    pub fn lift_sig(&self) -> Value { self.manifest.get("lift_sig").cloned().unwrap_or(Value::Null) }
    pub fn version(&self) -> Value { self.manifest.get("version").cloned().unwrap_or(Value::Null) }
    pub fn host_sig(&self) -> Value { self.manifest.get("host_sig").cloned().unwrap_or(Value::Null) }
}

#[derive(Debug, Clone)]
pub struct Dump {
    pub base: PathBuf,
    pub exefs: PathBuf,
    pub romfs: PathBuf,
    pub build_ids: HashMap<String, String>,
}

/// The folder holding `exefs` and `romfs`: the game folder, its `base`, or a `romfs` whose parent is the game folder.
pub fn find_base(game: &Path) -> Result<PathBuf, Refused> {
    let raw = show(game);
    let trimmed = raw.trim().trim_matches('"');
    let base = full(Path::new(trimmed));
    if is_file(&base) {
        let ext = base.extension().and_then(|e| e.to_str()).map(|e| format!(".{}", e.to_ascii_lowercase())).unwrap_or_default();
        if matches!(ext.as_str(), ".nsp" | ".xci" | ".nup" | ".nca") {
            return Err(Refused(format!(
                "{} is a packed game file. This tool reads the unpacked game folder (the one holding base\\exefs\\main and base\\romfs); unpacking a {} needs your own keys and is not done here.",
                show(&base), ext
            )));
        }
        return Err(Refused(format!("{} is a file, not the game folder.", show(&base))));
    }
    for cand in [base.join("base"), base.clone()] {
        if is_file(&cand.join("exefs").join("main")) {
            return Ok(cand);
        }
    }
    if base.file_name().and_then(|n| n.to_str()) == Some("romfs") {
        if let Some(parent) = base.parent() {
            if is_file(&parent.join("exefs").join("main")) {
                return Ok(parent.to_path_buf());
            }
        }
    }
    Err(Refused(format!(
        "No game found in {} (No game dump found: expected the folder \"THE DUSKBLOODS NETWORK TEST VER\" (with base\\exefs\\main and base\\romfs)).",
        show(&base)
    )))
}

pub fn nso_header(path: &Path) -> Result<[u8; 0x100], Refused> {
    let mut buf = [0u8; 0x100];
    let ok = File::open(path).and_then(|mut f| f.read_exact(&mut buf)).is_ok();
    if !ok || &buf[..4] != b"NSO0" {
        return Err(Refused(format!("{} is not a Switch executable (NSO).", show(path))));
    }
    Ok(buf)
}

fn u32_at(b: &[u8], off: usize) -> u32 {
    u32::from_le_bytes([b[off], b[off + 1], b[off + 2], b[off + 3]])
}

fn lz4_block_decompress(src: &[u8], expected: usize) -> Result<Vec<u8>, String> {
    let mut out: Vec<u8> = Vec::with_capacity(expected);
    let mut i = 0usize;
    while i < src.len() {
        let token = src[i]; i += 1;
        let mut lit = (token >> 4) as usize;
        if lit == 15 {
            loop {
                if i >= src.len() { return Err("truncated literal length".to_string()); }
                let b = src[i]; i += 1;
                lit += b as usize;
                if b != 255 { break; }
            }
        }
        if i + lit > src.len() { return Err("truncated literals".to_string()); }
        out.extend_from_slice(&src[i..i + lit]);
        i += lit;
        if i >= src.len() { break; }
        if i + 2 > src.len() { return Err("truncated match offset".to_string()); }
        let offset = u16::from_le_bytes([src[i], src[i + 1]]) as usize;
        i += 2;
        if offset == 0 || offset > out.len() { return Err("bad match offset".to_string()); }
        let mut mlen = (token & 0x0f) as usize + 4;
        if (token & 0x0f) == 15 {
            loop {
                if i >= src.len() { return Err("truncated match length".to_string()); }
                let b = src[i]; i += 1;
                mlen += b as usize;
                if b != 255 { break; }
            }
        }
        for _ in 0..mlen {
            let b = out[out.len() - offset];
            out.push(b);
        }
    }
    if out.len() != expected {
        return Err(format!("unpacked {} bytes, expected {}", out.len(), expected));
    }
    Ok(out)
}

pub fn check_segments(path: &Path, head: &[u8; 0x100]) -> Result<(), Refused> {
    let raw = fs::read(path).map_err(|e| Refused(format!("cannot read {}: {e}", show(path))))?;
    let flags = u32_at(head, 0xC);
    for i in 0..3usize {
        let foff = u32_at(head, 0x10 + 0x10 * i) as usize;
        let size = u32_at(head, 0x18 + 0x10 * i) as usize;
        let csize = u32_at(head, 0x60 + 4 * i) as usize;
        let end = foff.saturating_add(csize).min(raw.len());
        let slice = if foff <= raw.len() { &raw[foff..end] } else { &[] };
        let mut data: Vec<u8> = slice.to_vec();
        if flags & (1 << i) != 0 {
            data = lz4_block_decompress(slice, size).map_err(|e| {
                Refused(format!("{} is damaged (segment {} cannot be unpacked: {}): dump the game again.", show(path), i, e))
            })?;
        }
        if flags & (8 << i) != 0 {
            let digest = Sha256::digest(&data);
            let want = &head[0xA0 + 0x20 * i..0xC0 + 0x20 * i];
            if digest.as_slice() != want {
                return Err(Refused(format!(
                    "{} is damaged (segment {} does not match its hash): dump the game again.", show(path), i
                )));
            }
        }
    }
    Ok(())
}

/// The dump's build ids from the NSO headers only; check_dump also checks romfs and unpacks every segment.
pub fn dump_header(game: &Path) -> Result<Dump, Refused> {
    let base = find_base(game)?;
    let exefs = base.join("exefs");
    let romfs = base.join("romfs");
    let mut ids = HashMap::new();
    for m in MODULES {
        let p = exefs.join(m);
        if !is_file(&p) {
            return Err(Refused(format!("{} is missing: the ExeFS dump is incomplete: the dump is incomplete.", show(&p))));
        }
        let head = nso_header(&p)?;
        let raw = &head[0x40..0x60];
        let end = raw.iter().rposition(|&b| b != 0).map(|i| i + 1).unwrap_or(0);
        ids.insert(m.to_string(), hex::encode(&raw[..end]));
    }
    let main_id = ids.get("main").map(String::as_str).unwrap_or("");
    if !main_id.starts_with(GAME_BUILD) {
        let shown = if main_id.is_empty() { "(none)".to_string() } else { main_id.chars().take(16).collect() };
        return Err(Refused(format!(
            "This is not the supported game version: main has build id {}, this tool needs {} (THE DUSKBLOODS NETWORK TEST, the version the beta plays). Nothing was changed.",
            shown, GAME_BUILD
        )));
    }
    Ok(Dump { base, exefs, romfs, build_ids: ids })
}

pub fn check_dump(game: &Path) -> Result<Dump, Refused> {
    let Dump { base, exefs, romfs, build_ids: ids } = dump_header(game)?;
    let romfs_ok = is_dir(&romfs) && fs::read_dir(&romfs).map(|mut r| r.next().is_some()).unwrap_or(false);
    if !romfs_ok {
        return Err(Refused(format!("{} is missing or empty: the ExeFS dump is incomplete: the dump is incomplete.", show(&romfs))));
    }
    for m in MODULES {
        let p = exefs.join(m);
        let head = nso_header(&p)?;
        check_segments(&p, &head)?;
    }
    Ok(Dump { base, exefs, romfs, build_ids: ids })
}

// ---- processor level ------------------------------------------------------------------------------------------------
const V3: [&str; 8] = ["avx", "avx2", "bmi", "bmi2", "fma", "f16c", "lzcnt", "movbe"];
const V2: [&str; 4] = ["cx16", "popcnt", "sse4.2", "ssse3"];

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum March { V2, V3 }
impl March {
    pub fn parse(s: &str) -> Option<March> { match s { "v2" => Some(March::V2), "v3" => Some(March::V3), _ => None } }
    pub fn as_str(self) -> &'static str { match self { March::V2 => "v2", March::V3 => "v3" } }
}

pub fn cpu_features() -> HashSet<String> {
    #[cfg(any(target_arch = "x86", target_arch = "x86_64"))]
    {
        let mut have = HashSet::new();
        if std::is_x86_feature_detected!("cmpxchg16b") { have.insert("cx16".to_string()); }
        if std::is_x86_feature_detected!("popcnt") { have.insert("popcnt".to_string()); }
        if std::is_x86_feature_detected!("sse4.2") { have.insert("sse4.2".to_string()); }
        if std::is_x86_feature_detected!("ssse3") { have.insert("ssse3".to_string()); }
        if std::is_x86_feature_detected!("avx") { have.insert("avx".to_string()); }
        if std::is_x86_feature_detected!("avx2") { have.insert("avx2".to_string()); }
        if std::is_x86_feature_detected!("bmi1") { have.insert("bmi".to_string()); }
        if std::is_x86_feature_detected!("bmi2") { have.insert("bmi2".to_string()); }
        if std::is_x86_feature_detected!("fma") { have.insert("fma".to_string()); }
        if std::is_x86_feature_detected!("f16c") { have.insert("f16c".to_string()); }
        if std::is_x86_feature_detected!("lzcnt") { have.insert("lzcnt".to_string()); }
        if std::is_x86_feature_detected!("movbe") { have.insert("movbe".to_string()); }
        have
    }
    #[cfg(not(any(target_arch = "x86", target_arch = "x86_64")))]
    {
        HashSet::new()
    }
}

fn march_flags(mut flags: Vec<String>, march: March) -> Vec<String> {
    if march == March::V2 {
        flags = flags.into_iter().filter(|f| f != "-mfma")
            .map(|f| if f == "-march=x86-64-v3" { "-march=x86-64-v2".to_string() } else { f }).collect();
    }
    flags
}

pub fn chunk_flags(bundle: &Bundle, march: March) -> Vec<String> {
    march_flags(bundle.flags("chunk"), march)
}

pub fn gen_flags(bundle: &Bundle, march: March) -> Vec<String> {
    march_flags(bundle.flags("gen"), march)
}

fn check_cpu_with(march: March, detect: impl Fn(&str) -> bool) -> Result<March, Refused> {
    let lack2: Vec<&str> = V2.iter().copied().filter(|f| !detect(f)).collect();
    if !lack2.is_empty() {
        return Err(Refused(format!("This processor lacks {}, which every build needs.", lack2.join(", "))));
    }
    let lack3: Vec<&str> = V3.iter().copied().filter(|f| !detect(f)).collect();
    if march == March::V3 && !lack3.is_empty() {
        return Err(Refused(format!(
            "This processor lacks {}, which the default build uses. Start again with --march v2: a build for this processor with the same results, slower.",
            lack3.join(", ")
        )));
    }
    Ok(if lack3.is_empty() { March::V3 } else { March::V2 })
}

pub fn check_cpu(_bundle: &Bundle, march: March) -> Result<March, Refused> {
    let have = cpu_features();
    check_cpu_with(march, |f| have.contains(f))
}

// ---- state and JSON formatting --------------------------------------------------------------------------------------
#[derive(Debug, Clone, Default)]
pub struct State { pub fields: Vec<(String, Value)> }
impl State {
    pub fn get(&self, k: &str) -> Option<&Value> { self.fields.iter().find(|(n, _)| n == k).map(|(_, v)| v) }
    pub fn set(&mut self, k: &str, v: Value) {
        if let Some((_, old)) = self.fields.iter_mut().find(|(n, _)| n == k) { *old = v; }
        else { self.fields.push((k.to_string(), v)); }
    }
    pub fn remove(&mut self, k: &str) { self.fields.retain(|(n, _)| n != k); }
    fn as_json(&self) -> Value {
        let mut m = serde_json::Map::new();
        for (k, v) in &self.fields { m.insert(k.clone(), v.clone()); }
        Value::Object(m)
    }
}
fn state_from_value(v: &Value) -> State {
    let mut st = State::default();
    if let Value::Object(m) = v {
        for (k, v) in m { st.fields.push((k.clone(), v.clone())); }
    }
    st
}
pub fn load_state(out: &Path) -> State {
    let p = out.join(STATE);
    let Ok(text) = fs::read_to_string(&p) else { return State::default(); };
    let Ok(v) = serde_json::from_str::<Value>(&text) else { return State::default(); };
    state_from_value(&v)
}
pub fn save_state(out: &Path, st: &State) -> Result<(), String> {
    let tmp = out.join(format!("{}.tmp", STATE));
    let dst = out.join(STATE);
    let mut text = String::new();
    py_pretty(&st.as_json(), 0, &mut text);
    if let Err(e) = fs::write(&tmp, text.as_bytes()) {
        let _ = fs::remove_file(&tmp);
        return Err(format!("cannot write {}: {e}", show(&tmp)));
    }
    if let Err(e) = fs::rename(&tmp, &dst) {
        let _ = fs::remove_file(&dst);
        if let Err(e2) = fs::rename(&tmp, &dst) {
            let _ = fs::remove_file(&tmp);
            return Err(format!("cannot replace {}: {e} ({e2})", show(&dst)));
        }
    }
    Ok(())
}

fn py_quote(s: &str) -> String {
    let mut out = String::from("\"");
    for c in s.chars() {
        match c {
            '"' => out.push_str("\\\""),
            '\\' => out.push_str("\\\\"),
            '\u{08}' => out.push_str("\\b"),
            '\u{0c}' => out.push_str("\\f"),
            '\n' => out.push_str("\\n"),
            '\r' => out.push_str("\\r"),
            '\t' => out.push_str("\\t"),
            c if (c as u32) < 0x20 => out.push_str(&format!("\\u{:04x}", c as u32)),
            c if (c as u32) > 0x7e => {
                let cp = c as u32;
                if cp <= 0xffff { out.push_str(&format!("\\u{:04x}", cp)); }
                else {
                    let x = cp - 0x10000;
                    out.push_str(&format!("\\u{:04x}\\u{:04x}", 0xD800 + (x >> 10), 0xDC00 + (x & 0x3FF)));
                }
            }
            c => out.push(c),
        }
    }
    out.push('"');
    out
}

fn py_num(n: &serde_json::Number) -> String {
    if n.is_i64() || n.is_u64() { return n.to_string(); }
    let f = n.as_f64().unwrap_or(0.0);
    let mut s = format!("{:?}", f);
    if !s.contains('.') && !s.contains('e') && !s.contains('E') { s.push_str(".0"); }
    s
}

fn py_pretty(v: &Value, level: usize, out: &mut String) {
    match v {
        Value::Null => out.push_str("null"),
        Value::Bool(b) => out.push_str(if *b { "true" } else { "false" }),
        Value::Number(n) => out.push_str(&py_num(n)),
        Value::String(s) => out.push_str(&py_quote(s)),
        Value::Array(a) => {
            if a.is_empty() { out.push_str("[]"); return; }
            out.push_str("[\n");
            for (i, item) in a.iter().enumerate() {
                out.push_str(&" ".repeat(level + 1));
                py_pretty(item, level + 1, out);
                if i + 1 < a.len() { out.push(','); }
                out.push('\n');
            }
            out.push_str(&" ".repeat(level));
            out.push(']');
        }
        Value::Object(m) => {
            if m.is_empty() { out.push_str("{}"); return; }
            out.push_str("{\n");
            for (i, (k, val)) in m.iter().enumerate() {
                out.push_str(&" ".repeat(level + 1));
                out.push_str(&py_quote(k));
                out.push_str(": ");
                py_pretty(val, level + 1, out);
                if i + 1 < m.len() { out.push(','); }
                out.push('\n');
            }
            out.push_str(&" ".repeat(level));
            out.push('}');
        }
    }
}

/// `converter_progress.json`, byte-compatible with `scripts/progress.py`'s `Compile`.
pub struct ProgressWriter {
    path: Option<PathBuf>,
    pub count: usize,
    weight_total: f64,
    weight_done: f64,
    compiled: f64,
    pub done: usize,
    seeded: usize,
    rate: f64,
    eta: Option<f64>,
    step: &'static str,
    finished: bool,
    target: Option<String>,
    jobs: usize,
    t0: f64,
    samples: VecDeque<(f64, f64)>,
    clock: Box<dyn FnMut() -> f64>,
}
const WINDOW: f64 = 150.0;
impl ProgressWriter {
    pub fn new(out: &Path, jobs: usize, target: &Path) -> ProgressWriter {
        let start = Instant::now();
        let clock: Box<dyn FnMut() -> f64> = Box::new(move || start.elapsed().as_secs_f64());
        Self::with_clock(out, jobs, Some(show(target)), clock)
    }
    pub fn with_clock(out: &Path, jobs: usize, target: Option<String>, mut clock: Box<dyn FnMut() -> f64>) -> ProgressWriter {
        let path = out.join("converter_progress.json");
        let now = clock();
        let mut p = ProgressWriter {
            path: Some(path), count: 0, weight_total: 1.0, weight_done: 0.0, compiled: 0.0,
            done: 0, seeded: 0, rate: 0.0, eta: None, step: "compile", finished: false,
            target, jobs, t0: now, samples: VecDeque::new(), clock,
        };
        p.samples.push_back((now, 0.0));
        p.write();
        p
    }
    pub fn new_with_now(out: &Path, jobs: usize, target: Option<String>, start: Instant) -> ProgressWriter {
        let clock: Box<dyn FnMut() -> f64> = Box::new(move || start.elapsed().as_secs_f64());
        let mut p = Self::with_clock(out, jobs, target, clock);
        let _ = &mut p;
        p
    }
    pub fn elapsed(&mut self) -> f64 { (self.clock)() - self.t0 }
    pub fn percent(&self) -> usize {
        // (percent uses no clock; elapsed not needed)
        if self.count == 0 { return if self.finished { 100 } else { 0 }; }
        let v = 100.0 * self.weight_done / self.weight_total;
        let r = (v * 1.0).round_ties_even() as i64;
        r.clamp(0, 100) as usize
    }
    pub fn plan(&mut self, count: usize, weight_total: f64) {
        self.count = count;
        self.weight_total = if weight_total > 0.0 { weight_total } else if count > 0 { count as f64 } else { 1.0 };
        self.write();
    }
    fn sample(&mut self, now: f64) {
        self.samples.push_back((now, self.compiled));
        let keep = std::cmp::max(2, self.jobs + 1);
        while self.samples.len() > keep && now - self.samples[1].0 >= WINDOW {
            self.samples.pop_front();
        }
        if let Some(&(t0, w0)) = self.samples.front() {
            if now > t0 {
                let recent = (self.compiled - w0) / (now - t0);
                let avg = if now > self.t0 { self.compiled / (now - self.t0) } else { 0.0 };
                self.rate = recent.max(avg);
            }
        }
    }
    pub fn add(&mut self, weight: f64) {
        self.done += 1;
        self.weight_done += weight;
        self.compiled += weight;
        let now = (self.clock)();
        self.sample(now);
        let left = (self.weight_total - self.weight_done).max(0.0);
        self.eta = if self.rate > 0.0 { Some(left / self.rate) } else { None };
        self.write();
    }
    pub fn linking(&mut self) {
        self.step = "link";
        self.eta = None;
        self.write();
    }
    pub fn finish(&mut self) {
        self.finished = true;
        self.write();
    }
    fn state_json(&mut self) -> String {
        let elapsed = self.elapsed();
        let elapsed_r = (elapsed * 10.0).round_ties_even() / 10.0;
        let pct = self.percent();
        let eta = match self.eta { Some(e) => {
            let r = (e * 10.0).round_ties_even() / 10.0;
            format!("{:.1}", r)
        }, None => "null".to_string() };
        let target = match &self.target { Some(t) => py_quote(t), None => "null".to_string() };
        format!(
            "{{\"step\": {}, \"done\": {}, \"total\": {}, \"percent\": {}, \"eta_seconds\": {}, \"elapsed\": {:.1}, \"seeded\": {}, \"jobs\": {}, \"target\": {}, \"finished\": {}, \"failed\": false}}",
            py_quote(self.step), self.done, self.count, pct, eta, elapsed_r, self.seeded, self.jobs, target,
            if self.finished { "true" } else { "false" }
        )
    }
    fn write(&mut self) {
        let Some(path) = self.path.clone() else { return; };
        let json = self.state_json();
        let tmp = PathBuf::from(format!("{}.tmp{}", show(&path), std::process::id()));
        let res = fs::write(&tmp, json.as_bytes()).and_then(|_| fs::rename(&tmp, &path).or_else(|_| {
            let _ = fs::remove_file(&path);
            fs::rename(&tmp, &path)
        }));
        if res.is_err() {
            let _ = fs::remove_file(&tmp);
        }
    }
}

// ---- resources ------------------------------------------------------------------------------------------------------
pub fn dir_size(path: &Path) -> u64 {
    let mut total = 0u64;
    let Ok(rd) = fs::read_dir(path) else { return 0; };
    for e in rd.flatten() {
        let p = e.path();
        if let Ok(ft) = e.file_type() {
            if ft.is_dir() {
                total = total.saturating_add(dir_size(&p));
            } else if let Ok(m) = e.metadata() {
                total = total.saturating_add(m.len());
            }
        }
    }
    total
}

pub fn memory() -> (u64, u64) {
    #[cfg(windows)]
    {
        #[repr(C)]
        struct MemStatus { length: u32, load: u32, phys: u64, avail_phys: u64, page: u64, avail_page: u64, virt: u64, avail_virt: u64, avail_ext: u64 }
        extern "system" { fn GlobalMemoryStatusEx(lp: *mut MemStatus) -> i32; }
        let mut m = MemStatus { length: std::mem::size_of::<MemStatus>() as u32, load: 0, phys: 0, avail_phys: 0, page: 0, avail_page: 0, virt: 0, avail_virt: 0, avail_ext: 0 };
        if unsafe { GlobalMemoryStatusEx(&mut m) } != 0 { return (m.phys, m.avail_phys); }
        (0, 0)
    }
    #[cfg(not(windows))]
    { (0, 0) }
}

pub fn default_jobs(per_job_gb: f64) -> usize {
    #[cfg(windows)]
    {
        let (_, avail) = memory();
        let cpus = std::thread::available_parallelism().map(|n| n.get()).unwrap_or(2) as i64;
        let by_mem = ((avail as f64 / GB) * 0.8 / per_job_gb) as i64;
        let n = std::cmp::max(1, std::cmp::min(cpus - 1, by_mem));
        n.max(1) as usize
    }
    #[cfg(not(windows))]
    { let _ = per_job_gb; 1 }
}

pub fn peak_mem() -> (u64, u64) {
    #[cfg(windows)]
    {
        #[repr(C)]
        #[derive(Default)]
        struct ProcessMemoryCounters { cb: u32, faults: u32, peak_ws: usize, ws: usize, qpp: usize, qp: usize, qnpp: usize, qnp: usize, commit: usize, peak_commit: usize }
        extern "system" {
            fn GetCurrentProcess() -> *mut std::ffi::c_void;
            fn K32GetProcessMemoryInfo(handle: *mut std::ffi::c_void, counters: *mut ProcessMemoryCounters, cb: u32) -> i32;
        }
        let mut m = ProcessMemoryCounters::default();
        m.cb = std::mem::size_of::<ProcessMemoryCounters>() as u32;
        if unsafe { K32GetProcessMemoryInfo(GetCurrentProcess(), &mut m, m.cb) } != 0 {
            return (m.peak_ws as u64, m.peak_commit as u64);
        }
        (0, 0)
    }
    #[cfg(not(windows))]
    { (0, 0) }
}

#[cfg(windows)]
fn peak_mem_child(child: &Child) -> (u64, u64) {
    use std::os::windows::io::AsRawHandle;
    #[repr(C)]
    #[derive(Default)]
    struct ProcessMemoryCounters { cb: u32, faults: u32, peak_ws: usize, ws: usize, qpp: usize, qp: usize, qnpp: usize, qnp: usize, commit: usize, peak_commit: usize }
    extern "system" { fn K32GetProcessMemoryInfo(handle: *mut std::ffi::c_void, counters: *mut ProcessMemoryCounters, cb: u32) -> i32; }
    let mut m = ProcessMemoryCounters::default();
    m.cb = std::mem::size_of::<ProcessMemoryCounters>() as u32;
    let h = child.as_raw_handle();
    if unsafe { K32GetProcessMemoryInfo(h as *mut std::ffi::c_void, &mut m, m.cb) } != 0 {
        return (m.peak_ws as u64, m.peak_commit as u64);
    }
    (0, 0)
}
#[cfg(not(windows))]
fn peak_mem_child(_child: &Child) -> (u64, u64) { (0, 0) }

fn existing_ancestor(p: &Path) -> PathBuf {
    let mut c = full(p);
    loop {
        if c.exists() { return c; }
        if !c.pop() { break; }
    }
    std::env::current_dir().unwrap_or_else(|_| PathBuf::from("."))
}

pub fn disk_free(path: &Path) -> u64 {
    let probe = existing_ancestor(path);
    #[cfg(windows)]
    {
        use std::os::windows::ffi::OsStrExt;
        extern "system" { fn GetDiskFreeSpaceExW(dir: *const u16, avail: *mut u64, total: *mut u64, free: *mut u64) -> i32; }
        let wide: Vec<u16> = probe.as_os_str().encode_wide().chain(std::iter::once(0)).collect();
        let (mut avail, mut total, mut free) = (0u64, 0u64, 0u64);
        if unsafe { GetDiskFreeSpaceExW(wide.as_ptr(), &mut avail, &mut total, &mut free) } != 0 {
            return avail;
        }
        0
    }
    #[cfg(not(windows))]
    {
        let out = Command::new("df").arg("-Pk").arg(&probe).output();
        if let Ok(o) = out {
            let text = String::from_utf8_lossy(&o.stdout);
            if let Some(line) = text.lines().rev().find(|l| !l.trim().is_empty()) {
                let cols: Vec<&str> = line.split_whitespace().collect();
                if cols.len() >= 4 {
                    if let Ok(kb) = cols[3].parse::<u64>() { return kb.saturating_mul(1024); }
                }
            }
        }
        0
    }
}

fn drive_of(path: &Path) -> String {
    let s = show(&full(path));
    if cfg!(windows) {
        if s.len() >= 2 && s.as_bytes()[1] == b':' { return s[..2].to_string(); }
        return s;
    }
    "/".to_string()
}

// ---- emitter / child processes --------------------------------------------------------------------------------------
pub(crate) struct Emitter<'a> {
    report: &'a mut dyn FnMut(&str),
    log: Option<PathBuf>,
}
impl<'a> Emitter<'a> {
    fn new(report: &'a mut dyn FnMut(&str), log: Option<PathBuf>) -> Emitter<'a> {
        Emitter { report, log }
    }
    fn say(&mut self, msg: &str) {
        let mut lines: Vec<&str> = msg.split('\n').collect();
        if lines.last() == Some(&"") { lines.pop(); }
        for line in lines {
            (self.report)(line);
            if let Some(p) = &self.log {
                if let Some(parent) = p.parent() { let _ = fs::create_dir_all(parent); }
                if let Ok(mut f) = OpenOptions::new().create(true).append(true).open(p) {
                    let _ = writeln!(f, "{}", line);
                }
            }
        }
    }
}

fn windows_flags(cmd: &mut Command) {
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        cmd.creation_flags(0x0800_0000 | 0x0000_4000);
    }
    #[cfg(not(windows))]
    { let _ = cmd; }
}

fn child_env(cmd: &mut Command, bundle: &Bundle) {
    let sep = if cfg!(windows) { ";" } else { ":" };
    let old = std::env::var("PATH").unwrap_or_default();
    cmd.env("PATH", format!("{}{}{}", show(&bundle.dir.join("bin")), sep, old));
    cmd.env("A64_LZ4_DLL", show(&bundle.dir.join("bin").join("lz4.dll")));
    cmd.env("PYTHONDONTWRITEBYTECODE", "1");
    cmd.env("PYTHONUNBUFFERED", "1");
    cmd.env("PYTHONIOENCODING", "utf-8");
}

/// The lift knobs of a `--fast` bundle (manifest `lift_env`), for the lift alone.
fn lift_env(cmd: &mut Command, bundle: &Bundle) {
    if let Some(Value::Object(m)) = bundle.manifest.get("lift_env") {
        for (k, v) in m {
            if let (true, Some(v)) = (k.starts_with("AG_LIFT_"), v.as_str()) { cmd.env(k, v); }
        }
    }
}

/// The bundle's native-kernel pack: its prepare.py makes the sources from this lift. None: the bundle has none.
fn prepare_kernels(bundle: &Bundle, out: &Path, st: &mut State, say: &mut Emitter) -> Result<Option<PathBuf>, Fail> {
    let script = bundle.dir.join("kernels").join("prepare.py");
    if !is_file(&script) { return Ok(None); }
    let dst = out.join("sa").join("build").join("kernels");
    let sig = json!({"kernels": bundle.manifest.get("kernels_sig"), "lift": st.get("lift")});
    if st.get("kernels") == Some(&sig) && is_dir(&dst) { return Ok(Some(dst)); }
    st.remove("kernels");
    save_state(out, st).map_err(Fail::failed)?;
    say.say("Kernels: making the faster versions of the game's busiest functions ...");
    let python = resolve_python(&bundle.dir, "Kernels:").map_err(Fail::failed)?;
    let mut cmd = Command::new(&python);
    cmd.args([show(&script), show(&out.join("sa").join("gen")), show(&dst)]);
    child_env(&mut cmd, bundle);
    let mut last = String::new();
    let mut on_line = |line: &str| {
        if line.starts_with("kernels:") { say.say(line); }
        last = line.to_string();
    };
    match run_streaming(cmd, &mut on_line) {
        Ok((0, _, _)) => {}
        Ok(_) => return Err(Fail::failed(format!("Kernels: {last}"))),
        Err(e) => return Err(Fail::failed(format!("Kernels: {e}"))),
    }
    st.set("kernels", sig);
    save_state(out, st).map_err(Fail::failed)?;
    Ok(Some(dst))
}

fn spawn_line_readers(child: &mut Child, tx: mpsc::Sender<String>) {
    use std::sync::Arc;
    use std::sync::Mutex;
    let tx = Arc::new(Mutex::new(tx));
    let mut handles = Vec::new();
    for pipe in [
        child.stdout.take().map(|p| Box::new(p) as Box<dyn Read + Send>),
        child.stderr.take().map(|p| Box::new(p) as Box<dyn Read + Send>),
    ].into_iter().flatten() {
        let tx = Arc::clone(&tx);
        handles.push(std::thread::spawn(move || {
            let mut r = BufReader::new(pipe);
            let mut buf = Vec::new();
            loop {
                buf.clear();
                match r.read_until(b'\n', &mut buf) {
                    Ok(0) | Err(_) => break,
                    Ok(_) => {
                        while buf.last().is_some_and(|&b| b == b'\n' || b == b'\r') { buf.pop(); }
                        let s = String::from_utf8_lossy(&buf).into_owned();
                        if let Ok(g) = tx.lock() { if g.send(s).is_err() { break; } }
                    }
                }
            }
        }));
    }
    // (readers finish when the pipes close; the caller joins via drop/close)
    // Detach here: the channel closes when both Arc handles in the threads drop.
    drop(handles);
}

fn run_streaming(mut cmd: Command, say: &mut dyn FnMut(&str)) -> Result<(i32, u64, u64), String> {
    cmd.stdin(Stdio::null()).stdout(Stdio::piped()).stderr(Stdio::piped());
    windows_flags(&mut cmd);
    let mut child = cmd.spawn().map_err(|e| format!("cannot start: {e}"))?;
    let (tx, rx) = mpsc::channel::<String>();
    spawn_line_readers(&mut child, tx);
    for line in rx {
        say(&line);
    }
    let status = child.wait().map_err(|e| format!("wait failed: {e}"))?;
    let peak = peak_mem_child(&child);
    Ok((status.code().unwrap_or(1), peak.0, peak.1))
}

fn run_capture(cmd: Command) -> Result<(i32, String, u64), String> {
    run_capture_with_input(cmd, None)
}

fn run_capture_with_input(mut cmd: Command, input: Option<&str>) -> Result<(i32, String, u64), String> {
    cmd.stdin(if input.is_some() { Stdio::piped() } else { Stdio::null() })
        .stdout(Stdio::piped()).stderr(Stdio::piped());
    windows_flags(&mut cmd);
    let mut child = cmd.spawn().map_err(|e| format!("cannot start: {e}"))?;
    let (tx, rx) = mpsc::channel::<String>();
    spawn_line_readers(&mut child, tx);
    if let Some(text) = input {
        if let Some(mut stdin) = child.stdin.take() {
            let data = text.as_bytes().to_vec();
            std::thread::spawn(move || { let _ = stdin.write_all(&data); });
        }
    }
    let mut lines = Vec::new();
    for line in rx { lines.push(line); }
    let status = child.wait().map_err(|e| format!("wait failed: {e}"))?;
    let peak = peak_mem_child(&child);
    Ok((status.code().unwrap_or(1), lines.join("\n"), peak.0))
}

fn lift_done(bundle: &Bundle, dump: &Dump, out: &Path, st: &State) -> bool {
    if st.get("lift") != Some(&json!({"lift": bundle.lift_sig(), "main": dump.build_ids.get("main").cloned().unwrap_or_default()})) {
        return false;
    }
    if !is_file(&out.join("sa").join("image").join("image.bin")) { return false; }
    let gen = out.join("sa").join("gen");
    match fs::read_dir(&gen) {
        Ok(rd) => rd.flatten().any(|e| e.file_name().to_string_lossy().starts_with("code_")),
        Err(_) => false,
    }
}

/// The converted game in out is this bundle's: the lift is current and its host objects are the bundle's (host_sig).
/// A manifest without host_sig (made before it existed) can't tell, so only the lift counts.
pub(crate) fn game_current(bundle: &Bundle, dump: &Dump, out: &Path) -> bool {
    let st = load_state(out);
    lift_done(bundle, dump, out, &st) && host_current(bundle, &st)
        && march_of(&st).map_or(true, |m| !stamp_changed(st.get("pgo").map_or(st.get("flags"), |p| p.get("flags")),
                                                          &flags_stamp(bundle, m)))
}

/// The chunk and gen flags a compile for march uses: compile_all stamps them, game_current compares.
fn flags_stamp(bundle: &Bundle, march: March) -> Value {
    json!({"chunk": chunk_flags(bundle, march), "gen": gen_flags(bundle, march)})
}

/// st has a flags stamp and it differs from want (no stamp, or an empty one, is not a change).
fn flags_changed(st: &State, want: &Value) -> bool { stamp_changed(st.get("flags"), want) }

fn stamp_changed(have: Option<&Value>, want: &Value) -> bool {
    let truthy = have.map(|v| match v {
        Value::Object(m) => !m.is_empty(), Value::Array(a) => !a.is_empty(), Value::String(s) => !s.is_empty(),
        Value::Bool(b) => *b, Value::Number(n) => n.as_f64().unwrap_or(0.0) != 0.0, _ => false,
    }).unwrap_or(false);
    truthy && have != Some(want)
}

fn host_current(bundle: &Bundle, st: &State) -> bool {
    let want = bundle.host_sig();
    want.is_null() || st.get("done").and_then(|d| d.get("host_sig")) == Some(&want)
}

/// game_current for a converter tool path and a game folder (or its romfs); false without a bundle.
pub(crate) fn game_current_at(tool: &Path, game: &Path, out: &Path) -> bool {
    let Some(bundle) = resolve_bundle(tool).and_then(|d| Bundle::load(&d).ok()) else { return false };
    current_in(&bundle, game, out)
}

fn current_in(bundle: &Bundle, game: &Path, out: &Path) -> bool {
    match dump_header(game) {
        Ok(dump) => game_current(bundle, &dump, out),
        Err(_) => host_current(bundle, &load_state(out)), // (no exefs beside the romfs: the lift can't be judged)
    }
}

/// The march out was converted for: "done" records it; older conversions show it in the chunk flags stamp.
pub(crate) fn saved_march(out: &Path) -> Option<March> {
    march_of(&load_state(out))
}

fn march_of(st: &State) -> Option<March> {
    if let Some(m) = st.get("done").and_then(|d| d.get("march")).and_then(Value::as_str) {
        return March::parse(m);
    }
    let chunk = st.get("flags")?.get("chunk")?.as_array()?;
    Some(if chunk.iter().any(|f| f.as_str() == Some("-march=x86-64-v2")) { March::V2 } else { March::V3 })
}

pub(crate) fn lift(bundle: &Bundle, dump: &Dump, out: &Path, st: &mut State, say: &mut Emitter) -> Result<(), Fail> {
    let sig = json!({"lift": bundle.lift_sig(), "main": dump.build_ids.get("main").cloned().unwrap_or_default()});
    if lift_done(bundle, dump, out, st) {
        say.say("Lift: already done for this game and this converter, kept.");
        return Ok(());
    }
    let _ = fs::remove_file(out.join("discovered_funcs.pkl"));
    st.remove("lift");
    st.set("lift_sig_seen", bundle.lift_sig());
    save_state(out, st).map_err(Fail::failed)?;
    say.say("Lift: turning the game's code into C (the first step reads all three game modules) ...");
    let python = resolve_python(&bundle.dir, "Lift:").map_err(|e| Fail::failed(e))?;
    let src = bundle.dir.join("src");
    let lift_py = src.join("scripts").join("lift.py");
    let mut cmd = Command::new(&python);
    cmd.args([show(&lift_py), "--exefs".to_string(), show(&dump.exefs), "--work".to_string(), show(out),
              "--host".to_string(), show(&src.join("host")),
              "--progress-json".to_string(), show(&out.join("converter_progress.json"))]);
    child_env(&mut cmd, bundle);
    lift_env(&mut cmd, bundle);
    let mut peak_ws = 0u64;
    let mut peak_commit = 0u64;
    let mut on_line = |line: &str| say.say(line);
    match run_streaming(cmd, &mut on_line) {
        Ok((rc, ws, commit)) => {
            if ws > peak_ws { peak_ws = ws; }
            if commit > peak_commit { peak_commit = commit; }
            if rc != 0 {
                return Err(Fail::coded(code::MANIFEST, "Lift: the lifter failed (see above); tell the organiser."));
            }
        }
        Err(e) => return Err(Fail::failed(format!("Lift: {e}"))),
    }
    let check_py = src.join("scripts").join("overload_check.py");
    let mut cmd = Command::new(&python);
    cmd.args([show(&check_py), show(&src.join("host")), show(out)]);
    child_env(&mut cmd, bundle);
    let mut on_line = |line: &str| say.say(line);
    match run_streaming(cmd, &mut on_line) {
        Ok((rc, ws, commit)) => {
            if ws > peak_ws { peak_ws = ws; }
            if commit > peak_commit { peak_commit = commit; }
            if rc != 0 {
                say.say("Lift: the hook check failed (see above); tell the organiser.");
                return Err(Fail::silent(code::MANIFEST));
            }
        }
        Err(e) => {
            say.say("Lift: the hook check failed (see above); tell the organiser.");
            return Err(Fail::failed(format!("Lift: {e}")));
        }
    }
    st.set("lift", sig);
    st.set("lift_peak", json!([peak_ws, peak_commit]));
    save_state(out, st).map_err(Fail::failed)?;
    Ok(())
}

// ---- tuning (profile-guided optimisation on the player's own PC, crate::tune) ----------------------------------------
/// How a conversion compiles the game's code: plainly, to record a profile, or with a recorded one.
#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub enum PgoMode {
    #[default]
    None,
    Record,
    Use(PathBuf),
}
impl PgoMode {
    /// Each mode has an object folder of its own: objects of two modes are never linked together.
    fn obj_subdir(&self, base: &str) -> Result<String, String> {
        Ok(match self {
            PgoMode::None => base.to_string(),
            PgoMode::Record => format!("{base}_pgogen"),
            PgoMode::Use(p) => format!("{base}_pgo_{}", file_hash8(p)?),
        })
    }
    fn compile_flags(&self) -> Vec<String> {
        match self {
            PgoMode::None => Vec::new(),
            PgoMode::Record => vec!["-fprofile-generate".into(), "-DAFTERGLOW_PGO_GEN".into()],
            // (as scripts/build_speed.py: code the profile never saw, or saw differently, is not an error)
            PgoMode::Use(p) => vec![format!("-fprofile-use={}", show(p)), "-Wno-profile-instr-unprofiled".into(),
                                    "-Wno-profile-instr-out-of-date".into(), "-Wno-backend-plugin".into()],
        }
    }
}

fn file_hash8(p: &Path) -> Result<String, String> {
    let mut f = File::open(p).map_err(|e| format!("cannot read {}: {e}", show(p)))?;
    let mut h = Sha256::new();
    std::io::copy(&mut f, &mut h).map_err(|e| format!("cannot read {}: {e}", show(p)))?;
    Ok(hex::encode(h.finalize())[..8].to_string())
}

/// Why this bundle cannot tune the game, if it cannot.
pub fn tuning_unavailable(bundle: &Bundle) -> Option<&'static str> {
    if !bundle.is_mingw() {
        return Some("this converter uses Microsoft's libraries, which it cannot compile the profile writer against");
    }
    let named = bundle.manifest.get("tools").is_some_and(|t| t.get("profdata").is_some());
    let major = bundle.manifest.get("clang_major").and_then(Value::as_str).unwrap_or_default();
    let runtime = bundle.dir.join("lib").join("clang").join(major).join("lib").join("windows")
        .join("libclang_rt.profile-x86_64.a");
    if !named || !is_file(&bundle.tool("profdata")) || !is_file(&runtime) || bundle.flags("prof").is_empty() {
        return Some("this converter was made without the profile tools");
    }
    None
}

/// The tuning a plain conversion of `out` keeps, and what to say when it cannot be kept.
pub(crate) fn kept_tuning(bundle: &Bundle, out: &Path, game_lib: bool) -> (PgoMode, Option<String>) {
    if game_lib {
        return (PgoMode::None, None);
    }
    let st = load_state(out);
    let Some(p) = st.get("pgo") else { return (PgoMode::None, None) };
    let use_it = p.get("mode").and_then(Value::as_str) == Some("use");
    let profile = crate::tune::profile_path(out);
    let why = if p.get("lift_sig") != Some(&bundle.lift_sig()) {
        "the profile is from another version of the game's code"
    } else if let Some(why) = tuning_unavailable(bundle) {
        why
    } else if use_it && !is_file(&profile) {
        "the tuned profile is gone"
    } else {
        return (if use_it { PgoMode::Use(profile) } else { PgoMode::Record }, None);
    };
    (PgoMode::None, Some(format!("Tuning: {why}; converting without it. Record a new profile to tune the game again.")))
}

/// Merges what the recording build wrote into the profile an Apply compiles with.
pub(crate) fn merge_profiles(bundle: &Bundle, out: &Path, mut report: impl FnMut(&str)) -> Result<PathBuf, String> {
    if let Some(why) = tuning_unavailable(bundle) { return Err(format!("Tuning: {why}.")); }
    if crate::tune::profiles(out).is_empty() {
        return Err("Tuning: no recorded profile yet: record one, then play for a while.".to_string());
    }
    let sig = bundle.lift_sig();
    if crate::tune::recorded_on(out).as_ref() != Some(&sig) {
        return Err("Tuning: the recorded profile is from another version of the game's code: record a new one.".to_string());
    }
    let dst = crate::tune::profile_path(out);
    let mut cmd = Command::new(resolve_python(&bundle.dir, "Tuning:")?);
    cmd.arg(bundle.dir.join("src").join("scripts").join("pgo_merge.py"))
        .arg(&dst).arg(crate::tune::dir(out))
        .arg("--lift-sig").arg(sig.as_str().unwrap_or_default())
        .arg("--tool").arg(bundle.tool("profdata"));
    child_env(&mut cmd, bundle);
    report("Tuning: merging the recorded profiles ...");
    match run_streaming(cmd, &mut report)? {
        (0, _, _) => Ok(dst),
        (rc, _, _) => Err(format!("Tuning: the profiles could not be merged (code {rc}, see above).")),
    }
}

/// Removes the object folders of the tuning modes, except `keep`.
pub(crate) fn remove_tuned_objects(bundle: &Bundle, out: &Path, keep: Option<&Path>) {
    let base = bundle.str_field("obj_subdir").unwrap_or_else(|| "obj".to_string());
    let Ok(rd) = fs::read_dir(out.join("sa").join("build")) else { return };
    for e in rd.flatten() {
        let name = e.file_name().to_string_lossy().into_owned();
        let tag = name.strip_prefix(&base).unwrap_or_default();
        if (tag == "_pgogen" || tag.starts_with("_pgo_")) && keep != Some(e.path().as_path()) {
            let _ = fs::remove_dir_all(e.path());
        }
    }
}

// ---- compile --------------------------------------------------------------------------------------------------------
fn compile_line(n: usize, total: usize, pct: f64, label: &str, ws: u64) -> String {
    format!("[{:3}/{:3}] {:3}%  {}  (compiler memory {:.1} GB)",
            n, total, pct as u64, label, ws as f64 / GB)
}

fn read_depfile(depfile: &Path) -> Option<Vec<String>> {
    let text = fs::read_to_string(depfile).ok()?;
    let text = text.replace("\r\n", "\n").replace("\\\n", " ");
    let (_, after) = if cfg!(windows) {
        text.split_once(": ").or_else(|| text.split_once(":\n"))?
    } else {
        text.split_once(':')?
    };
    let after = after.replace("\\ ", "\u{0}");
    let mut deps = Vec::new();
    for dep in after.split_whitespace() {
        let mut d = dep.replace('\u{0}', " ");
        if d.len() > 1 && d.starts_with('"') && d.ends_with('"') { d = d[1..d.len() - 1].to_string(); }
        deps.push(d);
    }
    Some(deps)
}

fn norm_path(p: &Path) -> String {
    let abs = fs::canonicalize(p).unwrap_or_else(|_| full(p));
    let mut s = show(&abs);
    if cfg!(windows) { s = s.to_ascii_lowercase(); }
    s
}

fn needs_build(src: &Path, obj: &Path, force: bool) -> bool {
    if force || !obj.exists() { return true; }
    let obj_meta = match fs::metadata(obj) { Ok(m) => m, Err(_) => return true };
    let obj_mt = obj_meta.modified().ok();
    let src_meta = match fs::metadata(src) { Ok(m) => m, Err(_) => return true };
    if let (Some(sm), Some(om)) = (src_meta.modified().ok(), obj_mt) {
        if sm > om { return true; }
    }
    let depfile = PathBuf::from(format!("{}.d", show(obj)));
    let deps = match read_depfile(&depfile) { Some(d) if !d.is_empty() => d, _ => return true };
    if norm_path(Path::new(&deps[0])) != norm_path(src) { return true; }
    if let Some(om) = obj_mt {
        for d in &deps {
            match fs::metadata(d).and_then(|m| m.modified()) {
                Ok(mt) => { if mt > om { return true; } }
                Err(_) => return true,
            }
        }
    }
    false
}

#[derive(Clone)]
struct Job { label: String, src: PathBuf, obj: PathBuf, cmd: Vec<String> }

fn replace_placeholders(s: &str, gen: &Path, sysroot: &Path) -> String {
    s.replace("{gen}", &show(gen)).replace("{sysroot}", &show(sysroot))
}

// ---- ENTRY_HOOK(addr) (host/hos.h:49-54): splice `if (entry_0x<addr>(c)) return;` into the lifted function ----------
// Mirrors scripts/build.py::collect_entry_hooks + build_hooked_chunks so converter builds wire up hos_patches.c and
// other host ENTRY_HOOKs (HOS_DRAW_THREAD, HOS_GX_WORKERS, guards, etc.) into gen_hooked/code_*.c with unchanged .o names.
fn parse_entry_hook_line(line: &str) -> Option<u32> {
    let s = line.trim_start();
    if s.starts_with('#') { return None; }
    let rest = s.strip_prefix("ENTRY_HOOK(")?.trim_start();
    let hex_rest = rest.strip_prefix("0x").or_else(|| rest.strip_prefix("0X"))?;
    let n = hex_rest.bytes().take_while(|b| b.is_ascii_hexdigit()).count();
    if n == 0 || n > 8 { return None; }
    let after = hex_rest[n..].trim_start();
    if !after.starts_with(')') { return None; }
    u32::from_str_radix(&hex_rest[..n], 16).ok()
}

fn collect_entry_hooks(host_dir: &Path, win_any: bool) -> Result<BTreeMap<u32, String>, String> {
    if !is_dir(host_dir) {
        return Err(format!("ENTRY_HOOK: host source directory not found: {}", show(host_dir)));
    }
    // Mirror scripts/build.py:930-940 per-platform host C source list.
    let mut files: Vec<PathBuf> = Vec::new();
    let collect_dir = |dir: &Path, only: Option<&[&str]>, out: &mut Vec<PathBuf>| -> Result<(), String> {
        let rd = fs::read_dir(dir).map_err(|e| format!("cannot read {}: {e}", show(dir)))?;
        let mut dir_files: Vec<PathBuf> = rd.flatten()
            .map(|e| e.path())
            .filter(|p| {
                if p.extension().and_then(|x| x.to_str()) != Some("c") { return false; }
                match only {
                    Some(allow) => p.file_name().and_then(|n| n.to_str()).map(|n| allow.contains(&n)).unwrap_or(false),
                    None => true,
                }
            })
            .collect();
        dir_files.sort();
        out.extend(dir_files);
        Ok(())
    };
    collect_dir(host_dir, None, &mut files)?;
    let posix_dir = host_dir.join("posix");
    if is_dir(&posix_dir) {
        let allow: Option<&[&str]> = if win_any { Some(&["display_sdl.c", "linux_stubs.c"]) } else { None };
        collect_dir(&posix_dir, allow, &mut files)?;
    }
    if win_any {
        let win_dir = host_dir.join("win");
        if is_dir(&win_dir) {
            collect_dir(&win_dir, None, &mut files)?;
        }
    }

    let mut hooks: BTreeMap<u32, String> = BTreeMap::new();
    for path in files {
        let bytes = fs::read(&path).map_err(|e| format!("cannot read {}: {e}", show(&path)))?;
        let text = String::from_utf8_lossy(&bytes);
        for (idx, line) in text.lines().enumerate() {
            if let Some(addr) = parse_entry_hook_line(line) {
                let loc = format!("{}:{}", show(&path), idx + 1);
                if let Some(prev) = hooks.insert(addr, loc.clone()) {
                    return Err(format!("ENTRY_HOOK(0x{addr:08x}): defined twice, {prev} and {loc}"));
                }
            }
        }
    }
    Ok(hooks)
}

fn atomic_write(dst: &Path, bytes: &[u8]) -> Result<(), String> {
    let fname = dst.file_name().and_then(|n| n.to_str()).unwrap_or("tmp");
    let tmp = dst.with_file_name(format!("{fname}.tmp.{}", std::process::id()));
    fs::write(&tmp, bytes).map_err(|e| format!("cannot write {}: {e}", show(&tmp)))?;
    if fs::rename(&tmp, dst).is_ok() {
        return Ok(());
    }
    // On Windows fs::rename fails when dst already exists; remove and retry.
    let _ = fs::remove_file(dst);
    fs::rename(&tmp, dst).map_err(|e| {
        let _ = fs::remove_file(&tmp);
        format!("cannot replace {}: {e}", show(dst))
    })
}

fn splice_entry_hooks(gen_dir: &Path, hook_dir: &Path, hooks: &BTreeMap<u32, String>,
                      say: &mut Emitter) -> Result<HashMap<String, PathBuf>, String> {
    if hooks.is_empty() { return Ok(HashMap::new()); }
    let mut chunks: Vec<PathBuf> = fs::read_dir(gen_dir)
        .map_err(|e| format!("cannot read {}: {e}", show(gen_dir)))?
        .flatten()
        .map(|e| e.path())
        .filter(|p| {
            p.file_name().and_then(|n| n.to_str())
                .map(|n| n.starts_with("code_") && n.ends_with(".c"))
                .unwrap_or(false)
        })
        .collect();
    chunks.sort();

    let mut found: HashMap<u32, Vec<(PathBuf, usize)>> = HashMap::new();
    for path in &chunks {
        let file = File::open(path).map_err(|e| format!("cannot read {}: {e}", show(path)))?;
        let mut reader = BufReader::new(file);
        let mut buf = Vec::new();
        let mut idx = 0usize;
        loop {
            buf.clear();
            let n = reader.read_until(b'\n', &mut buf)
                .map_err(|e| format!("cannot read {}: {e}", show(path)))?;
            if n == 0 { break; }
            let line = String::from_utf8_lossy(&buf);
            if let Some(rest) = line.strip_prefix("void f_") {
                if rest.len() >= 9 && rest.as_bytes()[8] == b'('
                    && rest.as_bytes()[..8].iter().all(|b| b.is_ascii_hexdigit())
                    && line.trim_end().ends_with('{')
                {
                    if let Ok(addr) = u32::from_str_radix(&rest[..8], 16) {
                        if hooks.contains_key(&addr) {
                            found.entry(addr).or_default().push((path.clone(), idx));
                        }
                    }
                }
            }
            idx += 1;
        }
    }

    let mut by_chunk: BTreeMap<PathBuf, Vec<(u32, usize)>> = BTreeMap::new();
    for &addr in hooks.keys() {
        let hits = found.remove(&addr).unwrap_or_default();
        if hits.len() != 1 {
            return Err(format!(
                "ENTRY_HOOK(0x{addr:08x}): expected one definition of f_{addr:08x} in {}, found {}",
                show(gen_dir), hits.len()
            ));
        }
        let (path, idx) = hits.into_iter().next().unwrap();
        by_chunk.entry(path).or_default().push((addr, idx));
    }

    fs::create_dir_all(hook_dir).map_err(|e| format!("cannot create {}: {e}", show(hook_dir)))?;
    let mut out: HashMap<String, PathBuf> = HashMap::new();
    for (src_path, mut entries) in by_chunk {
        entries.sort_by_key(|&(addr, _)| addr);
        let fname = src_path.file_name().unwrap_or_default().to_string_lossy().into_owned();
        let stem = src_path.file_stem().unwrap_or_default().to_string_lossy().into_owned();
        let dst = hook_dir.join(&fname);
        let src_meta = fs::metadata(&src_path).map_err(|e| format!("cannot stat {}: {e}", show(&src_path)))?;
        let addrs_str: Vec<String> = entries.iter().map(|(a, _)| format!("ENTRY_HOOK(0x{a:08x})")).collect();
        let stamp = format!("/* converter entry_hooks v1: {} from {} ({} bytes) */",
                            addrs_str.join(" "), fname, src_meta.len());
        let fresh = fs::File::open(&dst).ok().and_then(|f| {
            let mut first = String::new();
            BufReader::new(f).read_line(&mut first).ok()?;
            if first.trim_end_matches(&['\r', '\n'][..]) != stamp { return Some(false); }
            let dm = fs::metadata(&dst).ok()?.modified().ok()?;
            let sm = src_meta.modified().ok()?;
            Some(dm >= sm)
        }).unwrap_or(false);

        if !fresh {
            let bytes = fs::read(&src_path)
                .map_err(|e| format!("cannot read {}: {e}", show(&src_path)))?;
            let text = String::from_utf8_lossy(&bytes);
            let mut lines: Vec<String> = text.split_inclusive('\n').map(|s| s.to_string()).collect();
            entries.sort_by(|a, b| b.1.cmp(&a.1));
            for (addr, idx) in entries {
                let head = lines.get(idx).cloned().unwrap_or_default();
                if !head.trim_end().ends_with('{') {
                    return Err(format!(
                        "ENTRY_HOOK(0x{addr:08x}): {}:{} is not a one-line function head",
                        show(&src_path), idx + 1
                    ));
                }
                let spliced = vec![
                    format!("int entry_0x{addr:08x}(Ctx *c);\n"),
                    head,
                    format!("  if (entry_0x{addr:08x}(c)) return;\n"),
                ];
                lines.splice(idx..=idx, spliced);
            }
            let mut body = String::with_capacity(stamp.len() + 1 + text.len() + 256);
            body.push_str(&stamp);
            body.push('\n');
            for l in lines { body.push_str(&l); }
            atomic_write(&dst, body.as_bytes())?;
        }
        out.insert(stem, dst);
    }
    say.say(&format!("ENTRY_HOOK: spliced {} hook(s) into {} chunk(s)", hooks.len(), out.len()));
    Ok(out)
}

#[derive(Debug)]
pub struct CompileOut {
    pub obj_dir: PathBuf,
    pub objs: Vec<PathBuf>,
}

pub(crate) fn compile_all(bundle: &Bundle, out: &Path, jobs: usize, st: &mut State, march: March,
                          pgo: &PgoMode, prog: &mut ProgressWriter, game_lib: bool,
                          cancel: Option<&std::sync::Arc<std::sync::atomic::AtomicBool>>, say: &mut Emitter)
                          -> Result<CompileOut, Fail> {
    let gen = out.join("sa").join("gen");
    let obj_subdir = bundle.str_field("obj_subdir").unwrap_or_else(|| "obj".to_string());
    let obj_subdir = pgo.obj_subdir(&obj_subdir).map_err(Fail::failed)?;
    let obj_dir = out.join("sa").join("build").join(obj_subdir);
    fs::create_dir_all(&obj_dir).map_err(|e| Fail::failed(format!("cannot create {}: {e}", show(&obj_dir))))?;
    let clang = bundle.tool("clang");
    let sysinc: Vec<String> = if bundle.is_mingw() { Vec::new() } else {
        vec!["-nostdlibinc".to_string(), "-isystem".to_string(), show(&bundle.dir.join("sysinc"))]
    };
    let sysroot = bundle.dir.join("sysroot");
    let mut chunk = chunk_flags(bundle, march);
    let mut gen_flags = gen_flags(bundle, march);
    chunk.extend(pgo.compile_flags());
    gen_flags.extend(pgo.compile_flags());
    let host_flags = |which: &str| -> Vec<String> {
        march_flags(bundle.flags(which), march).iter()
            .map(|f| f.replace("{src}", &show(&bundle.dir.join("src"))).replace("{out}", &show(out))).collect()
    };
    let flags_now = flags_stamp(bundle, march);
    let force = *pgo == PgoMode::None && flags_changed(st, &flags_now);
    if *pgo != PgoMode::None {   // (a stamp beside the objects: the state's "flags" stay the untuned objects')
        let stamp = obj_dir.join("flags.json");
        let want = if *pgo == PgoMode::Record {
            json!({"flags": flags_now, "host_sig": bundle.host_sig(), "prof": host_flags("prof")}).to_string()
        } else {
            flags_now.to_string()
        };
        if fs::read_to_string(&stamp).ok().as_deref() != Some(want.as_str()) {
            fs::remove_dir_all(&obj_dir).and_then(|_| fs::create_dir_all(&obj_dir)).and_then(|_| fs::write(&stamp, &want))
                .map_err(|e| Fail::failed(format!("cannot renew {}: {e}", show(&obj_dir))))?;
        }
    }

    let host_dir = bundle.dir.join("src").join("host");
    let win_any = cfg!(windows) || bundle.is_mingw();
    let mut entry_hooks = collect_entry_hooks(&host_dir, win_any).map_err(Fail::failed)?;
    let kernels = if march == March::V3 {
        prepare_kernels(bundle, out, st, say)?
    } else {
        if is_file(&bundle.dir.join("kernels").join("prepare.py")) {
            say.say("Kernels: skipped on x86-64-v2 processor (AVX2/FMA required)");
        }
        None
    };
    if let Some(dir) = &kernels {
        for (addr, loc) in collect_entry_hooks(dir, win_any).map_err(Fail::failed)? {
            if let Some(prev) = entry_hooks.insert(addr, loc.clone()) {
                return Err(Fail::failed(format!("ENTRY_HOOK(0x{addr:08x}): defined twice, {prev} and {loc}")));
            }
        }
    }
    let hook_dir = out.join("sa").join("build").join("gen_hooked");
    let mut hooked = splice_entry_hooks(&gen, &hook_dir, &entry_hooks, say).map_err(Fail::failed)?;
    match splice_fixes_py(bundle, &gen, &out.join("sa").join("build"), &hooked, say) {
        Ok(m) => hooked.extend(m),
        Err(e) => say.say(&format!("splices: {e}, the HOS_TEXPOOL_EXTRA_MB, HOS_GFPOOL_EXTRA_MB and HOS_FIX_A62 knobs have no effect")),
    }

    let mut specs: Vec<(String, PathBuf, String, Vec<String>)> = Vec::new();
    let mut chunks: Vec<(String, u64)> = Vec::new();
    if let Ok(rd) = fs::read_dir(&gen) {
        for e in rd.flatten() {
            let name = e.file_name().to_string_lossy().into_owned();
            if name.starts_with("code_") && name.ends_with(".c") {
                chunks.push((name, e.metadata().map(|m| m.len()).unwrap_or(0)));
            }
        }
    }
    chunks.sort_by(|a, b| b.1.cmp(&a.1));
    for (f, _) in &chunks {
        let stem = Path::new(f).file_stem().unwrap_or_default().to_string_lossy().into_owned();
        let src_path = hooked.get(&stem).cloned().unwrap_or_else(|| gen.join(f));
        specs.push((f.clone(), src_path, format!("{}.o", stem), chunk.clone()));
    }

    let host_exports = if game_lib { Some(load_host_exports(bundle)?) } else { None };
    let mut stub_done = false;
    for f in bundle.array_field("gen_game") {
        let p = gen.join(&f);
        if !p.exists() { continue; }
        if game_lib && f == "a64_stubs.c" {
            let dst = out.join("sa").join("build").join("gen_lib_stubs.c");
            filter_game_stubs_py(bundle, &p, &dst, host_exports.as_ref().unwrap()).map_err(Fail::failed)?;
            specs.push((f.clone(), dst, "a64_stubs.o".to_string(), gen_flags.clone()));
            stub_done = true;
        } else {
            let stem = Path::new(&f).file_stem().unwrap_or_default().to_string_lossy().into_owned();
            specs.push((f.clone(), p, format!("{}.o", stem), gen_flags.clone()));
        }
    }
    if game_lib && !stub_done {
        let p = gen.join("a64_stubs.c");
        if p.exists() {
            let dst = out.join("sa").join("build").join("gen_lib_stubs.c");
            filter_game_stubs_py(bundle, &p, &dst, host_exports.as_ref().unwrap()).map_err(Fail::failed)?;
            specs.push(("a64_stubs.c".to_string(), dst, "a64_stubs.o".to_string(), gen_flags.clone()));
        }
    }
    if game_lib {
        let build_dir = out.join("sa").join("build");
        fs::create_dir_all(&build_dir).map_err(|e| Fail::failed(format!("cannot create {}: {e}", show(&build_dir))))?;
        let def_path = build_dir.join("afterglow_game.def");
        write_game_def_py(bundle, &def_path).map_err(Fail::failed)?;
        let h = find_game_api_include(bundle)?;
        let entry = build_dir.join("afterglow_game_entry.c");
        write_game_entry_py(bundle, &entry).map_err(Fail::failed)?;
        let mut eflags = gen_flags.clone();
        eflags.push(format!("-I{}", show(&h)));
        let posix = h.join("posix");
        if !cfg!(windows) && !bundle.is_mingw() && is_dir(&posix) { eflags.push(format!("-I{}", show(&posix))); }
        specs.push(("afterglow_game_entry.c".to_string(), entry, "afterglow_game_entry.o".to_string(), eflags));
    }

    if *pgo == PgoMode::Record {   // (the bundle's own win_prof.o has no profile writer: this one is linked in its place)
        let mut flags = host_flags("prof");
        flags.extend(pgo.compile_flags());
        specs.push(("prof.c".to_string(), host_dir.join("win").join("prof.c"), "win_prof.o".to_string(), flags));
    }
    if let Some(dir) = &kernels {
        let mut flags = host_flags("kernels");
        flags.push(format!("-I{}", show(dir)));
        let mut files: Vec<PathBuf> = fs::read_dir(dir).map_err(|e| Fail::failed(format!("cannot read {}: {e}", show(dir))))?
            .flatten().map(|e| e.path()).filter(|p| p.extension().is_some_and(|x| x == "c")).collect();
        files.sort();
        for p in files {
            let stem = p.file_stem().unwrap_or_default().to_string_lossy().into_owned();
            specs.push((format!("{stem}.c"), p, format!("kernel_{stem}.o"), flags.clone()));
        }
    }

    let mut all_jobs: Vec<Job> = Vec::new();
    let mut todo: Vec<Job> = Vec::new();
    for (label, src, objname, flags) in specs {
        let obj = obj_dir.join(&objname);
        let mut cmd: Vec<String> = vec![show(&clang)];
        for f in &flags { cmd.push(replace_placeholders(f, &gen, &sysroot)); }
        cmd.extend(sysinc.iter().cloned());
        cmd.push("-MD".to_string());
        cmd.push("-MF".to_string());
        cmd.push(format!("{}.d", show(&obj)));
        cmd.push("-c".to_string());
        cmd.push(show(&src));
        cmd.push("-o".to_string());
        cmd.push(show(&obj));
        let job = Job { label, src: src.clone(), obj, cmd };
        if needs_build(&src, &job.obj, force) { todo.push(job.clone()); }
        all_jobs.push(job);
    }

    if *pgo == PgoMode::None {
        st.set("flags", flags_now);
        save_state(out, st).map_err(Fail::failed)?;
    }
    let total_bytes: f64 = if todo.is_empty() { 1.0 } else {
        todo.iter().map(|j| fs::metadata(&j.src).map(|m| m.len()).unwrap_or(0) as f64).sum::<f64>().max(1.0)
    };
    prog.plan(todo.len(), total_bytes);
    let total_jobs = all_jobs.len();
    say.say(&format!("Compile: {} files to compile, {} already done, {} at a time.",
                     todo.len(), total_jobs.saturating_sub(todo.len()), jobs));
    let mut done_bytes: u64 = 0;
    let mut peak: u64 = st.get("compile_peak_ws").and_then(Value::as_u64).unwrap_or(0);
    let todo_len = todo.len();
    if todo_len > 0 {
        let todo_arc = std::sync::Arc::new(todo);
        let next = std::sync::Arc::new(std::sync::atomic::AtomicUsize::new(0));
        let workers = std::cmp::max(1, jobs.min(todo_len));
        let (tx, rx) = mpsc::channel::<(String, u64, i32, String, u64)>();
        for _ in 0..workers {
            let tx = tx.clone();
            let todo_arc = std::sync::Arc::clone(&todo_arc);
            let next = std::sync::Arc::clone(&next);
            let cancel_w = cancel.cloned();
            std::thread::spawn(move || loop {
                if cancel_w.as_ref().is_some_and(|c| c.load(std::sync::atomic::Ordering::SeqCst)) { break; }
                let i = next.fetch_add(1, std::sync::atomic::Ordering::SeqCst);
                if i >= todo_arc.len() { break; }
                let job = &todo_arc[i];
                let _ = fs::remove_file(format!("{}.d", show(&job.obj)));
                let mut cmd = Command::new(&job.cmd[0]);
                cmd.args(&job.cmd[1..]);
                let (rc, text, ws) = match run_capture(cmd) {
                    Ok((rc, text, ws)) => (rc, text, ws),
                    Err(e) => (-1, e, 0),
                };
                let size = fs::metadata(&job.src).map(|m| m.len()).unwrap_or(0);
                if tx.send((job.label.clone(), size, rc, text, ws)).is_err() { break; }
            });
        }
        drop(tx);
        let mut n = 0usize;
        let mut first_fail: Option<(String, String)> = None;
        for (label, size, rc, text, ws) in rx {
            n += 1;
            if rc != 0 {
                if first_fail.is_none() { first_fail = Some((label, text)); }
                continue;
            }
            done_bytes = done_bytes.saturating_add(size);
            if ws > peak { peak = ws; }
            prog.add(size as f64);
            let pct = if total_bytes > 0.0 { done_bytes as f64 * 100.0 / total_bytes } else { 0.0 };
            say.say(&compile_line(n, todo_len, pct, &label, ws));
        }
        if cancel.is_some_and(|c| c.load(std::sync::atomic::Ordering::SeqCst)) {
            return Err(Fail::coded(code::FAILED, "Compile: cancelled."));
        }
        if let Some((label, text)) = first_fail {
            for line in text.lines() { say.say(line); }
            return Err(Fail::coded(code::FAILED, format!(
                "Compile: {} failed. Start again to retry; if it fails again, tell the organiser.", label)));
        }
    }
    st.set("compile_peak_ws", json!(peak));
    save_state(out, st).map_err(Fail::failed)?;
    Ok(CompileOut { obj_dir, objs: all_jobs.into_iter().map(|j| j.obj).collect() })
}

fn host_artifact_dirs(bundle: &Bundle) -> Vec<PathBuf> {
    vec![bundle.dir.join("prebuilt").join("lib"), bundle.dir.join("lib"), bundle.dir.join("host"), bundle.dir.clone()]
}
fn find_host_artifact(bundle: &Bundle, name: &str) -> Option<PathBuf> {
    for d in host_artifact_dirs(bundle) {
        let p = d.join(name);
        if is_file(&p) { return Some(p); }
    }
    None
}
fn parse_exports(path: &Path) -> Result<HashSet<String>, String> {
    let text = fs::read_to_string(path).map_err(|e| format!("cannot read {}: {e}", show(path)))?;
    let name = path.file_name().and_then(|n| n.to_str()).unwrap_or("").to_ascii_lowercase();
    let mut set = HashSet::new();
    if name.ends_with(".macos") {
        for l in text.lines() {
            let t = l.trim();
            if t.is_empty() || t.starts_with('#') || t.starts_with(';') { continue; }
            let sym = t.strip_prefix('_').unwrap_or(t);
            if !sym.is_empty() { set.insert(sym.to_string()); }
        }
    } else if name.ends_with(".def") {
        for l in text.lines() {
            let t = l.trim();
            if t.is_empty() || t.starts_with(';') || t.eq_ignore_ascii_case("EXPORTS") { continue; }
            let sym = t.split_whitespace().next().unwrap_or("");
            if !sym.is_empty() { set.insert(sym.to_string()); }
        }
    } else {
        for l in text.lines() {
            let t = l.trim();
            if t.is_empty() || t == "{" || t == "};" || t.starts_with('#') { continue; }
            let t = t.trim_end_matches(';').trim();
            if !t.is_empty() { set.insert(t.to_string()); }
        }
    }
    Ok(set)
}
fn load_host_exports(bundle: &Bundle) -> Result<HashSet<String>, Fail> {
    let candidates: Vec<&str> = if cfg!(windows) {
        vec!["afterglow_host.def", "afterglow_host.exports", "afterglow_host.exports.macos"]
    } else if cfg!(target_os = "macos") {
        vec!["afterglow_host.exports.macos", "afterglow_host.exports", "afterglow_host.def"]
    } else {
        vec!["afterglow_host.exports", "afterglow_host.def", "afterglow_host.exports.macos"]
    };
    for name in candidates {
        if let Some(p) = find_host_artifact(bundle, name) {
            let set = parse_exports(&p).map_err(Fail::failed)?;
            if !set.is_empty() { return Ok(set); }
        }
    }
    Err(Fail::failed("Game stubs: afterglow_host.exports or afterglow_host.def was not found in the bundle"))
}

fn find_game_api_include(bundle: &Bundle) -> Result<PathBuf, Fail> {
    let mut searched = Vec::new();
    for h in [bundle.dir.join("src").join("host"), bundle.dir.join("host")] {
        let api = h.join("hos_game_api.h");
        searched.push(show(&api));
        if is_file(&api) { return Ok(h); }
    }
    Err(Fail::failed(format!(
        "Game library: hos_game_api.h was not found (searched: {})", searched.join(", ")
    )))
}

const BUILD_LIB_PY: &str = r#"
import sys, os, json
b = sys.argv[1]
sys.path[:0] = [os.path.join(b, "src", "scripts")]
sys.path[:0] = [os.path.join(b, "src", "scripts", "win")]
import env
sys.path[:0] = env.LIFTER_PATHS
import build_lib
op = sys.argv[2]
if op == "filter_game_stubs":
    exports = set(json.loads(sys.stdin.read()))
    removed, kept = build_lib.filter_game_stubs(sys.argv[3], sys.argv[4], exports)
    print("FILTERED=%d,%d" % (removed, kept))
elif op == "write_game_entry":
    build_lib.write_game_entry(sys.argv[3])
elif op == "write_game_def":
    build_lib.write_game_def(sys.argv[3])
elif op == "splice_fixes":
    import build
    gen, build_dir = sys.argv[3], sys.argv[4]
    hooked = json.loads(sys.stdin.read())
    _, texpool_src, a62_srcs = build.scan_chunks(gen, [])
    spliced = build.splice_fixes(gen, build_dir, hooked, texpool_src, a62_srcs, strict=False)
    print("SPLICED=" + json.dumps(spliced), flush=True)
else:
    raise SystemExit("build_lib: unknown operation: " + op)
"#;

fn run_build_lib(bundle: &Bundle, op: &str, args: &[&str], input: Option<&str>) -> Result<String, String> {
    let python = resolve_python(&bundle.dir, "Lift:")?;
    let mut cmd = Command::new(python);
    cmd.args(["-c", BUILD_LIB_PY, &show(&bundle.dir), op]);
    cmd.args(args);
    child_env(&mut cmd, bundle);
    let (rc, out, _) = run_capture_with_input(cmd, input)?;
    if rc != 0 {
        let tail: Vec<&str> = out.lines().map(str::trim).filter(|l| !l.is_empty()).collect();
        let detail = if tail.is_empty() { String::new() } else { format!(": {}", tail.join(" | ")) };
        return Err(format!("build_lib {} failed (exit {}){}", op, rc, detail));
    }
    Ok(out)
}

fn filter_game_stubs_py(bundle: &Bundle, src: &Path, dst: &Path,
                        host_exports: &HashSet<String>) -> Result<(usize, usize), String> {
    let mut exports: Vec<&str> = host_exports.iter().map(String::as_str).collect();
    exports.sort_unstable();
    let input = serde_json::to_string(&exports).map_err(|e| format!("build_lib filter_game_stubs: {e}"))?;
    let src_s = show(src);
    let dst_s = show(dst);
    let out = run_build_lib(bundle, "filter_game_stubs", &[&src_s, &dst_s], Some(&input))?;
    let line = out.lines().rev().find(|l| l.starts_with("FILTERED="))
        .ok_or_else(|| format!("build_lib filter_game_stubs: missing FILTERED result: {}", out.trim()))?;
    let mut nums = line["FILTERED=".len()..].split(',');
    let removed = nums.next().and_then(|s| s.parse::<usize>().ok())
        .ok_or_else(|| format!("build_lib filter_game_stubs: bad result: {line}"))?;
    let kept = nums.next().and_then(|s| s.parse::<usize>().ok())
        .ok_or_else(|| format!("build_lib filter_game_stubs: bad result: {line}"))?;
    Ok((removed, kept))
}

fn write_game_entry_py(bundle: &Bundle, path: &Path) -> Result<(), String> {
    let path_s = show(path);
    run_build_lib(bundle, "write_game_entry", &[&path_s], None).map(|_| ())
}

fn write_game_def_py(bundle: &Bundle, path: &Path) -> Result<(), String> {
    let path_s = show(path);
    run_build_lib(bundle, "write_game_def", &[&path_s], None).map(|_| ())
}

fn splice_fixes_py(bundle: &Bundle, gen: &Path, build_dir: &Path, hooked: &HashMap<String, PathBuf>,
                   say: &mut Emitter) -> Result<HashMap<String, PathBuf>, String> {
    let map: BTreeMap<&str, String> = hooked.iter().map(|(k, v)| (k.as_str(), show(v))).collect();
    let input = serde_json::to_string(&map).map_err(|e| format!("build_lib splice_fixes: {e}"))?;
    let (gen_s, build_s) = (show(gen), show(build_dir));
    let out = run_build_lib(bundle, "splice_fixes", &[&gen_s, &build_s], Some(&input))?;
    parse_splices(&out, &mut |l: &str| say.say(l))
}

/// The SPLICED= map from the splice_fixes op; every other line goes to say, SPLICE_SKIPPED= as a warning.
fn parse_splices(out: &str, say: &mut dyn FnMut(&str)) -> Result<HashMap<String, PathBuf>, String> {
    let line = out.lines().rev().find(|l| l.starts_with("SPLICED="))
        .ok_or_else(|| format!("build_lib splice_fixes: missing SPLICED result: {}", out.trim()))?;
    let map: HashMap<String, String> = serde_json::from_str(line["SPLICED=".len()..].trim())
        .map_err(|e| format!("build_lib splice_fixes: bad result: {e}"))?;
    for line in out.lines().map(str::trim_end).filter(|l| !l.is_empty() && !l.starts_with("SPLICED=")) {
        match line.strip_prefix("SPLICE_SKIPPED=") {
            Some(rest) => {
                let (builder, reason) = rest.split_once(": ").unwrap_or((rest, ""));
                let knob = match builder {
                    "texpool" => "HOS_TEXPOOL_EXTRA_MB/HOS_GFPOOL_EXTRA_MB",
                    "a62" => "HOS_FIX_A62",
                    b => b,
                };
                say(&format!("splices: {reason}, the {knob} knob has no effect"));
            }
            None => say(line),
        }
    }
    Ok(map.into_iter().map(|(k, v)| (k, PathBuf::from(v))).collect())
}

// ---- link -----------------------------------------------------------------------------------------------------------
fn write_rsp(path: &Path, objs: &[PathBuf], forward_slashes: bool) -> Result<(), String> {
    if let Some(p) = path.parent() { fs::create_dir_all(p).map_err(|e| format!("cannot create {}: {e}", show(p)))?; }
    let mut s = String::new();
    for o in objs {
        let mut v = show(o);
        if forward_slashes { v = v.replace('\\', "/"); }
        s.push('"'); s.push_str(&v); s.push_str("\"\n");
    }
    fs::write(path, s.as_bytes()).map_err(|e| format!("cannot write {}: {e}", show(path)))
}

fn replace_file(tmp: &Path, dst: &Path) -> Result<(), String> {
    if let Err(e) = fs::rename(tmp, dst) {
        let _ = fs::remove_file(dst);
        fs::rename(tmp, dst).map_err(|e2| format!("cannot replace {}: {e} ({e2})", show(dst)))
    } else { Ok(()) }
}

fn log_cmd(mut cmd: Command, log: &Path, truncate: bool) -> Result<i32, String> {
    if let Some(p) = log.parent() { fs::create_dir_all(p).map_err(|e| format!("cannot create {}: {e}", show(p)))?; }
    let file = if truncate { File::create(log) } else { OpenOptions::new().create(true).append(true).open(log) };
    let f = file.map_err(|e| format!("cannot write {}: {e}", show(log)))?;
    let f2 = f.try_clone().map_err(|e| format!("cannot write {}: {e}", show(log)))?;
    cmd.stdin(Stdio::null()).stdout(Stdio::from(f)).stderr(Stdio::from(f2));
    windows_flags(&mut cmd);
    let status = cmd.status().map_err(|e| format!("cannot start link: {e}"))?;
    Ok(status.code().unwrap_or(1))
}

fn link_failure(log: &Path) -> Fail {
    let text = fs::read_to_string(log).unwrap_or_default();
    let lines: Vec<String> = text.lines().filter(|l| l.to_lowercase().contains("error")).take(20).map(str::to_string).collect();
    Fail::coded(code::FAILED, format!("*** LINK FAILED ***\n{}\n(the full log: {})", lines.join("\n"), show(log)))
}

fn rel_slash(base: &Path, path: &Path) -> String {
    let b = full(base); let p = full(path);
    if let Ok(rest) = p.strip_prefix(&b) {
        let parts: Vec<String> = rest.components().map(|c| c.as_os_str().to_string_lossy().into_owned()).collect();
        if parts.is_empty() { return ".".to_string(); }
        return parts.join("/");
    }
    let bc: Vec<_> = b.components().map(|c| c.as_os_str().to_string_lossy().into_owned()).collect();
    let pc: Vec<_> = p.components().map(|c| c.as_os_str().to_string_lossy().into_owned()).collect();
    let mut i = 0usize;
    while i < bc.len() && i < pc.len() && bc[i] == pc[i] { i += 1; }
    let mut out: Vec<String> = Vec::new();
    for _ in i..bc.len() { out.push("..".to_string()); }
    for c in &pc[i..] { out.push(c.clone()); }
    out.join("/")
}

pub fn mingw_libs_used(bundle: &Bundle) -> Vec<String> {
    let dirs = [bundle.dir.join("sysroot").join("lib"), bundle.dir.join("x86_64-w64-mingw32").join("lib")];
    let mut libs: Vec<String> = bundle.array_field("link_libs");
    libs.push("-lpthread".to_string());
    libs.extend(bundle.array_field("link_syslibs"));
    let mut used = Vec::new();
    for l in libs {
        let name = l.strip_prefix("-l").unwrap_or(&l);
        let cands: Vec<String> = if l == "-lpthread" {
            vec![format!("lib{}.a", name)]
        } else {
            vec![format!("lib{}.dll.a", name), format!("lib{}.a", name)]
        };
        let mut found: Option<PathBuf> = None;
        'outer: for d in &dirs {
            for cand in &cands {
                let p = d.join(cand);
                if is_file(&p) { found = Some(p); break 'outer; }
            }
        }
        used.push(match found {
            Some(p) => rel_slash(&bundle.dir, &p),
            None => format!("UNRESOLVED {}", l),
        });
    }
    used
}

fn msvc_libs_used(log: &Path) -> Vec<String> {
    let text = fs::read_to_string(log).unwrap_or_default();
    let mut set = std::collections::BTreeSet::new();
    for line in text.lines() {
        if line.contains("Loaded ") && line.contains('(') {
            if let Some((_, rest)) = line.split_once("Loaded ") {
                if let Some((name, _)) = rest.split_once('(') {
                    set.insert(name.to_string());
                }
            }
        }
    }
    set.into_iter().collect()
}

fn copy_runtime(bundle: &Bundle, out: &Path) -> Result<(), String> {
    for r in bundle.array_field("runtime") {
        let staged = bundle.dir.join("prebuilt").join("runtime").join(&r);
        let root = bundle.dir.parent().map(|p| p.join(&r)).unwrap_or_else(|| PathBuf::from(&r));
        let src = if is_file(&staged) {
            staged
        } else if is_file(&root) {
            root
        } else {
            return Err(format!(
                "cannot copy runtime file {r}: not found at {} or {}",
                show(&staged), show(&root)
            ));
        };
        let dst = out.join(&r);
        let s_meta = fs::metadata(&src).map_err(|e| format!("cannot read {}: {e}", show(&src)))?;
        let need = match fs::metadata(&dst) {
            Err(_) => true,
            Ok(d_meta) => {
                let d_mt = d_meta.modified().ok();
                let s_mt = s_meta.modified().ok();
                d_meta.len() != s_meta.len() || matches!((d_mt, s_mt), (Some(d), Some(s)) if d < s)
            }
        };
        if need {
            if let Some(p) = dst.parent() { fs::create_dir_all(p).map_err(|e| format!("cannot create {}: {e}", show(p)))?; }
            fs::copy(&src, &dst).map_err(|e| format!("cannot copy {} to {}: {e}", show(&src), show(&dst)))?;
            if let Ok(m) = fs::metadata(&src) {
                if let (Ok(a), Ok(mt)) = (m.accessed(), m.modified()) {
                    if let Ok(f) = OpenOptions::new().write(true).open(&dst) {
                        let _ = f.set_times(fs::FileTimes::new().set_accessed(a).set_modified(mt));
                    }
                }
            }
        }
    }
    Ok(())
}

fn finish_link(bundle: &Bundle, out: &Path, log: &Path, exe: &Path, prog: Option<&mut ProgressWriter>,
               say: &mut Emitter) -> Result<PathBuf, Fail> {
    let used = if bundle.is_mingw() { mingw_libs_used(bundle) } else { msvc_libs_used(log) };
    let mut text = used.join("\n");
    text.push('\n');
    fs::write(out.join("converter_libs_used.txt"), text.as_bytes())
        .map_err(|e| Fail::failed(format!("cannot write converter_libs_used.txt: {e}")))?;
    copy_runtime(bundle, out).map_err(Fail::failed)?;
    let size = fs::metadata(exe).map(|m| m.len()).unwrap_or(0) as f64;
    say.say(&format!("Successfully linked {} ({:.1} MB)", show(exe), size / (1024.0 * 1024.0)));
    if let Some(p) = prog { p.finish(); }
    Ok(exe.to_path_buf())
}

fn resolve_link_lib(bundle: &Bundle, name: &str) -> String {
    let prebuilt = bundle.dir.join("prebuilt").join("lib").join(name);
    if is_file(&prebuilt) { show(&prebuilt) } else { name.to_string() }
}

fn prebuilt_obj_path(bundle: &Bundle, march: March, name: &str) -> PathBuf {
    if march == March::V2 {
        let v2 = bundle.dir.join("prebuilt").join("obj_v2").join(name);
        if is_file(&v2) { return v2; }
    }
    bundle.dir.join("prebuilt").join("obj").join(name)
}

/// The bundle's own objects a link takes: one compiled on this PC replaces the prebuilt one of its name.
fn prebuilt_objs(bundle: &Bundle, objs: &[PathBuf], march: March) -> Vec<PathBuf> {
    bundle.array_field("prebuilt_objs").into_iter()
        .filter(|o| !objs.iter().any(|p| p.file_name().is_some_and(|n| n == o.as_str())))
        .map(|o| prebuilt_obj_path(bundle, march, &o)).collect()
}

pub(crate) fn link_monolithic(bundle: &Bundle, out: &Path, objs: &[PathBuf], march: March, pgo: &PgoMode,
                              mut prog: Option<&mut ProgressWriter>, say: &mut Emitter) -> Result<PathBuf, Fail> {
    let exe = out.join("afterglow.exe");
    let tmp = out.join("afterglow.new.exe");
    let rsp = out.join("sa").join("build").join("converter_objs.rsp");
    let mut all = objs.to_vec();
    all.extend(prebuilt_objs(bundle, objs, march));
    let log = out.join("converter_link.log");
    say.say(&format!("Link: {} objects ...", all.len()));
    if let Some(p) = prog.as_deref_mut() { p.linking(); }
    let mut cmd;
    if bundle.is_mingw() {
        write_rsp(&rsp, &all, true).map_err(Fail::failed)?;
        let mut args: Vec<String> = vec![
            "--target=x86_64-w64-mingw32".into(), "-mcx16".into(), "-fuse-ld=lld".into(),
            format!("@{}", show(&rsp)),
            format!("-L{}", show(&bundle.dir.join("sysroot").join("lib"))),
        ];
        args.extend(bundle.array_field("link_libs"));
        args.extend(["-Wl,-Bstatic".to_string(), "-lpthread".to_string(), "-Wl,-Bdynamic".to_string()]);
        args.extend(bundle.array_field("link_syslibs"));
        args.extend(bundle.array_field("link_flags"));
        if *pgo == PgoMode::Record { args.push("-fprofile-generate".into()); }   // (the profile runtime)
        args.extend(["-o".to_string(), show(&tmp)]);
        cmd = Command::new(bundle.tool("clang++"));
        cmd.args(&args);
        cmd.env("LIB", "").env("LIBPATH", "");
    } else {
        write_rsp(&rsp, &all, false).map_err(Fail::failed)?;
        let mut libs: Vec<String> = bundle.array_field("libs").into_iter()
            .map(|l| resolve_link_lib(bundle, &l)).collect();
        for l in bundle.array_field("system_libs") { libs.push(format!("{}.lib", l)); }
        let mut libpath: Vec<String> = vec![format!("-libpath:{}", show(&bundle.dir.join("lib").join("clang")
            .join(bundle.manifest.get("clang_major").map(|v| v.as_str().map(str::to_string).unwrap_or_else(|| v.to_string())).unwrap_or_default())
            .join("lib").join("windows")))];
        for p in bundle.array_field("sysroot_libpaths") {
            libpath.push(format!("-libpath:{}", show(&bundle.dir.join(p))));
        }
        let mut args: Vec<String> = vec![format!("-out:{}", show(&tmp)), "-defaultlib:libcmt".into(),
                                        "-defaultlib:oldnames".into(), "-nologo".into(), format!("@{}", show(&rsp))];
        args.extend(libs);
        args.extend(bundle.array_field("link_flags"));
        args.extend(libpath);
        args.push("/verbose".into());
        cmd = Command::new(bundle.tool("lld"));
        cmd.args(&args);
        cmd.env("LIB", "").env("LIBPATH", "");
    }
    let rc = log_cmd(cmd, &log, true).map_err(Fail::failed)?;
    if rc != 0 || !is_file(&tmp) {
        return Err(link_failure(&log));
    }
    replace_file(&tmp, &exe).map_err(Fail::failed)?;
    finish_link(bundle, out, &log, &exe, prog, say)
}

pub fn game_lib_name() -> &'static str {
    if cfg!(windows) { "afterglow_game.dll" }
    else if cfg!(target_os = "macos") { "afterglow_game.dylib" }
    else { "afterglow_game.so" }
}

pub(crate) fn link_game_lib(bundle: &Bundle, out: &Path, objs: &[PathBuf], mut prog: Option<&mut ProgressWriter>,
                            say: &mut Emitter) -> Result<PathBuf, Fail> {
    let exe = out.join(game_lib_name());
    let rsp = out.join("sa").join("build").join("converter_objs.rsp");
    let log = out.join("converter_link.log");
    let build_dir = out.join("sa").join("build");
    fs::create_dir_all(&build_dir).map_err(|e| Fail::failed(format!("cannot create {}: {e}", show(&build_dir))))?;
    say.say(&format!("Link: {} objects ...", objs.len()));
    if let Some(p) = prog.as_deref_mut() { p.linking(); }
    let mut cmd;
    #[cfg(windows)]
    {
        let host_def = find_host_artifact(bundle, "afterglow_host.def")
            .ok_or_else(|| Fail::failed("Link: afterglow_host.def was not found in the bundle"))?;
        let imp_lib = build_dir.join("afterglow_host.lib");
        let game_def = build_dir.join("afterglow_game.def");
        let mut imp_cmd = Command::new(bundle.tool("lld"));
        imp_cmd.args(["/lib", "/nologo", "/machine:x64", &format!("/def:{}", show(&host_def)),
                      &format!("/out:{}", show(&imp_lib))]);
        let rc_imp = log_cmd(imp_cmd, &log, true).map_err(Fail::failed)?;
        if rc_imp != 0 || !is_file(&imp_lib) {
            return Err(link_failure(&log));
        }
        if bundle.is_mingw() {
            write_rsp(&rsp, objs, true).map_err(Fail::failed)?;
            cmd = Command::new(bundle.tool("clang"));
            cmd.args(["-shared", "-fuse-ld=lld", "-static", &format!("@{}", show(&rsp)),
                      &show(&imp_lib), "-o", &show(&exe)]);
        } else {
            write_rsp(&rsp, objs, false).map_err(Fail::failed)?;
            cmd = Command::new(bundle.tool("lld"));
            cmd.args(["/nologo", "/dll", "/machine:x64", "/opt:ref", "/opt:icf", "/incremental:no",
                      &format!("/def:{}", show(&game_def)), &format!("/out:{}", show(&exe)),
                      &format!("@{}", show(&rsp)), &show(&imp_lib)]);
        }
        cmd.env("LIB", "").env("LIBPATH", "");
        let rc = log_cmd(cmd, &log, false).map_err(Fail::failed)?;
        if rc != 0 || !is_file(&exe) { return Err(link_failure(&log)); }
    }
    #[cfg(not(windows))]
    {
        write_rsp(&rsp, objs, bundle.is_mingw()).map_err(Fail::failed)?;
        #[cfg(target_os = "macos")]
        {
            cmd = Command::new(bundle.tool("clang"));
            cmd.args(["-dynamiclib", "-Wl,-undefined,dynamic_lookup", "-Wl,-dead_strip",
                      &format!("@{}", show(&rsp)), "-o", &show(&exe)]);
        }
        #[cfg(not(target_os = "macos"))]
        {
            cmd = Command::new(bundle.tool("clang"));
            cmd.args(["-shared", "-fuse-ld=lld", &format!("-Wl,-soname,{}", game_lib_name()),
                      "-Wl,--allow-shlib-undefined", &format!("@{}", show(&rsp)), "-lm", "-o", &show(&exe)]);
        }
        let rc = log_cmd(cmd, &log, true).map_err(Fail::failed)?;
        if rc != 0 || !is_file(&exe) { return Err(link_failure(&log)); }
    }
    finish_link(bundle, out, &log, &exe, prog, say)
}

// ---- selftest -------------------------------------------------------------------------------------------------------
const SELFTEST_PY: &str = r#"
import sys, os
b = sys.argv[1]
sys.path[:0] = [os.path.join(b, "src", "scripts")]
sys.path[:0] = [os.path.join(b, "src", "scripts", "win")]
import env
sys.path[:0] = env.LIFTER_PATHS
import importlib
for m in ("lift", "build", "overload_check", "kit", "nso2", "nso", "insn", "lift_fixes", "nx_image", "a64_lift", "a64emit", "a64_rtgen", "rtgen", "standalone", "chunks", "lz4.block"):
    importlib.import_module(m)
import a64emit
texts, _ = a64emit.translate([(0x1000, 0xd503201f)])
print("A64EMIT_BYTES=%d" % len(texts[0]))
"#;

pub fn selftest(bundle: &Bundle) -> Result<String, String> {
    let tool_keys: Vec<String> = match bundle.manifest.get("tools").and_then(Value::as_object) {
        Some(m) if !m.is_empty() => m.keys().cloned().collect(),
        _ => vec!["clang".into(), "lld".into(), "cxxfilt".into()],
    };
    for k in &tool_keys {
        let p = bundle.tool(k);
        if !is_file(&p) {
            let name = p.file_name().and_then(|n| n.to_str()).unwrap_or(k);
            return Err(format!("selftest: bin\\{name} missing"));
        }
    }
    if !is_file(&bundle.dir.join("bin").join("lz4.dll")) {
        return Err("selftest: bin\\lz4.dll missing".to_string());
    }
    let python = resolve_python(&bundle.dir, "Lift:")?;
    let mut cmd = Command::new(&python);
    cmd.args(["-c", SELFTEST_PY, &show(&bundle.dir)]);
    child_env(&mut cmd, bundle);
    let (rc, out, _) = run_capture(cmd)?;
    if rc != 0 {
        let tail: Vec<&str> = out.lines().rev().take(6).collect();
        return Err(format!("selftest: the lifter modules failed (exit {}): {}", rc, tail.into_iter().rev().collect::<Vec<_>>().join(" | ")));
    }
    let n = out.lines().find_map(|l| l.strip_prefix("A64EMIT_BYTES=").and_then(|s| s.trim().parse::<usize>().ok())).unwrap_or(19);
    Ok(format!("selftest: lifter modules, a64emit ({} bytes of C for a NOP), lz4 and the tools: OK", n))
}

// ---- main -----------------------------------------------------------------------------------------------------------
#[derive(Debug, Clone)]
pub struct Options {
    pub bundle: PathBuf,
    pub game: Option<PathBuf>,
    pub out: Option<PathBuf>,
    pub march: March,
    pub jobs: Option<usize>,
    pub check_only: bool,
    pub dry_run: bool,
    pub game_txt: Option<PathBuf>,
    pub log: bool,
    pub game_lib: bool,
    pub selftest: bool,
    pub pgo: PgoMode,
    pub cancel: Option<std::sync::Arc<std::sync::atomic::AtomicBool>>,
}

/// The free space a conversion needs, less what `used` already holds; a tuning mode's first build adds its objects.
fn disk_need(bundle: &Bundle, out: &Path, used: f64, pgo: &PgoMode) -> f64 {
    let need = bundle.num_field("disk_need_gb", 4.0) * GB - used;
    let base = bundle.str_field("obj_subdir").unwrap_or_else(|| "obj".to_string());
    let extra = match pgo { PgoMode::None => return need, PgoMode::Record => 5.0, PgoMode::Use(_) => 2.0 };
    let there = pgo.obj_subdir(&base).is_ok_and(|d| is_dir(&out.join("sa").join("build").join(d)));
    need.max(0.0) + if there { 0.0 } else { extra * GB }
}

pub fn run<F: FnMut(&str)>(opts: &Options, mut report: F) -> i32 {
    let bundle_dir = full(&opts.bundle);
    let default_out = bundle_dir.parent().map(|p| p.join("game")).unwrap_or_else(|| bundle_dir.join("game"));
    let out = full(&opts.out.clone().unwrap_or(default_out));
    let log = if opts.log && !opts.dry_run { Some(out.join("converter_log.txt")) } else { None };
    let mut say = Emitter::new(&mut report, log);
    let bundle = match Bundle::load(&bundle_dir) {
        Ok(b) => b,
        Err(e) => { say.say(&format!("converter: {e}")); return code::FAILED; }
    };
    if opts.selftest {
        return match selftest(&bundle) {
            Ok(msg) => { say.say(&msg); code::DONE }
            Err(e) => { say.say(&e); code::FAILED }
        };
    }
    let game = match opts.game.as_ref().filter(|p| !p.as_os_str().is_empty()) {
        Some(g) => g,
        None => { say.say("usage: --game is needed"); return code::USAGE; }
    };
    let dump = match check_dump(game) {
        Ok(d) => d,
        Err(Refused(msg)) => { say.say(&format!("REFUSED: {msg}")); return code::REFUSED; }
    };
    let main_id = dump.build_ids.get("main").map(String::as_str).unwrap_or("");
    say.say(&format!("Game: {} (main build {}, checked)", show(&dump.base), main_id.chars().take(16).collect::<String>()));
    let level = match check_cpu(&bundle, opts.march) {
        Ok(l) => l,
        Err(Refused(msg)) => { say.say(&format!("REFUSED: {msg}")); return code::PROCESSOR; }
    };
    say.say(&format!("Processor: x86-64-{}; building for x86-64-{}.", level.as_str(), opts.march.as_str()));
    if opts.check_only {
        if let Some(path) = &opts.game_txt {
            if let Some(p) = path.parent() { if let Err(e) = fs::create_dir_all(p) { say.say(&format!("cannot create {}: {e}", show(p))); return code::FAILED; } }
            if let Err(e) = fs::write(path, format!("{}\n", show(&dump.romfs))) {
                say.say(&format!("cannot write {}: {e}", show(path))); return code::FAILED;
            }
        }
        return code::DONE;
    }
    if opts.pgo != PgoMode::None {
        let why = if opts.game_lib { Some("the tuning needs the normal game build, not --game-lib") }
                  else { tuning_unavailable(&bundle) };
        if let Some(why) = why { say.say(&format!("Tuning: {why}.")); return code::FAILED; }
        say.say(match opts.pgo {
            PgoMode::Record => "Tuning: building a game that records a profile while you play (slower than usual).",
            _ => "Tuning: building the game with your recorded profile.",
        });
    }
    let jobs = match opts.jobs { Some(n) if n > 0 => n, _ => default_jobs(bundle.num_field("gb_per_job", 3.5)) };
    let target = if opts.game_lib { out.join(game_lib_name()) } else { out.join("afterglow.exe") };
    if opts.dry_run {
        let st = load_state(&out);
        say.say("Dry run: nothing is written.");
        let gen = out.join("sa").join("gen");
        if lift_done(&bundle, &dump, &out, &st) {
            say.say(&format!("Lift: into {} (already done, kept).", show(&gen)));
        } else {
            say.say(&format!("Lift: into {} (no finished lift there).", show(&gen)));
        }
        say.say(&format!("Compile: the lift's chunk files and the game helpers, {} at a time, for x86-64-{}.", jobs, opts.march.as_str()));
        say.say(&format!("Link: {}", show(&target)));
        let used = if is_dir(&out.join("sa")) { dir_size(&out.join("sa")) as f64 } else { 0.0 };
        let need = disk_need(&bundle, &out, used, &opts.pgo);
        let free = disk_free(&out);
        say.say(&format!("Disk: {:.1} GB needed, {:.1} GB free on {}.", need / GB, free as f64 / GB, drive_of(&out)));
        if (free as f64) < need {
            say.say(&format!("REFUSED: {} has {:.1} GB free; the conversion needs {:.1} GB more.",
                             show(&out), free as f64 / GB, need / GB));
            return code::DISK;
        }
        return code::DONE;
    }
    if let Err(e) = fs::create_dir_all(&out) {
        say.say(&format!("cannot create {}: {e}", show(&out)));
        return code::FAILED;
    }
    let mut st = load_state(&out);
    let used = if is_dir(&out.join("sa")) { dir_size(&out.join("sa")) as f64 } else { 0.0 };
    let need = disk_need(&bundle, &out, used, &opts.pgo);
    let free = disk_free(&out);
    if (free as f64) < need {
        say.say(&format!("REFUSED: {} has {:.1} GB free; the conversion needs {:.1} GB more.",
                         show(&out), free as f64 / GB, need / GB));
        return code::DISK;
    }
    let cancelled = || opts.cancel.as_ref().is_some_and(|c| c.load(std::sync::atomic::Ordering::SeqCst));
    if cancelled() {
        say.say("Cancelled.");
        return code::FAILED;
    }
    let t0 = Instant::now();
    if let Err(f) = lift(&bundle, &dump, &out, &mut st, &mut say) {
        if let Some(m) = f.message { say.say(&m); }
        return f.code;
    }
    if cancelled() {
        say.say("Cancelled.");
        return code::FAILED;
    }
    let lift_s = t0.elapsed().as_secs_f64();
    let mut prog = ProgressWriter::new(&out, jobs, &target);
    let t0 = Instant::now();
    let comp = match compile_all(&bundle, &out, jobs, &mut st, opts.march, &opts.pgo, &mut prog, opts.game_lib,
                                 opts.cancel.as_ref(), &mut say) {
        Ok(c) => c,
        Err(f) => { if let Some(m) = f.message { say.say(&m); } return f.code; }
    };
    if cancelled() {
        say.say("Cancelled.");
        return code::FAILED;
    }
    let compile_s = t0.elapsed().as_secs_f64();
    let t0 = Instant::now();
    let link_res = if opts.game_lib {
        link_game_lib(&bundle, &out, &comp.objs, Some(&mut prog), &mut say)
    } else {
        link_monolithic(&bundle, &out, &comp.objs, opts.march, &opts.pgo, Some(&mut prog), &mut say)
    };
    let exe = match link_res {
        Ok(e) => e,
        Err(f) => { if let Some(m) = f.message { say.say(&m); } return f.code; }
    };
    let link_s = t0.elapsed().as_secs_f64();
    st.set("done", json!({"exe": show(&exe), "main": main_id, "converter": bundle.version(),
                          "host_sig": bundle.host_sig(), "march": opts.march.as_str()}));
    if !opts.game_lib {
        let mode = match &opts.pgo { PgoMode::None => "", PgoMode::Record => "record", PgoMode::Use(_) => "use" };
        if mode.is_empty() {
            st.remove("pgo");
        } else {
            st.set("pgo", json!({"mode": mode, "lift_sig": bundle.lift_sig(), "flags": flags_stamp(&bundle, opts.march)}));
        }
    }
    if matches!(opts.pgo, PgoMode::Use(_)) { remove_tuned_objects(&bundle, &out, Some(&comp.obj_dir)); }
    st.set("steps_s", json!({"lift": lift_s, "compile": compile_s, "link": link_s}));
    let out_bytes = dir_size(&out);
    st.set("out_bytes", json!(out_bytes));
    let mut saved = save_state(&out, &st);
    if opts.pgo == PgoMode::Record {
        saved = saved.and_then(|_| crate::tune::start_recording(&out, &json!({"lift": bundle.lift_sig()})));
    }
    if let Err(e) = saved {
        say.say(&e);
        return code::FAILED;
    }
    let lift_ws = st.get("lift_peak").and_then(|v| v.as_array()).and_then(|a| a.first()).and_then(|v| v.as_u64()).unwrap_or(0);
    let comp_ws = st.get("compile_peak_ws").and_then(Value::as_u64).unwrap_or(0);
    say.say(&format!("Done. Lift memory peak {:.1} GB, compiler memory peak {:.1} GB, output folder {:.1} GB.",
                     lift_ws as f64 / GB, comp_ws as f64 / GB, out_bytes as f64 / GB));
    code::DONE
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::cell::Cell;
    use std::rc::Rc;
    use std::time::{SystemTime, UNIX_EPOCH};

    fn tmp_dir(name: &str) -> PathBuf {
        let n = SystemTime::now().duration_since(UNIX_EPOCH).unwrap().as_nanos();
        let p = std::env::temp_dir().join(format!("afterglow-converter-{}-{}-{}", std::process::id(), name, n));
        fs::create_dir_all(&p).unwrap();
        p
    }

    #[test]
    fn progress_json_matches_python_compile_writer_bytes() {
        let dir = tmp_dir("progress");
        let now = Rc::new(Cell::new(10.0));
        let now2 = Rc::clone(&now);
        let mut p = ProgressWriter::with_clock(&dir, 2, Some("lib x".into()),
                                              Box::new(move || now2.get()));
        let path = dir.join("converter_progress.json");
        let expected = |done: usize, total: usize, percent: usize, eta: &str, elapsed: &str,
                        step: &str, finished: bool| format!(
            "{{\"step\": \"{}\", \"done\": {}, \"total\": {}, \"percent\": {}, \"eta_seconds\": {}, \"elapsed\": {}, \"seeded\": 0, \"jobs\": 2, \"target\": \"lib x\", \"finished\": {}, \"failed\": false}}",
            step, done, total, percent, eta, elapsed, if finished { "true" } else { "false" });
        assert_eq!(fs::read_to_string(&path).unwrap(), expected(0, 0, 0, "null", "0.0", "compile", false));

        now.set(12.0);
        p.plan(4, 10.0);
        assert_eq!(fs::read_to_string(&path).unwrap(), expected(0, 4, 0, "null", "2.0", "compile", false));

        p.add(5.0);
        assert_eq!(fs::read_to_string(&path).unwrap(), expected(1, 4, 50, "2.0", "2.0", "compile", false));

        now.set(14.0);
        p.linking();
        assert_eq!(fs::read_to_string(&path).unwrap(), expected(1, 4, 50, "null", "4.0", "link", false));

        now.set(15.0);
        p.finish();
        assert_eq!(fs::read_to_string(&path).unwrap(), expected(1, 4, 50, "null", "5.0", "link", true));
        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn compile_line_matches_python_compile_log_format() {
        assert_eq!(compile_line(7, 24, 33.9, "chunk_007.c", 1610612736),
                   "[  7/ 24]  33%  chunk_007.c  (compiler memory 1.5 GB)");
        assert_eq!(compile_line(12, 12, 100.0, "game_helpers.c", 0),
                   "[ 12/ 12] 100%  game_helpers.c  (compiler memory 0.0 GB)");
    }

    #[test]
    fn state_json_matches_python_indent_one_and_field_order() {
        let dir = tmp_dir("state");
        let mut st = State::default();
        st.set("b", json!(1));
        st.set("a", json!({"x": true, "y": [1, 2.5, "q\"\n"]}));
        st.set("c", json!(null));
        save_state(&dir, &st).unwrap();
        let expected = "{\n \"b\": 1,\n \"a\": {\n  \"x\": true,\n  \"y\": [\n   1,\n   2.5,\n   \"q\\\"\\n\"\n  ]\n },\n \"c\": null\n}";
        assert_eq!(fs::read_to_string(dir.join("converter_state.json")).unwrap(), expected);
        let loaded = load_state(&dir);
        let keys: Vec<&str> = loaded.fields.iter().map(|(k, _)| k.as_str()).collect();
        assert_eq!(keys, ["b", "a", "c"]);
        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn cpu_lack_maps_to_message_and_march() {
        let all: HashSet<String> = ["cx16", "popcnt", "sse4.2", "ssse3", "avx", "avx2", "bmi", "bmi2", "fma", "f16c", "lzcnt", "movbe"]
            .iter().map(|s| s.to_string()).collect();
        let has = |have: &HashSet<String>| { let have = have.clone(); move |f: &str| have.contains(f) };
        assert_eq!(check_cpu_with(March::V3, has(&all)), Ok(March::V3));
        assert_eq!(check_cpu_with(March::V2, has(&all)), Ok(March::V3));
        let v2: HashSet<String> = V2.iter().map(|s| s.to_string()).collect();
        assert_eq!(check_cpu_with(March::V2, has(&v2)), Ok(March::V2));
        let e = check_cpu_with(March::V3, has(&v2)).unwrap_err().to_string();
        assert_eq!(e, "This processor lacks avx, avx2, bmi, bmi2, fma, f16c, lzcnt, movbe, which the default build uses. Start again with --march v2: a build for this processor with the same results, slower.");
        let none = HashSet::new();
        let e = check_cpu_with(March::V2, has(&none)).unwrap_err().to_string();
        assert_eq!(e, "This processor lacks cx16, popcnt, sse4.2, ssse3, which every build needs.");
    }

    #[test]
    fn game_current_needs_the_lift_and_the_bundles_host_sig() {
        let root = tmp_dir("current");
        let (game, out) = (root.join("dump"), root.join("out"));
        fs::create_dir_all(game.join("exefs")).unwrap();
        fs::create_dir_all(out.join("sa").join("gen")).unwrap();
        fs::create_dir_all(out.join("sa").join("image")).unwrap();
        fs::write(out.join("sa").join("gen").join("code_000.c"), b"").unwrap();
        fs::write(out.join("sa").join("image").join("image.bin"), b"img").unwrap();
        let mut head = [0u8; 0x100];
        head[..4].copy_from_slice(b"NSO0");
        head[0x40..0x48].copy_from_slice(&hex::decode(GAME_BUILD).unwrap());
        for m in MODULES { fs::write(game.join("exefs").join(m), head).unwrap(); }
        let dump = dump_header(&game).unwrap();
        let bundle = |host: &str, version: &str| Bundle {
            dir: root.clone(), manifest: json!({"lift_sig": "L", "host_sig": host, "version": version}),
        };
        let mut st = State::default();
        st.set("lift", json!({"lift": "L", "main": GAME_BUILD}));
        save_state(&out, &st).unwrap();
        assert!(!game_current(&bundle("H", "a"), &dump, &out)); // (converted before host_sig: stale once)
        st.set("done", json!({"main": GAME_BUILD, "converter": "a", "host_sig": "H", "march": "v2"}));
        save_state(&out, &st).unwrap();
        assert!(game_current(&bundle("H", "a"), &dump, &out));
        assert!(game_current(&bundle("H", "b"), &dump, &out)); // a launcher-only update keeps the game
        assert!(!game_current(&bundle("H2", "a"), &dump, &out));
        assert!(!game_current(&Bundle { dir: root.clone(), manifest: json!({"lift_sig": "L2", "host_sig": "H"}) },
                              &dump, &out));
        // (an older manifest without host_sig must not loop on Convert)
        assert!(game_current(&Bundle { dir: root.clone(), manifest: json!({"lift_sig": "L"}) }, &dump, &out));
        assert_eq!(saved_march(&out), Some(March::V2));
        // (same sigs, but the bundle's chunk flags are not the ones the game was compiled with)
        let flagged = |chunk: &[&str]| Bundle { dir: root.clone(), manifest: json!({"lift_sig": "L", "host_sig": "H",
                                                  "flags": {"chunk": chunk, "gen": ["-O2"]}}) };
        st.set("flags", json!({"chunk": ["-O2", "-march=x86-64-v2"], "gen": ["-O2"]}));
        save_state(&out, &st).unwrap();
        assert!(game_current(&flagged(&["-O2", "-march=x86-64-v3", "-mfma"]), &dump, &out));
        assert!(!game_current(&flagged(&["-O3", "-march=x86-64-v3", "-mfma"]), &dump, &out));
        let romfs = root.join("romfs");
        fs::create_dir_all(&romfs).unwrap();
        assert!(dump_header(&romfs).is_err());
        assert!(current_in(&bundle("H", "a"), &romfs, &out)); // (no exefs: host_sig alone decides)
        assert!(!current_in(&bundle("H2", "a"), &romfs, &out));
        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn saved_march_falls_back_to_the_chunk_flags_stamp() {
        let out = tmp_dir("march");
        assert_eq!(saved_march(&out), None);
        let mut st = State::default();
        st.set("flags", json!({"chunk": ["-O2", "-march=x86-64-v2"], "gen": []}));
        save_state(&out, &st).unwrap();
        assert_eq!(saved_march(&out), Some(March::V2));
        st.set("flags", json!({"chunk": ["-O2", "-march=x86-64-v3", "-mfma"], "gen": []}));
        save_state(&out, &st).unwrap();
        assert_eq!(saved_march(&out), Some(March::V3));
        let _ = fs::remove_dir_all(&out);
    }

    #[test]
    fn exit_codes_and_missing_game_is_usage() {
        assert_eq!((code::DONE, code::FAILED, code::REFUSED, code::DISK,
                    code::MANIFEST, code::PROCESSOR, code::USAGE),
                   (0, 1, 2, 3, 4, 5, 64));
        let dir = tmp_dir("usage");
        fs::write(dir.join("manifest.json"), "{}").unwrap();
        let opts = Options {
            bundle: dir.clone(), game: None, out: None, march: March::V3, jobs: None,
            check_only: false, dry_run: false, game_txt: None, log: false, game_lib: false,
            selftest: false, pgo: PgoMode::None, cancel: None,
        };
        let mut lines = Vec::new();
        let rc = run(&opts, |line| lines.push(line.to_string()));
        assert_eq!(rc, 64);
        assert_eq!(lines, ["usage: --game is needed"]);
        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn copy_runtime_falls_back_to_bundle_root_and_fails_when_missing() {
        let root = tmp_dir("runtime");
        let bundle_dir = root.join("converter");
        let staged_dir = bundle_dir.join("prebuilt").join("runtime");
        fs::create_dir_all(&staged_dir).unwrap();
        fs::write(staged_dir.join("staged.dll"), b"from prebuilt/runtime").unwrap();
        fs::write(staged_dir.join("both.dll"), b"prebuilt wins").unwrap();
        fs::write(root.join("both.dll"), b"root loses").unwrap();
        fs::write(root.join("root.dll"), b"from bundle root").unwrap();
        let out = root.join("out");
        let bundle = Bundle {
            dir: bundle_dir.clone(),
            manifest: json!({"runtime": ["staged.dll", "root.dll", "both.dll"]}),
        };
        copy_runtime(&bundle, &out).unwrap();
        assert_eq!(fs::read(out.join("staged.dll")).unwrap(), b"from prebuilt/runtime");
        assert_eq!(fs::read(out.join("root.dll")).unwrap(), b"from bundle root");
        assert_eq!(fs::read(out.join("both.dll")).unwrap(), b"prebuilt wins");

        let missing = Bundle {
            dir: bundle_dir.clone(),
            manifest: json!({"runtime": ["missing.dll"]}),
        };
        let err = copy_runtime(&missing, &out).unwrap_err();
        assert!(err.contains("missing.dll"), "{err}");
        assert!(err.contains(&show(&staged_dir.join("missing.dll"))), "{err}");
        assert!(err.contains(&show(&root.join("missing.dll"))), "{err}");
        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn missing_game_api_header_is_a_hard_fail_that_names_searched_paths() {
        let dir = tmp_dir("game_api_missing");
        let bundle = Bundle { dir: dir.clone(), manifest: json!({}) };
        let fail = find_game_api_include(&bundle).unwrap_err();
        let msg = fail.message.unwrap_or_default();
        assert_eq!(fail.code, code::FAILED);
        assert!(msg.contains("hos_game_api.h"), "{msg}");
        assert!(msg.contains(&show(&dir.join("src").join("host").join("hos_game_api.h"))), "{msg}");
        assert!(msg.contains(&show(&dir.join("host").join("hos_game_api.h"))), "{msg}");
        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn bundle_tool_resolves_manifest_entries_and_fallback_suffix() {
        let dir = PathBuf::from("bundle");
        let with_exe = Bundle {
            dir: dir.clone(),
            manifest: json!({
                "tool_suffix": ".exe",
                "tools": { "clang": "clang.exe", "lld": "LLD-LINK.EXE" }
            }),
        };
        assert_eq!(with_exe.tool("clang"), dir.join("bin").join("clang.exe"));
        assert_eq!(with_exe.tool("lld"), dir.join("bin").join("LLD-LINK.EXE"));
        assert_eq!(with_exe.tool("cxxfilt"), dir.join("bin").join("llvm-cxxfilt.exe"));

        let no_suffix = Bundle {
            dir: dir.clone(),
            manifest: json!({ "tool_suffix": "" }),
        };
        assert_eq!(no_suffix.tool("clang"), dir.join("bin").join("clang"));
        assert_eq!(no_suffix.tool("lld"), dir.join("bin").join("lld-link"));
        assert_eq!(no_suffix.tool("cxxfilt"), dir.join("bin").join("llvm-cxxfilt"));

        let empty = Bundle { dir: dir.clone(), manifest: json!({}) };
        assert_eq!(empty.tool("clang"), dir.join("bin").join("clang.exe"));
        assert_eq!(empty.tool("lld"), dir.join("bin").join("lld-link.exe"));
        assert_eq!(empty.tool("cxxfilt"), dir.join("bin").join("llvm-cxxfilt.exe"));
    }

    #[test]
    fn read_depfile_handles_crlf_continuations_and_caches_build() {
        let dir = tmp_dir("depfile_crlf");
        let src = dir.join("code_000.c");
        let hdr = dir.join("shared.h");
        let obj = dir.join("code_000.o");
        let dep = PathBuf::from(format!("{}.d", show(&obj)));
        fs::write(&hdr, b"int x;\n").unwrap();
        fs::write(&src, b"#include \"shared.h\"\n").unwrap();
        fs::write(&obj, b"obj").unwrap();
        let dep_text = format!("{}: {} \\\r\n  {}\r\n", show(&obj), show(&src), show(&hdr));
        fs::write(&dep, dep_text.as_bytes()).unwrap();
        let deps = read_depfile(&dep).expect("parsed CRLF depfile");
        assert_eq!(deps, vec![show(&src), show(&hdr)]);
        assert!(!needs_build(&src, &obj, false));

        // Colon followed directly by CRLF (`:\r\n`) also parses cleanly.
        let dep_nl = format!("{}:\r\n  {} \\\r\n  {}\r\n", show(&obj), show(&src), show(&hdr));
        fs::write(&dep, dep_nl.as_bytes()).unwrap();
        let deps_nl = read_depfile(&dep).expect("parsed colon-CRLF depfile");
        assert_eq!(deps_nl, vec![show(&src), show(&hdr)]);
        assert!(!needs_build(&src, &obj, false));
        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn resolve_link_lib_prefers_prebuilt_else_bare_name() {
        let dir = tmp_dir("link_lib");
        let pre = dir.join("prebuilt").join("lib");
        fs::create_dir_all(&pre).unwrap();
        fs::write(pre.join("ooz.lib"), b"lib").unwrap();
        let bundle = Bundle { dir: dir.clone(), manifest: json!({}) };
        assert_eq!(resolve_link_lib(&bundle, "ooz.lib"), show(&pre.join("ooz.lib")));
        assert_eq!(resolve_link_lib(&bundle, "clang_rt.builtins-x86_64.lib"), "clang_rt.builtins-x86_64.lib");
        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn entry_hooks_collect_splice_and_cache() {
        let dir = tmp_dir("entry_hooks");
        let host = dir.join("host");
        let posix = host.join("posix");
        let win = host.join("win");
        let gen = dir.join("gen");
        let hook_dir = dir.join("gen_hooked");
        fs::create_dir_all(&posix).unwrap();
        fs::create_dir_all(&win).unwrap();
        fs::create_dir_all(&gen).unwrap();

        // Missing host dir must error loudly.
        assert!(collect_entry_hooks(&dir.join("no_such_host"), true).unwrap_err().contains("not found"));

        fs::write(host.join("hos.h"), "#define ENTRY_HOOK(addr) int entry_##addr(Ctx *c)\n").unwrap();
        // Include a non-UTF-8 byte in a comment to verify lossy reading.
        let mut patches = b"#define ENTRY_HOOK(x) ignored\n/* \xff non-utf8 */\nENTRY_HOOK(0x81234560) { return 0; }\n".to_vec();
        patches.extend_from_slice(b"  ENTRY_HOOK( 0x81234570 ) { return 1; }\n");
        fs::write(host.join("hos_patches.c"), &patches).unwrap();
        // POSIX-only file ignored on Windows, included on non-Windows; host/win included on Windows.
        fs::write(posix.join("crash.c"), "ENTRY_HOOK(0x81234580) { return 0; }\n").unwrap();
        fs::write(posix.join("display_sdl.c"), "ENTRY_HOOK(0x81234590) { return 0; }\n").unwrap();
        fs::write(win.join("prof.c"), "ENTRY_HOOK(0x812345a0) { return 0; }\n").unwrap();

        let win_hooks = collect_entry_hooks(&host, true).expect("collect win hooks");
        assert!(win_hooks.contains_key(&0x81234560));
        assert!(win_hooks.contains_key(&0x81234570));
        assert!(win_hooks.contains_key(&0x81234590));
        assert!(win_hooks.contains_key(&0x812345a0));
        assert!(!win_hooks.contains_key(&0x81234580));

        let unix_hooks = collect_entry_hooks(&host, false).expect("collect unix hooks");
        assert!(unix_hooks.contains_key(&0x81234580));
        assert!(!unix_hooks.contains_key(&0x812345a0));

        // Trim back to the two hos_patches.c hooks for splicing tests.
        fs::remove_file(posix.join("display_sdl.c")).unwrap();
        fs::remove_file(win.join("prof.c")).unwrap();
        let hooks = collect_entry_hooks(&host, true).expect("collect hooks");
        assert_eq!(hooks.len(), 2);

        fs::write(gen.join("code_000.c"),
                  "void f_81234560(Ctx *c);\nvoid f_81234560(Ctx *c) {\n  c->x[0] = 1;\n}\nvoid f_81234570(Ctx *c) {\n  c->x[0] = 2;\n}\n").unwrap();

        let mut sink = |_: &str| {};
        let mut say = Emitter::new(&mut sink, None);
        let spliced = splice_entry_hooks(&gen, &hook_dir, &hooks, &mut say).expect("splice");
        let dst = spliced.get("code_000").expect("code_000 spliced").clone();
        let text = fs::read_to_string(&dst).unwrap();
        assert!(text.starts_with("/* converter entry_hooks v1: ENTRY_HOOK(0x81234560) ENTRY_HOOK(0x81234570) from code_000.c"));
        assert!(text.contains("int entry_0x81234560(Ctx *c);\nvoid f_81234560(Ctx *c) {\n  if (entry_0x81234560(c)) return;\n"));
        assert!(text.contains("int entry_0x81234570(Ctx *c);\nvoid f_81234570(Ctx *c) {\n  if (entry_0x81234570(c)) return;\n"));

        // Second call with unchanged src & hooks must hit cache and leave dst untouched.
        let marker = format!("{}\n/* cache sentinel */\n", text.lines().next().unwrap());
        fs::write(&dst, marker.as_bytes()).unwrap();
        splice_entry_hooks(&gen, &hook_dir, &hooks, &mut say).expect("cached splice");
        assert!(fs::read_to_string(&dst).unwrap().contains("/* cache sentinel */"), "cached dst should not be rewritten");

        // Changed hook set must rewrite dst.
        let mut hooks_one = hooks.clone();
        hooks_one.remove(&0x81234570);
        splice_entry_hooks(&gen, &hook_dir, &hooks_one, &mut say).expect("rewritten splice");
        let after_change = fs::read_to_string(&dst).unwrap();
        assert!(!after_change.contains("/* cache sentinel */"));
        assert!(!after_change.contains("entry_0x81234570"));

        // Missing definition (found == 0) must error.
        let mut missing = hooks_one.clone();
        missing.insert(0x89999990, "hos_patches.c:99".to_string());
        assert!(splice_entry_hooks(&gen, &hook_dir, &missing, &mut say).unwrap_err().contains("found 0"));

        // Multiple definitions (found > 1) must error.
        fs::write(gen.join("code_001.c"), "void f_81234560(Ctx *c) {\n}\n").unwrap();
        assert!(splice_entry_hooks(&gen, &hook_dir, &hooks_one, &mut say).unwrap_err().contains("found 2"));

        // Duplicate ENTRY_HOOK in another host .c must error.
        fs::write(host.join("dup.c"), "ENTRY_HOOK(0x81234560) { return 0; }\n").unwrap();
        let err = collect_entry_hooks(&host, true).unwrap_err();
        assert!(err.contains("defined twice"), "{err}");

        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn splices_parse_forwards_lines_and_warns_on_skips() {
        let out = "texpool knob: f_81c11d30 -> code_020.c (from code_020.c, anchor at line 9)\n\
                   SPLICE_SKIPPED=a62: A62 fix5: no chunk defines 'void f_84568500(' in gen\n\
                   SPLICED={\"code_020\": \"b/gen_texpool/code_020.c\"}\n";
        let mut said: Vec<String> = Vec::new();
        let m = parse_splices(out, &mut |l: &str| said.push(l.to_string())).unwrap();
        assert_eq!(m.len(), 1);
        assert_eq!(m["code_020"], PathBuf::from("b/gen_texpool/code_020.c"));
        assert_eq!(said, vec![
            "texpool knob: f_81c11d30 -> code_020.c (from code_020.c, anchor at line 9)".to_string(),
            "splices: A62 fix5: no chunk defines 'void f_84568500(' in gen, the HOS_FIX_A62 knob has no effect".to_string(),
        ]);
        let mut bad_said: Vec<String> = Vec::new();
        let err = parse_splices("texpool knob: partial\nTraceback ...\n", &mut |l: &str| bad_said.push(l.to_string())).unwrap_err();
        assert!(err.contains("missing SPLICED"), "{err}");
        assert!(bad_said.is_empty(), "{bad_said:?}");
        assert!(parse_splices("texpool knob: partial\nSPLICED=not json\n", &mut |l: &str| bad_said.push(l.to_string())).is_err());
        assert!(bad_said.is_empty(), "{bad_said:?}");
    }

    #[test]
    fn splices_override_the_entry_hook_copy_of_a_stem() {
        let mut hooked: HashMap<String, PathBuf> = HashMap::from([
            ("code_020".to_string(), PathBuf::from("b/gen_hooked/code_020.c")),
            ("code_030".to_string(), PathBuf::from("b/gen_hooked/code_030.c")),
        ]);
        let out = "SPLICED={\"code_020\": \"b/gen_texpool/code_020.c\", \"code_052\": \"b/gen_a62f5/code_052.c\"}\n";
        hooked.extend(parse_splices(out, &mut |_: &str| {}).unwrap());
        assert_eq!(hooked["code_020"], PathBuf::from("b/gen_texpool/code_020.c"));
        assert_eq!(hooked["code_030"], PathBuf::from("b/gen_hooked/code_030.c"));
        assert_eq!(hooked["code_052"], PathBuf::from("b/gen_a62f5/code_052.c"));
    }

    /// A mingw bundle with the profile tools, its paths under `dir`.
    fn tuning_bundle(dir: &Path) -> Bundle {
        let put = |rel: &str| {
            let p = dir.join(rel);
            fs::create_dir_all(p.parent().unwrap()).unwrap();
            fs::write(p, b"x").unwrap();
        };
        put("bin/llvm-profdata.exe");
        put("lib/clang/21/lib/windows/libclang_rt.profile-x86_64.a");
        Bundle { dir: dir.to_path_buf(), manifest: json!({
            "toolchain": "mingw", "clang_major": "21", "lift_sig": "L", "host_sig": "H", "obj_subdir": "obj_t",
            "tools": {"profdata": "llvm-profdata.exe"}, "flags": {"prof": ["-O2"]},
            "prebuilt_objs": ["win_main.o", "win_prof.o"]}) }
    }

    #[test]
    fn each_tuning_mode_has_its_own_objects_and_flags() {
        let dir = tmp_dir("pgo-modes");
        let (a, b) = (dir.join("a"), dir.join("b"));
        fs::write(&a, b"one").unwrap();
        fs::write(&b, b"two").unwrap();
        let sub = |m: &PgoMode| m.obj_subdir("obj_t").unwrap();
        assert_eq!(sub(&PgoMode::None), "obj_t");
        assert_eq!(sub(&PgoMode::Record), "obj_t_pgogen");
        let (ua, ub) = (PgoMode::Use(a.clone()), PgoMode::Use(b));
        assert_eq!(sub(&ua).len(), "obj_t_pgo_".len() + 8);
        assert_ne!(sub(&ua), sub(&ub)); // (the name follows the profile's bytes, not its path)
        assert!(PgoMode::Use(dir.join("gone")).obj_subdir("obj_t").is_err());
        assert!(PgoMode::None.compile_flags().is_empty());
        assert_eq!(PgoMode::Record.compile_flags(), ["-fprofile-generate", "-DAFTERGLOW_PGO_GEN"]);
        assert_eq!(ua.compile_flags()[0], format!("-fprofile-use={}", show(&a)));
        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn tuning_needs_a_mingw_bundle_with_the_profile_tools() {
        let dir = tmp_dir("pgo-tools");
        let mut b = tuning_bundle(&dir);
        assert_eq!(tuning_unavailable(&b), None);
        fs::remove_file(dir.join("bin").join("llvm-profdata.exe")).unwrap();
        assert!(tuning_unavailable(&b).is_some());
        b = tuning_bundle(&dir);
        b.manifest["tools"] = json!({});
        assert!(tuning_unavailable(&b).is_some());
        b = tuning_bundle(&dir);
        b.manifest["toolchain"] = json!("msvc");
        assert!(tuning_unavailable(&b).unwrap().contains("Microsoft"));
        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn a_plain_conversion_keeps_only_a_tuning_that_still_fits() {
        let root = tmp_dir("pgo-kept");
        let (b, out) = (tuning_bundle(&root.join("converter")), root.join("game"));
        fs::create_dir_all(crate::tune::dir(&out)).unwrap();
        assert_eq!(kept_tuning(&b, &out, false), (PgoMode::None, None)); // (never tuned: nothing to say)
        let state = |mode: &str, lift: &str| {
            let mut st = State::default();
            st.set("pgo", json!({"mode": mode, "lift_sig": lift, "flags": {}}));
            save_state(&out, &st).unwrap();
        };
        state("record", "L");
        assert_eq!(kept_tuning(&b, &out, false), (PgoMode::Record, None));
        state("use", "L");
        let (mode, why) = kept_tuning(&b, &out, false);
        assert!(mode == PgoMode::None && why.unwrap().contains("is gone"));
        let profile = crate::tune::profile_path(&out);
        fs::write(&profile, b"x").unwrap();
        assert_eq!(kept_tuning(&b, &out, false), (PgoMode::Use(profile), None));
        assert_eq!(kept_tuning(&b, &out, true), (PgoMode::None, None));
        state("use", "older");
        let (mode, why) = kept_tuning(&b, &out, false);
        assert!(mode == PgoMode::None && why.unwrap().contains("another version"));
        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn merging_wants_recorded_profiles_of_this_lift() {
        let root = tmp_dir("pgo-merge");
        let (b, out) = (tuning_bundle(&root.join("converter")), root.join("game"));
        let err = || merge_profiles(&b, &out, |_| {}).unwrap_err();
        assert!(err().contains("no recorded profile yet"));
        crate::tune::start_recording(&out, &json!({"lift": "older"})).unwrap();
        fs::write(crate::tune::dir(&out).join("pgo-1.profraw"), b"x").unwrap();
        assert!(err().contains("another version"));
        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn the_profile_writer_replaces_the_prebuilt_one_only_when_compiled() {
        let b = tuning_bundle(&tmp_dir("pgo-prof"));
        let names = |objs: &[PathBuf]| -> Vec<String> {
            prebuilt_objs(&b, objs, March::V3).iter().map(|p| p.file_name().unwrap().to_string_lossy().into_owned()).collect()
        };
        assert_eq!(names(&[PathBuf::from("code_000.o")]), ["win_main.o", "win_prof.o"]);
        assert_eq!(names(&[PathBuf::from("code_000.o"), PathBuf::from("win_prof.o")]), ["win_main.o"]);
        let _ = fs::remove_dir_all(&b.dir);
    }

    #[test]
    fn reset_removes_only_the_tuning_objects() {
        let root = tmp_dir("pgo-reset");
        let b = tuning_bundle(&root.join("converter"));
        let build = root.join("sa").join("build");
        for d in ["obj_t", "obj_t_pgogen", "obj_t_pgo_01234567", "obj_t_pgo_89abcdef", "obj_other"] {
            fs::create_dir_all(build.join(d)).unwrap();
        }
        let there = || {
            let mut v: Vec<String> = fs::read_dir(&build).unwrap().flatten()
                .map(|e| e.file_name().to_string_lossy().into_owned()).collect();
            v.sort();
            v
        };
        remove_tuned_objects(&b, &root, Some(&build.join("obj_t_pgo_01234567")));
        assert_eq!(there(), ["obj_other", "obj_t", "obj_t_pgo_01234567"]);
        remove_tuned_objects(&b, &root, None);
        assert_eq!(there(), ["obj_other", "obj_t"]);
        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn a_tuned_game_compares_its_own_flags_stamp() {
        let b = Bundle { dir: PathBuf::new(), manifest: json!({"flags": {"chunk": ["-O2"]}}) };
        let now = flags_stamp(&b, March::V3);
        assert!(!stamp_changed(Some(&now), &now));
        assert!(!stamp_changed(None, &now)); // (no stamp: not a change)
        assert!(stamp_changed(Some(&json!({"chunk": ["-O1"]})), &now));
    }

    #[test]
    fn prebuilt_obj_path_uses_obj_v2_override_only_on_v2() {
        let dir = tmp_dir("pre_obj");
        let base = dir.join("prebuilt").join("obj");
        let v2 = dir.join("prebuilt").join("obj_v2");
        fs::create_dir_all(&base).unwrap();
        fs::create_dir_all(&v2).unwrap();
        fs::write(base.join("a64_rt.o"), b"v3").unwrap();
        fs::write(base.join("hos_main.o"), b"base").unwrap();
        fs::write(v2.join("a64_rt.o"), b"v2").unwrap();
        let bundle = Bundle { dir: dir.clone(), manifest: json!({}) };
        assert_eq!(prebuilt_obj_path(&bundle, March::V3, "a64_rt.o"), base.join("a64_rt.o"));
        assert_eq!(prebuilt_obj_path(&bundle, March::V2, "a64_rt.o"), v2.join("a64_rt.o"));
        assert_eq!(prebuilt_obj_path(&bundle, March::V2, "hos_main.o"), base.join("hos_main.o"));
        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn gen_flags_downgrades_v3_and_drops_fma_on_v2() {
        let dir = tmp_dir("gen_flags");
        let bundle = Bundle {
            dir: dir.clone(),
            manifest: json!({"flags": {"gen": ["-O2", "-march=x86-64-v3", "-mfma", "-ffp-contract=off"]}}),
        };
        assert_eq!(gen_flags(&bundle, March::V3), vec!["-O2", "-march=x86-64-v3", "-mfma", "-ffp-contract=off"]);
        assert_eq!(gen_flags(&bundle, March::V2), vec!["-O2", "-march=x86-64-v2", "-ffp-contract=off"]);
        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn kernel_flags_downgrade_on_v2() {
        let flags = vec!["-O2".to_string(), "-march=x86-64-v3".to_string(), "-ffp-contract=off".to_string()];
        assert_eq!(march_flags(flags.clone(), March::V3), flags);
        assert_eq!(march_flags(flags, March::V2), vec!["-O2", "-march=x86-64-v2", "-ffp-contract=off"]);
    }
}
