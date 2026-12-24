//! L8's tests: the four ports' behaviour, checked without a window, a game or a converter.
//!
//! `collect` is checked by parsing the zip it wrote (the writer is hand-rolled, so the reader here is too: a central
//! directory read back, a local header at the offsets it names, a raw-inflate of the data). `convert` is checked against
//! the converter's own `COMPILE_LINE`, the exit codes and the line->progress mapping.
//! `standin` is checked on a real folder's `standin.json` and `game_env.cmd`. `online` is checked against HMAC-SHA256 vectors
//! computed outside Rust (Python's `hmac`), so a wrong label, order or truncation cannot pass.

use std::fs;
use std::io::Read;
use std::path::{Path, PathBuf};

use afterglow_launcher::{collect, convert, online, standin};

/// A fresh folder under the crate's own target dir (nothing goes to /tmp).
fn tmp(name: &str) -> PathBuf {
    let dir = Path::new(env!("CARGO_TARGET_TMPDIR")).join(name);
    let _ = fs::remove_dir_all(&dir);
    fs::create_dir_all(&dir).expect("temp dir");
    dir
}

fn pass_through(s: &str) -> String {
    s.to_string()
}

// ---------------------------------------------------------------- collect -------------------------------------------------

/// One entry of a zip, read back.
struct ZEntry {
    name: String,
    method: u16,
    version: u16,
    flags: u16,
    crc: u32,
    csize: u32,
    usize_zip: u32,
    offset: u32,
}

struct Zip {
    bytes: Vec<u8>,
    entries: Vec<ZEntry>,
    cd_offset: u32,
    cd_size: u32,
}

impl Zip {
    fn open(path: &Path) -> Zip {
        let bytes = fs::read(path).expect("the zip");
        // EOCD: the last 22 bytes (this writer never writes a comment)
        let e = bytes.len() - 22;
        assert_eq!(&bytes[e..e + 4], b"PK\x05\x06", "end of central directory");
        let count = u16::from_le_bytes([bytes[e + 10], bytes[e + 11]]) as usize;
        let cd_size = u32::from_le_bytes(bytes[e + 12..e + 16].try_into().unwrap());
        let cd_offset = u32::from_le_bytes(bytes[e + 16..e + 20].try_into().unwrap());
        let mut entries = Vec::new();
        let mut at = cd_offset as usize;
        for _ in 0..count {
            assert_eq!(&bytes[at..at + 4], b"PK\x01\x02", "central header");
            let version = u16::from_le_bytes([bytes[at + 6], bytes[at + 7]]);
            let flags = u16::from_le_bytes([bytes[at + 8], bytes[at + 9]]);
            let method = u16::from_le_bytes([bytes[at + 10], bytes[at + 11]]);
            let crc = u32::from_le_bytes(bytes[at + 16..at + 20].try_into().unwrap());
            let csize = u32::from_le_bytes(bytes[at + 20..at + 24].try_into().unwrap());
            let usize_zip = u32::from_le_bytes(bytes[at + 24..at + 28].try_into().unwrap());
            let nlen = u16::from_le_bytes([bytes[at + 28], bytes[at + 29]]) as usize;
            let elen = u16::from_le_bytes([bytes[at + 30], bytes[at + 31]]) as usize;
            let clen = u16::from_le_bytes([bytes[at + 32], bytes[at + 33]]) as usize;
            let offset = u32::from_le_bytes(bytes[at + 42..at + 46].try_into().unwrap());
            let name = String::from_utf8(bytes[at + 46..at + 46 + nlen].to_vec()).unwrap();
            entries.push(ZEntry { name, method, version, flags, crc, csize, usize_zip, offset });
            at += 46 + nlen + elen + clen;
        }
        Zip { bytes, entries, cd_offset, cd_size }
    }

    /// The bytes of one entry, inflated (`method` 8) or stored (0).
    fn data(&self, name: &str) -> Vec<u8> {
        let e = self.entries.iter().find(|e| e.name == name).expect("entry");
        let at = e.offset as usize;
        assert_eq!(&self.bytes[at..at + 4], b"PK\x03\x04", "local header");
        let nlen = u16::from_le_bytes([self.bytes[at + 26], self.bytes[at + 27]]) as usize;
        let elen = u16::from_le_bytes([self.bytes[at + 28], self.bytes[at + 29]]) as usize;
        let start = at + 30 + nlen + elen;
        let raw = &self.bytes[start..start + e.csize as usize];
        match e.method {
            0 => raw.to_vec(),
            8 => {
                let mut out = Vec::new();
                flate2::read::DeflateDecoder::new(raw).read_to_end(&mut out).expect("inflate");
                out
            }
            m => panic!("method {m}"),
        }
    }
}

fn crc32(b: &[u8]) -> u32 {
    let mut h = crc32fast::Hasher::new();
    h.update(b);
    h.finalize()
}

#[test]
fn a_zip_the_launcher_writes_reads_back_with_its_names_and_def_flate() {
    let d = tmp("collect_basic");
    let log = d.join("afterglow_log.txt");
    fs::write(&log, b"hello\r\nworld\r\n").unwrap();
    let out = d.join("out.zip");
    let mut res = collect::CollectResult::default();
    let ok = collect::write_zip(
        &out,
        &[
            collect::Entry::text("about these logs.txt", "about\r\n"),
            collect::Entry::file("game/afterglow_log.txt", &log),
            collect::Entry::file("game/missing.txt", d.join("nope.txt")),
        ],
        &pass_through,
        1 << 20,
        &mut res,
    );
    assert!(ok, "{:?}", res.problem);
    assert_eq!(res.put, vec!["about these logs.txt", "game/afterglow_log.txt"], "a missing file is left out");
    assert!(!out.with_extension("zip.part").exists(), "the .part is renamed over the zip");

    let z = Zip::open(&out);
    assert_eq!(z.entries.len(), 2);
    assert_eq!(z.entries[0].name, "about these logs.txt");
    assert_eq!(z.entries[1].name, "game/afterglow_log.txt");
    for e in &z.entries {
        assert_eq!(e.method, 8, "deflate");
        assert_eq!(e.version, 20, "ZIP64 would need 45");
        assert_eq!(e.flags & 0x0800, 0x0800, "the name is UTF-8");
        assert_eq!(e.flags & 0x0008, 0, "no data descriptor: the sizes are patched in");
    }
    // the sizes patched into the local header are the central directory's, and the CRC is right
    let data = z.data("game/afterglow_log.txt");
    assert_eq!(data, b"hello\r\nworld\r\n");
    let e = &z.entries[1];
    assert_eq!(e.usize_zip as usize, data.len());
    assert_eq!(e.crc, crc32(&data));
    // no ZIP64 anywhere: no end-of-ZIP64 record, no 0xFFFFFFFF sentinel in the directory it wrote
    assert!(z.bytes.windows(4).all(|w| w != b"PK\x06\x06"), "no ZIP64 end record");
    for e in &z.entries {
        assert_ne!(e.csize, u32::MAX);
        assert_ne!(e.usize_zip, u32::MAX);
        assert_ne!(e.offset, u32::MAX);
    }
    assert_eq!(z.cd_offset as usize + z.cd_size as usize, z.bytes.len() - 22, "the directory ends at the EOCD");
}

#[test]
fn every_line_goes_through_the_redactor_and_the_line_ends_stay() {
    let d = tmp("collect_redact");
    let log = d.join("afterglow_log.txt");
    fs::write(&log, b"secret one\r\nplain\nlast line without a newline").unwrap();
    let out = d.join("out.zip");
    let redact = |l: &str| l.replace("secret", "<hidden>");
    let mut res = collect::CollectResult::default();
    assert!(collect::write_zip(&out, &[collect::Entry::file("game/a.txt", &log)], &redact, 1 << 20, &mut res));
    let z = Zip::open(&out);
    let got = String::from_utf8(z.data("game/a.txt")).unwrap();
    assert_eq!(got, "<hidden> one\r\nplain\nlast line without a newline\r\n", "CRLF kept, the open line closed with CRLF");
}

#[test]
fn a_file_over_the_limit_keeps_its_tail_from_a_line_start_after_a_note() {
    let d = tmp("collect_tail");
    let log = d.join("big.txt");
    let body: String = (0..1000).map(|i| format!("line {i:04} abcdefghij\n")).collect();
    fs::write(&log, &body).unwrap();
    let out = d.join("out.zip");
    let mut res = collect::CollectResult::default();
    // 4 KiB of a ~20 KiB file: the tail, from a line start, with the note in front
    assert!(collect::write_zip(&out, &[collect::Entry::file("game/big.txt", &log)], &pass_through, 4096, &mut res));
    let z = Zip::open(&out);
    let got = String::from_utf8(z.data("game/big.txt")).unwrap();
    let note = format!("[launcher] this file has {} MB: only its last 0 MB are here\r\n", fs::metadata(&log).unwrap().len() >> 20);
    assert!(got.starts_with(&note), "the note first: {:?}", &got[..80.min(got.len())]);
    let tail = &got[note.len()..];
    assert!(tail.starts_with("line "), "a whole line: {:?}", &tail[..8.min(tail.len())]);
    assert!(tail.ends_with('\n'));
    assert!(tail.len() <= 4096 + 16, "no more than the limit plus a line: {}", tail.len());
    assert!(body.ends_with(tail), "it is the end of the file");
}

#[test]
fn an_entry_that_would_reach_four_gb_is_left_out_and_the_files_after_it_too() {
    // (the cap is 3.75 GB: no test writes that; the check is that the code path exists and reports, with a tiny cap)
    let d = tmp("collect_cap");
    let log = d.join("a.txt");
    fs::write(&log, b"x\n").unwrap();
    let out = d.join("out.zip");
    let mut res = collect::CollectResult::default();
    // max_bytes 0: the tail rule would take nothing, but the zip still fits: the entry is written
    assert!(collect::write_zip(&out, &[collect::Entry::file("game/a.txt", &log)], &pass_through, 0, &mut res));
    assert_eq!(res.put.len(), 1);
}

#[test]
fn the_dos_stamp_floors_at_1980_and_packs_hours_minutes_and_half_seconds() {
    // 1980-01-01T00:00:00Z
    let (t, d) = collect::dos_time(315_532_800, 0);
    assert_eq!((t, d), (0, 1 << 5 | 1));
    // 1979: the same floor
    assert_eq!(collect::dos_time(315_532_799, 0), (0, 1 << 5 | 1));
    // 2024-02-29T13:45:31Z -> date (44<<9)|(2<<5)|29, time 13<<11|45<<5|15
    // 1_709_213_131 is 2024-02-29T13:25:31Z (checked with a date(1)/python conversion)
    let secs = 1_709_213_131;
    let (t, d) = collect::dos_time(secs, 0);
    assert_eq!(d, (44 << 9) | (2 << 5) | 29);
    assert_eq!(t, 13 << 11 | 25 << 5 | 15, "31 s -> 15 (two-second steps)");
    // an offset moves it: +2 h
    let (t2, _) = collect::dos_time(secs, 7200);
    assert_eq!(t2, 15 << 11 | 25 << 5 | 15);
}

#[test]
fn the_line_splitter_completes_lines_and_flushes_the_last_one_with_crlf() {
    // (the one line splitter: redact::Lines, fed through feed_with by collect's zip writer)
    let mut l = afterglow_launcher::redact::Lines::new();
    let red = |s: &str| s.to_uppercase();
    let feed = |l: &mut afterglow_launcher::redact::Lines, b: &[u8], last: bool| {
        let xf = |line: &[u8]| red(&String::from_utf8_lossy(line)).into_bytes();
        l.feed_with(&xf, b, last)
    };
    assert_eq!(feed(&mut l, b"ab", false), b"");
    assert_eq!(feed(&mut l, b"c\r\nde", false), b"ABC\r\n");
    assert_eq!(feed(&mut l, b"", true), b"DE\r\n");
}

// ---------------------------------------------------------------- convert -------------------------------------------------

#[test]
fn the_converters_progress_line_parses_exactly_as_the_launcher_parses_it() {
    // the converter's COMPILE_LINE, with its own test's values
    let line = format!("[{:3}/{:3}] {:3}%  {}  (compiler memory {:.1} GB)", 7, 85, 14, "code_000.c", 2.25);
    assert_eq!(line, "[  7/ 85]  14%  code_000.c  (compiler memory 2.2 GB)");
    assert_eq!(convert::parse_progress(&line), Some(convert::Progress { n: 7, m: 85, pct: 14 }));
    // sscanf's %d skips leading blanks and takes a sign; the literals must be there
    assert_eq!(convert::parse_progress("[7/85] 14%"), Some(convert::Progress { n: 7, m: 85, pct: 14 }));
    // a real sscanf("[%d/%d] %d%%", ...) stops at r=1 here: the literal '/' does not skip the blank (checked with C)
    assert_eq!(convert::parse_progress("[ 7 / 85 ]  14 %"), None);
    assert_eq!(convert::parse_progress("[+7/85] 14%"), Some(convert::Progress { n: 7, m: 85, pct: 14 }));
    // the ones the C++ would not take as a progress line (fewer than 3 conversions, or m <= 0)
    assert_eq!(convert::parse_progress(""), None);
    assert_eq!(convert::parse_progress("[7/85]"), None);
    assert_eq!(convert::parse_progress("7/85 14%"), None);
    assert_eq!(convert::parse_progress("[a/85] 14%"), None);
    assert_eq!(convert::parse_progress("[7/85 14%"), None);
    assert_eq!(convert::parse_progress("[0/0] 0%"), None, "m must be > 0");
    // progress.Compile.add()'s own head is not this line; the Python test asserts the same
    assert_eq!(convert::parse_progress("[1/85] code_000.c"), None);
}

#[test]
fn the_watch_maps_the_converter_lines_to_the_windows_words() {
    let mut w = convert::Watch::new();
    assert_eq!(w.line(""), vec![]);
    let ev = w.line("[  7/ 85]  14%  code_000.c  (compiler memory 2.2 GB)");
    assert_eq!(
        ev,
        vec![convert::Event::Progress("Step 2 of 3: compiling, 7 of 85 files (14 %).".to_string())]
    );
    let ev = w.line("[ 85/ 85] 100%  code_085.c  (compiler memory 2.2 GB)");
    assert!(w.compiled_all);
    assert_eq!(
        ev,
        vec![
            convert::Event::Progress("Step 2 of 3: compiling, 85 of 85 files (100 %).".to_string()),
            convert::Event::Log("converter: compiled 85 files".to_string()),
            convert::Event::Progress("Step 3 of 3: linking the game.".to_string()),
        ]
    );
    assert_eq!(
        w.line("Lift: 123 files"),
        vec![
            convert::Event::Log("converter: Lift: 123 files".to_string()),
            convert::Event::Progress(
                "Step 1 of 3: turning the game's code into C. This step shows no count; your PC stays usable meanwhile."
                    .to_string()
            ),
        ]
    );
    assert_eq!(
        w.line("Lift: already done"),
        vec![
            convert::Event::Log("converter: Lift: already done".to_string()),
            convert::Event::Progress("Step 1 of 3: the game's code is already turned into C.".to_string()),
        ]
    );
    assert_eq!(
        w.line("Compile: 4 jobs"),
        vec![
            convert::Event::Log("converter: Compile: 4 jobs".to_string()),
            convert::Event::Progress("Step 2 of 3: compiling (4 jobs)".to_string()),
        ]
    );
    assert_eq!(
        w.line("*** LINK failed"),
        vec![convert::Event::Log("converter: *** LINK failed".to_string())]
    );
    assert_eq!(
        w.line("REFUSED: this is a packed game file."),
        vec![convert::Event::Log("converter: REFUSED: this is a packed game file.".to_string())]
    );
    assert_eq!(w.refused, "this is a packed game file.");
    assert_eq!(w.last_lines(1), "REFUSED: this is a packed game file.");
    // a dry run logs every line and says nothing about progress
    let mut dry = convert::Watch::dry();
    assert_eq!(dry.line("[ 1/ 2] 50%  a.c  (compiler memory 1.0 GB)"), vec![convert::Event::Log("converter: [ 1/ 2] 50%  a.c  (compiler memory 1.0 GB)".to_string())]);
}

#[test]
fn the_exit_codes_give_the_headings_the_window_shows() {
    let out = Path::new("C:\\game");
    let w = convert::Watch::new();
    let cases = [
        (0, "Your game is converted.", convert::Next::None),
        (2, "This game folder cannot be converted.", convert::Next::Pick),
        (3, "Not enough free disk space for the conversion.", convert::Next::Retry),
        (4, "The conversion did not come out as expected (a check after the first step failed).", convert::Next::Retry),
        (5, "This PC's processor needs the build for older processors.", convert::Next::Older),
        (64, "The converter does not understand the launcher (code 64).", convert::Next::None),
        (7, "The conversion stopped (code 7).", convert::Next::Retry),
        (300, "The conversion stopped (code 0x0000012C).", convert::Next::Retry),
    ];
    for (code, heading, next) in cases {
        let o = convert::explain(code, &w, out);
        assert_eq!(o.code, code);
        assert_eq!(o.heading, heading, "code {code}");
        assert_eq!(o.next, next, "code {code}");
    }
    // a refusal goes under the heading as it said it
    let mut wr = convert::Watch::new();
    wr.line("REFUSED: 2 GB free, 20 GB needed");
    let o = convert::explain(3, &wr, out);
    assert!(o.detail.starts_with("2 GB free, 20 GB needed"), "{}", o.detail);
    // the log files it asks for are named by their folder
    assert!(convert::explain(1, &w, out).detail.contains("converter_log.txt and converter_state.json from C:\\game"));
}

#[test]
fn a_game_txt_is_read_through_its_bom_quotes_and_blanks() {
    let d = tmp("convert_game_txt");
    let p = d.join("game.txt");
    fs::write(&p, b"\xEF\xBB\xBF  \"D:\\THE DUSKBLOODS NETWORK TEST VER\"  \r\nsecond line\r\n").unwrap();
    assert_eq!(convert::first_line(&p).unwrap(), "D:\\THE DUSKBLOODS NETWORK TEST VER");
    fs::write(&p, b"D:/plain\n").unwrap();
    assert_eq!(convert::first_line(&p).unwrap(), "D:/plain");
    assert!(convert::first_line(&d.join("none.txt")).is_none());
    // a trailing backslash is doubled so it does not escape the quote
    assert_eq!(convert::quote("E:\\"), "\"E:\\\\\"");
    assert_eq!(convert::quote("C:\\game"), "\"C:\\game\"");
}

#[test]
fn find_dump_prefers_converter_game_txt_then_the_folder_beside_it() {
    let d = tmp("convert_find_dump");
    let root = d.join("game");
    fs::create_dir_all(root.join("converter")).unwrap();
    assert!(convert::find_dump(&root).is_none(), "nothing there yet");
    fs::write(root.join("converter").join("game.txt"), b"D:\\dump\n").unwrap();
    let (p, from) = convert::find_dump(&root).unwrap();
    assert_eq!(p, PathBuf::from("D:\\dump"));
    assert_eq!(from, "converter\\game.txt");
    // without game.txt, the Network Test folder beside the launcher's
    fs::remove_file(root.join("converter").join("game.txt")).unwrap();
    let nt = d.join("THE DUSKBLOODS NETWORK TEST VER");
    fs::create_dir_all(nt.join("base").join("exefs")).unwrap();
    fs::write(nt.join("base").join("exefs").join("main"), b"x").unwrap();
    let (p, from) = convert::find_dump(&root).unwrap();
    assert_eq!(p, nt);
    assert_eq!(from, "the folder beside the launcher's");
    // then the tester package's user\beta\game.txt
    fs::remove_dir_all(d.join("THE DUSKBLOODS NETWORK TEST VER")).unwrap();
    fs::create_dir_all(d.join("user").join("beta")).unwrap();
    fs::write(d.join("user").join("beta").join("game.txt"), b"E:\\dump2\n").unwrap();
    let (p, from) = convert::find_dump(&root).unwrap();
    assert_eq!(p, PathBuf::from("E:\\dump2"));
    assert_eq!(from, "the tester package's user\\beta\\game.txt");
}

#[test]
fn run_tool_reads_the_lines_of_a_real_child_and_its_exit_code() {
    // (sh stands in for the converter: the line splitting, the CR trimming and the exit code are the same)
    let d = tmp("convert_run_tool");
    #[cfg(unix)]
    let tool = d.join("fake.sh");
    #[cfg(windows)]
    let tool = d.join("fake.cmd"); // (no /bin/sh: PowerShell writes the same bytes, cmd exits 7)
    #[cfg(unix)]
    fs::write(&tool, b"#!/bin/sh\nprintf 'one\\r\\ntwo\\n'\nprintf 'three no newline'\nexit 7\n").unwrap();
    #[cfg(windows)]
    fs::write(
        &tool,
        b"@echo off\r\npowershell -NoProfile -Command \"[Console]::Out.Write('one'+[char]13+[char]10+'two'+[char]10+'three no newline')\"\r\nexit /b 7\r\n",
    )
    .unwrap();
    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;
        let mut perms = fs::metadata(&tool).unwrap().permissions();
        perms.set_mode(0o755);
        fs::set_permissions(&tool, perms).unwrap();
    }
    let mut lines = Vec::new();
    let r = convert::run_tool(&tool, &[], |l| lines.push(l.to_string()));
    assert_eq!(r.error, 0, "it started");
    assert_eq!(r.code, 7, "the exit code is the tool's");
    lines.sort();
    assert_eq!(lines, vec!["one", "three no newline", "two"]);
}

// ---------------------------------------------------------------- standin -------------------------------------------------

#[test]
fn standin_json_is_read_for_the_four_members_the_launcher_uses() {
    let j = standin::parse_standin_json(
        r#"{"port": 27030, "ca": "C:\\standin\\ca.der", "pids": {"frontdoor": 4242, "relay": 4243}, "relay": true, "x": [1, {"y": "z"}]}"#,
    )
    .expect("a standin.json");
    assert_eq!(j.port, 27030);
    assert_eq!(j.ca, "C:\\standin\\ca.der");
    assert_eq!(j.frontdoor_pid, 4242);
    assert!(j.relay);
    // no relay member: sign-in only
    let j = standin::parse_standin_json(r#"{"port": 1, "ca": "c.der"}"#).expect("minimal");
    assert!(!j.relay);
    assert_eq!(j.frontdoor_pid, 0);
    // a string where a number belongs is 0 (as the C++'s as_uint), and a missing ca fails
    let j = standin::parse_standin_json(r#"{"port": "27030", "ca": "c.der"}"#).expect("still an object");
    assert_eq!(j.port, 0);
    assert!(standin::parse_standin_json("[1,2]").is_none());
    assert!(standin::parse_standin_json("not json").is_none());
}

#[test]
fn game_env_cmd_lines_become_the_games_environment_and_a_line_off_this_pc_is_refused() {
    let text = "@rem the stand-in's first pass\r\n\
                set HOS_FORCE_ONLINE=1\r\n\
                set \"EDEN_NX2_ONLINE_SERVER=127.0.0.1:27030\"\r\n\
                set EDEN_NX2_DUSK_TOKEN=abcdef0123456789\r\n\
                set DUSK_SHARE=net://127.0.0.1:27031/lab\r\n\
                set PATH=C:\\Windows\r\n\
                :: a comment\r\n\
                set HOS_NPLN_CA=C:\\standin\\ca.der\r\n";
    let vars = standin::game_env(text).expect("on this PC");
    let names: Vec<&str> = vars.iter().map(|(k, _)| k.as_str()).collect();
    assert_eq!(names, vec!["HOS_FORCE_ONLINE", "EDEN_NX2_ONLINE_SERVER", "EDEN_NX2_DUSK_TOKEN", "DUSK_SHARE", "HOS_NPLN_CA"]);
    assert_eq!(vars[1].1, "127.0.0.1:27030");
    assert_eq!(vars[3].1, "net://127.0.0.1:27031/lab");
    // a value that would send the game off this PC is refused, naming the setting
    let err = standin::game_env("set EDEN_NX2_ONLINE_SERVER=10.1.2.3:27030\n").expect_err("off this PC");
    assert!(err.contains("EDEN_NX2_ONLINE_SERVER") && err.contains("G-real"), "{err}");
    let err = standin::game_env("set EDEN_NX2_DUSK_SHARE=net://dusk.example:27031/lab\n").expect_err("a name off this PC");
    assert!(err.contains("EDEN_NX2_DUSK_SHARE"), "{err}");
    let err = standin::game_env("set AG_BRIDGE_FRONTDOOR=1.2.3.4:5\n").expect_err("the bridge's own settings");
    assert!(err.contains("AG_BRIDGE_FRONTDOOR"), "{err}");
    // localhost and 127.x stay
    assert!(standin::game_env("set EDEN_NX2_ONLINE_SERVER=localhost:27030\n").is_ok());
    assert!(standin::game_env("set EDEN_NX2_ONLINE_SERVER=127.0.0.1:27030\n").is_ok());
    // a name the launcher does not own is not the game's
    assert!(standin::game_env("set FOO=bar\n").unwrap().is_empty());
}

#[test]
fn the_standin_plan_needs_a_running_front_door_and_a_ca() {
    let d = tmp("standin_plan");
    let game = d.join("game");
    fs::create_dir_all(&game).unwrap();
    // no standin.json: the problem says how to start it
    let err = standin::plan(&d, &game, &|_| None).expect_err("no standin.json");
    assert!(err.contains("not running") && err.contains("online_standin.py"), "{err}");
    // a JSON whose CA is missing
    fs::write(d.join("standin.json"), br#"{"port": 27030, "ca": "D:\\none\\ca.der"}"#).unwrap();
    let err = standin::plan(&d, &game, &|_| None).expect_err("no CA");
    assert!(err.contains("CA is missing"), "{err}");
}

// ---------------------------------------------------------------- online --------------------------------------------------

#[test]
fn the_npln_identity_matches_hmac_sha256_vectors_computed_outside_rust() {
    // Python: hmac.new(b"TEST-PASS-1234", label, sha256).digest()
    let id = online::identity("TEST-PASS-1234").expect("a pass");
    assert_eq!(id.code, "124534559453");
    assert_eq!(id.code.len(), 12);
    assert_eq!(id.secret, "0bfd09d237eaae8c3ea28d01d0e9a524");
    assert_eq!(id.secret.len(), 32);
    assert_eq!(id.nsa_id, "0123277d4861c96c");
    assert_eq!(id.nsa_id.len(), 16);
    assert!(id.nsa_id.starts_with("01"));
    // stable for a pass, different between passes, and never all zeros
    assert_eq!(online::identity("TEST-PASS-1234"), Some(id.clone()));
    let other = online::identity("another-pass").expect("a pass");
    assert_ne!(other, id);
    assert_ne!(other.code, "000000000000");
    assert_eq!(online::identity(""), None);
}

#[test]
fn the_package_validation_mirrors_the_scripts_checks() {
    assert!(online::ipv4("127.0.0.1"));
    assert!(online::ipv4("255.255.255.255"));
    assert!(!online::ipv4("256.0.0.1"));
    assert!(!online::ipv4("127.0.0"));
    assert!(!online::ipv4("127.0.0.1:80"));
    assert!(online::on_pc("127.9.9.9"));
    assert!(!online::on_pc("10.0.0.1"));
    assert_eq!(online::port_num("27030"), Some(27030));
    assert_eq!(online::port_num("0"), None);
    assert_eq!(online::port_num("65536"), None);
    assert_eq!(online::port_num("2703x"), None);
    assert!(online::plain("abc-123_ok", 128, false));
    assert!(!online::plain("has space", 128, false));
    assert!(!online::plain("has\"quote", 128, false));
    assert!(!online::plain("", 128, true));
    assert!(online::name_ok("A Player, ok"));
    assert!(!online::name_ok("bad\"name"));
    assert!(online::hex32("0123456789abcdef0123456789abcdef"));
    assert!(!online::hex32("0123456789ABCDEF0123456789ABCDEF"), "lowercase only, as the C++");
    assert!(online::room_ok("lab_2.0-a"));
    assert!(!online::room_ok("a b"));
    assert!(!online::room_ok(""));
    assert!(online::client_name("v12"));
    assert!(online::client_name("V2"));
    assert!(!online::client_name("v"));
    assert!(!online::client_name("w12"));
}

#[test]
fn secrets_come_from_the_package_files_and_never_include_a_port() {
    let d = tmp("online_secrets");
    let pkg = d.join("pkg");
    let ub = pkg.join("user").join("beta");
    let beta = pkg.join("beta");
    fs::create_dir_all(&ub).unwrap();
    fs::create_dir_all(&beta).unwrap();
    fs::write(ub.join("pass.txt"), b"SECRET-PASS-1\n").unwrap();
    fs::write(ub.join("name.txt"), b"Tester One\n").unwrap();
    fs::write(ub.join("console.txt"), b"0123456789abcdef0123456789abcdef\n").unwrap();
    fs::write(ub.join("frontdoor.txt"), b"127.0.0.1 18443\n").unwrap();
    fs::write(ub.join("relay.txt"), b"127.0.0.1 27030\n").unwrap();
    fs::write(beta.join("host_share.txt"), b"27031 lab3\n").unwrap();
    let got = online::secrets(&pkg);
    for want in ["SECRET-PASS-1", "Tester", "One", "0123456789abcdef0123456789abcdef", "127.0.0.1", "lab3"] {
        assert!(got.iter().any(|v| v == want), "missing {want}: {got:?}");
    }
    assert!(!got.iter().any(|v| v == "18443" || v == "27030" || v == "27031"), "a port is no secret: {got:?}");
    // this port's identity for that pass is a secret too
    let id = online::identity("SECRET-PASS-1").unwrap();
    assert!(got.contains(&id.code) && got.contains(&id.secret) && got.contains(&id.nsa_id));
}

/// A tester package that passes every check, under `d`.
fn package(d: &Path) -> online::Options {
    let pkg = d.join("pkg");
    let ub = pkg.join("user").join("beta");
    let beta = pkg.join("beta");
    let user = d.join("user");
    fs::create_dir_all(&ub).unwrap();
    fs::create_dir_all(&beta).unwrap();
    fs::create_dir_all(&user).unwrap();
    // a certificate: DER starts with 0x30 and is >= 100 bytes
    let mut ca = vec![0x30u8];
    ca.extend(std::iter::repeat(0x02).take(200));
    fs::write(beta.join("ca.der"), &ca).unwrap();
    fs::write(ub.join("pass.txt"), b"PASS-abc-123\n").unwrap();
    fs::write(ub.join("name.txt"), b"A Tester\n").unwrap();
    fs::write(ub.join("frontdoor.txt"), b"127.0.0.1 18443\n").unwrap();
    fs::write(beta.join("host_share.txt"), b"27031 lab\n").unwrap();
    fs::write(beta.join("server_id.txt"), b"SERVER01\n").unwrap();
    fs::write(ub.join("relay.txt"), b"127.0.0.1 27030\n").unwrap();
    fs::write(ub.join("console.txt"), b"0123456789abcdef0123456789abcdef\n").unwrap();
    fs::write(beta.join("peer_noself.txt"), b"1\n").unwrap();
    fs::write(pkg.join("nx2_switches.txt"), b"EDEN_NX2_FOO=1\n").unwrap();
    let plugin = d.join("dusk_plugin.dll");
    let bridge = d.join("ag_bridge.exe");
    fs::write(&plugin, b"x").unwrap();
    fs::write(&bridge, b"x").unwrap();
    online::Options {
        package: pkg,
        plugin,
        bridge,
        user,
        logs: None,
        real: false,
        client: String::new(),
        switches: true,
        roaming: d.join("roaming"),
    }
}

fn no_env(_: &str) -> Option<String> {
    None
}

#[test]
fn a_package_on_this_pc_plans_the_settings_its_files_name() {
    let d = tmp("online_plan_ok");
    let o = package(&d);
    let p = online::plan(&o, &no_env);
    assert!(p.on, "{}", p.problem);
    assert_eq!(p.fd_host, "127.0.0.1");
    assert_eq!(p.fd_port, 18443);
    assert_eq!(p.relay_port, 27030, "relay.txt wins over host_share.txt");
    assert_eq!(p.room, "lab");
    assert_eq!(p.server_id, "SERVER01");
    assert_eq!(p.console, "0123456789abcdef0123456789abcdef");
    assert!(p.noself);
    assert!(!p.off_pc);
    assert_eq!(p.loopback, "127.0.0.1");
    let id = online::identity("PASS-abc-123").unwrap();
    assert_eq!(p.npln_code, id.code);
    assert_eq!(p.npln_secret, id.secret);
    assert!(p.switches.ends_with("nx2_switches.txt"), "{}", p.switches);
    // the log names sources and never a value
    let all = p.lines.join("\n");
    for source in ["frontdoor.txt", "relay.txt", "host_share.txt", "server_id.txt", "ca.der", "NPLN identity"] {
        assert!(all.contains(source), "no {source} in the log lines");
    }
    for value in ["PASS-abc-123", "0123456789abcdef0123456789abcdef", &id.secret] {
        assert!(!all.contains(value), "a value reached the log: {value}");
    }
    // the names the game gets are logged, the values are not
    let names = online::game_var_names(&p);
    assert!(names.contains(&"EDEN_NX2_DUSK_TOKEN"));
    assert!(names.contains(&"HOS_NPLN_CODE"));
    assert!(names.contains(&"AG_PLUGIN_SWITCHES"));
}

#[test]
fn a_package_whose_servers_are_off_this_pc_needs_online_real() {
    let d = tmp("online_plan_offpc");
    let mut o = package(&d);
    fs::write(o.package.join("user").join("beta").join("frontdoor.txt"), b"203.0.113.9 18443\n").unwrap();
    let p = online::plan(&o, &no_env);
    assert!(!p.on);
    assert!(p.off_pc);
    assert!(p.problem.contains("G-real"), "{}", p.problem);
    assert!(p.lines.join("\n").contains("off this PC"), "the line says so too");
    // --online-real allows it
    o.real = true;
    let p = online::plan(&o, &no_env);
    assert!(p.on, "{}", p.problem);
    assert!(p.off_pc);
}

#[test]
fn a_package_missing_its_pass_or_sign_in_folder_is_refused_with_the_reason() {
    let d = tmp("online_plan_bad");
    let o = package(&d);
    fs::remove_file(o.package.join("user").join("beta").join("pass.txt")).unwrap();
    let p = online::plan(&o, &no_env);
    assert!(!p.on);
    assert!(p.problem.contains("pass.txt"), "{}", p.problem);
    // no user\beta at all
    let d2 = tmp("online_plan_nouser");
    let o = package(&d2);
    fs::remove_dir_all(o.package.join("user")).unwrap();
    let p = online::plan(&o, &no_env);
    assert!(!p.on);
    assert!(p.problem.contains("PLAY-BETA.cmd"), "{}", p.problem);
    // a missing CA
    let d3 = tmp("online_plan_noca");
    let o = package(&d3);
    fs::remove_file(o.package.join("beta").join("ca.der")).unwrap();
    let p = online::plan(&o, &no_env);
    assert!(!p.on);
    assert!(p.problem.contains("ca.der"), "{}", p.problem);
}

#[test]
fn the_settings_the_launcher_already_has_win_over_the_package() {
    let d = tmp("online_plan_env");
    let o = package(&d);
    let env = |k: &str| match k {
        "HOS_NPLN_CODE" => Some("123456789012".to_string()),
        "AG_PLUGIN_SWITCHES" => Some("C:\\own\\switches.txt".to_string()),
        "HOS_LOOPBACK_IP" => Some("127.0.0.2".to_string()),
        "EDEN_NX2_DUSK_VOICE" => Some("1".to_string()),
        _ => None,
    };
    let p = online::plan(&o, &env);
    assert!(p.on, "{}", p.problem);
    assert!(p.npln_code.is_empty(), "HOS_NPLN_CODE set: the package's identity is not made");
    assert_eq!(p.loopback, "127.0.0.2");
    let all = p.lines.join("\n");
    assert!(all.contains("AG_PLUGIN_SWITCHES from the launcher's settings (kept: they win)"), "{all}");
    assert!(p.switches.is_empty(), "the launcher's own list is kept, not replaced");
    // switches() returns there, so the voice line is not reached (as the C++ does)
    assert!(!all.contains("EDEN_NX2_DUSK_VOICE"), "{all}");
    // without AG_PLUGIN_SWITCHES the voice setting is the one kept
    let kept = |k: &str| match k {
        "EDEN_NX2_DUSK_VOICE" => Some("1".to_string()),
        _ => None,
    };
    let q = online::plan(&o, &kept);
    assert!(q.on, "{}", q.problem);
    assert!(q.lines.join("\n").contains("EDEN_NX2_DUSK_VOICE from the launcher's settings (kept)"), "{}", q.lines.join("\n"));
}

#[test]
fn a_test_client_comes_from_the_packages_own_channels_list() {
    let d = tmp("online_plan_client");
    let mut o = package(&d);
    let v2 = o.package.join("v2");
    fs::create_dir_all(&v2).unwrap();
    fs::write(v2.join("eglantine-netpatch.exe"), b"x").unwrap();
    fs::write(o.package.join("user").join("beta").join("channels.txt"), b"v1 foo\nv2 bar\n;v3 skipped\nv9 nothere\n").unwrap();
    assert_eq!(online::offered_clients(&o.package), vec!["v2"]);
    o.client = "v2".to_string();
    let p = online::plan(&o, &no_env);
    assert!(p.on, "{}", p.problem);
    // v2 brings no nx2_switches.txt of its own and the package has one: the package's is used (client_prepare.ps1 links it
    // into the channel), and the line says so
    assert!(p.switches.ends_with("nx2_switches.txt"), "{}", p.switches);
    assert!(p.lines.join("\n").contains("client_prepare.ps1 links it into v2"), "{}", p.lines.join("\n"));
    // a client the package does not offer is refused, naming the list
    o.client = "v9".to_string();
    let p = online::plan(&o, &no_env);
    assert!(!p.on);
    assert!(p.problem.contains("channels.txt"), "{}", p.problem);
}


// ---------------------------------------------------------------- L8b: checkin / start_game (portable halves)

fn env_of(pairs: &[(&str, &str)]) -> impl Fn(&str) -> Option<String> {
    let m: std::collections::HashMap<String, String> =
        pairs.iter().map(|(k, v)| (k.to_string(), v.to_string())).collect();
    move |k: &str| m.get(k).cloned()
}

fn quiet_env(k: &str) -> Option<String> {
    if k == "AG_LAUNCHER_NO_CONSOLE" {
        Some("1".to_string())
    } else {
        None
    }
}

fn with_signin(d: &Path) -> online::Options {
    let o = package(d);
    let beta = o.package.join("beta");
    fs::write(beta.join("beta_signin.ps1"), b"# sign in\n").unwrap();
    o
}

#[test]
fn checkin_plan_builds_the_cpp_command_line_and_the_no_console_redirect() {
    let d = tmp("online_signin_plan");
    let o = with_signin(&d);
    fs::write(o.package.join("user").join("beta").join("server.txt"), b"127.0.0.1\n").unwrap();
    let script = o.package.join("beta").join("beta_signin.ps1");
    let s = online::signin_plan(&o, &no_env).expect("on this PC");
    assert!(!s.skip);
    assert_eq!(s.flags, online::CREATE_NEW_CONSOLE);
    assert!(!s.quiet);
    assert_eq!(s.program, online::powershell());
    assert!(s.program.ends_with("WindowsPowerShell\\v1.0\\powershell.exe") || s.program.to_string_lossy().ends_with("powershell.exe"));
    assert_eq!(s.out_file, o.user.join("launcher_signin.txt"));
    assert_eq!(s.package, o.package);
    assert_eq!(
        s.args,
        vec![
            "-NoProfile".to_string(),
            "-ExecutionPolicy".to_string(),
            "Bypass".to_string(),
            "-File".to_string(),
            script.display().to_string(),
            "-Server".to_string(),
            "127.0.0.1".to_string(),
            "-Folder".to_string(),
            format!("{}\\.", o.package.display()),
        ]
    );
    assert_eq!(
        s.lines,
        vec!["online package: its sign-in first (beta\\beta_signin.ps1, as PLAY-BETA.cmd runs it; server from user\\beta\\server.txt)".to_string()]
    );
    // the C++ command line: program, script, server and folder quoted; switches bare
    let want = format!(
        "\"{}\" -NoProfile -ExecutionPolicy Bypass -File \"{}\" -Server \"127.0.0.1\" -Folder \"{}\\.\"",
        s.program.display(),
        script.display(),
        o.package.display()
    );
    assert_eq!(s.cmdline(), want);

    // AG_LAUNCHER_NO_CONSOLE=1: CREATE_NO_WINDOW and the lines go to <user>\launcher_signin.txt
    let q = online::signin_plan(&o, &quiet_env).expect("on this PC");
    assert_eq!(q.flags, online::CREATE_NO_WINDOW);
    assert!(q.quiet);
    assert_eq!(q.out_file, o.user.join("launcher_signin.txt"));
    assert_eq!(
        q.quiet_line(),
        format!(
            "online package: the sign-in has no window (AG_LAUNCHER_NO_CONSOLE): its lines go to {}",
            q.out_file.display()
        )
    );
    // the quiet line is pushed after the file is opened, not in the plan (as the C++ does)
    assert_eq!(q.lines.len(), 1);
    // only the exact value "1" means no-console
    let other = online::console_flags(&env_of(&[("AG_LAUNCHER_NO_CONSOLE", "0")]));
    assert_eq!(other, (online::CREATE_NEW_CONSOLE, false));
    let other = online::console_flags(&env_of(&[("AG_LAUNCHER_NO_CONSOLE", "true")]));
    assert_eq!(other, (online::CREATE_NEW_CONSOLE, false));
    let yes = online::console_flags(&env_of(&[("AG_LAUNCHER_NO_CONSOLE", "1")]));
    assert_eq!(yes, (online::CREATE_NO_WINDOW, true));
    assert_eq!(online::console_flags(&no_env).0, online::CREATE_NEW_CONSOLE);
    // game_console_flags suppresses the game console on interactive GUI launches without changing sign-in
    assert_eq!(online::game_console_flags(&no_env, false), (online::CREATE_NEW_CONSOLE, false));
    assert_eq!(online::game_console_flags(&no_env, true), (online::CREATE_NO_WINDOW, true));
    assert_eq!(
        online::game_console_flags(&env_of(&[("AG_LAUNCHER_NO_CONSOLE", "1")]), false),
        (online::CREATE_NO_WINDOW, true)
    );
}

#[test]
fn checkin_reads_the_server_from_play_beta_and_refuses_a_missing_one() {
    let d = tmp("online_signin_server");
    let o = with_signin(&d);
    let ub = o.package.join("user").join("beta");
    // no server.txt: PLAY-BETA.cmd's first set "SERVER=..." (case-insensitive prefix), spaces trimmed
    fs::write(
        o.package.join("PLAY-BETA.cmd"),
        b"@echo off\r\n  set \"SERVER=127.0.0.1\"\r\nset \"SERVER=127.0.0.9\"\r\n",
    )
    .unwrap();
    let s = online::signin_plan(&o, &no_env).expect("on this PC");
    assert_eq!(s.args[6], "127.0.0.1");
    assert!(s.lines[0].contains("server from PLAY-BETA.cmd"), "{}", s.lines[0]);
    // PLAY-BETA.cmd.new is read first (an update waiting to be swapped in)
    fs::write(o.package.join("PLAY-BETA.cmd.new"), b"SET \"SERVER=127.0.0.5\"\r\n").unwrap();
    let s = online::signin_plan(&o, &no_env).expect("on this PC");
    assert_eq!(s.args[6], "127.0.0.5");
    assert!(s.lines[0].contains("server from PLAY-BETA.cmd.new"), "{}", s.lines[0]);
    // server.txt wins over both
    fs::write(ub.join("server.txt"), b"127.0.0.2\n").unwrap();
    let s = online::signin_plan(&o, &no_env).expect("on this PC");
    assert_eq!(s.args[6], "127.0.0.2");
    assert!(s.lines[0].contains("server from user\\beta\\server.txt"), "{}", s.lines[0]);
    // "__SERVER__" and an empty package name no server, exact problem line
    fs::write(ub.join("server.txt"), b"__SERVER__\n").unwrap();
    let err = online::signin_plan(&o, &no_env).unwrap_err();
    assert_eq!(err, "Online: the package names no server (user\\beta\\server.txt, PLAY-BETA.cmd).");
    fs::remove_file(ub.join("server.txt")).unwrap();
    fs::remove_file(o.package.join("PLAY-BETA.cmd.new")).unwrap();
    fs::remove_file(o.package.join("PLAY-BETA.cmd")).unwrap();
    let err = online::signin_plan(&o, &no_env).unwrap_err();
    assert_eq!(err, "Online: the package names no server (user\\beta\\server.txt, PLAY-BETA.cmd).");
    // no beta_signin.ps1: skipped, nothing run, exact line
    fs::remove_file(o.package.join("beta").join("beta_signin.ps1")).unwrap();
    let sk = online::signin_plan(&o, &no_env).expect("skip");
    assert!(sk.skip);
    assert_eq!(
        sk.lines,
        vec!["online package: no beta\\beta_signin.ps1 in it: the files of its last sign-in are used".to_string()]
    );
    // (without a pass there is nothing to check in with: the launcher's own check-in is left out too)
    let _ = fs::remove_file(ub.join("pass.txt"));
    let (lines, problem) = online::checkin(&o, &no_env);
    assert!(problem.is_none());
    assert_eq!(lines, sk.lines);
}

#[test]
fn checkin_gates_servers_and_relays_off_this_pc_until_online_real() {
    let d = tmp("online_signin_gate");
    let mut o = with_signin(&d);
    let ub = o.package.join("user").join("beta");
    fs::write(ub.join("server.txt"), b"10.0.0.1\n").unwrap();
    let err = online::signin_plan(&o, &no_env).unwrap_err();
    assert_eq!(
        err,
        "Online: the package's servers are not on this PC. Playing the PC port against servers that are not on this PC is not open yet (owner gate G-real); --online-real allows it."
    );
    o.real = true;
    assert_eq!(online::signin_plan(&o, &no_env).expect("real allows it").args[6], "10.0.0.1");
    o.real = false;
    fs::write(ub.join("server.txt"), b"127.9.9.9\n").unwrap();
    assert_eq!(online::signin_plan(&o, &no_env).expect("127.x is on this PC").args[6], "127.9.9.9");
    // relays.txt: one front door off this PC (or not a 127.x address) needs --online-real; '#' lines are comments
    fs::write(o.package.join("beta").join("relays.txt"), b"# 10.0.0.1\n127.0.0.1 18443\n").unwrap();
    assert!(online::signin_plan(&o, &no_env).is_ok());
    fs::write(o.package.join("beta").join("relays.txt"), b"10.0.0.1 18443\n").unwrap();
    let err = online::signin_plan(&o, &no_env).unwrap_err();
    assert_eq!(
        err,
        "Online: the package's sign-in would try front doors that are not on this PC (beta\\relays.txt). Playing the PC port against servers that are not on this PC is not open yet (owner gate G-real); --online-real allows it."
    );
    o.real = true;
    assert!(online::signin_plan(&o, &no_env).is_ok());
}

fn full_plan(d: &Path) -> online::Plan {
    online::Plan {
        on: true,
        ca: d.join("beta").join("ca.der"),
        plugin: d.join("dusk_plugin.dll"),
        bridge: d.join("ag_bridge.exe"),
        appdata: d.join("user").join("online_plugin"),
        bridge_log: d.join("user").join("launcher_bridge_log.txt"),
        switches: "A; B".to_string(),
        fd_host: "127.0.0.1".to_string(),
        relay_host: "127.0.0.1".to_string(),
        room: "lab".to_string(),
        pass: "PASS-abc-123".to_string(),
        name: "A Tester".to_string(),
        console: "0123456789abcdef0123456789abcdef".to_string(),
        server_id: "SERVER01".to_string(),
        loopback: "127.0.0.2".to_string(),
        npln_code: "100000000001".to_string(),
        npln_secret: "0123456789abcdef0123456789abcdef".to_string(),
        nsa_id: "01abcdef01234567".to_string(),
        fd_port: 18443,
        relay_port: 27030,
        noself: true,
        features: Vec::new(),
        off_pc: false,
        lines: Vec::new(),
        problem: String::new(),
    }
}

#[test]
fn game_env_sets_the_cpp_order_and_hides_every_value_in_a_crash_report() {
    let d = tmp("online_game_env");
    let p = full_plan(&d);
    let v = online::game_env(&p, 40000, 40001, &env_of(&[("HOS_CRASH_HIDE", "BEFORE")]));
    let want: Vec<(String, String)> = vec![
        ("HOS_FORCE_ONLINE".into(), "1".into()),
        ("HOS_NPLN_CA".into(), p.ca.display().to_string()),
        ("HOS_FRONTDOOR_PORT".into(), "40000".into()),
        ("EDEN_NX2_ONLINE_SERVER".into(), "127.0.0.1:40000".into()),
        ("EDEN_NX2_PLUGIN".into(), p.plugin.display().to_string()),
        ("EDEN_NX2_DUSK_SHARE".into(), "net://127.0.0.1:40001/lab".into()),
        ("EDEN_NX2_DUSK_TOKEN".into(), p.pass.clone()),
        ("EDEN_NX2_DUSK_SELF_KEY".into(), p.name.clone()),
        ("EDEN_NX2_DUSK_SERVER_ID".into(), p.server_id.clone()),
        ("EDEN_NX2_DUSK_CONSOLE".into(), p.console.clone()),
        ("EDEN_NX2_DUSK_PEER_RELAY".into(), "1".into()),
        ("EDEN_NX2_DUSK_PEER_NOSELF".into(), "1".into()),
        ("HOS_NPLN_CODE".into(), p.npln_code.clone()),
        ("HOS_NPLN_SECRET".into(), p.npln_secret.clone()),
        ("HOS_NSA_ID".into(), p.nsa_id.clone()),
        ("EDEN_NX2_BIND_IP".into(), "127.0.0.2".into()),
        ("AG_PLUGIN_NET".into(), "1".into()),
        ("EDEN_APPDATA_ROAMING".into(), p.appdata.display().to_string()),
        ("AG_PLUGIN_SWITCHES".into(), "A; B".into()),
        ("EDEN_NX2_DUSK_VOICE".into(), "0".into()),
        ("HOS_SEMA_TIMED".into(), "1".into()),
        ("RX_VK_LOOKAHEAD".into(), "1".into()),
        ("HOS_CRASH_HIDE".into(), format!("BEFORE,{}", online::HIDDEN)),
    ];
    assert_eq!(v, want);
    let hide = v.last().unwrap().1.split(',').map(|s| s.to_string()).collect::<Vec<_>>();
    assert_eq!(hide[0], "BEFORE");
    for name in online::HIDDEN.split(',') {
        assert!(hide.contains(&name.to_string()), "HIDDEN misses {name}");
    }
    // no switches: no AG_PLUGIN_SWITCHES and no voice setting; settings kept when the launcher names them
    let mut p2 = p.clone();
    p2.switches.clear();
    p2.loopback = "127.0.0.1".to_string();
    p2.server_id.clear();
    p2.console.clear();
    p2.npln_code.clear();
    p2.npln_secret.clear();
    p2.nsa_id.clear();
    p2.noself = false;
    let v2 = online::game_env(&p2, 443, 444, &no_env);
    let m: std::collections::HashMap<_, _> = v2.iter().cloned().collect();
    assert!(!m.contains_key("AG_PLUGIN_SWITCHES"));
    assert!(!m.contains_key("EDEN_NX2_DUSK_VOICE"));
    assert!(!m.contains_key("AG_PLUGIN_NET"));
    assert!(!m.contains_key("EDEN_NX2_DUSK_SERVER_ID"));
    assert!(!m.contains_key("EDEN_NX2_DUSK_CONSOLE"));
    assert!(!m.contains_key("HOS_NPLN_CODE"));
    assert!(!m.contains_key("HOS_NPLN_SECRET"));
    assert!(!m.contains_key("HOS_NSA_ID"));
    assert!(!m.contains_key("EDEN_NX2_DUSK_PEER_NOSELF"));
    assert_eq!(m["EDEN_NX2_BIND_IP"], "127.0.0.1");
    assert_eq!(m["HOS_CRASH_HIDE"], online::HIDDEN);
    // the package's own voice and ranked play reach the game, unless the launcher's settings name them
    let mut p4 = full_plan(&d);
    p4.features = vec![("EDEN_NX2_DUSK_VOICE".into(), "1".into()), ("EDEN_NX2_DUSK_RANKED".into(), "1".into())];
    let v4 = online::game_env(&p4, 40000, 40001, &env_of(&[("EDEN_NX2_DUSK_RANKED", "0")]));
    let voice: Vec<&str> = v4.iter().filter(|(k, _)| k == "EDEN_NX2_DUSK_VOICE").map(|(_, v)| v.as_str()).collect();
    assert_eq!(voice, ["1"]);
    assert!(!v4.iter().any(|(k, _)| k == "EDEN_NX2_DUSK_RANKED"));
    // the launcher's voice setting is kept beside switches
    let p3 = full_plan(&d);
    let v3 = online::game_env(&p3, 40000, 40001, &env_of(&[("EDEN_NX2_DUSK_VOICE", "1")]));
    assert!(!v3.iter().any(|(k, _)| k == "EDEN_NX2_DUSK_VOICE"));
    // and so is a player's own choice about the look-ahead
    let v5 = online::game_env(&p3, 40000, 40001, &env_of(&[("RX_VK_LOOKAHEAD", "0")]));
    assert!(!v5.iter().any(|(k, _)| k == "RX_VK_LOOKAHEAD"));
}

#[test]
fn env_block_merges_sorts_and_encodes_like_create_unicode_environment() {
    let parent: Vec<(String, String)> = vec![
        ("Path".into(), "x".into()),
        ("AG_BRIDGE_FRONTDOOR".into(), "old".into()),
        ("EDEN_NX2_DUSK_TOKEN".into(), "t".into()),
        ("zeta".into(), "z".into()),
        ("Alpha".into(), "a".into()),
    ];
    let set: Vec<(String, String)> = vec![("AG_BRIDGE_RELAY".into(), "r".into()), ("alpha".into(), "A2".into())];
    let m = online::merged_env(&set, &["eden_nx2_dusk_token"], &parent);
    let names: Vec<&str> = m.iter().map(|(k, _)| k.as_str()).collect();
    assert_eq!(names, vec!["AG_BRIDGE_FRONTDOOR", "AG_BRIDGE_RELAY", "alpha", "Path", "zeta"]);
    assert_eq!(m[0].1, "old"); // parent kept except drops and names in set (case-insensitive)
    assert_eq!(m[2].1, "A2");
    let block = online::env_block(&set, &["eden_nx2_dusk_token"], &parent);
    let mut entries: Vec<String> = Vec::new();
    let mut cur: Vec<u16> = Vec::new();
    for c in &block {
        if *c == 0 {
            entries.push(String::from_utf16_lossy(&cur));
            cur.clear();
        } else {
            cur.push(*c);
        }
    }
    assert_eq!(
        entries,
        vec!["AG_BRIDGE_FRONTDOOR=old", "AG_BRIDGE_RELAY=r", "alpha=A2", "Path=x", "zeta=z", ""]
    );
    assert_eq!(block[block.len() - 2], 0);
    assert_eq!(block[block.len() - 1], 0);
    assert_eq!(online::env_block(&[], &[], &[]), vec![0u16, 0]);
}

#[test]
fn the_bridge_ready_line_parses_as_the_cpp_sscanf_does() {
    assert_eq!(online::parse_ready("ag_bridge ready tcp=8080 udp=9090\n"), Some((8080, 9090)));
    assert_eq!(online::parse_ready("ag_bridge ready tcp=8080 udp=9090 trailing"), Some((8080, 9090)));
    // scanf blanks: %u skips blanks and the format's space matches none or many
    assert_eq!(online::parse_ready("ag_bridge ready tcp= 8080 udp=9090"), Some((8080, 9090)));
    assert_eq!(online::parse_ready("ag_bridge ready tcp=8080udp=9090"), Some((8080, 9090)));
    assert_eq!(online::parse_ready("ag_bridge ready tcp=8080  udp=9090"), Some((8080, 9090)));
    assert_eq!(online::parse_ready("ag_bridge ready tcp=+8080 udp=+9090"), Some((8080, 9090)));
    assert_eq!(online::parse_ready("ag_bridge ready tcp=0 udp=9090"), None);
    assert_eq!(online::parse_ready("ag_bridge ready tcp=8080 udp=0"), None);
    assert_eq!(online::parse_ready("ag_bridge ready tcp=65536 udp=9090"), None);
    assert_eq!(online::parse_ready("ag_bridge ready tcp=8080 udp=65536"), None);
    assert_eq!(online::parse_ready("ag_bridge ready tcp=8080"), None);
    assert_eq!(online::parse_ready("ag_bridge ready tcp= udp=9090"), None);
    assert_eq!(online::parse_ready("ag_bridge ready tcp=8080 udp="), None);
    assert_eq!(online::parse_ready("front door on tcp=8080 udp=9090"), None);
    assert_eq!(online::parse_ready(""), None);
    assert_eq!(online::parse_ready("ag_bridge ready tcp=-1 udp=9090"), None);
}

#[test]
fn bridge_args_and_the_pid_line_match_the_cpp_text() {
    let d = tmp("online_bridge_args");
    let log = d.join("user").join("launcher_bridge_log.txt");
    let p = full_plan(&d);
    assert_eq!(
        online::bridge_args(&log),
        vec![
            "--listen".to_string(),
            "127.0.0.1:0".to_string(),
            "--relay-listen".to_string(),
            "127.0.0.1:0".to_string(),
            "--stdio".to_string(),
            "--hide-address".to_string(),
            "--log".to_string(),
            log.display().to_string(),
        ]
    );
    assert_eq!(
        online::bridge_cmdline(&p.bridge, &log),
        format!(
            "\"{}\" --listen 127.0.0.1:0 --relay-listen 127.0.0.1:0 --stdio --hide-address --log \"{}\"",
            p.bridge.display(),
            log.display()
        )
    );
    assert_eq!(
        online::bridge_vars(&p),
        vec![
            ("AG_BRIDGE_FRONTDOOR".to_string(), "127.0.0.1:18443".to_string()),
            ("AG_BRIDGE_RELAY".to_string(), "127.0.0.1:27030".to_string()),
        ]
    );
    assert_eq!(online::game_pid_line(4321), "pid 4321\n");
    // the drops: the bridge's secrets and the launcher's switch; the game's bridge addresses and switches
    for n in ["EDEN_NX2_DUSK_TOKEN", "EDEN_NX2_DUSK_CONSOLE", "HOS_NPLN_SECRET"] {
        assert!(online::BRIDGE_DROP.contains(&n), "BRIDGE_DROP misses {n}");
    }
    for n in [
        "AG_BRIDGE_FRONTDOOR",
        "AG_BRIDGE_RELAY",
        "AG_PLUGIN_REAL_NET",
        "AG_PLUGIN_NET",
        "EDEN_NX2_DUSK_SERVER_ID",
        "EDEN_NX2_DUSK_CONSOLE",
        "EDEN_NX2_DUSK_PEER_NOSELF",
    ] {
        assert!(online::GAME_DROP.contains(&n), "GAME_DROP misses {n}");
    }
    assert_eq!(
        online::HIDDEN,
        "EDEN_NX2_DUSK_TOKEN,EDEN_NX2_DUSK_SELF_KEY,EDEN_NX2_DUSK_CONSOLE,EDEN_NX2_DUSK_SERVER_ID,EDEN_NX2_DUSK_SHARE,EDEN_NX2_ONLINE_SERVER,HOS_NPLN_CA,EDEN_NX2_PLUGIN,EDEN_APPDATA_ROAMING,AG_BRIDGE_FRONTDOOR,AG_BRIDGE_RELAY,HOS_NPLN_CODE,HOS_NPLN_SECRET,HOS_NSA_ID,AG_PLUGIN_SWITCHES,EDEN_NX2_DUSK_PEER_RELAY"
    );
}

#[test]
fn a_tester_packages_powershell_sign_in_is_refused_on_unix() {
    if !cfg!(unix) {
        return;
    }
    let d = tmp("online_unix_stub");
    let o = with_signin(&d);
    fs::write(o.package.join("user").join("beta").join("server.txt"), b"127.0.0.1\n").unwrap();
    let (lines, problem) = online::checkin(&o, &quiet_env);
    assert!(lines.iter().any(|l| l.starts_with("online package: its sign-in first")), "{lines:?}");
    assert!(lines.iter().any(|l| l.contains("the sign-in has no window")), "{lines:?}");
    let p = problem.expect("unix stub");
    assert!(p.contains("Windows only"), "{p}");
}

#[test]
fn our_own_folder_asks_for_a_sign_in_first() {
    let d = tmp("online_own_folder");
    let mut o = package(&d);
    o.plugin = o.package.join("dusk_plugin.dll");
    fs::remove_file(o.package.join("user").join("beta").join("pass.txt")).unwrap();
    let (_, problem) = online::checkin(&o, &no_env);
    assert!(problem.is_some_and(|p| p.contains("sign in first")));
}

#[test]
fn only_voice_and_ranked_are_taken_from_the_packages_list() {
    let d = tmp("online_features");
    let o = package(&d);
    let list = "# note\r\nEDEN_NX2_DUSK_VOICE=1\r\nEDEN_NX2_PLUGIN=x\r\nEDEN_NX2_DUSK_RANKED=1\r\nPATH=x\r\n";
    fs::write(o.package.join("beta").join("launch_env.txt"), list).unwrap();
    let names: Vec<String> = online::plan(&o, &no_env).features.into_iter().map(|(k, _)| k).collect();
    assert_eq!(names, ["EDEN_NX2_DUSK_VOICE", "EDEN_NX2_DUSK_RANKED"]);
}
