//! Live smoke tests against the real scripts/build.py.  Ignored by default:
//! run with AFTERGLOW_REPO=<tree> cargo test --test live_build -- --ignored --nocapture.

use afterglow_launcher::rebuild::{BuildPaths, BuildStep};
use std::path::PathBuf;
use std::time::Duration;

fn repo() -> PathBuf {
    PathBuf::from(std::env::var("AFTERGLOW_REPO").expect("AFTERGLOW_REPO"))
}

fn paths(work: PathBuf, host: PathBuf) -> BuildPaths {
    let repo = repo();
    let mut p = BuildPaths::new(work, host);
    p.build_script = repo.join("scripts/build.py");
    p
}

#[test]
#[ignore]
fn bad_host_early_exit_marks_progress_failed_and_drains_output() {
    let work = PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("target").join(format!("afterglow-live-bad-{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&work);
    std::fs::create_dir_all(work.join("sa/gen")).unwrap();
    let p = paths(work.clone(), work.join("missing-host"));
    let mut run = p.spawn_build().expect("spawn build.py");
    let mut steps = Vec::new();
    let deadline = std::time::Instant::now() + Duration::from_secs(60);
    loop {
        let poll = run.poll().expect("poll");
        if let Some(pr) = &poll.progress {
            if steps.last().map(|s| s != &pr.step) != Some(false) {
                steps.push(pr.step.clone());
            }
        }
        if poll.finished { break; }
        assert!(std::time::Instant::now() < deadline, "build.py did not finish");
        std::thread::sleep(Duration::from_millis(50));
    }
    let out = run.wait().expect("wait");
    let p = out.progress.clone().expect("progress JSON");
    eprintln!("steps={steps:?} progress={p:?} success={} exit={:?}", out.success, out.exit_code);
    assert!(steps.contains(&BuildStep::Scan), "steps={steps:?}");
    assert!(p.failed, "progress={p:?}");
    assert_eq!(p.exit_code, Some(1));
    assert!(!out.success);
    assert!(!out.verdict());
    let _ = std::fs::remove_dir_all(&work);
}

#[test]
#[ignore]
fn check_against_a_fake_lifted_tree() {
    let work = PathBuf::from(std::env::var("AFTERGLOW_LIVE_WORK").expect("AFTERGLOW_LIVE_WORK"));
    let p = paths(work, repo().join("host"));
    let c = p.check().expect("build.py --check");
    eprintln!("check={c:?}");
    assert!(c.compile > 0);
    assert!(c.relink);
    assert!(c.gen_changed);
    assert!(c.needs_build());
}
