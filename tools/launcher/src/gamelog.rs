//! (afterglow) Game log pipe capture, redaction, and rotation across platforms:
//! <game>/afterglow_log.txt, the four runs before kept as afterglow_log.1.txt (the last) to .4.txt, each line with this PC's
//! details hidden (redact.rs). The game's own output is shown as it comes.
use std::fs::{self, File, OpenOptions};
use std::io::{Read, Write};
#[cfg(unix)]
use std::os::fd::OwnedFd;
#[cfg(unix)]
use std::os::unix::net::UnixStream;
#[cfg(unix)]
use std::os::unix::process::ExitStatusExt;
use std::path::{Path, PathBuf};
use std::process::{Child, Command, ExitStatus, Stdio};
use std::sync::{Arc, Mutex};
use std::thread::JoinHandle;

use crate::redact::{Lines, Redact};

/// AG_GAME_LOG is not 0.
pub fn enabled() -> bool {
    crate::util::env("AG_GAME_LOG") != "0"
}

pub struct Relay {
    path: PathBuf,
    red: Redact,
    file: Option<Arc<Mutex<File>>>,
    /// the child's end of the pair: its stdout and stderr (taken by the child's Stdio). Unix: one socket pair, so both of
    /// the game's streams land in the log in the order it wrote them; Windows: two pipes, one reader each.
    #[cfg(unix)]
    child_end: Option<UnixStream>,
    /// the launcher's end, read by the thread started() makes
    #[cfg(unix)]
    parent_end: Option<UnixStream>,
    /// (windows) the log pipe's write end and read end, and NUL for the game's stdin
    #[cfg(not(unix))]
    child_in: Option<File>,
    #[cfg(not(unix))]
    child_out: Option<File>,
    #[cfg(not(unix))]
    win_read: Option<File>,
    child: Option<Child>,
    /// other processes to wait for with the game (online::ag_bridge)
    extra: Vec<Child>,
    readers: Vec<JoinHandle<()>>,
}

fn open_log_file(dir: &Path, header: &str) -> Result<(PathBuf, File), String> {
    let _ = fs::create_dir_all(dir);
    let path = dir.join("afterglow_log.txt");
    for k in (1..=4).rev() {
        let from = if k == 1 { path.clone() } else { dir.join(format!("afterglow_log.{}.txt", k - 1)) };
        let to = dir.join(format!("afterglow_log.{}.txt", k));
        if from.is_file() {
            let _ = fs::rename(&from, &to); // (replaces what was there)
        }
    }
    let mut file = OpenOptions::new()
        .write(true)
        .create_new(true)
        .open(&path)
        .map_err(|e| format!("the game's log could not be made ({}): the game starts as before", e))?;
    let _ = file.write_all(format!("{}\r\n", header).as_bytes());
    let _ = file.flush();
    Ok((path, file))
}

/// Rotates <dir>/afterglow_log.txt and returns the open file so a detached game can write directly without a pipe.
pub fn open_detached(dir: &Path, header: &str) -> Result<(PathBuf, File), String> {
    open_log_file(dir, header)
}

impl Relay {
    /// Rotates <dir>/afterglow_log.txt and makes it new with header as its first line, and the pipe. Err: the game starts as
    /// before.
    pub fn open(dir: &Path, red: Redact, header: &str) -> Result<Relay, String> {
        let (path, file) = open_log_file(dir, header)?;
        #[cfg(unix)]
        {
            let (child_end, parent_end) = UnixStream::pair()
                .map_err(|e| format!("the game's log pipe could not be made ({}): the game starts as before", e))?;
            return Ok(Relay {
                path,
                red,
                file: Some(Arc::new(Mutex::new(file))),
                child_end: Some(child_end),
                parent_end: Some(parent_end),
                child: None,
                extra: Vec::new(),
                readers: Vec::new(),
            });
        }
        #[cfg(not(unix))]
        {
            use std::os::windows::io::OwnedHandle;
            let (rd, wr) = std::io::pipe()
                .map_err(|e| format!("the game's log pipe could not be made ({}): the game starts as before", e))?;
            let win_read = File::from(OwnedHandle::from(rd));
            let child_out = File::from(OwnedHandle::from(wr));
            let child_in = OpenOptions::new()
                .read(true)
                .write(true)
                .open("NUL")
                .map_err(|e| format!("no NUL handle for the game's log ({}): the game starts as before", e))?;
            Ok(Relay {
                path,
                red,
                file: Some(Arc::new(Mutex::new(file))),
                child_in: Some(child_in),
                child_out: Some(child_out),
                win_read: Some(win_read),
                child: None,
                extra: Vec::new(),
                readers: Vec::new(),
            })
        }
    }

    pub fn path(&self) -> &Path {
        &self.path
    }

    /// Child PIDs tracked while waiting on this relay.
    pub fn pids(&self) -> Vec<u32> {
        let mut out = Vec::new();
        if let Some(c) = &self.child {
            out.push(c.id());
        }
        for c in &self.extra {
            out.push(c.id());
        }
        out
    }

    /// The child's stdout (and, a second call, its stderr): the pipe into the log.
    #[cfg(unix)]
    pub fn stdio(&self) -> Stdio {
        match self.child_end.as_ref() {
            Some(s) => Stdio::from(OwnedFd::from(s.try_clone().expect("the log pipe"))),
            None => Stdio::inherit(),
        }
    }

    /// The game log's two child handles (the null device for stdin, the pipe's write end for stdout and stderr) for
    /// online::start_game.
    #[cfg(not(unix))]
    pub fn child_files(&self) -> Option<(File, File)> {
        Some((self.child_in.as_ref()?.try_clone().ok()?, self.child_out.as_ref()?.try_clone().ok()?))
    }

    #[cfg(unix)]
    pub fn child_files(&self) -> Option<(File, File)> {
        let out = OwnedFd::from(self.child_end.as_ref()?.try_clone().ok()?);
        Some((File::open("/dev/null").ok()?, File::from(out)))
    }

    /// Another process to wait for with the game (online: ag_bridge).
    pub fn keep(&mut self, child: Child) {
        self.extra.push(child);
    }

    /// Starts cmd with the game's stdout and stderr going into the log. The Command's own copies of the pipe are given up
    /// here: while the launcher holds write handles, EOF never arrives.
    pub fn spawn(&self, cmd: &mut Command) -> std::io::Result<Child> {
        #[cfg(unix)]
        {
            cmd.stdout(self.stdio()).stderr(self.stdio());
            let child = cmd.spawn()?;
            cmd.stdout(Stdio::inherit()).stderr(Stdio::inherit());
            Ok(child)
        }
        #[cfg(not(unix))]
        {
            let (Some(i), Some(o)) = (self.child_in.as_ref(), self.child_out.as_ref()) else {
                return Err(std::io::Error::new(std::io::ErrorKind::Other, "the game's log pipe is closed"));
            };
            cmd.stdin(Stdio::from(i.try_clone()?))
                .stdout(Stdio::from(o.try_clone()?))
                .stderr(Stdio::from(o.try_clone()?));
            let child = cmd.spawn()?;
            cmd.stdin(Stdio::inherit()).stdout(Stdio::inherit()).stderr(Stdio::inherit());
            Ok(child)
        }
    }

    /// After the child has started: its lines go to the file (hidden) and to the launcher's own output, from now on.
    pub fn started(&mut self, child: Child) {
        // (the game has its own copies of the pipe: the parent's write end goes, so the reader sees the end of the log)
        #[cfg(unix)]
        {
            self.child_end = None;
        }
        let Some(file) = self.file.clone() else {
            self.child = Some(child);
            return;
        };
        let red = self.red.clone();
        #[cfg(unix)]
        if let Some(parent) = self.parent_end.take() {
            self.readers.push(std::thread::spawn(move || read_into(parent, file, red)));
        }
        #[cfg(not(unix))]
        {
            self.child_in = None;
            self.child_out = None; // (the game's copies keep the pipe open: it ends with the game)
            if let Some(rd) = self.win_read.take() {
                let (f, r) = (file.clone(), red.clone());
                self.readers.push(std::thread::spawn(move || read_into(rd, f, r)));
            }
        }
        self.child = Some(child);
    }

    /// Waits for the game's end and its last lines, writes the exit code line; the exit code.
    pub fn finish(&mut self) -> u32 {
        #[cfg(unix)]
        {
            self.child_end = None; // (nothing of the launcher's is still writing into the log)
        }
        let (code, crash) = match self.child.take() {
            Some(mut c) => ended(&c.wait()),
            None => (0, false),
        };
        for mut c in self.extra.drain(..) {
            let _ = c.wait(); // (online: ag_bridge stops with the game once the pid was handed over)
        }
        for handle in self.readers.drain(..) {
            let _ = handle.join(); // (the last lines, before the exit line)
        }
        if let Some(file) = self.file.as_ref() {
            if let Ok(mut f) = file.lock() {
                let line = format!(
                    "[launcher] the game ended, exit code 0x{:08x}{}\r\n",
                    code,
                    if crash { " (a crash: please send this file and afterglow_crash.txt beside it)" } else { "" }
                );
                let _ = f.write_all(line.as_bytes());
                let _ = f.flush();
            }
        }
        code
    }

    /// The game could not be started: the file says so, nothing is left open.
    pub fn abandon(&mut self) {
        #[cfg(unix)]
        {
            self.child_end = None;
            self.parent_end = None;
        }
        #[cfg(not(unix))]
        {
            self.child_in = None;
            self.child_out = None;
            self.win_read = None;
        }
        if let Some(file) = self.file.as_ref() {
            if let Ok(mut f) = file.lock() {
                let _ = f.write_all(b"[launcher] the game could not be started\r\n");
                let _ = f.flush();
            }
        }
        self.file = None;
    }
}

/// When the game log holds only the launcher's header (and its closing line) with no game output,
/// and AG_LAUNCH_ARGS was set: a note that the wrapper may have redirected or detached the output.
pub fn empty_wrapped_log_note(log_text: &str, launch_args: &str) -> Option<String> {
    let args = launch_args.trim();
    if args.is_empty() {
        return None;
    }
    let mut header = false;
    for line in log_text.lines() {
        let line = line.trim();
        if line.is_empty() {
            continue;
        }
        if line.starts_with("afterglow game log through Afterglow launcher ") {
            header = true;
        } else if line.starts_with("[launcher] the game ended, exit code ") {
            // (the launcher's own ending line: still no game output)
        } else {
            return None;
        }
    }
    if !header {
        return None;
    }
    Some(format!(
        "the game's log has no output (only the launcher's header) and AG_LAUNCH_ARGS is set ({}): \
         the wrapper may have redirected or detached the game's output",
        args
    ))
}

/// One of the child's streams into the log, redacted, as it comes.
fn read_into<R: Read>(mut from: R, file: Arc<Mutex<File>>, red: Redact) {
    let mut lines = Lines::new();
    let mut buf = vec![0u8; 65536];
    let mut out = std::io::stdout();
    loop {
        match from.read(&mut buf) {
            Ok(0) | Err(_) => break,
            Ok(n) => {
                let _ = out.write_all(&buf[..n]); // (the game's lines as it wrote them)
                let _ = out.flush();
                let text = lines.feed(&red, &buf[..n], false);
                if !text.is_empty() {
                    if let Ok(mut f) = file.lock() {
                        let _ = f.write_all(&text);
                    }
                }
            }
        }
    }
    let text = lines.feed(&red, b"", true);
    if let Ok(mut f) = file.lock() {
        if !text.is_empty() {
            let _ = f.write_all(&text);
        }
        let _ = f.flush();
    }
}

fn ended(status: &std::io::Result<ExitStatus>) -> (u32, bool) {
    match status {
        Ok(s) => {
            #[cfg(unix)]
            {
                let code = match s.code() {
                    Some(c) => c as u32,
                    None => 128 + s.signal().unwrap_or(0) as u32, // (a signal: the shell's number for it)
                };
                // On Unix, signal termination is reported as a crash; on Windows, NTSTATUS >= 0xC0000000.
                (code, s.signal().is_some() || code >= 0xC000_0000)
            }
            #[cfg(not(unix))]
            {
                // Windows: NTSTATUS >= 0xC0000000 indicates an unhandled crash.
                let code = s.code().unwrap_or(0) as u32;
                (code, code >= 0xC000_0000)
            }
        }
        Err(_) => (0, false),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn red() -> Redact {
        let mut r = Redact::new();
        r.path("/home/ann/game", "<game>");
        r
    }

    // The child the log test runs: the game's lines as it wrote them (CRLF, then LF), then exit 3. Ignored, so the
    // test binary runs it only when the test asks for --ignored; the same command works on Unix and Windows.
    #[test]
    #[ignore]
    fn log_child_writes_its_lines_and_exits_three() {
        let mut out = std::io::stdout();
        out.write_all(b"open /home/ann/game/x\r\nsecond\n").unwrap();
        out.flush().unwrap();
        std::process::exit(3);
    }

    #[test]
    fn empty_wrapped_log_note_only_when_game_output_is_missing_and_launch_args_are_set() {
        let header = "afterglow game log through Afterglow launcher 0.1.0. Hidden: paths.\r\n";
        let ended = "[launcher] the game ended, exit code 0x00000000\r\n";
        let only_header = format!("{}{}", header, ended);
        let note = empty_wrapped_log_note(&only_header, "gamemoderun %command%").unwrap();
        assert!(note.contains("no output"), "{note}");
        assert!(note.contains("AG_LAUNCH_ARGS"), "{note}");
        assert!(note.contains("wrapper"), "{note}");
        assert!(note.contains("gamemoderun %command%"), "{note}");
        assert!(empty_wrapped_log_note(&only_header, "  ").is_none());
        assert!(empty_wrapped_log_note(&only_header, "").is_none());
        assert!(empty_wrapped_log_note(&format!("{}game line\r\n{}", header, ended), "gamemoderun").is_none());
        assert!(empty_wrapped_log_note("game line\r\n", "gamemoderun").is_none());
        assert!(empty_wrapped_log_note("", "gamemoderun").is_none());
        assert!(empty_wrapped_log_note(&header, "gamemoderun").is_some());
    }

    #[test]
    fn rotates_and_keeps_the_last_lines() {
        let keep = crate::util::TestDir::new("gamelog"); // (under the target dir, not /tmp)
        let dir = keep.path().to_path_buf();
        fs::write(dir.join("afterglow_log.txt"), "old\n").unwrap();
        let mut r = Relay::open(&dir, red(), "header").unwrap();
        assert!(dir.join("afterglow_log.1.txt").is_file());
        let mut cmd = Command::new(std::env::current_exe().unwrap());
        cmd.args(["--ignored", "log_child_writes_its_lines_and_exits_three", "--nocapture"]);
        let child = r.spawn(&mut cmd).unwrap();
        r.started(child);
        assert_eq!(r.finish(), 3);
        let text = fs::read_to_string(dir.join("afterglow_log.txt")).unwrap();
        assert!(text.starts_with("header\r\n"), "{:?}", text);
        assert!(text.contains("open <game>/x\r\n"), "{:?}", text);
        assert!(text.contains("second\n"), "{:?}", text); // (the game's own line ends as it wrote them)
        assert!(text.contains("[launcher] the game ended, exit code 0x00000003"), "{:?}", text);
        fs::remove_dir_all(&dir).unwrap();
    }

    #[cfg(unix)] // (windows has no signals: there the NTSTATUS exit code is the crash)
    #[test]
    fn a_signal_is_a_crash() {
        let keep = crate::util::TestDir::new("gamelog_crash"); // (under the target dir, not /tmp)
        let dir = keep.path().to_path_buf();
        let mut r = Relay::open(&dir, red(), "header").unwrap();
        let mut cmd = Command::new("/bin/sh");
        cmd.arg("-c").arg("kill -SEGV $$");
        let child = r.spawn(&mut cmd).unwrap();
        r.started(child);
        assert_eq!(r.finish(), 139);
        let text = fs::read_to_string(dir.join("afterglow_log.txt")).unwrap();
        assert!(text.contains("exit code 0x0000008b (a crash"), "{:?}", text);
        fs::remove_dir_all(&dir).unwrap();
    }
}
