//! (afterglow) "Collect my logs": the port's logs in one zip beside the game, every line hidden the way the launcher's
//! game log hides it.
//!
//! The zip is written in one pass exactly as the C++ does it: a local header with zeros, the deflated data, then a seek
//! back to patch CRC and both sizes; the central directory and the end record close the file, and `<zip>.part` is renamed
//! over the old zip. No ZIP64: the zip and every entry stay below 4 GB, and a file that would cross that limit is left out
//! (with the files after it) and reported. A file bigger than `max_bytes` keeps its last `max_bytes` from a line start,
//! after a note saying so.
//!
//! The unified launcher supplies the redaction (`redact` closure): this module never knows a rule, it only asks for one
//! line at a time, which is exactly what `gamelog::Redact::apply` is (L7's `redact` module).

use std::fs::{self, File, OpenOptions};
use std::io::{Read, Seek, SeekFrom, Write};
use std::path::{Path, PathBuf};

use flate2::{Compress, Compression, FlushCompress, Status};

/// 3.75 GB cap (keeps archive below 32-bit ZIP64 limits).
pub const ZIP_MAX: u64 = 0xF000_0000;
/// Archive filename written under the logs directory.
pub const ZIP_NAME: &str = "Duskbloods PC logs.zip";
/// `AG_COLLECT_FILE_MB` default: 1 GiB per collected file.
pub const DEFAULT_MAX_FILE_MB: u64 = 1024;

/// One entry of the zip: a file on this PC (missing: left out) or a text the launcher wrote, as is.
#[derive(Clone, Debug)]
pub struct Entry {
    pub name: String,
    pub file: Option<PathBuf>,
    pub text: Option<String>,
}

impl Entry {
    /// A text the launcher wrote (`about these logs.txt`).
    pub fn text(name: impl Into<String>, text: impl Into<String>) -> Entry {
        Entry { name: name.into(), file: None, text: Some(text.into()) }
    }
    /// A file on this PC; a file that is not there is left out of the zip.
    pub fn file(name: impl Into<String>, path: impl Into<PathBuf>) -> Entry {
        Entry { name: name.into(), file: Some(path.into()), text: None }
    }
}

/// What `write_zip` did: the names written, and why a zip was not written or a file left out.
#[derive(Debug, Default, Clone)]
pub struct CollectResult {
    /// The names written, in the order of the entries (`about these logs.txt` first when the launcher passes it).
    pub put: Vec<String>,
    /// Non-empty: the zip reached its size limit, or could not be written at all.
    pub problem: String,
}

/// Writes `zip` through `zip.part`, then replaces it. `redact` hides one line at a time; `max_bytes` is the largest part
/// of a file that goes in (`AG_COLLECT_FILE_MB`). false + `res.problem`: nothing was written.
pub fn write_zip(
    zip: &Path,
    entries: &[Entry],
    redact: &dyn Fn(&str) -> String,
    max_bytes: u64,
    res: &mut CollectResult,
) -> bool {
    let part = with_suffix(zip, ".part");
    let file = match OpenOptions::new().read(true).write(true).create(true).truncate(true).open(&part) {
        Ok(f) => f,
        Err(e) => {
            res.problem = format!("the zip could not be made (Windows error {})", io_code(&e));
            return false;
        }
    };
    let mut out = Out { file, at: 0, ok: true };
    let mut done: Vec<Written> = Vec::new();
    let mut stop = false;
    for e in entries {
        let mut w = Written { name: e.name.clone(), ..Default::default() };
        let mut too_big = false;
        match entry(&mut out, e, redact, max_bytes, &mut w, &mut too_big) {
            Some(()) => {
                done.push(w);
                res.put.push(e.name.clone());
            }
            None => {
                if too_big {
                    res.problem = format!(
                        "the zip reached its size limit: {} and the files after it are left out",
                        e.name
                    );
                    stop = true;
                }
            }
        }
        if stop || !out.ok {
            break;
        }
    }
    let cd = out.at;
    for w in &done {
        out.u32(0x0201_4b50);
        out.u16(20);
        out.u16(20);
        out.u16(0x0800);
        out.u16(8);
        out.u16(w.time);
        out.u16(w.date);
        out.u32(w.crc);
        out.u32(w.csize);
        out.u32(w.usize);
        out.u16(w.name.len() as u16);
        out.u16(0);
        out.u16(0);
        out.u16(0);
        out.u16(1); // (1: a text file)
        out.u32(0);
        out.u32(w.offset);
        out.put(w.name.as_bytes());
    }
    let cd_size = out.at - cd;
    out.u32(0x0605_4b50);
    out.u16(0);
    out.u16(0);
    out.u16(done.len() as u16);
    out.u16(done.len() as u16);
    out.u32(cd_size as u32);
    out.u32(cd as u32);
    out.u16(0);
    let ok = out.ok;
    drop(out);
    if !ok || !replace_file(&part, zip) {
        res.problem = "the zip could not be written".to_string();
        res.put.clear();
        let _ = fs::remove_file(&part);
        return false;
    }
    true
}

/// The DOS date and time of a zip entry from a Unix time and the offset from UTC to apply (`FileTimeToLocalFileTime` in
/// the C++: the launcher passes this PC's offset, tests pass 0). Below 1980 it is 1980-01-01 00:00, as there.
pub fn dos_time(unix_secs: i64, offset_secs: i64) -> (u16, u16) {
    let t = unix_secs + offset_secs;
    let days = t.div_euclid(86_400);
    let secs = t.rem_euclid(86_400);
    let (y, m, d) = civil_from_days(days);
    if y < 1980 {
        return (0, 1 << 5 | 1); // 1980-01-01 00:00 (the C++'s SYSTEMTIME{1980,1,0,...})
    }
    let time = ((secs / 3600) as u16) << 11 | (((secs / 60) % 60) as u16) << 5 | ((secs % 60) / 2) as u16;
    let date = (((y - 1980) as u16) << 9) | ((m as u16) << 5) | d as u16;
    (time, date)
}

/// Feeds one piece of an entry through the shared line splitter (crate::redact::Lines), hiding each line with
/// `redact`; `last` flushes an unfinished line with CRLF.
fn feed(redact: &dyn Fn(&str) -> String, lines: &mut crate::redact::Lines, data: &[u8], last: bool) -> Vec<u8> {
    let xf = |b: &[u8]| redact(&lossy(b)).into_bytes();
    lines.feed_with(&xf, data, last)
}

struct Out {
    file: File,
    at: u64,
    ok: bool,
}

impl Out {
    fn put(&mut self, b: &[u8]) {
        if self.ok && !b.is_empty() {
            self.ok = self.file.write_all(b).is_ok();
        }
        self.at += b.len() as u64;
    }
    fn u16(&mut self, v: u16) {
        self.put(&v.to_le_bytes());
    }
    fn u32(&mut self, v: u32) {
        self.put(&v.to_le_bytes());
    }
    fn seek(&mut self, to: u64) -> bool {
        self.ok = self.ok && self.file.seek(SeekFrom::Start(to)).is_ok();
        self.ok
    }
}

#[derive(Default)]
struct Written {
    name: String,
    crc: u32,
    csize: u32,
    usize: u32,
    offset: u32,
    time: u16,
    date: u16,
}

/// One entry; None: left out (a missing file), or too big for a zip without ZIP64 (`too_big`, and nothing of it stays).
fn entry(
    o: &mut Out,
    e: &Entry,
    redact: &dyn Fn(&str) -> String,
    max_bytes: u64,
    w: &mut Written,
    too_big: &mut bool,
) -> Option<()> {
    let mut file = None;
    let mut size = 0u64;
    let mtime;
    if let Some(p) = &e.file {
        let f = File::open(p).ok()?;
        let md = f.metadata().ok()?;
        size = md.len();
        mtime = md.modified().ok();
        file = Some(f);
    } else {
        mtime = Some(std::time::SystemTime::now());
    }
    w.name = e.name.clone();
    w.offset = o.at as u32;
    let (time, date) = mtime.map(unix_secs).map(|s| dos_time(s, 0)).unwrap_or((0, 1 << 5 | 1));
    w.time = time;
    w.date = date;
    o.u32(0x0403_4b50);
    o.u16(20);
    o.u16(0x0800); // (0x0800: the name is UTF-8)
    o.u16(8);
    o.u16(w.time);
    o.u16(w.date);
    o.u32(0); // (CRC and sizes: below, when known)
    o.u32(0);
    o.u32(0);
    o.u16(w.name.len() as u16);
    o.u16(0);
    o.put(w.name.as_bytes());
    let mut d = Deflate::new();
    let mut lines = crate::redact::Lines::new();
    match file.as_mut() {
        None => {
            let text = e.text.clone().unwrap_or_default();
            d.feed(o, feed(redact, &mut lines, text.as_bytes(), true).as_slice(), true);
        }
        Some(f) => {
            let mut skip_line = false;
            if size > max_bytes {
                skip_line = true;
                let _ = f.seek(SeekFrom::Start(size - max_bytes));
                let note = format!(
                    "[launcher] this file has {} MB: only its last {} MB are here\r\n",
                    size >> 20,
                    max_bytes >> 20
                );
                d.feed(o, note.as_bytes(), false);
            }
            let mut buf = vec![0u8; 1 << 20];
            loop {
                let n = match f.read(&mut buf) {
                    Ok(0) | Err(_) => 0,
                    Ok(n) => n,
                };
                if n == 0 || !d.ok || !o.ok || o.at >= ZIP_MAX || d.in_bytes >= ZIP_MAX {
                    break;
                }
                let mut at = 0usize;
                if skip_line {
                    match memchr(b'\n', &buf[..n]) {
                        None => continue,
                        Some(off) => {
                            at = off + 1;
                            skip_line = false;
                        }
                    }
                }
                let lines_out = feed(redact, &mut lines, &buf[at..n], false);
                d.feed(o, &lines_out, false);
            }
            let last = feed(redact, &mut lines, &[], true);
            d.feed(o, &last, true);
        }
    }
    if !o.ok {
        return None;
    }
    if !d.ok || o.at >= ZIP_MAX || d.in_bytes >= ZIP_MAX {
        // (too big for this zip: back to where the entry began)
        *too_big = d.ok;
        o.at = w.offset as u64;
        if o.seek(w.offset as u64) {
            let _ = o.file.set_len(w.offset as u64);
        }
        return None;
    }
    w.crc = d.crc.finalize();
    w.csize = d.out_bytes as u32;
    w.usize = d.in_bytes as u32;
    let end = o.at;
    o.seek(w.offset as u64 + 14);
    o.u32(w.crc);
    o.u32(w.csize);
    o.u32(w.usize);
    o.seek(end);
    o.at = end;
    if o.ok {
        Some(())
    } else {
        None
    }
}

/// One entry's data: CRC and both sizes as it goes (raw deflate, level 6, as `deflateInit2(-15, 8)` there).
struct Deflate {
    c: Compress,
    crc: crc32fast::Hasher,
    in_bytes: u64,
    out_bytes: u64,
    ok: bool,
}

impl Deflate {
    fn new() -> Deflate {
        Deflate {
            c: Compress::new(Compression::new(6), false),
            crc: crc32fast::Hasher::new(),
            in_bytes: 0,
            out_bytes: 0,
            ok: true,
        }
    }

    fn feed(&mut self, o: &mut Out, data: &[u8], finish: bool) {
        if !self.ok {
            return;
        }
        self.crc.update(data);
        self.in_bytes += data.len() as u64;
        let mut buf = [0u8; 65536];
        let mut fed = 0usize;
        loop {
            let before_in = self.c.total_in();
            let before_out = self.c.total_out();
            let flush = if finish { FlushCompress::Finish } else { FlushCompress::None };
            let status = match self.c.compress(&data[fed..], &mut buf, flush) {
                Ok(s) => s,
                Err(_) => {
                    self.ok = false;
                    return;
                }
            };
            fed += (self.c.total_in() - before_in) as usize;
            let produced = (self.c.total_out() - before_out) as usize;
            o.put(&buf[..produced]);
            self.out_bytes += produced as u64;
            if finish {
                if status == Status::StreamEnd {
                    return;
                }
            } else if fed >= data.len() && produced == 0 {
                return;
            }
            if !o.ok {
                self.ok = false;
                return;
            }
        }
    }
}

fn with_suffix(p: &Path, suffix: &str) -> PathBuf {
    let mut s = p.as_os_str().to_os_string();
    s.push(suffix);
    PathBuf::from(s)
}

/// `<part>` over `<zip>`: `MoveFileExW(MOVEFILE_REPLACE_EXISTING)` there; on Windows `rename` refuses an existing file.
fn replace_file(part: &Path, zip: &Path) -> bool {
    if fs::rename(part, zip).is_ok() {
        return true;
    }
    if zip.exists() && fs::remove_file(zip).is_ok() {
        return fs::rename(part, zip).is_ok();
    }
    false
}

fn unix_secs(t: std::time::SystemTime) -> i64 {
    match t.duration_since(std::time::UNIX_EPOCH) {
        Ok(d) => d.as_secs() as i64,
        Err(e) => -(e.duration().as_secs() as i64),
    }
}

/// `SystemTime` -> Unix seconds (the DOS stamp's input).
pub fn system_time_secs(t: std::time::SystemTime) -> i64 {
    unix_secs(t)
}

/// The Windows error code of an `io::Error` (the C++ prints `GetLastError`); 0 when it is not one.
fn io_code(e: &std::io::Error) -> u32 {
    e.raw_os_error().unwrap_or(0) as u32
}

fn memchr(needle: u8, hay: &[u8]) -> Option<usize> {
    hay.iter().position(|&b| b == needle)
}

fn lossy(b: &[u8]) -> String {
    String::from_utf8_lossy(b).into_owned()
}

/// 1970-01-01 + days -> (year, month, day) (Howard Hinnant's civil_from_days).
fn civil_from_days(z: i64) -> (i64, u32, u32) {
    let z = z + 719_468;
    let era = if z >= 0 { z } else { z - 146_096 } / 146_097;
    let doe = (z - era * 146_097) as u64; // [0, 146096]
    let yoe = (doe - doe / 1460 + doe / 36_524 - doe / 146_096) / 365; // [0, 399]
    let y = yoe as i64 + era * 400;
    let doy = doe - (365 * yoe + yoe / 4 - yoe / 100); // [0, 365]
    let mp = (5 * doy + 2) / 153; // [0, 11]
    let d = (doy - (153 * mp + 2) / 5 + 1) as u32; // [1, 31]
    let m = if mp < 10 { mp + 3 } else { mp - 9 } as u32; // [1, 12]
    (if m <= 2 { y + 1 } else { y }, m, d)
}
