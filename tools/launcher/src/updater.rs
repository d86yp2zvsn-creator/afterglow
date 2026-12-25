//! (afterglow) Launcher self-update: the GitHub preview release feed, version identity, checksum manifest, target
//! detection, verified download, and the Linux AppImage / Windows bundle apply primitives.
//! Off by default: `AG_AUTO_UPDATE=1` only checks at start; `--check-update` asks once and changes nothing.
use std::collections::BTreeMap;
use std::fs;
use std::io::{Read, Write};
use std::path::{Path, PathBuf};
use std::sync::Once;
use std::time::Duration;

use sha2::{Digest, Sha256};

/// Release feed base: the GitHub releases API of the GitHub preview repository.
pub const FEED_URL: &str = "https://api.github.com/repos/d86yp2zvsn-creator/afterglow/releases";
/// User-Agent for feed, manifest and asset requests; GitHub's REST API requires one.
pub const FEED_USER_AGENT: &str = concat!("afterglow-launcher/", env!("CARGO_PKG_VERSION"));
/// Per-release checksum manifest asset; CI uploads it with every release, signed as `MANIFEST_SIG`.
pub const MANIFEST_ASSET: &str = "afterglow-manifest.json";
/// Ed25519 signature over the exact bytes of `MANIFEST_ASSET`, base64 on one line.
pub const MANIFEST_SIG: &str = "afterglow-manifest.json.sig";
/// Manifest `assets` key for the Linux AppImage.
pub const ASSET_KEY_LINUX: &str = "linux-x86_64-appimage";
/// Manifest `assets` key for the Windows bundle zip.
pub const ASSET_KEY_WINDOWS: &str = "windows-x86_64";

/// Windows bundle program entry names; user data folders are never touched.
pub const WINDOWS_EXE: &str = "afterglow.exe";
/// Top-level bundle folders an update must never write into.
/// Keep in sync with `scripts/converter/make_bundle.py` and `.forgejo/workflows/release.yml`.
pub const PROTECTED_TOP_DIRS: [&str; 4] = ["game", "user", "config", "logs"];

/// Largest a Windows update payload may unpack to.
pub const MAX_UNZIP_BYTES: u64 = 2 * 1024 * 1024 * 1024;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Channel {
    Stable,
    Prerelease,
}

impl Channel {
    /// `prerelease` (aliases: pre, beta, unstable); anything else is `stable`.
    pub fn parse(s: &str) -> Channel {
        match s.trim().to_ascii_lowercase().as_str() {
            "prerelease" | "pre" | "beta" | "unstable" => Channel::Prerelease,
            _ => Channel::Stable,
        }
    }
    pub fn as_str(self) -> &'static str {
        match self {
            Channel::Stable => "stable",
            Channel::Prerelease => "prerelease",
        }
    }
}

/// Where a self-update could install into, found from the running executable and `$APPIMAGE`.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum TargetKind {
    /// A Linux AppImage: `$APPIMAGE` is the writable file a new build atomically replaces.
    AppImage { path: PathBuf },
    /// A Windows bundle folder holding `afterglow.exe`.
    WindowsBundle { dir: PathBuf },
    /// Nothing can be installed here (Nix store, cargo dev build, distro path, no AppImage, ...).
    ReadOnly { reason: String },
}

impl TargetKind {
    pub fn label(&self) -> String {
        match self {
            TargetKind::AppImage { path } => format!("Linux AppImage {}", path.display()),
            TargetKind::WindowsBundle { dir } => format!("Windows bundle {}", dir.display()),
            TargetKind::ReadOnly { reason } => format!("read-only ({})", reason),
        }
    }
    pub fn asset_key(&self) -> Option<&'static str> {
        match self {
            TargetKind::AppImage { .. } => Some(ASSET_KEY_LINUX),
            TargetKind::WindowsBundle { .. } => Some(ASSET_KEY_WINDOWS),
            TargetKind::ReadOnly { .. } => None,
        }
    }
    pub fn can_install(&self) -> bool {
        !matches!(self, TargetKind::ReadOnly { .. })
    }
}

/// The manifest asset key for this compiled platform (and its asset form).
pub fn platform_asset_key() -> Option<&'static str> {
    if cfg!(target_os = "linux") {
        Some(ASSET_KEY_LINUX)
    } else if cfg!(target_os = "windows") {
        Some(ASSET_KEY_WINDOWS)
    } else {
        None
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ReleaseAsset {
    pub name: String,
    pub url: String,
    pub size: u64,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Release {
    pub id: u64,
    pub tag: String,
    pub name: String,
    pub body: String,
    pub draft: bool,
    pub prerelease: bool,
    pub published_at: String,
    pub assets: Vec<ReleaseAsset>,
}

/// Parse the release list JSON (`GET /repos/{owner}/{repo}/releases` or Forgejo `/api/v1/repos/.../releases`).
pub fn parse_releases(text: &str) -> Result<Vec<Release>, String> {
    let v: serde_json::Value = serde_json::from_str(text).map_err(|e| format!("release feed is not JSON: {}", e))?;
    let arr = v.as_array().ok_or_else(|| "release feed is not a JSON array".to_string())?;
    let mut out = Vec::with_capacity(arr.len());
    for (i, r) in arr.iter().enumerate() {
        let o = r.as_object().ok_or_else(|| format!("release {} is not an object", i))?;
        let tag = o.get("tag_name").and_then(|x| x.as_str()).unwrap_or("").trim().to_string();
        if tag.is_empty() {
            return Err(format!("release {} has no tag_name", i));
        }
        let s = |k: &str| o.get(k).and_then(|x| x.as_str()).unwrap_or("").to_string();
        let mut assets = Vec::new();
        if let Some(list) = o.get("assets").and_then(|x| x.as_array()) {
            for a in list {
                let Some(ao) = a.as_object() else { continue };
                let name = ao.get("name").and_then(|x| x.as_str()).unwrap_or("").to_string();
                let url = ao.get("browser_download_url").and_then(|x| x.as_str()).unwrap_or("").to_string();
                if name.is_empty() || url.is_empty() {
                    continue;
                }
                let size = ao.get("size").and_then(|x| x.as_u64()).unwrap_or(0);
                assets.push(ReleaseAsset { name, url, size });
            }
        }
        out.push(Release {
            id: o.get("id").and_then(|x| x.as_u64()).unwrap_or(0),
            tag,
            name: s("name"),
            body: s("body"),
            draft: o.get("draft").and_then(|x| x.as_bool()).unwrap_or(false),
            prerelease: o.get("prerelease").and_then(|x| x.as_bool()).unwrap_or(false),
            published_at: s("published_at"),
            assets,
        });
    }
    Ok(out)
}

/// `vX.Y.Z` / `X.Y.Z` (no suffix) as a sortable triple.
pub fn parse_semver(tag: &str) -> Option<(u64, u64, u64)> {
    let s = tag.trim();
    let s = s.strip_prefix(['v', 'V']).unwrap_or(s);
    let mut it = s.split('.');
    let a: u64 = it.next()?.parse().ok()?;
    let b: u64 = it.next()?.parse().ok()?;
    let c: u64 = it.next()?.parse().ok()?;
    if it.next().is_some() || s.is_empty() || !s.chars().all(|ch| ch.is_ascii_digit() || ch == '.') {
        return None;
    }
    Some((a, b, c))
}

/// The tag without its leading `v`, used as the display version.
pub fn tag_version(tag: &str) -> String {
    tag.trim().trim_start_matches(['v', 'V']).to_string()
}

/// Picks the newest published stable release (`vX.Y.Z`, not prerelease) only when it is newer than `current_version`.
/// A `-suffix` tag (`v0.4.0-rc1`) is never stable: `parse_semver` rejects it even with `prerelease` false.
pub fn stable_candidate<'a>(releases: &'a [Release], current_version: &str) -> Option<&'a Release> {
    let current = parse_semver(current_version).unwrap_or((0, 0, 0));
    let mut best: Option<((u64, u64, u64), &Release)> = None;
    for r in releases {
        if r.draft || r.prerelease {
            continue;
        }
        let Some(v) = parse_semver(&r.tag) else { continue };
        if best.as_ref().is_none_or(|(bv, _)| v > *bv) {
            best = Some((v, r));
        }
    }
    best.filter(|(v, _)| *v > current).map(|(_, r)| r)
}

/// `vX.Y.Z-<suffix>`: the tag a prerelease is published under (e.g. `v0.3.6-ccfe35d`).
pub fn is_prerelease_tag(tag: &str) -> bool {
    let s = tag.trim();
    let s = s.strip_prefix(['v', 'V']).unwrap_or(s);
    let Some((base, suffix)) = s.split_once('-') else { return false };
    parse_semver(base).is_some()
        && !suffix.is_empty()
        && suffix.chars().all(|c| c.is_ascii_alphanumeric() || c == '.' || c == '-')
}

/// Picks the newest published prerelease (`vX.Y.Z-<suffix>`, `prerelease: true`), newest by publish time/id.
/// The suffix is a commit hash and does not sort; `check_build` compares manifest `commit_time` instead.
pub fn prerelease_candidate<'a>(releases: &'a [Release]) -> Option<&'a Release> {
    releases
        .iter()
        .filter(|r| !r.draft && r.prerelease && is_prerelease_tag(&r.tag))
        .max_by(|a, b| (a.published_at.as_str(), a.id).cmp(&(b.published_at.as_str(), b.id)))
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ManifestAsset {
    pub name: String,
    pub sha256: String,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Manifest {
    pub version: String,
    pub channel: String,
    pub commit: String,
    pub published: String,
    pub commit_time: u64,
    pub assets: BTreeMap<String, ManifestAsset>,
}

/// Parse `afterglow-manifest.json`; `commit_time` (unix seconds of the release commit, > 0) is required.
pub fn parse_manifest(text: &str) -> Result<Manifest, String> {
    let v: serde_json::Value = serde_json::from_str(text).map_err(|e| format!("manifest is not JSON: {}", e))?;
    let o = v.as_object().ok_or_else(|| "manifest is not a JSON object".to_string())?;
    let s = |k: &str| o.get(k).and_then(|x| x.as_str()).unwrap_or("").to_string();
    let commit_time = o
        .get("commit_time")
        .and_then(|x| x.as_u64())
        .filter(|t| *t > 0)
        .ok_or_else(|| "manifest commit_time is missing or not positive unix seconds".to_string())?;
    let mut assets = BTreeMap::new();
    if let Some(map) = o.get("assets").and_then(|x| x.as_object()) {
        for (key, val) in map {
            let Some(ao) = val.as_object() else { return Err(format!("manifest asset {} is not an object", key)) };
            let name = ao.get("name").and_then(|x| x.as_str()).unwrap_or("").to_string();
            let sha256 = ao.get("sha256").and_then(|x| x.as_str()).unwrap_or("").to_string();
            if name.is_empty() || name.contains(['/', '\\']) || name.contains("..") {
                return Err(format!("manifest asset {} has an unsafe name", key));
            }
            assets.insert(key.clone(), ManifestAsset { name, sha256 });
        }
    }
    Ok(Manifest {
        version: s("version"),
        channel: s("channel"),
        commit: s("commit"),
        published: s("published"),
        commit_time,
        assets,
    })
}

/// SHA-256 hex normalised to lowercase (64 hex digits), or None.
pub fn normalize_sha256(s: &str) -> Option<String> {
    let v = s.trim().to_ascii_lowercase();
    (v.len() == 64 && v.chars().all(|c| c.is_ascii_hexdigit())).then_some(v)
}

/// A git commit normalised to lowercase (7..64 hex digits), or None.
pub fn normalize_git_sha(s: &str) -> Option<String> {
    let v = s.trim().to_ascii_lowercase();
    if (7..=64).contains(&v.len()) && v.chars().all(|c| c.is_ascii_hexdigit()) {
        Some(v)
    } else {
        None
    }
}

/// True when two commit SHAs (full or short, either case) name the same commit.
pub fn sha_prefix_matches(a: &str, b: &str) -> bool {
    let (Some(a), Some(b)) = (normalize_git_sha(a), normalize_git_sha(b)) else { return false };
    let n = a.len().min(b.len()).min(40);
    n >= 7 && a[..n] == b[..n]
}

pub fn short_sha(s: &str) -> String {
    let s = s.trim().trim_end_matches("-dirty");
    s.chars().take(7).collect()
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ResolvedAsset {
    pub version: String,
    pub commit: String,
    pub published: String,
    pub asset_name: String,
    pub asset_url: String,
    pub sha256: String,
    pub commit_time: u64,
}

/// Resolve the platform asset and its checksum: the release must carry `afterglow-manifest.json` and its
/// `afterglow-manifest.json.sig`, `keys` must verify the signature over the exact manifest bytes before parsing,
/// and the manifest's channel (and, on stable, its version against the release tag) must match.
pub fn resolve_asset_with(
    keys: &[[u8; 32]],
    release: &Release,
    key: &str,
    channel: Channel,
    fetch: &mut dyn FnMut(&str) -> Result<String, String>,
) -> Result<ResolvedAsset, String> {
    let missing = |name: &str| {
        format!("release {} has no {}: refusing an update without a signed manifest", release.tag, name)
    };
    let manifest_asset = release.assets.iter().find(|a| a.name == MANIFEST_ASSET).ok_or_else(|| missing(MANIFEST_ASSET))?;
    let sig_asset = release.assets.iter().find(|a| a.name == MANIFEST_SIG).ok_or_else(|| missing(MANIFEST_SIG))?;
    let text = fetch(&manifest_asset.url)?;
    let sig = fetch(&sig_asset.url)?;
    crate::update_sig::verify_with(keys, text.as_bytes(), &sig)?;
    let man = parse_manifest(&text)?;
    if man.channel != channel.as_str() {
        return Err(format!(
            "manifest channel `{}` does not match the {} channel being checked",
            man.channel,
            channel.as_str()
        ));
    }
    if channel == Channel::Stable && tag_version(&man.version) != tag_version(&release.tag) {
        return Err(format!("manifest version `{}` does not match release tag {}", man.version, release.tag));
    }
    let entry = man
        .assets
        .get(key)
        .ok_or_else(|| format!("manifest has no `{}` asset", key))?;
    let asset = release
        .assets
        .iter()
        .find(|a| a.name == entry.name)
        .ok_or_else(|| format!("release {} has no asset named `{}`", release.tag, entry.name))?;
    let sha256 = normalize_sha256(&entry.sha256)
        .ok_or_else(|| format!("manifest sha256 for `{}` is not 64 hex digits", entry.name))?;
    let version = if man.version.trim().is_empty() {
        tag_version(&release.tag)
    } else {
        tag_version(&man.version)
    };
    Ok(ResolvedAsset {
        version,
        commit: man.commit,
        published: if man.published.trim().is_empty() { release.published_at.clone() } else { man.published },
        asset_name: asset.name.clone(),
        asset_url: asset.url.clone(),
        sha256,
        commit_time: man.commit_time,
    })
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct UpdatePlan {
    pub channel: Channel,
    pub version: String,
    pub tag: String,
    pub commit: String,
    pub published_at: String,
    pub asset_name: String,
    pub asset_url: String,
    pub sha256: String,
    pub notes: String,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub enum CheckOutcome {
    UpToDate { current: String, detail: String },
    Available(UpdatePlan),
    Unavailable { version: String, tag: String, reason: String },
}

fn feed_list_url(feed_base: &str) -> String {
    let base = feed_base.trim().trim_end_matches('/');
    let sep = if base.contains('?') { '&' } else { '?' };
    // GitHub reads per_page; Forgejo (AG_UPDATE_URL override) reads limit; each ignores the other.
    format!("{base}{sep}per_page=50&limit=50")
}

pub(crate) fn ensure_crypto_provider() {
    static ONCE: Once = Once::new();
    ONCE.call_once(|| {
        // ring is the provider this build links (no cmake, no aws-lc-rs); its deprecation note is about post-quantum
        // algorithms, not correctness of the TLS client.
        #[allow(deprecated)]
        let provider = rustls::crypto::ring::default_provider();
        let _ = provider.install_default();
    });
}

pub(crate) fn http_agent(timeout: Option<Duration>) -> ureq::Agent {
    ensure_crypto_provider();
    let config = ureq::Agent::config_builder()
        .timeout_global(timeout)
        .user_agent(FEED_USER_AGENT)
        .build();
    ureq::Agent::new_with_config(config)
}

pub(crate) fn http_get_text(agent: &ureq::Agent, url: &str) -> Result<String, String> {
    let mut resp = agent.get(url).call().map_err(|e| format!("GET {}: {}", url, e))?;
    resp.body_mut()
        .read_to_string()
        .map_err(|e| format!("GET {}: {}", url, e))
}

/// Ask the feed once about `channel`, verifying manifests with the keys built into this binary. Network only.
pub fn check(feed_base: &str, channel: Channel) -> Result<CheckOutcome, String> {
    check_with(crate::update_sig::UPDATE_PUBKEYS, feed_base, channel)
}

/// `check` against an explicit key list (tests pass a generated key, the launcher passes `UPDATE_PUBKEYS`).
pub fn check_with(keys: &[[u8; 32]], feed_base: &str, channel: Channel) -> Result<CheckOutcome, String> {
    check_build(keys, feed_base, channel, crate::GIT_SHA, crate::GIT_COMMIT_TIME)
}

/// `check_with` against explicit own-build identity values, so tests can exercise it without a real git build.
fn check_build(
    keys: &[[u8; 32]],
    feed_base: &str,
    channel: Channel,
    own_sha: &str,
    own_time: Option<u64>,
) -> Result<CheckOutcome, String> {
    let agent = http_agent(Some(Duration::from_secs(30)));
    let url = feed_list_url(feed_base);
    let text = http_get_text(&agent, &url)?;
    let releases = parse_releases(&text)?;
    let current = crate::version_string();
    match channel {
        Channel::Stable => {
            let Some(rel) = stable_candidate(&releases, crate::VERSION) else {
                return Ok(CheckOutcome::UpToDate {
                    current,
                    detail: format!("no stable release is newer than {}", crate::VERSION),
                });
            };
            let Some(key) = platform_asset_key() else {
                return Ok(CheckOutcome::Unavailable {
                    version: tag_version(&rel.tag),
                    tag: rel.tag.clone(),
                    reason: "no update package exists for this platform".to_string(),
                });
            };
            let mut fetch = |u: &str| http_get_text(&agent, u);
            match resolve_asset_with(keys, rel, key, channel, &mut fetch) {
                Ok(res) => Ok(CheckOutcome::Available(plan_for(rel, res, channel))),
                Err(reason) => Ok(CheckOutcome::Unavailable {
                    version: tag_version(&rel.tag),
                    tag: rel.tag.clone(),
                    reason,
                }),
            }
        }
        Channel::Prerelease => {
            let Some(rel) = prerelease_candidate(&releases) else {
                return Ok(CheckOutcome::UpToDate {
                    current,
                    detail: "no prerelease release is published".to_string(),
                });
            };
            let Some(key) = platform_asset_key() else {
                return Ok(CheckOutcome::Unavailable {
                    version: tag_version(&rel.tag),
                    tag: rel.tag.clone(),
                    reason: "no update package exists for this platform".to_string(),
                });
            };
            let mut fetch = |u: &str| http_get_text(&agent, u);
            let res = match resolve_asset_with(keys, rel, key, channel, &mut fetch) {
                Ok(r) => r,
                Err(reason) => {
                    return Ok(CheckOutcome::Unavailable {
                        version: tag_version(&rel.tag),
                        tag: rel.tag.clone(),
                        reason,
                    })
                }
            };
            if normalize_git_sha(&res.commit).is_none() {
                return Ok(CheckOutcome::Unavailable {
                    version: res.version,
                    tag: rel.tag.clone(),
                    reason: "the prerelease has no manifest commit to compare with this build".to_string(),
                });
            }
            if sha_prefix_matches(&res.commit, own_sha.trim_end_matches("-dirty")) {
                return Ok(CheckOutcome::UpToDate {
                    current,
                    detail: format!("this build is the prerelease at {}", short_sha(&res.commit)),
                });
            }
            // an older signed prerelease must not replace a newer build; unknown own time cannot compare
            let Some(own) = own_time else {
                return Ok(CheckOutcome::Unavailable {
                    version: res.version,
                    tag: rel.tag.clone(),
                    reason: "this build has no commit time to compare the prerelease with".to_string(),
                });
            };
            if res.commit_time < own {
                return Ok(CheckOutcome::UpToDate {
                    current,
                    detail: format!(
                        "the published prerelease ({}) is not newer than this build",
                        short_sha(&res.commit)
                    ),
                });
            }
            Ok(CheckOutcome::Available(plan_for(rel, res, channel)))
        }
    }
}

fn plan_for(rel: &Release, res: ResolvedAsset, channel: Channel) -> UpdatePlan {
    UpdatePlan {
        channel,
        version: res.version,
        tag: rel.tag.clone(),
        commit: res.commit,
        published_at: res.published,
        asset_name: res.asset_name,
        asset_url: res.asset_url,
        sha256: res.sha256,
        notes: rel.body.clone(),
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct UpdateConfig {
    pub feed: String,
    pub channel: Channel,
    pub auto_check: bool,
}

/// The channel a build of this kind starts on: `AG_BUILD_CHANNEL` from build.rs, else `Stable`.
pub fn default_channel() -> Channel {
    match option_env!("AG_BUILD_CHANNEL") {
        Some("prerelease") => Channel::Prerelease,
        _ => Channel::Stable,
    }
}

/// A saved `AG_UPDATE_CHANNEL` value, or `default` when it is empty.
pub fn channel_or_default(s: &str, default: Channel) -> Channel {
    if s.trim().is_empty() {
        default
    } else {
        Channel::parse(s)
    }
}

/// The channel a start follows: `AG_UPDATE_CHANNEL` when set, else the build's own channel.
pub fn channel(l: &crate::layout::Layout) -> Channel {
    channel_or_default(&crate::envfile::setting(l, "AG_UPDATE_CHANNEL"), default_channel())
}

/// `AG_UPDATE_URL` / `AG_UPDATE_CHANNEL` (the build's channel when unset) / `AG_AUTO_UPDATE` (off unless `1` or `true`),
/// from `config/launcher_env.txt` or the process environment.
pub fn config(l: &crate::layout::Layout) -> UpdateConfig {
    let url = crate::envfile::setting(l, "AG_UPDATE_URL");
    let url = url.trim();
    let auto = crate::envfile::setting(l, "AG_AUTO_UPDATE");
    let auto = auto.trim();
    UpdateConfig {
        feed: if url.is_empty() { FEED_URL.to_string() } else { url.to_string() },
        channel: channel(l),
        auto_check: auto == "1" || auto.eq_ignore_ascii_case("true"),
    }
}

/// Whether the startup auto-check is on (off by default; Nix installs never check).
pub fn auto_check_enabled(l: &crate::layout::Layout) -> bool {
    !nix_managed_now() && config(l).auto_check
}

/// `--check-update`: read-only status print. Exit 0 up to date, 1 update available, 2 unavailable/failed.
pub fn cli_check() -> i32 {
    cli_check_at(exe_dir().as_deref().unwrap_or(Path::new("")))
}

/// `--check-update` for a launcher in `here`; a Nix store install never contacts the feed.
pub fn cli_check_at(here: &Path) -> i32 {
    if under_store(here) {
        println!(
            "Afterglow launcher {}: updates are managed by Nix (nothing to check)",
            crate::version_string()
        );
        return 2;
    }
    let l = crate::layout::Layout::default();
    let cfg = config(&l);
    println!(
        "Afterglow launcher {} (check only: nothing is downloaded or changed)",
        crate::version_string()
    );
    println!("  feed:     {} ({} channel)", cfg.feed, cfg.channel.as_str());
    let kind = detect_target(here);
    println!("  target:   {}", kind.label());
    match check(&cfg.feed, cfg.channel) {
        Ok(CheckOutcome::UpToDate { detail, .. }) => {
            println!("  up to date: {}", detail);
            0
        }
        Ok(CheckOutcome::Available(plan)) => {
            println!("  update available: {} (tag {}, commit {})", plan.version, plan.tag, short_sha_or_unknown(&plan.commit));
            println!("  asset:    {} (sha256 {})", plan.asset_name, plan.sha256);
            if !plan.published_at.is_empty() {
                println!("  published: {}", plan.published_at);
            }
            if !plan.notes.trim().is_empty() {
                for line in plan.notes.trim().lines().take(20) {
                    println!("    {}", line);
                }
            }
            if !kind.can_install() {
                println!("  not installable in place: {}", kind.label());
            }
            1
        }
        Ok(CheckOutcome::Unavailable { version, tag, reason }) => {
            println!("  release:  {} (tag {})", version, tag);
            println!("  not installable: {}", reason);
            2
        }
        Err(e) => {
            println!("  check failed: {}", e);
            2
        }
    }
}

fn short_sha_or_unknown(s: &str) -> String {
    let s = s.trim();
    if s.is_empty() || normalize_git_sha(s).is_none() {
        "unknown".to_string()
    } else {
        short_sha(s)
    }
}

fn under_store(p: &Path) -> bool {
    p.starts_with("/nix/store")
}

/// The folder the running executable lives in; None when unknown.
pub fn exe_dir() -> Option<PathBuf> {
    std::env::current_exe().ok().and_then(|p| p.parent().map(Path::to_path_buf))
}

/// Nix owns updates when the launcher runs from the store (the store is read-only).
pub fn nix_managed_now() -> bool {
    exe_dir().is_some_and(|d| under_store(&d))
}

fn system_owned(dir: &Path) -> bool {
    ["/usr", "/bin", "/sbin", "/lib", "/opt", "/nix/store"].iter().any(|r| dir.starts_with(r))
}

/// True when a fresh file can be created in `dir` and removed again (probe only; never writes in system dirs).
fn writable_dir(dir: &Path) -> bool {
    if dir.as_os_str().is_empty() || system_owned(dir) || !dir.is_dir() {
        return false;
    }
    let probe = dir.join(format!(".afterglow-update-probe-{}", std::process::id()));
    match fs::OpenOptions::new().write(true).create_new(true).open(&probe) {
        Ok(_) => {
            let _ = fs::remove_file(&probe);
            true
        }
        Err(_) => false,
    }
}

/// `here` is a cargo target directory (`.../target/debug`, `.../target/<triple>/release`, ...).
fn is_dev_target(here: &Path) -> bool {
    let comps: Vec<String> = here
        .components()
        .filter_map(|c| c.as_os_str().to_str().map(|s| s.to_string()))
        .collect();
    for (i, c) in comps.iter().enumerate() {
        if c == "target" && comps[i + 1..].iter().any(|x| x == "debug" || x == "release") {
            return true;
        }
    }
    false
}

/// Find where a self-update could install, from the exe's folder and `$APPIMAGE`.
pub fn detect_target(here: &Path) -> TargetKind {
    if cfg!(windows) {
        // A cargo target dir has the new binary name too; never treat it as a bundle.
        if is_dev_target(here) {
            return TargetKind::ReadOnly { reason: "cargo development build".to_string() };
        }
        let markers = here.join(WINDOWS_EXE).is_file();
        if markers && !under_store(here) && writable_dir(here) {
            return TargetKind::WindowsBundle { dir: here.to_path_buf() };
        }
        let reason = if under_store(here) {
            "inside the read-only /nix/store: update through Nix"
        } else if markers {
            "the launcher's folder is not writable"
        } else {
            "not an Afterglow bundle"
        };
        return TargetKind::ReadOnly { reason: reason.to_string() };
    }
    let appimage = std::env::var("APPIMAGE").unwrap_or_default();
    let appimage = appimage.trim();
    if !appimage.is_empty() {
        let path = PathBuf::from(appimage);
        let parent = path.parent().unwrap_or(Path::new(""));
        if under_store(&path) || system_owned(parent) {
            return TargetKind::ReadOnly {
                reason: "the AppImage lives in a read-only system folder: update by hand".to_string(),
            };
        }
        if !writable_dir(parent) {
            return TargetKind::ReadOnly {
                reason: "the AppImage's folder is not writable: update by hand".to_string(),
            };
        }
        return TargetKind::AppImage { path };
    }
    let reason = if is_dev_target(here) {
        "cargo development build"
    } else if under_store(here) {
        "inside the read-only /nix/store: update through Nix"
    } else if system_owned(here) {
        "installed under a system prefix: update with your package manager"
    } else {
        "not an AppImage: no in-place update"
    };
    TargetKind::ReadOnly { reason: reason.to_string() }
}

/// Stream `url` into `part` hashing while writing; verify against `expected_sha256`.
/// On any error or mismatch the part file is removed.
pub fn download_verified(url: &str, expected_sha256: &str, part: &Path) -> Result<u64, String> {
    let expected = normalize_sha256(expected_sha256).ok_or_else(|| "expected sha256 is not 64 hex digits".to_string())?;
    if let Some(p) = part.parent() {
        if !p.as_os_str().is_empty() {
            fs::create_dir_all(p).map_err(|e| format!("create {}: {}", p.display(), e))?;
        }
    }
    let agent = http_agent(Some(Duration::from_secs(1800)));
    let mut resp = agent.get(url).call().map_err(|e| format!("GET {}: {}", url, e))?;
    let mut out = fs::File::create(part).map_err(|e| format!("create {}: {}", part.display(), e))?;
    let mut hasher = Sha256::new();
    let mut buf = [0u8; 64 * 1024];
    let mut total: u64 = 0;
    let run = (|| -> Result<(), String> {
        let mut reader = resp.body_mut().as_reader();
        loop {
            let n = reader
                .read(&mut buf)
                .map_err(|e| format!("download {}: {}", url, e))?;
            if n == 0 {
                break;
            }
            hasher.update(&buf[..n]);
            out.write_all(&buf[..n])
                .map_err(|e| format!("write {}: {}", part.display(), e))?;
            total += n as u64;
        }
        out.sync_all().map_err(|e| format!("sync {}: {}", part.display(), e))?;
        Ok(())
    })();
    drop(out);
    if let Err(e) = run {
        let _ = fs::remove_file(part);
        return Err(e);
    }
    let got = hex::encode(hasher.finalize());
    if got != expected {
        let _ = fs::remove_file(part);
        return Err(format!("sha256 mismatch: expected {}, got {}", expected, got));
    }
    Ok(total)
}

/// Make a verified part file executable and atomically rename it over the AppImage.
#[cfg(unix)]
pub fn replace_appimage(part: &Path, appimage: &Path) -> Result<(), String> {
    use std::os::unix::fs::PermissionsExt;
    fs::set_permissions(part, fs::Permissions::from_mode(0o755))
        .map_err(|e| format!("chmod {}: {}", part.display(), e))?;
    if let Err(e) = fs::rename(part, appimage) {
        let _ = fs::remove_file(part);
        return Err(format!("replace {}: {}", appimage.display(), e));
    }
    Ok(())
}

#[cfg(not(unix))]
pub fn replace_appimage(part: &Path, _appimage: &Path) -> Result<(), String> {
    let _ = fs::remove_file(part);
    Err("AppImage update is Linux only".to_string())
}

/// Download, verify and atomically replace the AppImage at `appimage` (`.part` in the same folder).
pub fn install_appimage(url: &str, expected_sha256: &str, appimage: &Path) -> Result<u64, String> {
    let parent = appimage.parent().ok_or_else(|| "AppImage path has no folder".to_string())?;
    let name = appimage
        .file_name()
        .and_then(|s| s.to_str())
        .filter(|s| !s.is_empty())
        .unwrap_or("afterglow.AppImage");
    let part = parent.join(format!(".{}.part", name));
    let bytes = download_verified(url, expected_sha256, &part)?;
    replace_appimage(&part, appimage)?;
    Ok(bytes)
}

fn le16(b: &[u8], off: usize) -> Option<u16> {
    b.get(off..off + 2).map(|s| u16::from_le_bytes([s[0], s[1]]))
}

fn le32(b: &[u8], off: usize) -> Option<u32> {
    b.get(off..off + 4).map(|s| u32::from_le_bytes([s[0], s[1], s[2], s[3]]))
}

fn find_eocd(b: &[u8]) -> Result<(usize, usize, usize), String> {
    if b.len() < 22 {
        return Err("zip is too short".to_string());
    }
    let min = b.len().saturating_sub(22 + 65535);
    let mut i = b.len() - 22;
    loop {
        if le32(b, i) == Some(0x0605_4b50) {
            let comment_len = le16(b, i + 20).unwrap_or(0) as usize;
            if i + 22 + comment_len == b.len() {
                let disk = le16(b, i + 4).unwrap_or(0);
                let cd_disk = le16(b, i + 6).unwrap_or(0);
                let disk_entries = le16(b, i + 8).unwrap_or(0);
                let total = le16(b, i + 10).unwrap_or(0);
                let cd_size = le32(b, i + 12).unwrap_or(0) as usize;
                let cd_off = le32(b, i + 16).unwrap_or(0) as usize;
                if disk != 0 || cd_disk != 0 || disk_entries != total {
                    return Err("multi-disk zip archives are not supported".to_string());
                }
                if total == 0xffff || cd_size == 0xffff_ffff || cd_off == 0xffff_ffff {
                    return Err("zip64 archives are not supported".to_string());
                }
                return Ok((total as usize, cd_size, cd_off));
            }
        }
        if i == min {
            break;
        }
        i -= 1;
    }
    Err("not a zip file (no end-of-central-directory record)".to_string())
}

/// A zip entry's relative path: no absolute paths, no `..`, no backslashes, no drive letters,
/// and never inside `game` / `user` / `config` / `logs`.
pub fn safe_zip_path(name: &str) -> Result<PathBuf, String> {
    if name.is_empty() {
        return Err("empty zip entry name".to_string());
    }
    if name.contains('\0') || name.contains('\\') {
        return Err(format!("unsafe zip entry name {:?}", name));
    }
    if name.starts_with('/') || name.contains(':') {
        return Err(format!("absolute or drive-qualified zip entry name {:?}", name));
    }
    let trimmed = name.trim_end_matches('/');
    if trimmed.is_empty() {
        return Err(format!("unsafe zip entry name {:?}", name));
    }
    let mut out = PathBuf::new();
    for (i, part) in trimmed.split('/').enumerate() {
        if part.is_empty() || part == "." || part == ".." {
            return Err(format!("unsafe zip entry name {:?}", name));
        }
        if i == 0 {
            let low = part.to_ascii_lowercase();
            if PROTECTED_TOP_DIRS.contains(&low.as_str()) {
                return Err(format!("zip entry {:?} is inside the protected `{}` folder", name, low));
            }
        }
        out.push(part);
    }
    Ok(out)
}

/// Extract a zip (stored and deflate entries, verified CRC32) into `dest` with traversal and protected-folder
/// checks. Returns the entry names written.
pub fn extract_zip_safe(zip_path: &Path, dest: &Path) -> Result<Vec<String>, String> {
    let bytes = fs::read(zip_path).map_err(|e| format!("read {}: {}", zip_path.display(), e))?;
    extract_zip_bytes(&bytes, dest)
}

pub fn extract_zip_bytes(bytes: &[u8], dest: &Path) -> Result<Vec<String>, String> {
    let (count, cd_size, cd_off) = find_eocd(bytes)?;
    let cd_end = cd_off.checked_add(cd_size).ok_or_else(|| "zip central directory overflow".to_string())?;
    if cd_end > bytes.len() {
        return Err("zip central directory is out of range".to_string());
    }
    fs::create_dir_all(dest).map_err(|e| format!("create {}: {}", dest.display(), e))?;
    let mut pos = cd_off;
    let mut names: Vec<String> = Vec::new();
    let mut total_unpacked: u64 = 0;
    for _ in 0..count {
        if le32(bytes, pos) != Some(0x0201_4b50) {
            return Err("bad zip central directory entry".to_string());
        }
        let flags = le16(bytes, pos + 8).ok_or_else(|| "truncated zip entry".to_string())?;
        let method = le16(bytes, pos + 10).ok_or_else(|| "truncated zip entry".to_string())?;
        let crc = le32(bytes, pos + 16).ok_or_else(|| "truncated zip entry".to_string())?;
        let csize = le32(bytes, pos + 20).ok_or_else(|| "truncated zip entry".to_string())? as usize;
        let usize_ = le32(bytes, pos + 24).ok_or_else(|| "truncated zip entry".to_string())? as usize;
        let name_len = le16(bytes, pos + 28).ok_or_else(|| "truncated zip entry".to_string())? as usize;
        let extra_len = le16(bytes, pos + 30).ok_or_else(|| "truncated zip entry".to_string())? as usize;
        let comment_len = le16(bytes, pos + 32).ok_or_else(|| "truncated zip entry".to_string())? as usize;
        let local_off = le32(bytes, pos + 42).ok_or_else(|| "truncated zip entry".to_string())? as usize;
        if flags & 1 != 0 {
            return Err("encrypted zip entries are not supported".to_string());
        }
        if csize == 0xffff_ffff || usize_ == 0xffff_ffff || local_off == 0xffff_ffff {
            return Err("zip64 entries are not supported".to_string());
        }
        let name_bytes = bytes
            .get(pos + 46..pos + 46 + name_len)
            .ok_or_else(|| "truncated zip entry name".to_string())?;
        let name = std::str::from_utf8(name_bytes)
            .map_err(|_| "zip entry name is not UTF-8".to_string())?
            .to_string();
        let rel = safe_zip_path(&name)?;
        pos = pos + 46 + name_len + extra_len + comment_len;
        if pos > cd_end {
            return Err("zip central directory entry runs past its end".to_string());
        }
        if le32(bytes, local_off) != Some(0x0403_4b50) {
            return Err(format!("bad local header for {}", name));
        }
        let ln = le16(bytes, local_off + 26).ok_or_else(|| "truncated local header".to_string())? as usize;
        let le = le16(bytes, local_off + 28).ok_or_else(|| "truncated local header".to_string())? as usize;
        let data_off = local_off
            .checked_add(30 + ln + le)
            .ok_or_else(|| "zip local header overflow".to_string())?;
        let data_end = data_off
            .checked_add(csize)
            .ok_or_else(|| "zip entry overflow".to_string())?;
        let data = bytes
            .get(data_off..data_end)
            .ok_or_else(|| format!("zip entry {} is out of range", name))?;
        if name.ends_with('/') {
            fs::create_dir_all(dest.join(&rel)).map_err(|e| format!("create dir: {}", e))?;
            names.push(name);
            continue;
        }
        total_unpacked = total_unpacked.saturating_add(usize_ as u64);
        if total_unpacked > MAX_UNZIP_BYTES {
            return Err("zip unpacks beyond the size limit".to_string());
        }
        let out_path = dest.join(&rel);
        if let Some(p) = out_path.parent() {
            fs::create_dir_all(p).map_err(|e| format!("create dir: {}", e))?;
        }
        let mut hasher = crc32fast::Hasher::new();
        let mut written: u64 = 0;
        let mut out = fs::File::create(&out_path).map_err(|e| format!("create {}: {}", out_path.display(), e))?;
        let outcome = (|| -> Result<(), String> {
            match method {
                0 => {
                    if data.len() != usize_ {
                        return Err(format!("stored entry {} size mismatch", name));
                    }
                    hasher.update(data);
                    out.write_all(data).map_err(|e| format!("write {}: {}", name, e))?;
                    written = data.len() as u64;
                }
                8 => {
                    let mut dec = flate2::read::DeflateDecoder::new(data);
                    let mut buf = [0u8; 64 * 1024];
                    loop {
                        let n = dec.read(&mut buf).map_err(|e| format!("inflate {}: {}", name, e))?;
                        if n == 0 {
                            break;
                        }
                        hasher.update(&buf[..n]);
                        out.write_all(&buf[..n]).map_err(|e| format!("write {}: {}", name, e))?;
                        written += n as u64;
                        if written > usize_ as u64 {
                            return Err(format!("entry {} is larger than its header says", name));
                        }
                    }
                }
                m => return Err(format!("zip entry {} uses unsupported method {}", name, m)),
            }
            out.flush().map_err(|e| format!("flush {}: {}", name, e))?;
            Ok(())
        })();
        drop(out);
        if let Err(e) = outcome {
            let _ = fs::remove_file(&out_path);
            return Err(e);
        }
        if written != usize_ as u64 {
            let _ = fs::remove_file(&out_path);
            return Err(format!("zip entry {} size mismatch", name));
        }
        if hasher.finalize() != crc {
            let _ = fs::remove_file(&out_path);
            return Err(format!("zip entry {} CRC mismatch", name));
        }
        names.push(name);
    }
    Ok(names)
}

pub fn script_version(version: &str) -> Result<String, String> {
    let v = version.trim();
    if v.is_empty() || !v.chars().all(|c| c.is_ascii_alphanumeric() || matches!(c, '.' | '_' | '-')) {
        return Err(format!("unsafe update version {:?}", version));
    }
    Ok(v.to_string())
}

/// The PowerShell script `<bundle>\_update\apply.ps1` runs after the launcher exits: it waits for the
/// launcher and its games to end, swaps the staged payload over the bundle (leaving `game`, `user`,
/// `config`, `logs` alone), records `applied`, or restores the backup and writes `error.txt`.
pub fn apply_script_text(version: &str, parent_pid: u32) -> String {
    let mut lines: Vec<String> = Vec::new();
    let mut add = |s: &str| lines.push(s.to_string());
    add("$ErrorActionPreference = 'Stop'");
    add("$bundle = Split-Path -Parent $PSScriptRoot");
    add(&format!("$payload = Join-Path $PSScriptRoot '{}\\payload'", version));
    add("$backup = Join-Path $PSScriptRoot 'backup'");
    add("$applied = Join-Path $PSScriptRoot 'applied'");
    add("$errorFile = Join-Path $PSScriptRoot 'error.txt'");
    add(&format!("$parentPid = {}", parent_pid));
    add("$deadline = (Get-Date).AddSeconds(180)");
    add("while ((Get-Date) -lt $deadline) {");
    add("  $parent = Get-Process -Id $parentPid -ErrorAction SilentlyContinue");
    // (no agconvert: the converter runs in this launcher; a pre-PR update runs that old launcher's own apply script,
    // which already waits for agconvert)
    add("  $busy = Get-Process -Name 'afterglow' -ErrorAction SilentlyContinue");
    add("  if (-not $parent -and -not $busy) { break }");
    add("  Start-Sleep -Milliseconds 300");
    add("}");
    add("$moved = @()");
    add("$added = @()");
    add("try {");
    add("  if ($parent -or $busy) { throw 'timed out waiting for launcher or game to exit' }");
    add("  if (-not (Test-Path -LiteralPath $payload)) { throw 'update payload is missing' }");
    add("  if (Test-Path -LiteralPath $backup) { Remove-Item -LiteralPath $backup -Recurse -Force }");
    add("  New-Item -ItemType Directory -Path $backup | Out-Null");
    add("  foreach ($item in Get-ChildItem -LiteralPath $payload -Force) {");
    add("    $target = Join-Path $bundle $item.Name");
    add("    $had = Test-Path -LiteralPath $target");
    add("    if ($had) {");
    add("      Move-Item -LiteralPath $target -Destination (Join-Path $backup $item.Name) -Force");
    add("      $moved += $item.Name");
    add("    } else {");
    add("      $added += $item.Name");
    add("    }");
    add("    Move-Item -LiteralPath $item.FullName -Destination $target -Force");
    add("  }");
    add(&format!("  Set-Content -LiteralPath $applied -Value '{}' -Encoding ASCII", version));
    add("  Remove-Item -LiteralPath $payload -Recurse -Force -ErrorAction SilentlyContinue");
    add(&format!(
        "  Start-Process -FilePath (Join-Path $bundle '{}') -WorkingDirectory $bundle",
        WINDOWS_EXE
    ));
    // keep the backup until the relaunch has actually been started: if Start-Process throws,
    // the catch block still needs the moved files to restore the old bundle
    add("  Remove-Item -LiteralPath $backup -Recurse -Force -ErrorAction SilentlyContinue");
    add("} catch {");
    add("  $message = $_.Exception.Message");
    add("  Set-Content -LiteralPath $errorFile -Value $message -Encoding UTF8");
    add("  foreach ($name in $added) { Remove-Item -LiteralPath (Join-Path $bundle $name) -Recurse -Force -ErrorAction SilentlyContinue }");
    add("  foreach ($name in $moved) {");
    add("    $orig = Join-Path $backup $name");
    add("    if (Test-Path -LiteralPath $orig) { Move-Item -LiteralPath $orig -Destination (Join-Path $bundle $name) -Force -ErrorAction SilentlyContinue }");
    add("  }");
    add("  exit 1");
    add("}");
    add("Remove-Item -LiteralPath $PSCommandPath -Force -ErrorAction SilentlyContinue");
    add("exit 0");
    lines.join("\r\n")
}

/// Stage a Windows update: extract the zip into `_update\<version>\payload` and write `_update\apply.ps1`.
/// Returns the script path; the caller starts it (when the launcher exits) and the script does the swap.
pub fn stage_windows_update(bundle: &Path, version: &str, zip: &Path, parent_pid: u32) -> Result<PathBuf, String> {
    let ver = script_version(version)?;
    let upd = bundle.join("_update");
    let payload = upd.join(&ver).join("payload");
    if payload.exists() {
        fs::remove_dir_all(&payload).map_err(|e| format!("clear {}: {}", payload.display(), e))?;
    }
    extract_zip_safe(zip, &payload)?;
    let script = upd.join("apply.ps1");
    fs::write(&script, apply_script_text(&ver, parent_pid)).map_err(|e| format!("write {}: {}", script.display(), e))?;
    Ok(script)
}

/// Startup cleanup after an applied Windows update: drop the `applied` marker, backup and staged payloads.
/// Touches only files under `<bundle>\_update`.
pub fn cleanup_applied(bundle: &Path) -> bool {
    let upd = bundle.join("_update");
    let marker = upd.join("applied");
    if !marker.is_file() {
        return false;
    }
    let _ = fs::remove_file(&marker);
    let _ = fs::remove_file(upd.join("apply.ps1"));
    let _ = fs::remove_file(upd.join("error.txt"));
    let _ = fs::remove_dir_all(upd.join("backup"));
    if let Ok(entries) = fs::read_dir(&upd) {
        for e in entries.flatten() {
            let p = e.path();
            if p.is_dir() {
                let _ = fs::remove_dir_all(p.join("payload"));
            }
        }
    }
    true
}

/// Best-effort startup cleanup using the running executable's folder.
pub fn startup_cleanup() -> bool {
    let Some(here) = exe_dir() else {
        return false;
    };
    cleanup_applied(&here)
}

/// If a staged Windows update failed (`_update/error.txt` left without an `applied` marker),
/// return its message so the startup/status UI can warn instead of failing silently.
pub fn pending_update_error(bundle: &Path) -> Option<String> {
    let upd = bundle.join("_update");
    if upd.join("applied").exists() {
        return None;
    }
    let text = fs::read_to_string(upd.join("error.txt")).ok()?;
    // Shown once: drop the message and the payloads the failed run left behind.
    let _ = fs::remove_file(upd.join("error.txt"));
    if let Ok(entries) = fs::read_dir(&upd) {
        for e in entries.flatten() {
            let p = e.path();
            if p.is_dir() {
                let _ = fs::remove_dir_all(p.join("payload"));
            }
        }
    }
    let msg = text.trim();
    if msg.is_empty() {
        Some("Windows update failed (see _update\\error.txt)".to_string())
    } else {
        Some(format!("Windows update failed: {}", msg))
    }
}

/// Best-effort startup check for a failed Windows update using the running executable's folder.
pub fn startup_update_error() -> Option<String> {
    let here = exe_dir()?;
    pending_update_error(&here)
}

/// Start `apply.ps1` detached and hidden on Windows (the script waits for this process to exit).
#[cfg(windows)]
pub fn spawn_apply_script(script: &Path) -> Result<(), String> {
    use std::os::windows::process::CommandExt;
    const CREATE_NO_WINDOW: u32 = 0x0800_0000;
    std::process::Command::new("powershell")
        .args(["-NoProfile", "-ExecutionPolicy", "Bypass", "-WindowStyle", "Hidden", "-File"])
        .arg(script)
        .creation_flags(CREATE_NO_WINDOW)
        .spawn()
        .map(|_| ())
        .map_err(|e| format!("powershell: {}", e))
}

/// Off Windows there is no PowerShell swap script to start.
#[cfg(not(windows))]
pub fn spawn_apply_script(_script: &Path) -> Result<(), String> {
    Err("the Windows update script runs only on Windows".to_string())
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::net::TcpListener;

    fn asset(name: &str, url: &str) -> ReleaseAsset {
        ReleaseAsset { name: name.into(), url: url.into(), size: 0 }
    }

    fn release(tag: &str, prerelease: bool, assets: Vec<ReleaseAsset>) -> Release {
        Release {
            id: 1,
            tag: tag.into(),
            name: String::new(),
            body: String::new(),
            draft: false,
            prerelease,
            published_at: "2026-12-17T00:00:00Z".into(),
            assets,
        }
    }

    fn sha_of(bytes: &[u8]) -> String {
        let mut h = Sha256::new();
        h.update(bytes);
        hex::encode(h.finalize())
    }

    #[test]
    fn channel_parse_accepts_prerelease_aliases() {
        assert_eq!(Channel::parse("stable"), Channel::Stable);
        assert_eq!(Channel::parse(" Prerelease "), Channel::Prerelease);
        assert_eq!(Channel::parse("beta"), Channel::Prerelease);
        assert_eq!(Channel::parse(""), Channel::Stable);
    }

    #[test]
    fn parse_releases_and_stable_pick_semver() {
        let json = r#"[
            {"id":1,"tag_name":"v0.3.5","draft":false,"prerelease":false,"published_at":"2026-01-01T00:00:00Z","assets":[]},
            {"id":2,"tag_name":"v0.3.8","draft":false,"prerelease":true,"published_at":"2026-02-01T00:00:00Z","assets":[]},
            {"id":3,"tag_name":"v0.3.7","draft":false,"prerelease":false,"published_at":"2026-03-01T00:00:00Z",
             "assets":[{"name":"Afterglow-0.3.7-x86_64.AppImage","browser_download_url":"https://x/a.AppImage","size":10}]},
            {"id":4,"tag_name":"v0.3.9","draft":true,"prerelease":false,"published_at":"2026-04-01T00:00:00Z","assets":[]},
            {"id":5,"tag_name":"v0.4.0-rc1","draft":false,"prerelease":false,"published_at":"2026-05-01T00:00:00Z","assets":[]}
        ]"#;
        let rs = parse_releases(json).unwrap();
        assert_eq!(rs.len(), 5);
        assert_eq!(rs[2].assets[0].name, "Afterglow-0.3.7-x86_64.AppImage");
        let pick = stable_candidate(&rs, "0.3.6").expect("0.3.7 is newer");
        assert_eq!(pick.tag, "v0.3.7");
        assert!(stable_candidate(&rs, "0.3.7").is_none());
        assert_eq!(parse_semver("v0.3.7"), Some((0, 3, 7)));
        assert_eq!(parse_semver("0.3.7"), Some((0, 3, 7)));
        assert_eq!(parse_semver("v0.4.0-rc1"), None);
        assert!(parse_releases("{}").is_err());
        assert!(parse_releases(r#"[{"draft":true}]"#).is_err());
    }

    #[test]
    fn prerelease_pick_and_commit_compare() {
        // only a `vX.Y.Z-<suffix>` tagged prerelease=true counts; the old rolling tag and plain vX.Y.Z do not
        let mut legacy = release("prerelease", true, vec![]);
        legacy.published_at = "2026-12-01T00:00:00Z".into();
        let mut nosuffix = release("v0.3.9", true, vec![]);
        nosuffix.published_at = "2026-12-02T00:00:00Z".into();
        let mut unflagged = release("v0.3.6-ccfe35d", false, vec![]);
        unflagged.published_at = "2026-12-03T00:00:00Z".into();
        let mut draft = release("v0.3.6-ddddddd", true, vec![]);
        draft.draft = true;
        draft.published_at = "2026-12-04T00:00:00Z".into();
        for r in [legacy, nosuffix, unflagged, draft, release("v0.3.10", false, vec![])] {
            assert!(prerelease_candidate(std::slice::from_ref(&r)).is_none(), "{}", r.tag);
        }
        assert!(is_prerelease_tag("v0.3.6-ccfe35d"));
        assert!(is_prerelease_tag("0.3.6-ccfe35d"));
        assert!(!is_prerelease_tag("v0.3.6"));
        assert!(!is_prerelease_tag("prerelease"));
        assert!(!is_prerelease_tag("v0.3.6-"));
        assert!(sha_prefix_matches("A1B2C3D4E5F60718293a4b5c6d7e8f9012345678", "a1b2c3d"));
        assert!(sha_prefix_matches("a1b2c3d", "a1b2c3d4e5f60718293a4b5c6d7e8f9012345678"));
        assert!(!sha_prefix_matches("a1b2c3d", "a1b2c3e"));
        assert!(!sha_prefix_matches("unknown", "a1b2c3d"));
        assert!(!sha_prefix_matches("a1b2c3", "a1b2c3d")); // shorter than 7 is not a commit
    }

    #[test]
    fn prerelease_pick_is_newest_by_publish_time() {
        // several v0.3.6-<sha7> prereleases: the newest published_at wins even when its id is lower
        let mut older = release("v0.3.6-aaaaaaa", true, vec![]);
        older.id = 12;
        older.published_at = "2026-12-01T00:00:00Z".into();
        let mut mid = release("v0.3.6-bbbbbbb", true, vec![]);
        mid.id = 20;
        mid.published_at = "2026-12-10T00:00:00Z".into();
        let mut newest = release("v0.3.6-ccfe35d", true, vec![]);
        newest.id = 7;
        newest.published_at = "2026-12-18T00:00:00Z".into();
        let mut draft = release("v0.3.6-ddddddd", true, vec![]);
        draft.draft = true;
        draft.published_at = "2026-12-19T00:00:00Z".into();
        let mut stable = release("v0.4.0", false, vec![]);
        stable.id = 30;
        stable.published_at = "2026-12-20T00:00:00Z".into();
        let rs = vec![older, mid, draft, newest, stable];
        assert_eq!(prerelease_candidate(&rs).unwrap().tag, "v0.3.6-ccfe35d");
        // a newer stable release is offered on the stable channel only, never on the prerelease channel
        assert_eq!(stable_candidate(&rs, "0.3.6").unwrap().tag, "v0.4.0");
        // and a `-rc` tag is never stable, even with prerelease false
        assert!(stable_candidate(&[release("v0.4.0-rc1", false, vec![])], "0.3.6").is_none());
    }

    const TEST_SHA: &str = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";

    fn test_key() -> (ring::signature::Ed25519KeyPair, [u8; 32]) {
        use ring::signature::KeyPair as _;
        let pkcs8 = ring::signature::Ed25519KeyPair::generate_pkcs8(&ring::rand::SystemRandom::new()).unwrap();
        let pair = ring::signature::Ed25519KeyPair::from_pkcs8(pkcs8.as_ref()).unwrap();
        let mut key = [0u8; 32];
        key.copy_from_slice(pair.public_key().as_ref());
        (pair, key)
    }

    fn sign_b64(pair: &ring::signature::Ed25519KeyPair, bytes: &[u8]) -> String {
        use base64::Engine as _;
        base64::engine::general_purpose::STANDARD.encode(pair.sign(bytes).as_ref())
    }

    fn stable_manifest(version: &str, channel: &str, commit_time: Option<u64>) -> String {
        let ct = commit_time.map(|t| format!(r#""commit_time":{},"#, t)).unwrap_or_default();
        format!(
            r#"{{"version":"{}","channel":"{}","commit":"a1b2c3d4e5f60718293a4b5c6d7e8f9012345678",
                "published":"2026-12-17T12:00:00Z",{}"assets":{{"linux-x86_64-appimage":{{"name":"Afterglow-{}-x86_64.AppImage","sha256":"{}"}},
                            "windows-x86_64":{{"name":"afterglow-{}-windows-x86_64.zip","sha256":"{}"}}}}}}"#,
            version, channel, ct, version, TEST_SHA, version, TEST_SHA
        )
    }

    fn signed_release(tag: &str, with_sig: bool) -> Release {
        let mut assets = vec![
            asset(MANIFEST_ASSET, "https://x/m.json"),
            asset("Afterglow-0.3.7-x86_64.AppImage", "https://x/app"),
        ];
        if with_sig {
            assets.push(asset(MANIFEST_SIG, "https://x/m.sig"));
        }
        release(tag, false, assets)
    }

    #[test]
    fn signed_manifest_is_accepted() {
        let (pair, key) = test_key();
        let manifest = stable_manifest("0.3.7", "stable", Some(1_767_225_600));
        let sig = sign_b64(&pair, manifest.as_bytes());
        let r = signed_release("v0.3.7", true);
        let mut fetch = |u: &str| match u {
            "https://x/m.json" => Ok(manifest.clone()),
            "https://x/m.sig" => Ok(sig.clone()),
            other => Err(format!("unexpected fetch {}", other)),
        };
        let got = resolve_asset_with(&[key], &r, ASSET_KEY_LINUX, Channel::Stable, &mut fetch).unwrap();
        assert_eq!(got.version, "0.3.7");
        assert_eq!(got.asset_name, "Afterglow-0.3.7-x86_64.AppImage");
        assert_eq!(got.sha256, TEST_SHA);
        assert_eq!(got.commit, "a1b2c3d4e5f60718293a4b5c6d7e8f9012345678");
        assert_eq!(got.commit_time, 1_767_225_600);

        // an unknown platform key is refused
        let mut fetch = |u: &str| if u == "https://x/m.json" { Ok(manifest.clone()) } else { Ok(sig.clone()) };
        assert!(resolve_asset_with(&[key], &r, "macos-arm64", Channel::Stable, &mut fetch).is_err());
    }

    #[test]
    fn unsigned_or_badly_signed_manifest_is_refused() {
        let (pair, key) = test_key();
        let (_, other_key) = test_key();
        let manifest = stable_manifest("0.3.7", "stable", Some(1_767_225_600));
        let good_sig = sign_b64(&pair, manifest.as_bytes());

        // no .sig attachment at all
        let r = signed_release("v0.3.7", false);
        let mut fetch = |_: &str| Ok(manifest.clone());
        let e = resolve_asset_with(&[key], &r, ASSET_KEY_LINUX, Channel::Stable, &mut fetch).unwrap_err();
        assert!(e.contains(MANIFEST_SIG), "{}", e);

        // no manifest: a .sha256 sidecar alone is not enough any more
        let r = release(
            "v0.3.7",
            false,
            vec![
                asset("Afterglow-0.3.7-x86_64.AppImage", "https://x/app"),
                asset("Afterglow-0.3.7-x86_64.AppImage.sha256", "https://x/app.sha256"),
            ],
        );
        let mut fetch = |_: &str| Err("no fetch expected".to_string());
        let e = resolve_asset_with(&[key], &r, ASSET_KEY_LINUX, Channel::Stable, &mut fetch).unwrap_err();
        assert!(e.contains(MANIFEST_ASSET), "{}", e);

        // a signature over different bytes
        let r = signed_release("v0.3.7", true);
        let bad_sig = sign_b64(&pair, b"some other manifest");
        let mut fetch = |u: &str| if u == "https://x/m.json" { Ok(manifest.clone()) } else { Ok(bad_sig.clone()) };
        assert!(resolve_asset_with(&[key], &r, ASSET_KEY_LINUX, Channel::Stable, &mut fetch).is_err());

        // the manifest changed after it was signed
        let tampered = manifest.replace("0.3.7", "0.3.8");
        let mut fetch = |u: &str| if u == "https://x/m.json" { Ok(tampered.clone()) } else { Ok(good_sig.clone()) };
        assert!(resolve_asset_with(&[key], &r, ASSET_KEY_LINUX, Channel::Stable, &mut fetch).is_err());

        // a signature that verifies under a different key
        let mut fetch = |u: &str| if u == "https://x/m.json" { Ok(manifest.clone()) } else { Ok(good_sig.clone()) };
        let e = resolve_asset_with(&[other_key], &r, ASSET_KEY_LINUX, Channel::Stable, &mut fetch).unwrap_err();
        assert!(e.contains("signature"), "{}", e);
    }

    #[test]
    fn manifest_channel_and_stable_tag_are_bound() {
        let (pair, key) = test_key();
        let r = signed_release("v0.3.7", true);

        // channel mismatch: a stable check refuses a prerelease manifest even though it is signed
        let pre = stable_manifest("0.3.7", "prerelease", Some(1_767_225_600));
        let sig = sign_b64(&pair, pre.as_bytes());
        let mut fetch = |u: &str| if u == "https://x/m.json" { Ok(pre.clone()) } else { Ok(sig.clone()) };
        let e = resolve_asset_with(&[key], &r, ASSET_KEY_LINUX, Channel::Stable, &mut fetch).unwrap_err();
        assert!(e.contains("channel"), "{}", e);

        // stable version that does not match the release tag
        let wrong = stable_manifest("0.3.8", "stable", Some(1_767_225_600));
        let sig = sign_b64(&pair, wrong.as_bytes());
        let mut fetch = |u: &str| if u == "https://x/m.json" { Ok(wrong.clone()) } else { Ok(sig.clone()) };
        let e = resolve_asset_with(&[key], &r, ASSET_KEY_LINUX, Channel::Stable, &mut fetch).unwrap_err();
        assert!(e.contains("does not match release tag"), "{}", e);
    }

    #[test]
    fn manifest_requires_positive_commit_time() {
        let ok = stable_manifest("0.3.7", "stable", Some(1_767_225_600));
        assert_eq!(parse_manifest(&ok).unwrap().commit_time, 1_767_225_600);
        assert!(parse_manifest(&stable_manifest("0.3.7", "stable", None)).is_err());
        for bad in ["0", "-1", "1.5", "\"1767225600\""] {
            let t = ok.replace("\"commit_time\":1767225600", &format!("\"commit_time\":{}", bad));
            assert!(parse_manifest(&t).is_err(), "{}", bad);
        }
        // bad manifest sha is still refused
        let bad_sha = ok.replace(TEST_SHA, "xyzxyz");
        let (pair, key) = test_key();
        let sig = sign_b64(&pair, bad_sha.as_bytes());
        let mut fetch = |u: &str| if u == "https://x/m.json" { Ok(bad_sha.clone()) } else { Ok(sig.clone()) };
        assert!(resolve_asset_with(&[key], &signed_release("v0.3.7", true), ASSET_KEY_LINUX, Channel::Stable, &mut fetch).is_err());
        // manifest naming an asset the release does not have is refused
        let missing = stable_manifest("0.3.7", "stable", Some(1_767_225_600)).replace("Afterglow-0.3.7-x86_64.AppImage", "missing.AppImage");
        let sig = sign_b64(&pair, missing.as_bytes());
        let mut fetch = |u: &str| if u == "https://x/m.json" { Ok(missing.clone()) } else { Ok(sig.clone()) };
        assert!(resolve_asset_with(&[key], &signed_release("v0.3.7", true), ASSET_KEY_LINUX, Channel::Stable, &mut fetch).is_err());
        assert_eq!(normalize_sha256(&TEST_SHA.to_uppercase()), Some(TEST_SHA.to_string()));
    }

    fn prerelease_manifest(commit: &str, commit_time: u64) -> String {
        format!(
            r#"{{"version":"0.3.6-ccfe35d","channel":"prerelease","commit":"{}","published":"2026-12-17T12:00:00Z","commit_time":{},
                "assets":{{"linux-x86_64-appimage":{{"name":"afterglow-0.3.6-ccfe35d-linux-x86_64.AppImage","sha256":"{}"}},
                            "windows-x86_64":{{"name":"afterglow-0.3.6-ccfe35d-windows-x86_64.zip","sha256":"{}"}}}}}}"#,
            commit, commit_time, TEST_SHA, TEST_SHA
        )
    }

    fn prerelease_check(
        pair: &ring::signature::Ed25519KeyPair,
        key: [u8; 32],
        commit: &str,
        commit_time: u64,
        own_sha: &str,
        own_time: Option<u64>,
    ) -> CheckOutcome {
        let manifest = prerelease_manifest(commit, commit_time);
        let sig = sign_b64(pair, manifest.as_bytes());
        let listener = TcpListener::bind("127.0.0.1:0").unwrap();
        let port = listener.local_addr().unwrap().port();
        let rel_json = format!(
            r#"[{{"id":9,"tag_name":"v0.3.6-ccfe35d","draft":false,"prerelease":true,"published_at":"2026-12-17T12:00:00Z","body":"","assets":[
                {{"name":"afterglow-manifest.json","browser_download_url":"http://127.0.0.1:{port}/m","size":10}},
                {{"name":"afterglow-manifest.json.sig","browser_download_url":"http://127.0.0.1:{port}/m.sig","size":10}},
                {{"name":"afterglow-0.3.6-ccfe35d-linux-x86_64.AppImage","browser_download_url":"http://127.0.0.1:{port}/app","size":10}},
                {{"name":"afterglow-0.3.6-ccfe35d-windows-x86_64.zip","browser_download_url":"http://127.0.0.1:{port}/win","size":10}}]}}]"#
        );
        spawn_server(
            listener,
            vec![
                ("/releases?per_page=50&limit=50".into(), rel_json.into_bytes()),
                ("/m".into(), manifest.into_bytes()),
                ("/m.sig".into(), sig.into_bytes()),
            ],
            3,
        );
        let base = format!("http://127.0.0.1:{port}/releases");
        check_build(&[key], &base, Channel::Prerelease, own_sha, own_time).unwrap()
    }

    #[test]
    fn prerelease_freshness_compares_commit_time() {
        let (pair, key) = test_key();
        let own_sha = "1111111111111111111111111111111111111111";
        let other_sha = "2222222222222222222222222222222222222222";
        // same commit as this build: up to date, including a dirty build of the published commit
        assert!(matches!(
            prerelease_check(&pair, key, own_sha, 1_000, own_sha, Some(1_000)),
            CheckOutcome::UpToDate { .. }
        ));
        let dirty_own = format!("{}-dirty", own_sha);
        assert!(matches!(
            prerelease_check(&pair, key, own_sha, 1_000, &dirty_own, Some(1_000)),
            CheckOutcome::UpToDate { .. }
        ));
        // an older prerelease must not replace a newer build
        match prerelease_check(&pair, key, other_sha, 999, own_sha, Some(1_000)) {
            CheckOutcome::UpToDate { detail, .. } => assert!(detail.contains("not newer"), "{}", detail),
            other => panic!("expected UpToDate at 999, got {:?}", other),
        }
        // a different commit with the same commit time is still offered
        assert!(matches!(
            prerelease_check(&pair, key, other_sha, 1_000, own_sha, Some(1_000)),
            CheckOutcome::Available(_)
        ));
        // a newer prerelease is offered, versioned from the manifest (not the old literal "prerelease")
        match prerelease_check(&pair, key, other_sha, 1_001, own_sha, Some(1_000)) {
            CheckOutcome::Available(plan) => {
                assert_eq!(plan.version, "0.3.6-ccfe35d");
                assert_eq!(plan.tag, "v0.3.6-ccfe35d");
                assert!(plan.asset_name.starts_with("afterglow-0.3.6-ccfe35d-"), "{}", plan.asset_name);
            }
            other => panic!("expected Available, got {:?}", other),
        }
        // unknown own time (Nix or no-.git AppImage) refuses a different commit
        match prerelease_check(&pair, key, other_sha, 999, own_sha, None) {
            CheckOutcome::Unavailable { reason, .. } => {
                assert_eq!(reason, "this build has no commit time to compare the prerelease with")
            }
            other => panic!("expected Unavailable, got {:?}", other),
        }
        // same commit with unknown own time is still up to date
        assert!(matches!(
            prerelease_check(&pair, key, own_sha, 1_000, own_sha, None),
            CheckOutcome::UpToDate { .. }
        ));
    }

    // --- tiny zip builder for tests (stored + deflate) ---
    fn crc32(b: &[u8]) -> u32 {
        let mut h = crc32fast::Hasher::new();
        h.update(b);
        h.finalize()
    }

    fn deflate(b: &[u8]) -> Vec<u8> {
        let mut enc = flate2::write::DeflateEncoder::new(Vec::new(), flate2::Compression::default());
        enc.write_all(b).unwrap();
        enc.finish().unwrap()
    }

    fn make_zip(entries: &[(&str, &[u8], bool)]) -> Vec<u8> {
        // (name, data, deflate?)
        let mut out = Vec::new();
        let mut central = Vec::new();
        for (name, data, use_deflate) in entries {
            let off = out.len() as u32;
            let (method, cdata) = if *use_deflate {
                (8u16, deflate(data))
            } else {
                (0u16, data.to_vec())
            };
            let crc = crc32(data);
            let nlen = name.len() as u16;
            out.extend_from_slice(&0x0403_4b50u32.to_le_bytes());
            out.extend_from_slice(&20u16.to_le_bytes());
            out.extend_from_slice(&0u16.to_le_bytes());
            out.extend_from_slice(&method.to_le_bytes());
            out.extend_from_slice(&0u16.to_le_bytes());
            out.extend_from_slice(&0u16.to_le_bytes());
            out.extend_from_slice(&crc.to_le_bytes());
            out.extend_from_slice(&(cdata.len() as u32).to_le_bytes());
            out.extend_from_slice(&(data.len() as u32).to_le_bytes());
            out.extend_from_slice(&nlen.to_le_bytes());
            out.extend_from_slice(&0u16.to_le_bytes());
            out.extend_from_slice(name.as_bytes());
            out.extend_from_slice(&cdata);
            // central header
            central.extend_from_slice(&0x0201_4b50u32.to_le_bytes());
            central.extend_from_slice(&20u16.to_le_bytes());
            central.extend_from_slice(&20u16.to_le_bytes());
            central.extend_from_slice(&0u16.to_le_bytes());
            central.extend_from_slice(&method.to_le_bytes());
            central.extend_from_slice(&0u16.to_le_bytes());
            central.extend_from_slice(&0u16.to_le_bytes());
            central.extend_from_slice(&crc.to_le_bytes());
            central.extend_from_slice(&(cdata.len() as u32).to_le_bytes());
            central.extend_from_slice(&(data.len() as u32).to_le_bytes());
            central.extend_from_slice(&nlen.to_le_bytes());
            central.extend_from_slice(&0u16.to_le_bytes());
            central.extend_from_slice(&0u16.to_le_bytes());
            central.extend_from_slice(&0u16.to_le_bytes());
            central.extend_from_slice(&0u16.to_le_bytes());
            central.extend_from_slice(&0u32.to_le_bytes());
            central.extend_from_slice(&off.to_le_bytes());
            central.extend_from_slice(name.as_bytes());
        }
        let cd_off = out.len() as u32;
        let cd_size = central.len() as u32;
        out.extend_from_slice(&central);
        out.extend_from_slice(&0x0605_4b50u32.to_le_bytes());
        out.extend_from_slice(&0u16.to_le_bytes());
        out.extend_from_slice(&0u16.to_le_bytes());
        out.extend_from_slice(&(entries.len() as u16).to_le_bytes());
        out.extend_from_slice(&(entries.len() as u16).to_le_bytes());
        out.extend_from_slice(&cd_size.to_le_bytes());
        out.extend_from_slice(&cd_off.to_le_bytes());
        out.extend_from_slice(&0u16.to_le_bytes());
        out
    }

    #[test]
    fn zip_stored_and_deflate_extract_ok() {
        let keep = crate::util::TestDir::new("updater_zip_ok");
        let zip = keep.path().join("u.zip");
        let dest = keep.path().join("payload");
        let bytes = make_zip(&[
            ("afterglow.exe", b"launcher exe body", false),
            ("converter/manifest.json", b"converter body ".repeat(50).as_slice(), true),
            ("afterglow_vk.dll", b"dll", false),
        ]);
        fs::write(&zip, &bytes).unwrap();
        let names = extract_zip_safe(&zip, &dest).unwrap();
        assert_eq!(names.len(), 3);
        assert_eq!(fs::read(dest.join("afterglow.exe")).unwrap(), b"launcher exe body");
        assert_eq!(fs::read(dest.join("converter/manifest.json")).unwrap(), b"converter body ".repeat(50).as_slice());
        assert_eq!(fs::read(dest.join("afterglow_vk.dll")).unwrap(), b"dll");
    }

    #[test]
    fn zip_rejects_traversal_and_protected_dirs() {
        for bad in [
            "../evil.txt",
            "a/../../evil.txt",
            "/abs.txt",
            "C:drive.txt",
            "game/sa/image.bin",
            "user/save.dat",
            "config/launcher_env.txt",
            "logs/game.log",
            "GAME/x",
            "a\\b.txt",
            "a//b.txt",
        ] {
            assert!(safe_zip_path(bad).is_err(), "{} should be rejected", bad);
        }
        assert!(safe_zip_path("converter/manifest.json").is_ok());
        assert!(safe_zip_path("game").is_err());
        assert!(safe_zip_path("gamer/x").is_ok());

        let keep = crate::util::TestDir::new("updater_zip_bad");
        let bytes = make_zip(&[("game/save.bin", b"nope", false)]);
        let e = extract_zip_bytes(&bytes, &keep.path().join("payload")).unwrap_err();
        assert!(e.contains("protected"), "{}", e);
        assert!(!keep.path().join("payload").join("game").exists());
        let bytes = make_zip(&[("../escape.txt", b"nope", false)]);
        assert!(extract_zip_bytes(&bytes, &keep.path().join("payload2")).is_err());
    }

    #[test]
    fn zip_rejects_bad_crc_and_unsupported_method() {
        let keep = crate::util::TestDir::new("updater_zip_crc");
        let mut bytes = make_zip(&[("a.exe", b"hello world", false)]);
        let (_, _, cd_off) = find_eocd(&bytes).unwrap();
        bytes[cd_off + 16] ^= 0xff; // central directory CRC (the one extraction verifies)
        let e = extract_zip_bytes(&bytes, &keep.path().join("p")).unwrap_err();
        assert!(e.contains("CRC"), "{}", e);
        assert!(!keep.path().join("p").join("a.exe").exists());
        // unsupported method in central dir (offset: cd_off + 10)
        let mut bytes = make_zip(&[("a.exe", b"hello", false)]);
        let (_, _, cd_off) = find_eocd(&bytes).unwrap();
        bytes[cd_off + 10] = 12; // (bzip2 method in the central directory)
        let e = extract_zip_bytes(&bytes, &keep.path().join("q")).unwrap_err();
        assert!(e.contains("unsupported method"), "{}", e);
    }

    #[test]
    fn apply_script_text_and_staging() {
        let script = apply_script_text("0.3.7", 4242);
        assert!(script.contains("$parentPid = 4242"), "{}", script);
        assert!(script.contains("0.3.7\\payload"), "{}", script);
        assert!(script.contains("afterglow.exe"), "{}", script);
        assert!(script.contains("applied"), "{}", script);
        assert!(script.contains("error.txt"), "{}", script);
        assert!(script.contains("Get-Process -Name 'afterglow'"), "{}", script);
        assert!(!script.contains("agconvert"), "{}", script);
        assert!(!script.contains("afterglow-launcher"), "{}", script);
        assert!(
            script.contains("if ($parent -or $busy) { throw 'timed out waiting for launcher or game to exit' }"),
            "{}",
            script
        );
        // the backup removal must come after Start-Process succeeds, not before it
        let start_at = script.find("Start-Process").unwrap();
        let backup_rm = script
            .match_indices("Remove-Item -LiteralPath $backup")
            .map(|(i, _)| i)
            .max()
            .unwrap();
        assert!(backup_rm > start_at, "backup is removed before relaunch starts");
        assert!(script.contains("\r\n"));
        assert!(script_version("../x").is_err());
        assert!(script_version("0.3.7-rc1").is_ok());

        let keep = crate::util::TestDir::new("updater_stage");
        let bundle = keep.path().join("bundle");
        fs::create_dir_all(&bundle).unwrap();
        let zip = keep.path().join("u.zip");
        let bytes = make_zip(&[("afterglow.exe", b"new exe", false), ("afterglow_vk.dll", b"new dll", false)]);
        fs::write(&zip, &bytes).unwrap();
        let s = stage_windows_update(&bundle, "0.3.7", &zip, 99).unwrap();
        assert_eq!(s, bundle.join("_update").join("apply.ps1"));
        assert!(s.is_file());
        assert_eq!(fs::read(bundle.join("_update/0.3.7/payload/afterglow.exe")).unwrap(), b"new exe");
        // protected zip is refused at staging and writes no payload file
        let bad = keep.path().join("bad.zip");
        fs::write(&bad, make_zip(&[("user/launcher_env.txt", b"x", false)])).unwrap();
        assert!(stage_windows_update(&bundle, "0.3.8", &bad, 99).is_err());
        assert!(!bundle.join("_update/0.3.8/payload/user").exists());
    }

    #[test]
    fn cleanup_applied_removes_only_update_files() {
        let keep = crate::util::TestDir::new("updater_cleanup");
        let bundle = keep.path().join("bundle");
        let upd = bundle.join("_update");
        fs::create_dir_all(upd.join("0.3.7/payload")).unwrap();
        fs::create_dir_all(upd.join("backup")).unwrap();
        fs::create_dir_all(bundle.join("game/sa")).unwrap();
        fs::create_dir_all(bundle.join("user")).unwrap();
        fs::write(upd.join("applied"), "0.3.7").unwrap();
        fs::write(upd.join("apply.ps1"), "x").unwrap();
        fs::write(upd.join("error.txt"), "e").unwrap();
        fs::write(upd.join("0.3.7/payload/a.txt"), "a").unwrap();
        fs::write(upd.join("backup/old.txt"), "o").unwrap();
        fs::write(bundle.join("game/sa/image.bin"), "save").unwrap();
        fs::write(bundle.join("user/keep.txt"), "keep").unwrap();
        assert!(!cleanup_applied(&keep.path().join("nowhere")));
        assert!(cleanup_applied(&bundle));
        assert!(!upd.join("applied").exists());
        assert!(!upd.join("apply.ps1").exists());
        assert!(!upd.join("error.txt").exists());
        assert!(!upd.join("backup").exists());
        assert!(!upd.join("0.3.7/payload").exists());
        assert!(bundle.join("game/sa/image.bin").is_file());
        assert!(bundle.join("user/keep.txt").is_file());
        assert!(!cleanup_applied(&bundle));
    }

    #[test]
    fn detect_target_linux_dev_and_store_are_readonly() {
        std::env::remove_var("APPIMAGE");
        let keep = crate::util::TestDir::new("updater_target");
        let dev = keep.path().join("target/debug");
        fs::create_dir_all(&dev).unwrap();
        if cfg!(windows) {
            // on Windows the marker check wins; on linux the dev-target rule
        } else {
            match detect_target(&dev) {
                TargetKind::ReadOnly { reason } => assert!(reason.contains("development"), "{}", reason),
                other => panic!("expected ReadOnly, got {:?}", other),
            }
            match detect_target(Path::new("/nix/store/abc/bin")) {
                TargetKind::ReadOnly { reason } => assert!(reason.contains("nix"), "{}", reason),
                other => panic!("expected ReadOnly, got {:?}", other),
            }
            // a bundle without $APPIMAGE is read-only on linux
            let b = keep.path().join("bundle");
            fs::create_dir_all(&b).unwrap();
            fs::write(b.join("afterglow.exe"), "x").unwrap();
            assert!(matches!(detect_target(&b), TargetKind::ReadOnly { .. }));
        }
    }

    // --- loopback HTTP server (127.0.0.1 only; offline) ---
    fn serve(routes: Vec<(String, Vec<u8>)>, requests: usize) -> u16 {
        let listener = TcpListener::bind("127.0.0.1:0").unwrap();
        let port = listener.local_addr().unwrap().port();
        spawn_server(listener, routes, requests);
        port
    }

    fn spawn_server(listener: TcpListener, routes: Vec<(String, Vec<u8>)>, requests: usize) {
        std::thread::spawn(move || {
            for _ in 0..requests {
                let Ok((mut sock, _)) = listener.accept() else { break };
                let mut buf = [0u8; 4096];
                let n = sock.read(&mut buf).unwrap_or(0);
                let req = String::from_utf8_lossy(&buf[..n]);
                let path = req.split_whitespace().nth(1).unwrap_or("/").to_string();
                let (status, body) = match routes.iter().find(|(p, _)| *p == path) {
                    Some((_, b)) => ("200 OK", b.clone()),
                    None => ("404 Not Found", b"not found".to_vec()),
                };
                let head = format!(
                    "HTTP/1.1 {}\r\nContent-Length: {}\r\nConnection: close\r\n\r\n",
                    status,
                    body.len()
                );
                let _ = sock.write_all(head.as_bytes());
                let _ = sock.write_all(&body);
            }
        });
    }

    #[test]
    fn download_verified_loopback() {
        let payload_vec = b"ELF fake appimage update payload".repeat(200);
        let payload: &[u8] = payload_vec.as_slice();
        let sha = sha_of(payload);
        let port = serve(vec![("/app.AppImage".into(), payload.to_vec())], 2);
        let keep = crate::util::TestDir::new("updater_dl");
        let part = keep.path().join(".app.part");
        // mismatch removes the part file
        let bogus = "ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff";
        let e = download_verified(&format!("http://127.0.0.1:{}/app.AppImage", port), bogus, &part).unwrap_err();
        assert!(e.contains("mismatch"), "{}", e);
        assert!(!part.exists());
        // match writes the verified download to the part path
        let n = download_verified(&format!("http://127.0.0.1:{}/app.AppImage", port), &sha, &part).unwrap();
        assert_eq!(n as usize, payload.len());
        assert_eq!(fs::read(&part).unwrap(), payload);
    }

    #[cfg(unix)]
    #[test]
    fn install_appimage_swap_loopback() {
        let payload_vec = b"ELF fake appimage update payload".repeat(200);
        let payload: &[u8] = payload_vec.as_slice();
        let sha = sha_of(payload);
        let port = serve(vec![("/app.AppImage".into(), payload.to_vec())], 1);
        let keep = crate::util::TestDir::new("updater_swap");
        // verified download + AppImage atomic replace (same filesystem)
        let target = keep.path().join("Afterglow.AppImage");
        fs::write(&target, b"old").unwrap();
        let n = install_appimage(&format!("http://127.0.0.1:{}/app.AppImage", port), &sha, &target).unwrap();
        assert_eq!(n as usize, payload.len());
        assert_eq!(fs::read(&target).unwrap(), payload);
        assert!(!keep.path().join(".Afterglow.AppImage.part").exists());
        use std::os::unix::fs::PermissionsExt;
        assert_eq!(fs::metadata(&target).unwrap().permissions().mode() & 0o777, 0o755);
    }

    #[test]
    fn check_loopback_stable_available_and_up_to_date() {
        let (pair, key) = test_key();
        let sha = TEST_SHA;
        let manifest = stable_manifest("0.3.7", "stable", Some(1_767_225_600));
        let sig = sign_b64(&pair, manifest.as_bytes());
        let rel_json = r#"[{"id":7,"tag_name":"v0.3.7","draft":false,"prerelease":false,"published_at":"2026-12-17T12:00:00Z",
            "body":"notes here",
            "assets":[{"name":"afterglow-manifest.json","browser_download_url":"/manifest","size":100},
                       {"name":"afterglow-manifest.json.sig","browser_download_url":"/manifest.sig","size":100},
                       {"name":"Afterglow-0.3.7-x86_64.AppImage","browser_download_url":"/app.AppImage","size":10},
                       {"name":"afterglow-0.3.7-windows-x86_64.zip","browser_download_url":"/win.zip","size":10}]}]"#;
        let listener = TcpListener::bind("127.0.0.1:0").unwrap();
        let port = listener.local_addr().unwrap().port();
        let rel_json = rel_json.replace("\"/manifest\"", &format!("\"http://127.0.0.1:{}/manifest\"", port));
        let rel_json = rel_json.replace("\"/manifest.sig\"", &format!("\"http://127.0.0.1:{}/manifest.sig\"", port));
        let rel_json = rel_json.replace("\"/app.AppImage\"", &format!("\"http://127.0.0.1:{}/app.AppImage\"", port));
        let rel_json = rel_json.replace("\"/win.zip\"", &format!("\"http://127.0.0.1:{}/win.zip\"", port));
        spawn_server(
            listener,
            vec![
                ("/releases?per_page=50&limit=50".into(), rel_json.as_bytes().to_vec()),
                ("/manifest".into(), manifest.as_bytes().to_vec()),
                ("/manifest.sig".into(), sig.as_bytes().to_vec()),
            ],
            3,
        );
        let base = format!("http://127.0.0.1:{}/releases", port);
        let out = check_with(&[key], &base, Channel::Stable).unwrap();
        match out {
            CheckOutcome::Available(plan) => {
                assert_eq!(plan.version, "0.3.7");
                assert_eq!(plan.tag, "v0.3.7");
                assert_eq!(plan.sha256, sha);
                assert_eq!(plan.notes, "notes here");
                // platform key is either of the two the mock manifest holds
                assert!(plan.asset_name.contains("0.3.7"));
            }
            other => panic!("expected Available, got {:?}", other),
        }
    }

    #[test]
    fn require_rustls_provider_installs_once() {
        ensure_crypto_provider();
        ensure_crypto_provider();
        // a second check must not panic (AlreadySet ignored)
        let port = serve(vec![("/releases?per_page=50&limit=50".into(), b"[]".to_vec())], 1);
        let base = format!("http://127.0.0.1:{}/releases", port);
        let out = check(&base, Channel::Stable).unwrap();
        assert!(matches!(out, CheckOutcome::UpToDate { .. }));
    }

    #[test]
    fn pending_update_error_surfaces_only_without_applied_marker() {
        let keep = crate::util::TestDir::new("updater_err");
        let bundle = keep.path().join("bundle");
        let upd = bundle.join("_update");
        fs::create_dir_all(upd.join("0.3.7/payload/game")).unwrap();
        fs::create_dir_all(bundle.join("game/sa")).unwrap();
        fs::write(upd.join("0.3.7/payload/game/a.txt"), "a").unwrap();
        fs::write(bundle.join("game/sa/image.bin"), "save").unwrap();
        assert!(pending_update_error(&bundle).is_none());
        fs::write(upd.join("error.txt"), "payload is missing\r\n").unwrap();
        let msg = pending_update_error(&bundle).expect("error must be surfaced");
        assert!(msg.contains("Windows update failed"), "{}", msg);
        assert!(msg.contains("payload is missing"), "{}", msg);
        assert!(!upd.join("error.txt").exists(), "the warning is shown once");
        assert!(!upd.join("0.3.7/payload").exists(), "the staged payload is gone");
        assert!(bundle.join("game/sa/image.bin").is_file());
        assert!(pending_update_error(&bundle).is_none(), "a second start is quiet");
        fs::write(upd.join("error.txt"), "e").unwrap();
        fs::write(upd.join("applied"), "0.3.7").unwrap();
        assert!(pending_update_error(&bundle).is_none(), "applied marker clears the warning");
    }

    #[test]
    fn update_config_defaults_off_and_reads_envfile() {
        let keep = crate::util::TestDir::new("updater_cfg");
        let mut l = crate::layout::Layout::default();
        l.env_file = keep.path().join("launcher_env.txt");
        std::env::remove_var("AG_AUTO_UPDATE");
        std::env::remove_var("AG_UPDATE_CHANNEL");
        std::env::remove_var("AG_UPDATE_URL");
        let c = config(&l);
        assert!(!c.auto_check, "AG_AUTO_UPDATE defaults off");
        assert_eq!(c.channel, default_channel());
        assert_eq!(c.feed, FEED_URL);
        assert!(!auto_check_enabled(&l));

        fs::write(
            &l.env_file,
            "AG_AUTO_UPDATE=1\r\nAG_UPDATE_CHANNEL=prerelease\r\nAG_UPDATE_URL=http://127.0.0.1:9/releases\r\n",
        )
        .unwrap();
        let c = config(&l);
        assert!(c.auto_check);
        assert_eq!(c.channel, Channel::Prerelease);
        assert_eq!(c.feed, "http://127.0.0.1:9/releases");
        assert!(auto_check_enabled(&l));

        fs::write(&l.env_file, "AG_AUTO_UPDATE=0\r\nAG_UPDATE_CHANNEL=stable\r\n").unwrap();
        assert!(!config(&l).auto_check);
        assert_eq!(config(&l).channel, Channel::Stable);

        fs::write(&l.env_file, "AG_AUTO_UPDATE=true\n").unwrap();
        assert!(config(&l).auto_check);
        // An empty AG_UPDATE_CHANNEL is no choice: the build's own channel applies.
        assert_eq!(config(&l).channel, default_channel());
    }

    #[test]
    fn channel_or_default_keeps_an_explicit_choice_over_the_build_channel() {
        assert_eq!(channel_or_default("", Channel::Prerelease), Channel::Prerelease);
        assert_eq!(channel_or_default("  ", Channel::Prerelease), Channel::Prerelease);
        assert_eq!(channel_or_default("", Channel::Stable), Channel::Stable);
        assert_eq!(channel_or_default("stable", Channel::Prerelease), Channel::Stable);
        assert_eq!(channel_or_default("prerelease", Channel::Stable), Channel::Prerelease);
        assert_eq!(channel_or_default(" Prerelease ", Channel::Stable), Channel::Prerelease);
    }

    #[test]
    fn under_store_matches_nix_store_only() {
        assert!(under_store(Path::new("/nix/store/abc/bin")));
        assert!(!under_store(Path::new("/tmp/x/bin")));
        assert!(!under_store(Path::new("/usr/bin")));
        assert!(!under_store(Path::new("/run/current-system/sw/bin")));
    }

    #[test]
    fn cli_check_at_store_path_returns_2() {
        assert_eq!(cli_check_at(Path::new("/nix/store/abc/bin")), 2);
    }
}
