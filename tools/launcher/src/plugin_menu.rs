//! An installed plugin's own settings pages (gpu/vk/plugin_menu.h), for the Settings window.
//!
//! The library is only ever loaded by a short-lived copy of this program (`--plugin-menu`), so an update can replace it
//! and a fault in it cannot take the launcher down. One run changes one setting at most, then prints one page as JSON.
use std::ffi::{c_char, CStr, CString};
use std::io::Read as _;
use std::path::{Path, PathBuf};
use std::time::Duration;

use crate::layout::Layout;

pub const FLAG: &str = "--plugin-menu";
const MARK: &str = "@@menu ";
const DISABLED: u32 = 1;
const MAX_ITEMS: u32 = 32;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Kind {
    Choice,
    Slider,
    Text,
    Action,
    Page,
    Link,
    Info,
    Signin,
}

impl Kind {
    fn from_u64(v: u64) -> Option<Kind> {
        Some(match v {
            1 => Kind::Choice,
            2 => Kind::Slider,
            3 => Kind::Text,
            4 => Kind::Action,
            5 => Kind::Page,
            6 => Kind::Link,
            7 => Kind::Info,
            8 => Kind::Signin,
            _ => return None,
        })
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Item {
    pub kind: Kind,
    pub disabled: bool,
    pub id: u32,
    pub value: i32,
    pub lo: i32,
    pub hi: i32,
    pub step: i32,
    pub name: String,
    pub text: String,
    pub help: String,
    pub choices: Vec<String>,
    pub url: String,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Menu {
    pub page: u32,
    pub parent: u32,
    /// Page 0's title, whichever page this is: the tab's name.
    pub tab: String,
    pub title: String,
    pub items: Vec<Item>,
}

/// One setting to change: the item's id, its new value, and its text (TEXT items).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Change {
    pub id: u32,
    pub value: i32,
    pub text: String,
}

/// The installed plugin's library, or None: the Settings window then has no page for it.
pub fn plugin_file(l: &Layout) -> Option<PathBuf> {
    let p = match l.online.as_ref() {
        Some(o) => o.plugin.clone(),
        None => l.game.join("online").join(crate::layout::plugin_name()),
    };
    p.is_file().then_some(p)
}

/// What `EDEN_APPDATA_ROAMING` is in a game with the plugin (online.rs `appdata`).
pub fn appdata(l: &Layout) -> PathBuf {
    l.user.join("online_plugin")
}

/// The folder the plugin keeps its settings in when the game runs it: a `user` folder beside the game's program, else
/// the one under `appdata`. This program can sit in another folder than the game's, so the helper is told.
fn user_dir(l: &Layout) -> PathBuf {
    let (program, _) = crate::cli::launch_target(l);
    let beside = crate::util::parent(&program).join("user");
    if beside.is_dir() { beside } else { appdata(l).join("lichii") }
}

/// Change one setting (or none), then read a page. Blocks: not for the window's thread.
pub fn ask(l: &Layout, plugin: &Path, page: u32, change: Option<&Change>) -> Result<Menu, String> {
    let exe = std::env::current_exe().map_err(|e| e.to_string())?;
    let mut cmd = std::process::Command::new(exe);
    cmd.arg(FLAG).arg(plugin).arg(page.to_string());
    if let Some(c) = change {
        cmd.arg(c.id.to_string()).arg(c.value.to_string()).arg(&c.text);
    }
    cmd.env("EDEN_APPDATA_ROAMING", appdata(l))
        .env("LICHII_USER_DIR", user_dir(l))
        .stdin(std::process::Stdio::null())
        .stdout(std::process::Stdio::piped())
        .stderr(std::process::Stdio::null());
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        cmd.creation_flags(crate::online::CREATE_NO_WINDOW);
    }
    let mut child = cmd.spawn().map_err(|e| format!("The plugin's settings could not be read: {e}"))?;
    let mut pipe = child.stdout.take().expect("stdout is piped");
    let (tx, rx) = std::sync::mpsc::channel();
    std::thread::spawn(move || {
        let mut out = Vec::new();
        let _ = pipe.read_to_end(&mut out);
        let _ = tx.send(out);
    });
    let out = rx.recv_timeout(Duration::from_secs(20));
    if out.is_err() {
        let _ = child.kill();
    }
    let _ = child.wait();
    parse(&String::from_utf8_lossy(&out.map_err(|_| "The plugin did not answer.".to_string())?), page)
}

/// The helper's `@@menu` line (the plugin may print lines of its own).
fn parse(out: &str, page: u32) -> Result<Menu, String> {
    let bad = || "This plugin has no settings pages (an older version?).".to_string();
    let line = out.lines().find_map(|l| l.strip_prefix(MARK)).ok_or_else(bad)?;
    let v: serde_json::Value = serde_json::from_str(line).map_err(|_| bad())?;
    if let Some(e) = v["error"].as_str() {
        return Err(e.to_string());
    }
    let int = |v: &serde_json::Value| v.as_i64().unwrap_or(0) as i32;
    let text = |v: &serde_json::Value| v.as_str().unwrap_or("").to_string();
    let items = v["items"].as_array().ok_or_else(bad)?;
    Ok(Menu {
        page,
        parent: v["parent"].as_u64().unwrap_or(0) as u32,
        tab: text(&v["tab"]),
        title: text(&v["title"]),
        items: items
            .iter()
            .filter_map(|i| {
                Some(Item {
                    kind: Kind::from_u64(i["kind"].as_u64()?)?, // (a kind this launcher does not know is left out)
                    disabled: i["flags"].as_u64().unwrap_or(0) as u32 & DISABLED != 0,
                    id: i["id"].as_u64()? as u32,
                    value: int(&i["value"]),
                    lo: int(&i["lo"]),
                    hi: int(&i["hi"]),
                    step: int(&i["step"]).max(1),
                    name: text(&i["name"]),
                    text: text(&i["text"]),
                    help: text(&i["help"]),
                    choices: i["choices"].as_array().map(|c| c.iter().map(text).collect()).unwrap_or_default(),
                    url: Some(text(&i["url"])).filter(|u| u.starts_with("https://")).unwrap_or_default(),
                })
            })
            .collect(),
    })
}

// ---- the helper process ----

#[repr(C)]
struct RawItem {
    kind: u32,
    flags: u32,
    id: u32,
    value: i32,
    lo: i32,
    hi: i32,
    step: i32,
    reserved: u32,
    name: *const c_char,
    text: *const c_char,
    help: *const c_char,
    choices: *const *const c_char,
    url: *const c_char,
}

#[repr(C)]
struct RawPage {
    struct_size: u32,
    item_size: u32,
    parent: u32,
    count: u32,
    title: *const c_char,
    items: *const RawItem,
}

type GetFn = unsafe extern "C" fn(u32, *mut RawPage) -> i32;
type SetFn = unsafe extern "C" fn(u32, i32, *const c_char) -> i32;

/// `--plugin-menu <library> <page> [<id> <value> <text>]`: Some(exit code) when argv asks for it.
pub fn dispatch(args: &[String]) -> Option<i32> {
    if args.first().map(String::as_str) != Some(FLAG) {
        return None;
    }
    let answer = serve(&args[1..]).unwrap_or_else(|e| serde_json::json!({ "error": e }));
    println!("{MARK}{answer}");
    Some(0)
}

fn serve(args: &[String]) -> Result<serde_json::Value, String> {
    let page: u32 = args.get(1).and_then(|s| s.parse().ok()).ok_or("no page")?;
    let lib = open(Path::new(&args[0])).ok_or("The plugin could not be loaded.")?;
    let (get, set) = (lib.sym(c"plugin_menu_get"), lib.sym(c"plugin_menu_set"));
    if get.is_null() || set.is_null() {
        return Err("This plugin has no settings pages (an older version?).".to_string());
    }
    // SAFETY: both symbols have the types plugin_menu.h gives them.
    let (get, set): (GetFn, SetFn) = unsafe { (std::mem::transmute(get), std::mem::transmute(set)) };
    if let (Some(id), Some(value)) = (args.get(2).and_then(|s| s.parse().ok()), args.get(3).and_then(|s| s.parse().ok())) {
        let text = CString::new(args.get(4).cloned().unwrap_or_default()).map_err(|_| "a text holds a NUL byte")?;
        // SAFETY: the text outlives the call.
        if unsafe { set(id, value, text.as_ptr()) } != 1 {
            return Err("The plugin did not take that setting.".to_string());
        }
    }
    let mut p = RawPage {
        struct_size: std::mem::size_of::<RawPage>() as u32,
        item_size: 0,
        parent: 0,
        count: 0,
        title: std::ptr::null(),
        items: std::ptr::null(),
    };
    // (page 0 first: a page's texts end with the next call)
    // SAFETY: `p` is a writable page of the size it names.
    let tab = if unsafe { get(0, &mut p) } == 1 { text_of(p.title) } else { String::new() };
    p.struct_size = std::mem::size_of::<RawPage>() as u32;
    // SAFETY: as above.
    if unsafe { get(page, &mut p) } != 1 || (p.item_size as usize) < std::mem::size_of::<RawItem>() {
        return Err("The plugin has no such page.".to_string());
    }
    let mut items = Vec::new();
    for n in 0..p.count.min(MAX_ITEMS) as usize {
        // SAFETY: the page holds `count` items of `item_size` bytes, valid until the next call.
        let i = unsafe { &*p.items.byte_add(n * p.item_size as usize) };
        let mut choices = Vec::new();
        if i.kind == 1 && !i.choices.is_null() {
            for c in 0..(i.hi.saturating_sub(i.lo)).clamp(0, 255) as usize + 1 {
                // SAFETY: a CHOICE item has hi - lo + 1 names.
                choices.push(text_of(unsafe { *i.choices.add(c) }));
            }
        }
        items.push(serde_json::json!({
            "kind": i.kind, "flags": i.flags, "id": i.id, "value": i.value, "lo": i.lo, "hi": i.hi, "step": i.step,
            "name": text_of(i.name), "text": text_of(i.text), "help": text_of(i.help), "choices": choices,
            "url": text_of(i.url),
        }));
    }
    let answer = serde_json::json!({ "parent": p.parent, "tab": tab, "title": text_of(p.title), "items": items });
    std::mem::forget(lib); // (the process ends next: no unload while a thread of its own may run)
    Ok(answer)
}

fn text_of(p: *const c_char) -> String {
    if p.is_null() {
        return String::new();
    }
    // SAFETY: every text of the menu ABI is NUL-terminated.
    unsafe { CStr::from_ptr(p) }.to_string_lossy().into_owned()
}

#[cfg(windows)]
fn open(path: &Path) -> Option<crate::sys::LoadedLib> {
    crate::sys::LoadedLib::open_path(path)
}

#[cfg(unix)]
fn open(path: &Path) -> Option<crate::sys::LoadedLib> {
    use std::os::unix::ffi::OsStrExt;
    crate::sys::LoadedLib::open(&CString::new(path.as_os_str().as_bytes()).ok()?)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_page_is_read_past_the_plugins_own_lines() {
        let out = concat!(
            "a line of the plugin\n",
            r#"@@menu {"parent":0,"tab":"Main","title":"Demo","items":[{"kind":1,"flags":1,"id":7,"value":1,"lo":0,"hi":1,"step":1,"name":"A","text":"On","help":"h","choices":["Off","On"],"url":""},{"kind":99,"id":8},{"kind":6,"id":9,"name":"L","url":"file:///x"}]}"#,
            "\n"
        );
        let m = parse(out, 3).unwrap();
        assert_eq!((m.page, m.parent, m.title.as_str(), m.items.len()), (3, 0, "Demo", 2));
        assert_eq!(m.tab, "Main");
        assert_eq!(m.items[0].kind, Kind::Choice);
        assert!(m.items[0].disabled);
        assert_eq!(m.items[0].choices, vec!["Off", "On"]);
        assert_eq!(m.items[1].url, "", "only https links are kept");
    }

    #[test]
    fn an_old_plugin_or_an_error_is_said() {
        assert!(parse("nothing\n", 0).is_err());
        assert_eq!(parse("@@menu {\"error\":\"no\"}\n", 0), Err("no".to_string()));
        assert_eq!(dispatch(&["--play".to_string()]), None);
    }

    #[test]
    fn a_layout_without_the_library_has_no_page() {
        let d = crate::util::TestDir::new("plugin_menu_none");
        let l = Layout { game: d.path().to_path_buf(), ..Default::default() };
        assert_eq!(plugin_file(&l), None);
        std::fs::create_dir_all(d.path().join("online")).unwrap();
        std::fs::write(d.path().join("online").join(crate::layout::plugin_name()), b"x").unwrap();
        assert!(plugin_file(&l).is_some());
    }
}
