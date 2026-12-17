//! (afterglow) Online mode resolution (`Way`, `pick_way`, `standin_dir`): stand-in on localhost (--standin,
//! AG_STANDIN_DIR) or a tester package (--online-package).
use std::path::PathBuf;

use crate::envfile::setting;
use crate::layout::Layout;
use crate::util::{full, show};

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Way {
    None,
    Standin,
    Package,
}

pub fn lower(s: &str) -> String {
    s.to_lowercase()
}

/// --standin, else AG_STANDIN_DIR; by_env: the setting came from launcher_env.txt.
pub fn standin_dir(l: &Layout, by_env: &mut bool) -> PathBuf {
    let e = setting(l, "AG_STANDIN_DIR");
    *by_env = l.standin.is_none() && !e.is_empty();
    match l.standin.as_ref() {
        Some(d) => d.clone(),
        None if e.is_empty() => PathBuf::new(),
        None => full(std::path::Path::new(&e)),
    }
}

/// Both given: the window's choice, else AG_ONLINE, else --online-package before AG_STANDIN_DIR; two flags and no choice: none.
pub fn pick_way(l: &Layout, window_choice: Option<&str>, note: &mut String, problem: &mut String) -> Way {
    let mut by_env = false;
    let st = !standin_dir(l, &mut by_env).as_os_str().is_empty();
    let pkg = l.online.is_some();
    let mut choice = match window_choice {
        Some(w) => w.to_string(),
        None => lower(&setting(l, "AG_ONLINE")),
    };
    let from = if window_choice.is_some() { "the window's choice" } else { "AG_ONLINE" };
    if choice == "off" {
        // AG_ONLINE=off is the player's own "no online package": no line about it,
        // and no other way is taken either (the row's "Use it" box is off).
        return Way::None;
    }
    if !choice.is_empty() && choice != "standin" && choice != "package" {
        *note = format!("AG_ONLINE={} left out (standin or package)", choice);
        choice.clear();
    }
    if st && pkg {
        if !choice.is_empty() {
            *note = format!("online way: {}", from);
            return if choice == "standin" { Way::Standin } else { Way::Package };
        }
        if by_env {
            *note = "online way: --online-package (AG_STANDIN_DIR left out)".to_string();
            return Way::Package;
        }
        *problem = "Two ways online were given (--standin and --online-package): choose one, in the window or with AG_ONLINE=standin \
                    or AG_ONLINE=package in config/launcher_env.txt."
            .to_string();
        return Way::None;
    }
    if !choice.is_empty() && ((choice == "standin" && !st && pkg) || (choice == "package" && !pkg && st)) {
        *note = format!(
            "online way: {} is {}, which is not set up for this start: the other one",
            from, choice
        );
    }
    if st {
        Way::Standin
    } else if pkg {
        Way::Package
    } else {
        Way::None
    }
}

/// The two ways' names in a message (the log names the folder it used).
pub fn standin_label(d: &std::path::Path, by_env: bool) -> String {
    format!("stand-in: {} ({})", show(d), if by_env { "AG_STANDIN_DIR" } else { "--standin" })
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::layout::Online;

    fn layout(tag: &str, standin: Option<&str>, package: Option<&str>, env: &str) -> Layout {
        let keep = crate::util::TestDir::new(&format!("ways_{}", tag)); // (under the target dir, not /tmp)
        let dir = keep.path().to_path_buf();
        std::mem::forget(keep); // (the test's layout points into it: it goes with the test's own remove_dir_all)
        std::fs::create_dir_all(dir.join("user")).unwrap();
        std::fs::write(dir.join("user").join("launcher_env.txt"), env).unwrap();
        let mut l = Layout::default();
        l.user = dir.join("user");
        l.env_file = l.user.join("launcher_env.txt");
        l.standin = standin.map(PathBuf::from);
        if package.is_some() {
            l.online = Some(Online { package: PathBuf::from(package.unwrap()), ..Default::default() });
        }
        l
    }

    #[test]
    fn neither() {
        let l = layout("a", None, None, "");
        let (mut n, mut p) = (String::new(), String::new());
        assert_eq!(pick_way(&l, None, &mut n, &mut p), Way::None);
        assert!(n.is_empty() && p.is_empty());
        std::fs::remove_dir_all(&l.user.parent().unwrap()).unwrap();
    }

    #[test]
    fn one_of_them() {
        let l = layout("b", Some("/s"), None, "");
        let (mut n, mut p) = (String::new(), String::new());
        assert_eq!(pick_way(&l, None, &mut n, &mut p), Way::Standin);
        std::fs::remove_dir_all(&l.user.parent().unwrap()).unwrap();
        let l = layout("b2", None, Some("/p"), "");
        let (mut n, mut p) = (String::new(), String::new());
        assert_eq!(pick_way(&l, None, &mut n, &mut p), Way::Package);
        std::fs::remove_dir_all(&l.user.parent().unwrap()).unwrap();
    }

    #[test]
    fn both_and_the_choice() {
        let l = layout("c", Some("/s"), Some("/p"), "AG_ONLINE=standin\n");
        let (mut n, mut p) = (String::new(), String::new());
        assert_eq!(pick_way(&l, None, &mut n, &mut p), Way::Standin);
        assert_eq!(n, "online way: AG_ONLINE");
        let (mut n, mut p) = (String::new(), String::new());
        assert_eq!(pick_way(&l, Some("package"), &mut n, &mut p), Way::Package);
        assert_eq!(n, "online way: the window's choice");
        std::fs::remove_dir_all(&l.user.parent().unwrap()).unwrap();
    }

    #[test]
    fn both_and_no_choice_is_a_problem() {
        let l = layout("d", Some("/s"), Some("/p"), "");
        let (mut n, mut p) = (String::new(), String::new());
        assert_eq!(pick_way(&l, None, &mut n, &mut p), Way::None);
        assert!(p.starts_with("Two ways online were given"));
        std::fs::remove_dir_all(&l.user.parent().unwrap()).unwrap();
    }

    #[test]
    fn ag_standin_dir_is_left_out_for_a_package() {
        let l = layout("e", None, Some("/p"), "AG_STANDIN_DIR=/s\n");
        let (mut n, mut p) = (String::new(), String::new());
        assert_eq!(pick_way(&l, None, &mut n, &mut p), Way::Package);
        assert_eq!(n, "online way: --online-package (AG_STANDIN_DIR left out)");
        std::fs::remove_dir_all(&l.user.parent().unwrap()).unwrap();
    }

    #[test]
    fn a_choice_that_is_not_set_up() {
        let l = layout("f", None, Some("/p"), "AG_ONLINE=standin\n");
        let (mut n, mut p) = (String::new(), String::new());
        assert_eq!(pick_way(&l, None, &mut n, &mut p), Way::Package);
        assert_eq!(n, "online way: AG_ONLINE is standin, which is not set up for this start: the other one");
        std::fs::remove_dir_all(&l.user.parent().unwrap()).unwrap();
    }

    #[test]
    fn off_is_no_way_even_with_a_package() {
        let l = layout("h", None, Some("/p"), "AG_ONLINE=off\n");
        let (mut n, mut p) = (String::new(), String::new());
        assert_eq!(pick_way(&l, None, &mut n, &mut p), Way::None);
        assert!(n.is_empty() && p.is_empty());
        std::fs::remove_dir_all(&l.user.parent().unwrap()).unwrap();
    }

    #[test]
    fn the_window_off_is_no_way_either() {
        let l = layout("i", Some("/s"), Some("/p"), "");
        let (mut n, mut p) = (String::new(), String::new());
        assert_eq!(pick_way(&l, Some("off"), &mut n, &mut p), Way::None);
        assert!(n.is_empty() && p.is_empty());
        std::fs::remove_dir_all(&l.user.parent().unwrap()).unwrap();
    }

    #[test]
    fn a_word_that_is_neither() {
        let l = layout("g", Some("/s"), None, "AG_ONLINE=online\n");
        let (mut n, mut p) = (String::new(), String::new());
        assert_eq!(pick_way(&l, None, &mut n, &mut p), Way::Standin);
        assert_eq!(n, "AG_ONLINE=online left out (standin or package)");
        std::fs::remove_dir_all(&l.user.parent().unwrap()).unwrap();
    }
}
