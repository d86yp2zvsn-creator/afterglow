//! Fast mode (`AG_FAST=1` in launcher_env.txt, off by default): one switch for the speed settings that were tested
//! together. A setting named in launcher_env.txt or in the launcher's own environment keeps that value.
use crate::envfile::{env_file_lines, setting};
use crate::layout::Layout;
use std::sync::Mutex;

pub const KEY: &str = "AG_FAST";

/// The helper-thread counts, only for a processor with this many threads.
const MANY_THREADS: usize = 12;
const THREADS: [(&str, &str); 2] = [("HOS_GX_WORKERS", "6"), ("RX_VK_UNITS_HANDS", "6")];

const SETTINGS: &[(&str, &str)] = &[
    ("HOS_AI_PATH_SHARED", "1"),
    ("HOS_DRAW_THREAD", "1"),
    ("HOS_DRAW_THREAD_EARLY", "2"),
    ("HOS_DRAW_THREAD_FX_DTOR", "1"),
    ("HOS_DRAW_THREAD_P53", "2"),
    ("HOS_DRAW_THREAD_PLAY_ONLY", "2"),
    ("HOS_DRAW_THREAD_SKIP", "0xC00"),
    ("HOS_DRAW_THREAD_SPIN_US", "200"),
    ("HOS_FAST_MEMOPS", "1"),
    ("HOS_GX_P53_INLINE", "1"),
    ("HOS_KERNEL_WAITADDR", "1"),
    ("HOS_LUAGC_HELPERS", "2"),
    ("HOS_MUTEX_FAST", "1"),
    // (only a game converted with a kernel pack reads it)
    ("HOS_NATIVE_KERNELS", "all,box2,k2,k3,k4,k5"),
    ("HOS_NVN_STORAGE_CLASS", "driver"),
    ("HOS_RAGDOLL_HELPERS", "2"),
    ("HOS_RWLOCK_WORD", "1"),
    ("HOS_SEMA_TIMED", "1"),
    ("HOS_SEM_EVENT_FAST", "1"),
    ("HOS_SOUND_TAIL", "1"),
    ("RX_VK_ASYNC", "1"),
    ("RX_VK_BARRIER_FASTPATH", "1"),
    ("RX_VK_CHUNK", "2048"),
    ("RX_VK_COLLECT_LOCK", "1"),
    ("RX_VK_COMPUTE_WAIT", "1"),
    ("RX_VK_DEPTH_LESS", "1"),
    ("RX_VK_DEVIO_STAGING_MB", "64"),
    ("RX_VK_DRAW_FAST", "1"),
    ("RX_VK_EVENT_ORDER_AT_WAIT", "1"),
    ("RX_VK_EVENT_SIGNAL_NO_BARRIER", "0"),
    ("RX_VK_GAME_BARRIER_NARROW", "1"),
    ("RX_VK_INLINE_LATER", "2"),
    ("RX_VK_INLINE_LATER_MAX", "128"),
    ("RX_VK_INVALIDATE_NO_CATCHUP", "1"),
    ("RX_VK_INVARIANT", "1"),
    ("RX_VK_MIRROR", "1"),
    ("RX_VK_MIRROR_TABLE", "1"),
    ("RX_VK_PARALLEL", "0"),
    ("RX_VK_PIPE_SLOW_MS", "100"),
    ("RX_VK_PRECOMPILE", "1"),
    ("RX_VK_READ_TEXELS_ASYNC", "1"),
    ("RX_VK_READ_TEXELS_FLUSH", "1"),
    ("RX_VK_READ_TEXELS_NO_CATCHUP", "1"),
    ("RX_VK_READ_TEXELS_OWN", "1"),
    ("RX_VK_READ_TEXELS_RING_EVICT", "1"),
    ("RX_VK_RECLEAR_TAKE", "1"),
    ("RX_VK_REPLAYED_ATOMIC", "1"),
    ("RX_VK_REPLAY_MU_FAIR", "1"),
    ("RX_VK_SAMPLED_FAST", "1"),
    ("RX_VK_SSBO_WIDE", "512"),
    ("RX_VK_STAGING_PRESIZE_MB", "256"),
    ("RX_VK_TEX_POOL", "1"),
    ("RX_VK_UNITS", "1"),
    ("RX_VK_UNITS_BARRIER_DEDUPE", "1"),
    ("RX_VK_UNITS_COUNTERS", "1"),
    ("RX_VK_UNITS_FLAT", "1"),
    ("RX_VK_UNITS_HAND", "all"),
    ("RX_VK_UNITS_HAND_PRIO", "0"),
    ("RX_VK_UNITS_LEAN", "1"),
    ("RX_VK_UNITS_LOCKS", "1"),
    ("RX_VK_UNITS_READER_PREF", "200"),
    ("RX_VK_UNITS_REJOIN", "1"),
    ("RX_VK_UNITS_RELEASE_QSUBMIT", "1"),
    ("RX_VK_UNITS_RELEASE_SEG", "1"),
    ("RX_VK_UNITS_RELEASE_WAIT", "1"),
    ("RX_VK_UNITS_SPANS", "1"),
    ("RX_VK_UNITS_VIEWS", "1"),
    ("RX_VK_UNIT_SPAN_MRU", "1"),
    ("RX_VK_VIEW_FLAT", "1"),
    ("RX_VK_VW_FAST", "1"),
    ("RX_VK_WRITE_TEXELS_QUEUE", "0"),
    ("RX_VK_XFER_BARRIER_GATE", "1"),
];

/// What this launcher set itself, so a later start with Fast mode off takes it back.
static SET: Mutex<Vec<&'static str>> = Mutex::new(Vec::new());

fn list(threads: usize) -> Vec<(&'static str, &'static str)> {
    let mut v = SETTINGS.to_vec();
    if threads >= MANY_THREADS {
        v.extend(THREADS);
    }
    v
}

/// True when Fast mode is active in `launcher_env.txt` (on by default on GitHub preview release; `AG_FAST=0` disables).
pub fn active(l: &Layout) -> bool {
    let v = setting(l, KEY);
    let t = v.trim();
    t != "0"
}

/// True when `key` is one of the knobs Fast mode sets.
pub fn includes(key: &str) -> bool {
    SETTINGS.iter().chain(THREADS.iter()).any(|(k, _)| *k == key)
}

/// The settings a start adds: Fast mode defaults (plus native kernels even when Fast mode is off),
/// never overriding a setting that launcher_env.txt names itself.
pub fn settings(l: &Layout) -> Vec<(&'static str, &'static str)> {
    let own = env_file_lines(l);
    if !active(l) {
        let mut out = Vec::new();
        if !own.iter().any(|e| e.ok && e.name == "HOS_NATIVE_KERNELS") {
            out.push(("HOS_NATIVE_KERNELS", "all,box2,k2,k3,k4,k5"));
        }
        return out;
    }
    let threads = std::thread::available_parallelism().map_or(1, |n| n.get());
    list(threads).into_iter().filter(|(k, _)| !own.iter().any(|e| e.ok && e.name == *k)).collect()
}

/// Sets them for the game this launcher starts. Returns how many.
pub fn apply(l: &Layout) -> usize {
    let mut set = SET.lock().unwrap_or_else(|e| e.into_inner());
    for k in set.drain(..) {
        std::env::remove_var(k);
    }
    for (k, v) in settings(l) {
        if std::env::var_os(k).is_none() {
            std::env::set_var(k, v);
            set.push(k);
        }
    }
    set.len()
}

#[cfg(test)]
mod tests {
    use super::*;

    fn layout(tag: &str, text: &str) -> (crate::util::TestDir, Layout) {
        let dir = crate::util::TestDir::new(&format!("fast_{tag}"));
        let mut l = Layout::default();
        l.env_file = dir.path().join("launcher_env.txt");
        std::fs::write(&l.env_file, text).unwrap();
        (dir, l)
    }

    #[test]
    fn on_by_default_and_zero_disables_fast_mode() {
        let (_d1, l1) = layout("none", "");
        assert!(active(&l1));
        assert!(settings(&l1).iter().any(|(k, _)| *k == "HOS_DRAW_THREAD"));
        assert!(settings(&l1).iter().any(|(k, _)| *k == "HOS_NATIVE_KERNELS"));
        let (_d2, l2) = layout("zero", "AG_FAST=0\n");
        assert!(!active(&l2));
        assert_eq!(settings(&l2), vec![("HOS_NATIVE_KERNELS", "all,box2,k2,k3,k4,k5")]);
        let (_d3, l3) = layout("both_off", "AG_FAST=0\nHOS_NATIVE_KERNELS=0\n");
        assert!(settings(&l3).is_empty());
    }

    #[test]
    fn a_setting_of_the_players_own_stays() {
        let (_dir, l) = layout("own", "AG_FAST=1\nRX_VK_ASYNC=0\n");
        let s = settings(&l);
        assert!(s.iter().any(|(k, _)| *k == "HOS_DRAW_THREAD"));
        assert!(!s.iter().any(|(k, _)| *k == "RX_VK_ASYNC"));
    }

    #[test]
    fn helper_threads_only_with_enough_processor_threads() {
        assert!(!list(8).iter().any(|(k, _)| *k == "HOS_GX_WORKERS"));
        assert!(list(16).iter().any(|(k, _)| *k == "HOS_GX_WORKERS"));
        let mut names: Vec<_> = list(16).into_iter().map(|(k, _)| k).collect();
        assert!(names.iter().all(|k| crate::envfile::passed_name(k)));
        names.sort_unstable();
        names.dedup();
        assert_eq!(names.len(), list(16).len());
    }

    #[test]
    fn fast_mode_does_not_disable_async_pipe_skip() {
        assert!(!list(16).iter().any(|(k, _)| *k == "RX_VK_PIPE_SKIP"));
    }

    #[test]
    fn fast_mode_does_not_pin_replaced_defaults() {
        // These knobs are on by default now (GLOBAL_GROUP globally, POLL_COUNTER
        // and SUBMITTED_PAGE_CACHE in mode 2): Fast mode must leave them unset.
        let entries = list(16);
        assert!(!entries.iter().any(|(k, _)| *k == "RX_VK_GLOBAL_GROUP"));
        assert!(!entries.iter().any(|(k, _)| *k == "RX_VK_POLL_COUNTER"));
        assert!(!entries.iter().any(|(k, _)| *k == "RX_VK_SUBMITTED_PAGE_CACHE"));
        let (_dir, l) = layout("defaults", "AG_FAST=1\n");
        let s = settings(&l);
        assert!(!s.iter().any(|(k, _)| *k == "RX_VK_GLOBAL_GROUP"));
        assert!(!s.iter().any(|(k, _)| *k == "RX_VK_POLL_COUNTER"));
        assert!(!s.iter().any(|(k, _)| *k == "RX_VK_SUBMITTED_PAGE_CACHE"));
    }
}
