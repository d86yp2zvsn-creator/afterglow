//! (afterglow) "Convert my game": `agconvert`'s two steps as `Convert.cmd` runs them, hidden, with its lines turned into
//! plain words for the UI and logs.
//!
//! Exit codes agreed with H7 (`TESTER_CONVERTER.md`): 0 done, 1 a step failed, 2 the dump refused, 3 disk space, 4 the
//! lift's check against the manifest, 5 the processor, 64 a command line it does not take. The progress line is the
//! converter's `COMPILE_LINE` (`scripts/converter/agconvert.py:32`) and is scanned byte-exactly as `sscanf("[%d/%d] %d%%",
//! ...)` does there, because the Python side has a test that the two agree.
//!
//! `run_tool` starts the converter with no window and below-normal priority and reads its output line by line. On Windows
//! the child goes into a job object with `KILL_ON_JOB_CLOSE`, so it and its compilers die with the launcher; on Unix the
//! child is left to its own process group and simply killed when the launcher goes away (`Drop`), no job object exists.

use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};

/// Converter exit codes.
pub mod code {
    pub const DONE: i32 = 0;
    pub const FAILED: i32 = 1;
    pub const REFUSED: i32 = 2;
    pub const DISK: i32 = 3;
    pub const MANIFEST: i32 = 4;
    pub const PROCESSOR: i32 = 5;
    pub const USAGE: i32 = 64;
}

/// One run of the converter (`Run` there): its exit code, or the error that kept it from starting.
#[derive(Debug, Default, Clone, Copy)]
pub struct Run {
    pub code: i32,
    pub error: u32,
}

/// What the window does next after a result (`convert::Result::NONE/PICK/RETRY/OLDER`).
#[derive(Debug, PartialEq, Eq, Clone, Copy)]
pub enum Next {
    None,
    Pick,
    Retry,
    Older,
}

/// One result: the heading, the detail under it and what the window offers next.
#[derive(Debug, Clone)]
pub struct Outcome {
    pub code: i32,
    pub heading: String,
    pub detail: String,
    pub next: Next,
}

impl Outcome {
    fn new(code: i32, heading: &str, detail: String, next: Next) -> Outcome {
        Outcome { code, heading: heading.to_string(), detail, next }
    }
}

/// The progress line, as the launcher's three `sscanf` conversions read it.
#[derive(Debug, PartialEq, Eq, Clone, Copy)]
pub struct Progress {
    pub n: i32,
    pub m: i32,
    pub pct: i32,
}

/// `sscanf(line, "[%d/%d] %d%%", &n, &m, &p) == 3 && m > 0`: the converter's `COMPILE_LINE` (`agconvert.py:32`).
/// Returns None exactly when the C++ would not take the line as a progress line.
pub fn parse_progress(line: &str) -> Option<Progress> {
    let s = line.as_bytes();
    let mut i = 0usize;
    if s.get(i) != Some(&b'[') {
        return None;
    }
    i += 1;
    let (n, ni) = scan_int(s, i)?;
    i = ni;
    if s.get(i) != Some(&b'/') {
        return None;
    }
    i += 1;
    let (m, mi) = scan_int(s, i)?;
    i = mi;
    if s.get(i) != Some(&b']') {
        return None;
    }
    i += 1;
    let (pct, pi) = scan_int(s, i)?;
    i = pi;
    if s.get(i) != Some(&b'%') {
        return None;
    }
    let _ = i;
    if m <= 0 {
        return None;
    }
    Some(Progress { n, m, pct })
}

/// One `%d`: leading whitespace skipped, an optional sign, at least one digit (`sscanf`'s conversion).
fn scan_int(s: &[u8], mut i: usize) -> Option<(i32, usize)> {
    while i < s.len() && (s[i] as char).is_ascii_whitespace() {
        i += 1;
    }
    let start = i;
    if i < s.len() && (s[i] == b'+' || s[i] == b'-') {
        i += 1;
    }
    let digits = i;
    while i < s.len() && s[i].is_ascii_digit() {
        i += 1;
    }
    if i == digits {
        return None;
    }
    let text = std::str::from_utf8(&s[start..i]).ok()?;
    // (sscanf overflows into the value it can hold; the launcher only ever sees small numbers)
    let v: i64 = text.parse().unwrap_or(0);
    Some((v.clamp(i32::MIN as i64, i32::MAX as i64) as i32, i))
}

/// What one step's output said: the refusal, the last lines (for a failure) and the progress line in plain words.
#[derive(Debug, Default)]
pub struct Watch {
    pub refused: String,
    pub tail: Vec<String>,
    pub compiled_all: bool,
    dry: bool,
}

/// One thing the window has to do with a line: log it, or show it as the progress.
#[derive(Debug, PartialEq, Eq, Clone)]
pub enum Event {
    Log(String),
    Progress(String),
}

impl Watch {
    pub fn new() -> Watch {
        Watch { ..Default::default() }
    }

    /// `--dry-run`: every line is the answer, logged as it is, no progress.
    pub fn dry() -> Watch {
        Watch { dry: true, ..Default::default() }
    }

    /// Feeds one line of the converter's output (`Watch::operator()` there).
    pub fn line(&mut self, l: &str) -> Vec<Event> {
        let mut out = Vec::new();
        if l.is_empty() {
            return out;
        }
        self.tail.push(l.to_string());
        if self.tail.len() > 12 {
            self.tail.remove(0);
        }
        if let Some(rest) = l.strip_prefix("REFUSED: ") {
            self.refused = rest.to_string();
        }
        if self.dry || l.starts_with("REFUSED: ") {
            out.push(Event::Log(format!("converter: {l}")));
        } else if l.starts_with("Game: ")
            || l.starts_with("Processor: ")
            || l.starts_with("Extras: ")
            || l.starts_with("Successfully linked")
            || l.starts_with("Done.")
            || l.starts_with("Start the game with")
            || l.contains(" failed")
        {
            out.push(Event::Log(format!("converter: {l}")));
        } else if l.starts_with("Lift: ") {
            out.push(Event::Log(format!("converter: {l}")));
            out.push(Event::Progress(if l.contains("already done") {
                "Step 1 of 3: the game's code is already turned into C.".to_string()
            } else {
                "Step 1 of 3: turning the game's code into C. This step shows no count; your PC stays usable meanwhile."
                    .to_string()
            }));
        } else if let Some(rest) = l.strip_prefix("Compile: ") {
            out.push(Event::Log(format!("converter: {l}")));
            out.push(Event::Progress(format!("Step 2 of 3: compiling ({rest})")));
        } else if let Some(p) = parse_progress(l) {
            out.push(Event::Progress(format!(
                "Step 2 of 3: compiling, {} of {} files ({} %).",
                p.n, p.m, p.pct
            )));
            if p.n == p.m {
                self.compiled_all = true;
                out.push(Event::Log(format!("converter: compiled {} files", p.m)));
                out.push(Event::Progress("Step 3 of 3: linking the game.".to_string()));
            }
        } else if l.starts_with("Link") || l.starts_with("*** LINK") {
            out.push(Event::Log(format!("converter: {l}")));
            if l.starts_with("Link") {
                out.push(Event::Progress("Step 3 of 3: linking the game.".to_string()));
            }
        }
        out
    }

    /// The last `k` lines, CRLF between them: the detail under a failure's heading.
    pub fn last_lines(&self, k: usize) -> String {
        let from = self.tail.len().saturating_sub(k);
        self.tail[from..].join("\r\n")
    }

    /// The refusal, else the last three lines: what a code 2/3/5 puts under its heading.
    fn why(&self) -> String {
        if self.refused.is_empty() {
            self.last_lines(3)
        } else {
            self.refused.clone()
        }
    }
}

/// Turns an exit code into the heading, detail and next step the window shows (`explain` there).
pub fn explain(code: i32, w: &Watch, out_dir: &Path) -> Outcome {
    let logs = format!(
        "converter_log.txt and converter_state.json from {}",
        out_dir.display()
    );
    match code {
        code::DONE => Outcome::new(0, "Your game is converted.", String::new(), Next::None),
        code::REFUSED => Outcome::new(
            code,
            "This game folder cannot be converted.",
            format!(
                "{}\r\nPress \"Choose my game folder\" and pick your unpacked game: the folder that holds exefs and romfs.",
                w.why()
            ),
            Next::Pick,
        ),
        code::DISK => Outcome::new(
            code,
            "Not enough free disk space for the conversion.",
            format!("{}\r\nFree some space on that drive, then press Convert again.", w.why()),
            Next::Retry,
        ),
        code::MANIFEST => Outcome::new(
            code,
            "The conversion did not come out as expected (a check after the first step failed).",
            format!("{}\r\nPlease send {logs} to the organiser.", w.last_lines(4)),
            Next::Retry,
        ),
        code::PROCESSOR => Outcome::new(
            code,
            "This PC's processor needs the build for older processors.",
            format!("{}\r\nPress \"Convert for an older processor\".", w.why()),
            Next::Older,
        ),
        code::USAGE => Outcome::new(
            code,
            "The converter does not understand the launcher (code 64).",
            format!(
                "{}\r\nUnpack the whole zip again: the converter and the launcher must come from the same bundle.",
                w.last_lines(2)
            ),
            Next::None,
        ),
        other => {
            let c = if !(0..=255).contains(&other) {
                format!("0x{:08X}", other as u32)
            } else {
                other.to_string()
            };
            Outcome::new(
                other,
                &format!("The conversion stopped (code {c})."),
                format!(
                    "{}\r\nPress Convert again: it carries on where it stopped. If it stops again, send {logs} to the organiser.",
                    w.last_lines(6)
                ),
                Next::Retry,
            )
        }
    }
}

/// `first_line`: the first line of a text file (UTF-8, maybe a BOM), quotes and blanks trimmed.
pub fn first_line(path: &Path) -> Option<String> {
    let data = std::fs::read(path).ok()?;
    let data = data.strip_prefix(b"\xEF\xBB\xBF").unwrap_or(&data);
    let end = data.iter().position(|&b| b == b'\r' || b == b'\n').unwrap_or(data.len());
    let s = String::from_utf8_lossy(&data[..end]);
    Some(s.trim_matches(|c| c == ' ' || c == '\t' || c == '"').to_string())
}

/// `quote`: a command-line argument quoted, a trailing backslash doubled so it does not escape the quote.
pub fn quote(s: &str) -> String {
    if s.ends_with('\\') {
        format!("\"{s}\\\"")
    } else {
        format!("\"{s}\"")
    }
}

/// `find_dump`: the unpacked game folder: `converter\game.txt`, else the folder beside the launcher's, else the tester
/// package's `user\beta\game.txt`. The second value says which of the three it came from.
pub fn find_dump(root: &Path) -> Option<(PathBuf, &'static str)> {
    let g = first_line(&root.join("converter").join("game.txt")).unwrap_or_default();
    if !g.is_empty() {
        return Some((PathBuf::from(g), "converter\\game.txt"));
    }
    let up = root.parent().unwrap_or(Path::new(""));
    let nt = up.join("THE DUSKBLOODS NETWORK TEST VER");
    if nt.join("base").join("exefs").join("main").is_file() {
        return Some((nt, "the folder beside the launcher's"));
    }
    let g = first_line(&up.join("user").join("beta").join("game.txt")).unwrap_or_default();
    if !g.is_empty() {
        return Some((PathBuf::from(g), "the tester package's user\\beta\\game.txt"));
    }
    None
}

/// Runs the converter once: no window, below normal priority, its output (stdout + stderr) line by line. A blank or
/// CR/space-terminated line never reaches `line`; the last piece without a newline does.
pub fn run_tool<F: FnMut(&str)>(tool: &Path, args: &[String], line: F) -> Run {
    run_tool_stopping(tool, args, None, line)
}

pub(crate) fn run_tool_stopping<F: FnMut(&str)>(
    tool: &Path,
    args: &[String],
    stop: Option<&std::sync::Arc<std::sync::Mutex<Option<crate::rebuild::BuildStopper>>>>,
    mut line: F,
) -> Run {
    let mut r = Run::default();
    let mut cmd = Command::new(tool);
    cmd.args(args)
        .stdin(Stdio::null())
        .stdout(Stdio::piped())
        .stderr(Stdio::piped())
        .env("PYTHONUNBUFFERED", "1")
        .env("PYTHONIOENCODING", "utf-8");
    if let Some(dir) = tool.parent() {
        cmd.current_dir(dir);
    }
    #[cfg(unix)]
    {
        use std::os::unix::process::CommandExt;
        cmd.process_group(0);
    }
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        const CREATE_NO_WINDOW: u32 = 0x0800_0000;
        const BELOW_NORMAL_PRIORITY_CLASS: u32 = 0x0000_4000;
        cmd.creation_flags(CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS);
    }
    let mut child = match cmd.spawn() {
        Ok(c) => c,
        Err(e) => {
            r.error = e.raw_os_error().unwrap_or(0) as u32;
            return r;
        }
    };
    let pid = child.id();
    let _active = crate::rebuild::register_active_pid(pid);
    let _unstopped_job = match stop {
        Some(slot) => {
            let stopper = crate::rebuild::BuildStopper::for_child(pid, None, job_object_for(&child));
            if let Ok(mut g) = slot.lock() {
                *g = Some(stopper);
            }
            None
        }
        None => Some(job_object_for(&child)),
    };
    let out = child.stdout.take();
    let err = child.stderr.take();
    // (the C++ merges both into one pipe, so their lines interleave as the tool wrote them; here each is read whole and
    // the lines are joined in their own order: the same lines, the interleaving between the two streams not guaranteed)
    let (tx, rx) = std::sync::mpsc::channel::<String>();
    let mut readers = Vec::new();
    let pipes: Vec<Box<dyn std::io::Read + Send>> = [out.map(|p| Box::new(p) as Box<dyn std::io::Read + Send>),
                                                   err.map(|p| Box::new(p) as Box<dyn std::io::Read + Send>)]
        .into_iter()
        .flatten()
        .collect();
    for pipe in pipes {
        let tx = tx.clone();
        readers.push(std::thread::spawn(move || {
            let mut pending: Vec<u8> = Vec::new();
            let mut buf = [0u8; 4096];
            let mut f = pipe;
            loop {
                use std::io::Read;
                let got = match f.read(&mut buf) {
                    Ok(0) | Err(_) => break,
                    Ok(n) => n,
                };
                pending.extend_from_slice(&buf[..got]);
                while let Some(nl) = pending.iter().position(|&b| b == b'\n') {
                    let mut l = pending[..nl].to_vec();
                    pending.drain(..=nl);
                    while matches!(l.last(), Some(b'\r') | Some(b' ')) {
                        l.pop();
                    }
                    let _ = tx.send(String::from_utf8_lossy(&l).into_owned());
                }
            }
            while matches!(pending.last(), Some(b'\r') | Some(b' ')) {
                pending.pop();
            }
            if !pending.is_empty() {
                let _ = tx.send(String::from_utf8_lossy(&pending).into_owned());
            }
        }));
    }
    drop(tx);
    for l in rx.iter() {
        line(&l);
    }
    for t in readers {
        let _ = t.join();
    }
    let status = child.wait();
    if let Some(slot) = stop {
        if let Ok(mut g) = slot.lock() {
            *g = None;
        }
    }
    let _ = _unstopped_job;
    r.code = status.ok().and_then(|s| s.code()).unwrap_or(0);
    r
}

/// The Windows arm: a job object with `KILL_ON_JOB_CLOSE`, so the converter and its compilers end with the launcher
/// Minimal Win32 Job Object FFI bindings declared directly to avoid pulling an extra `windows` crate dependency.
/// dependency; the handle is closed by `JobGuard::drop`, which kills the tree.
#[cfg(windows)]
pub(crate) fn job_object_for(child: &std::process::Child) -> Option<JobGuard> {
    use std::os::windows::io::AsRawHandle;
    let job = unsafe { CreateJobObjectW(std::ptr::null(), std::ptr::null()) };
    if job.is_null() {
        return None;
    }
    // JOBOBJECT_EXTENDED_LIMIT_INFORMATION with JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE (0x2000)
    let mut info = JobLimit::default();
    info.basic.limit_flags = 0x2000;
    let ok = unsafe {
        SetInformationJobObject(
            job,
            9, // JobObjectExtendedLimitInformation
            &info as *const _ as *const std::ffi::c_void,
            std::mem::size_of::<JobLimit>() as u32,
        )
    } != 0;
    if !ok {
        unsafe { CloseHandle(job) };
        return None;
    }
    let ok = unsafe { AssignProcessToJobObject(job, child.as_raw_handle() as *mut _) } != 0;
    if !ok {
        unsafe { CloseHandle(job) };
        return None;
    }
    Some(JobGuard(job))
}

#[cfg(windows)]
#[repr(C)]
#[derive(Default)]
struct JobBasic {
    per_process_user_time: i64,
    per_job_user_time: i64,
    limit_flags: u32,
    minimum_working_set_size: usize,
    maximum_working_set_size: usize,
    active_process_limit: u32,
    affinity_mask: usize,
    priority_class: u32,
    scheduling_class: u32,
}

#[cfg(windows)]
#[repr(C)]
#[derive(Default)]
struct JobLimit {
    basic: JobBasic,
    io_info: [u64; 6],
    process_memory_limit: usize,
    job_memory_limit: usize,
    peak_process_memory_used: usize,
    peak_job_memory_used: usize,
}

/// The job object's handle: dropping it closes the job, and `KILL_ON_JOB_CLOSE` ends everything in it.
#[cfg(windows)]
pub(crate) struct JobGuard(*mut std::ffi::c_void);

#[cfg(windows)]
unsafe impl Send for JobGuard {}

#[cfg(windows)]
impl Drop for JobGuard {
    fn drop(&mut self) {
        if !self.0.is_null() {
            unsafe { CloseHandle(self.0) };
        }
    }
}

#[cfg(windows)]
#[link(name = "kernel32")]
extern "system" {
    fn CreateJobObjectW(attrs: *const std::ffi::c_void, name: *const u16) -> *mut std::ffi::c_void;
    fn SetInformationJobObject(
        job: *mut std::ffi::c_void,
        class: u32,
        info: *const std::ffi::c_void,
        len: u32,
    ) -> i32;
    fn AssignProcessToJobObject(job: *mut std::ffi::c_void, process: *mut std::ffi::c_void) -> i32;
    fn CloseHandle(h: *mut std::ffi::c_void) -> i32;
}

/// The Unix arm: no job object exists, so the converter is only waited for; a launcher that goes away leaves it running,
/// as the C++ comments say the converter carries on at its next start anyway.
#[cfg(not(windows))]
pub(crate) fn job_object_for(_child: &std::process::Child) -> Option<()> {
    None
}
