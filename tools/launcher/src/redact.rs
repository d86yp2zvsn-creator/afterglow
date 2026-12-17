//! (afterglow) Log redactor (`Redact`, `Lines`) scrubbing personal paths, usernames, hostnames, and secrets ported line for
//! line): this PC's folders, the user name, the computer's name, addresses and passes, each replaced by a label.
//!
//! Case does not matter for paths, names and words; "/" and "\" are one; a folder or value with "\" is also found as JSON
//! writes it ("\\"). IPv4 addresses other than 127.x.x.x and 0.0.0.0 become <ip>.
use std::fs;

#[derive(Clone, Copy, PartialEq, Eq, PartialOrd, Ord, Debug)]
pub enum Kind {
    Value, // a secret, wherever it is (exact)
    Path,  // a folder and everything under it
    Name,  // a user name as part of a path (\name\, /name)
    Word,  // a whole word (the computer's name)
}

#[derive(Clone, Debug)]
struct Rule {
    kind: Kind,
    from: String, // folded unless Value
    to: String,
}

#[derive(Default, Clone)]
pub struct Redact {
    rules: Vec<Rule>,
}

fn fold(c: u8) -> u8 {
    if c.is_ascii_uppercase() {
        c - b'A' + b'a'
    } else if c == b'/' {
        b'\\'
    } else {
        c
    }
}

fn fold_all(s: &str) -> String {
    let bytes: Vec<u8> = s.bytes().map(fold).collect();
    match String::from_utf8(bytes) {
        Ok(s) => s,
        Err(e) => String::from_utf8_lossy(e.as_bytes()).into_owned(), // (cannot happen: fold keeps UTF-8)
    }
}

fn alnum(c: u8) -> bool {
    c.is_ascii_alphanumeric()
}

fn word_char(c: u8) -> bool {
    alnum(c) || c == b'_' || c == b'-' || c >= 0x80
}

fn sep(c: u8) -> bool {
    c == b'\\' || c == b'/'
}

// (a folder's name goes on past the match: /home/Ann is not /home/Ann2; a sentence's full stop is not a name)
fn name_goes_on(s: &[u8], at: usize) -> bool {
    if at >= s.len() {
        return false;
    }
    let c = s[at];
    if c == b'.' {
        return at + 1 < s.len() && word_char(s[at + 1]);
    }
    word_char(c)
}

// an IPv4 address at s[at] (not part of a longer dotted number such as a version): its length, else 0
fn ipv4_at(s: &[u8], at: usize, keep: &mut bool) -> usize {
    if at > 0 && (s[at - 1] == b'.' || s[at - 1].is_ascii_digit() || alnum(s[at - 1])) {
        return 0;
    }
    let mut i = at;
    let mut part = [0i32; 4];
    for (k, slot) in part.iter_mut().enumerate() {
        if k > 0 {
            if i >= s.len() || s[i] != b'.' {
                return 0;
            }
            i += 1;
        }
        let d0 = i;
        let mut v = 0i32;
        while i < s.len() && s[i].is_ascii_digit() && i - d0 < 4 {
            v = v * 10 + (s[i] - b'0') as i32;
            i += 1;
        }
        if i == d0 || i - d0 > 3 || v > 255 {
            return 0;
        }
        *slot = v;
    }
    if i < s.len()
        && (s[i].is_ascii_digit()
            || alnum(s[i])
            || (s[i] == b'.' && i + 1 < s.len() && s[i + 1].is_ascii_digit()))
    {
        return 0;
    }
    *keep = part[0] == 127 || (part[0] == 0 && part[1] == 0 && part[2] == 0 && part[3] == 0);
    i - at
}

impl Redact {
    pub fn new() -> Self {
        Self::default()
    }

    fn add(&mut self, kind: Kind, from: &str, to: &str) {
        let mut f = from.to_string();
        if kind == Kind::Path {
            while f.len() > 3 && (f.ends_with('\\') || f.ends_with('/')) {
                f.pop();
            }
        }
        let least = match kind {
            Kind::Value | Kind::Path => 4,
            Kind::Name => 2,
            Kind::Word => 3,
        };
        if f.len() < least {
            return; // (too short to hide safely)
        }
        let folded = if kind == Kind::Value { f.clone() } else { fold_all(&f) };
        let rule = Rule { kind, from: folded, to: to.to_string() };
        // (values first; then folders, the longest first, so a folder inside another gets its own label)
        let at = self
            .rules
            .iter()
            .position(|o| o.kind > kind || (o.kind == kind && o.from.len() < rule.from.len()))
            .unwrap_or(self.rules.len());
        self.rules.insert(at, rule.clone());
        let base = if kind == Kind::Path { rule.from.clone() } else { f }; // (a folder folded: "/" counts as "\")
        if (kind == Kind::Path || kind == Kind::Value) && base.contains('\\') && !base.contains("\\\\") {
            let json = base.replace('\\', "\\\\"); // (converter_state.json and other JSON: each "\" written as "\\")
            self.add(kind, &json, to);
        }
    }

    pub fn path(&mut self, folder: &str, to: &str) {
        self.add(Kind::Path, folder, to);
    }

    pub fn name(&mut self, user: &str, to: &str) {
        self.add(Kind::Name, user, to);
    }

    pub fn word(&mut self, w: &str, to: &str) {
        self.add(Kind::Word, w, to);
    }

    pub fn value(&mut self, v: &str, to: &str) {
        self.add(Kind::Value, v, to);
    }

    /// %USERPROFILE% (HOME), the user name, the computer's name, and the values of these comma-separated names set here.
    pub fn this_pc(&mut self, hidden_names: &str) {
        let profile = {
            let p = crate::util::env("USERPROFILE");
            if p.is_empty() {
                crate::util::env("HOME")
            } else {
                p
            }
        };
        self.path(&profile, "%USERPROFILE%");
        let user = {
            let mut u = crate::util::env("USERNAME");
            if u.is_empty() {
                u = crate::util::env("USER");
            }
            if u.is_empty() {
                u = crate::util::env("LOGNAME");
            }
            u
        };
        self.name(&user, "<user>");
        let pc = {
            let mut c = crate::util::env("COMPUTERNAME");
            if c.is_empty() {
                c = crate::util::env("HOSTNAME");
            }
            if c.is_empty() {
                c = fs::read_to_string("/proc/sys/kernel/hostname").map(|s| s.trim().to_string()).unwrap_or_default();
            }
            c
        };
        self.word(&pc, "<pc>");
        for n in hidden_names.split(',').filter(|n| !n.is_empty()) {
            self.value(&crate::util::env(n), "<hidden>");
        }
    }

    fn match_at(&self, s: &[u8], at: usize, r: &Rule) -> usize {
        let from = r.from.as_bytes();
        let n = from.len();
        if at + n > s.len() {
            return 0;
        }
        if r.kind == Kind::Value {
            return if &s[at..at + n] == from { n } else { 0 };
        }
        if r.kind == Kind::Name && (at == 0 || !sep(s[at - 1])) {
            return 0;
        }
        if r.kind == Kind::Word && at > 0 && word_char(s[at - 1]) {
            return 0;
        }
        for k in 0..n {
            if fold(s[at + k]) != from[k] {
                return 0;
            }
        }
        let after = if r.kind == Kind::Word { at + n < s.len() && word_char(s[at + n]) } else { name_goes_on(s, at + n) };
        if after {
            return 0;
        }
        n
    }

    /// The line with all of the above replaced (longest folder first), then IPv4 addresses other than 127.x.x.x and 0.0.0.0.
    pub fn apply_bytes(&self, line: &[u8]) -> Vec<u8> {
        let mut s = line.to_vec();
        for r in &self.rules {
            let first = r.from.as_bytes()[0]; // (folded, but for a value)
            let mut any = false;
            let mut out = Vec::with_capacity(s.len());
            let mut i = 0;
            while i < s.len() {
                let n = if (r.kind == Kind::Value && s[i] == first) || (r.kind != Kind::Value && fold(s[i]) == first) {
                    self.match_at(&s, i, r)
                } else {
                    0
                };
                if n > 0 {
                    out.extend_from_slice(r.to.as_bytes());
                    i += n;
                    any = true;
                } else {
                    out.push(s[i]);
                    i += 1;
                }
            }
            if any {
                s = out;
            }
        }
        let mut out = Vec::with_capacity(s.len());
        let mut changed = false;
        let mut i = 0;
        while i < s.len() {
            let mut keep = true;
            let n = if s[i].is_ascii_digit() { ipv4_at(&s, i, &mut keep) } else { 0 };
            if n > 0 && !keep {
                out.extend_from_slice(b"<ip>");
                i += n;
                changed = true;
            } else if n > 0 {
                out.extend_from_slice(&s[i..i + n]);
                i += n;
            } else {
                out.push(s[i]);
                i += 1;
            }
        }
        if changed {
            out
        } else {
            s
        }
    }

    pub fn apply(&self, line: &str) -> String {
        String::from_utf8_lossy(&self.apply_bytes(line.as_bytes())).into_owned()
    }
}

/// A text in pieces as whole lines, each hidden by a Redact, the line ends as written; a line not finished yet waits for the
/// next piece (last: it goes out with "\r\n"; a line over 1 MB goes out in parts).
#[derive(Default)]
pub struct Lines {
    part: Vec<u8>,
}

impl Lines {
    pub fn new() -> Self {
        Self::default()
    }

    pub fn feed(&mut self, r: &Redact, p: &[u8], last: bool) -> Vec<u8> {
        self.feed_with(&|line: &[u8]| r.apply_bytes(line), p, last)
    }

    /// Feeds a piece through any line transform (bytes in, bytes out): the shared line splitter of the game log
    /// and the log zip. Whole lines come out with their own line ends; an unfinished line waits, the last piece
    /// closes it with CRLF, and a line over 1 MB goes out in parts.
    pub fn feed_with(&mut self, xf: &dyn Fn(&[u8]) -> Vec<u8>, p: &[u8], last: bool) -> Vec<u8> {
        self.part.extend_from_slice(p);
        let mut out = Vec::with_capacity(self.part.len());
        let mut at = 0usize;
        while let Some(off) = self.part[at..].iter().position(|&b| b == b'\n') {
            let nl = at + off;
            let end = if nl > at && self.part[nl - 1] == b'\r' { nl - 1 } else { nl };
            out.extend_from_slice(&xf(&self.part[at..end]));
            out.extend_from_slice(&self.part[end..=nl]);
            at = nl + 1;
        }
        self.part.drain(..at);
        if !self.part.is_empty() && (last || self.part.len() >= 1 << 20) {
            out.extend_from_slice(&xf(&self.part));
            if last {
                out.extend_from_slice(b"\r\n");
            }
            self.part.clear();
        }
        out
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn pc() -> Redact {
        let mut r = Redact::new();
        r.path("/home/ann/Projects/Duskbloods PC", "<Duskbloods PC>");
        r.path("/home/ann/Projects/Duskbloods PC/game", "<game folder>");
        r.path("/home/ann/Projects/dump", "<your game>");
        r.name("ann", "<user>");
        r.word("desk", "<pc>");
        r.value("hunter2", "<hidden>");
        r
    }

    #[test]
    fn a_folder_and_everything_under_it() {
        let r = pc();
        // (the game folder's own rule is longer, so it wins inside the PC's folder)
        assert_eq!(r.apply("open /home/ann/Projects/Duskbloods PC/game/sa/image/image.bin"), "open <game folder>/sa/image/image.bin");
        assert_eq!(r.apply("save: /home/ann/Projects/Duskbloods PC/user/save/1"), "save: <Duskbloods PC>/user/save/1");
        assert_eq!(r.apply("dump: /home/ann/Projects/dump/romfs"), "dump: <your game>/romfs");
    }

    #[test]
    fn the_longest_folder_first() {
        // (the folder inside the other one gets its own label: the shorter rule would eat it)
        let mut r = Redact::new();
        r.path("/home/ann/Projects/Duskbloods PC/game", "<game folder>");
        r.path("/home/ann/Projects/Duskbloods PC", "<Duskbloods PC>");
        assert_eq!(r.apply("/home/ann/Projects/Duskbloods PC/game/x"), "<game folder>/x");
    }

    #[test]
    fn a_folder_as_json_writes_it() {
        let mut r = Redact::new();
        r.path("C:\\Users\\ann\\Duskbloods PC", "<Duskbloods PC>");
        assert_eq!(r.apply("{\"root\":\"C:\\\\Users\\\\ann\\\\Duskbloods PC\"}"), "{\"root\":\"<Duskbloods PC>\"}");
        // (and the plain form, with "/" as "\")
        assert_eq!(r.apply("C:/Users/ann/Duskbloods PC/game"), "<Duskbloods PC>/game");
    }

    #[test]
    fn a_user_name_only_as_part_of_a_path() {
        let r = pc();
        assert_eq!(r.apply("/home/ann/save"), "/home/<user>/save");
        assert_eq!(r.apply("/home/ann2/save"), "/home/ann2/save"); // (another name)
        assert_eq!(r.apply("said ann."), "said ann."); // (a sentence, not a folder)
        assert_eq!(r.apply("ann: hello"), "ann: hello"); // (no separator before it)
    }

    #[test]
    fn a_word_whole() {
        let r = pc();
        assert_eq!(r.apply("pc desk ready"), "pc <pc> ready");
        assert_eq!(r.apply("desk-1"), "desk-1"); // (a longer word)
        assert_eq!(r.apply("mydesk"), "mydesk");
    }

    #[test]
    fn a_value_wherever_it_is() {
        let r = pc();
        assert_eq!(r.apply("pass=hunter2&x=1"), "pass=<hidden>&x=1");
        assert_eq!(r.apply("HUNTER2"), "HUNTER2"); // (values are exact)
        assert_eq!(r.apply("hunter2hunter2"), "<hidden><hidden>");
    }

    #[test]
    fn addresses_but_127() {
        let r = pc();
        assert_eq!(r.apply("bind 127.0.0.1:1234"), "bind 127.0.0.1:1234");
        assert_eq!(r.apply("bind 0.0.0.0:1234"), "bind 0.0.0.0:1234");
        assert_eq!(r.apply("connect 192.168.1.4:1234"), "connect <ip>:1234");
        assert_eq!(r.apply("version 1.2.3.4.5"), "version 1.2.3.4.5"); // (not an address)
        assert_eq!(r.apply("1.2.3.4"), "<ip>");
    }

    #[test]
    fn a_line_split_across_pieces() {
        let r = pc();
        let mut l = Lines::new();
        assert_eq!(l.feed(&r, b"open /home/ann/Pro", false), b"");
        assert_eq!(l.feed(&r, b"jects/x\r\nnext ", false), b"open /home/<user>/Projects/x\r\n");
        assert_eq!(l.feed(&r, b"/home/ann/y", true), b"next /home/<user>/y\r\n");
    }

    #[test]
    fn too_short_to_hide() {
        let mut r = Redact::new();
        r.name("ab", "<user>"); // (2 letters: kept)
        r.name("a", "<user>"); // (1: too short)
        r.value("abc", "<hidden>"); // (3: too short for a value)
        // (a name needs a separator before it, so a bare "ab" at the start of a line stays)
        assert_eq!(r.apply("ab a abc"), "ab a abc");
        assert_eq!(r.apply("x/ab a abc"), "x/<user> a abc");
    }
}
