//! (afterglow) Signed online plugin sync (`pc-online` channel): downloads and updates `dusk_plugin.dll` and its
//! companion `beta/` files directly from a dusk-server instance into `<game>/online` without needing the emulator
//! launcher.
//!
//! All three server endpoints are `POST` with `Content-Type: application/json`:
//! - `POST /checkin`         `{"pass": "<token>"}`
//! - `POST /update/manifest` `{"pass": "<token>", "channel": "<channel>"}`
//! - `POST /update/file`     `{"pass": "<token>", "channel": "<channel>", "path": "<rel>"}`
//!
//! Every channel manifest is verified with RSA-2048 PKCS#1 v1.5 SHA-256 over the `dusk-manifest-v1` canonical payload
//! (ASCII / ordinal byte order) before any file is downloaded or removed, and every downloaded file is verified by
//! exact byte length and SHA-256 before any of them is moved into place. No server address, pass, or signing key is hardcoded here.

use std::collections::{BTreeMap, BTreeSet};
use std::fs;
use std::io::{Read, Write};
use std::net::{Ipv4Addr, Ipv6Addr, SocketAddr, ToSocketAddrs};
use std::path::{Component, Path, PathBuf};
use std::sync::atomic::{AtomicU64, Ordering};
use std::time::Duration;

use base64::engine::general_purpose::STANDARD;
use base64::Engine as _;
use ring::signature::{UnparsedPublicKey, RSA_PKCS1_2048_8192_SHA256};
use sha2::{Digest, Sha256};
use ureq::config::Config;
use ureq::http::{Response, Uri};
use ureq::tls::{parse_pem, Certificate, PemItem, RootCerts, TlsConfig, TlsProvider};
use ureq::unversioned::resolver::{ResolvedSocketAddrs, Resolver};
use ureq::unversioned::transport::{DefaultConnector, NextTimeout};
use ureq::Body;

use crate::updater::{ensure_crypto_provider, normalize_sha256};

/// Default channel name for standalone PC port online files (`dusk_plugin.dll` + `beta/`).
pub const DEFAULT_CHANNEL: &str = "pc-online";
/// Default TLS SNI / HTTP `Host` name expected by dusk-server's frontdoor.
pub const DEFAULT_HOST_HEADER: &str = "beta.dusk-online.test";
/// Hard upper bound for a single downloaded channel file (128 MiB).
pub const MAX_FILE_BYTES: u64 = 128 * 1024 * 1024;
/// HTTPS port used when the server address names none.
const DEFAULT_PORT: u16 = 18443;
/// How much of a server's error text is repeated to the player.
const MAX_ERROR_BYTES: usize = 512;
/// OBJECT IDENTIFIER 1.2.840.113549.1.1.1 (rsaEncryption).
const OID_RSA_ENCRYPTION: &[u8] = &[0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x01];
/// Minimum RSA modulus length accepted for manifest verification (2048 bits = 256 bytes).
const MIN_RSA_MODULUS_BYTES: usize = 256;

/// Runtime configuration for syncing a signed online plugin channel.
#[derive(Clone, Debug)]
pub struct SyncConfig {
    /// Server endpoint: `host`, `host:port` or `[ipv6]:port`, reached over HTTPS with `host_header` as SNI (port 18443
    /// by default). `http://` is accepted only for 127.0.0.1, ::1 and localhost.
    pub server: String,
    /// TLS SNI and HTTP `Host` header (default: `beta.dusk-online.test`).
    pub host_header: String,
    /// Beta pass token (kept in memory only; never logged).
    pub pass: String,
    /// Channel name to sync (default: `pc-online`).
    pub channel: String,
    /// Optional custom CA certificates (a PEM bundle or one DER) for verifying the server's TLS certificate.
    pub ca_cert: Option<PathBuf>,
    /// RSA-2048 public key for verifying channel manifests (`.NET` `<RSAKeyValue>` XML, PEM `PUBLIC KEY`,
    /// or PEM `RSA PUBLIC KEY`).
    pub pubkey: String,
    /// Destination directory where channel files are installed (typically `<game>/online`).
    pub dest_dir: PathBuf,
    /// Network timeout per request.
    pub timeout: Duration,
    /// What `/checkin` says of this copy: its client and version, and the SHA-256 of its plugin (empty: left out).
    pub launcher: String,
    pub plugin: String,
}

impl Default for SyncConfig {
    fn default() -> Self {
        Self {
            server: String::new(),
            host_header: DEFAULT_HOST_HEADER.to_string(),
            pass: String::new(),
            channel: DEFAULT_CHANNEL.to_string(),
            ca_cert: None,
            pubkey: String::new(),
            dest_dir: PathBuf::new(),
            timeout: Duration::from_secs(30),
            launcher: String::new(),
            plugin: String::new(),
        }
    }
}

/// One file entry in a signed channel manifest.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ManifestEntry {
    pub sha256: String,
    pub size: u64,
}

/// Parsed response from `POST /update/manifest`.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ChannelManifest {
    pub version: u64,
    pub published: String,
    pub files: BTreeMap<String, ManifestEntry>,
    pub removed: Vec<String>,
    pub signature: String,
}

/// One relay offered by `POST /checkin`.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct RelayEntry {
    pub name: String,
    pub address: String,
    pub port: u16,
    pub server_id: String,
}

/// Parsed response from `POST /checkin`.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct CheckinInfo {
    pub name: String,
    pub console: String,
    pub hours: u64,
    /// The channels this pass may read; `None` when the server does not list them.
    pub channels: Option<Vec<String>>,
    /// Relays offered by the server (in preference order).
    pub relays: Vec<RelayEntry>,
    /// The version the server wants before it lets this copy play; empty = none.
    pub update_required: String,
}

/// Result of `POST /redeem` (first-time invite code redemption).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct RedeemResult {
    pub ok: bool,
    pub need_name: bool,
    pub pass: String,
    pub name: String,
    pub error: String,
}

/// Result of a combined sign-in + optional channel sync.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct SigninSyncOutcome {
    pub checkin: CheckinInfo,
    pub sync: Option<SyncReport>,
}

/// Summary of a completed `sync_channel` run (safe to log: contains no secrets).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct SyncReport {
    pub channel: String,
    pub version: u64,
    pub downloaded: Vec<String>,
    pub skipped: Vec<String>,
    pub removed: Vec<String>,
    pub checkin: Option<CheckinInfo>,
}

// ---------------------------------------------------------------- RSA-2048 public key parsing --------------------------------

/// Encode a big-endian unsigned integer as an ASN.1 DER `INTEGER` (stripping leading zero bytes and prepending
/// `0x00` if the high bit is set so it remains non-negative).
fn der_integer(raw: &[u8]) -> Result<Vec<u8>, String> {
    let start = raw.iter().position(|&b| b != 0).unwrap_or(raw.len());
    let slice = &raw[start..];
    if slice.is_empty() {
        return Err("RSA key component is zero".to_string());
    }
    let needs_pad = (slice[0] & 0x80) != 0;
    let content_len = slice.len() + usize::from(needs_pad);
    let mut out = Vec::with_capacity(1 + 5 + content_len);
    out.push(0x02);
    der_push_len(&mut out, content_len);
    if needs_pad {
        out.push(0x00);
    }
    out.extend_from_slice(slice);
    Ok(out)
}

fn der_push_len(out: &mut Vec<u8>, len: usize) {
    if len < 0x80 {
        out.push(len as u8);
    } else if len <= 0xff {
        out.push(0x81);
        out.push(len as u8);
    } else if len <= 0xffff {
        out.push(0x82);
        out.push((len >> 8) as u8);
        out.push((len & 0xff) as u8);
    } else {
        out.push(0x83);
        out.push((len >> 16) as u8);
        out.push(((len >> 8) & 0xff) as u8);
        out.push((len & 0xff) as u8);
    }
}

fn der_sequence(inner: &[u8]) -> Vec<u8> {
    let mut out = Vec::with_capacity(1 + 5 + inner.len());
    out.push(0x30);
    der_push_len(&mut out, inner.len());
    out.extend_from_slice(inner);
    out
}

/// Read a single ASN.1 DER TLV at `pos`, returning `(tag, value_slice, next_pos)`.
fn der_read_tlv(buf: &[u8], pos: usize) -> Result<(u8, &[u8], usize), String> {
    if pos + 2 > buf.len() {
        return Err("truncated DER structure".to_string());
    }
    let tag = buf[pos];
    let len_byte = buf[pos + 1];
    let (len, hdr_end) = if (len_byte & 0x80) == 0 {
        (len_byte as usize, pos + 2)
    } else {
        let count = (len_byte & 0x7f) as usize;
        if count == 0 || count > 4 || pos + 2 + count > buf.len() {
            return Err("invalid DER length".to_string());
        }
        let mut l: usize = 0;
        for &b in &buf[pos + 2..pos + 2 + count] {
            l = (l << 8) | (b as usize);
        }
        (l, pos + 2 + count)
    };
    let end = hdr_end
        .checked_add(len)
        .filter(|&end| end <= buf.len())
        .ok_or_else(|| "DER value exceeds buffer".to_string())?;
    Ok((tag, &buf[hdr_end..end], end))
}

/// Validate a PKCS#1 `RSAPublicKey` DER blob and enforce a >= 2048-bit modulus.
fn validate_pkcs1_rsa_der(der: &[u8]) -> Result<Vec<u8>, String> {
    let (tag, body, end) = der_read_tlv(der, 0)?;
    if tag != 0x30 || end != der.len() {
        return Err("RSA public key is not a DER SEQUENCE".to_string());
    }
    let (n_tag, n_val, pos) = der_read_tlv(body, 0)?;
    let (e_tag, e_val, pos) = der_read_tlv(body, pos)?;
    if n_tag != 0x02 || e_tag != 0x02 || pos != body.len() {
        return Err("RSA public key SEQUENCE does not contain (modulus, exponent)".to_string());
    }
    let n_trim = n_val.strip_prefix(&[0x00]).unwrap_or(n_val);
    if n_trim.len() < MIN_RSA_MODULUS_BYTES {
        return Err(format!(
            "RSA modulus is {} bytes ({} bits); at least 2048 bits is required",
            n_trim.len(),
            n_trim.len() * 8
        ));
    }
    if e_val.is_empty() {
        return Err("RSA exponent is empty".to_string());
    }
    Ok(der.to_vec())
}

/// Extract inner PKCS#1 `RSAPublicKey` DER from an X.509 `SubjectPublicKeyInfo` DER blob.
fn spki_to_pkcs1(spki: &[u8]) -> Result<Vec<u8>, String> {
    let (tag, body, end) = der_read_tlv(spki, 0)?;
    if tag != 0x30 || end != spki.len() {
        return Err("SPKI public key is not a DER SEQUENCE".to_string());
    }
    // AlgorithmIdentifier SEQUENCE, then BIT STRING containing the PKCS#1 RSAPublicKey.
    let (alg_tag, alg, pos) = der_read_tlv(body, 0)?;
    if alg_tag != 0x30 {
        return Err("SPKI missing AlgorithmIdentifier SEQUENCE".to_string());
    }
    let (oid_tag, oid, _) = der_read_tlv(alg, 0)?;
    if oid_tag != 0x06 || oid != OID_RSA_ENCRYPTION {
        return Err("SPKI public key algorithm is not rsaEncryption".to_string());
    }
    let (bs_tag, bs_val, end2) = der_read_tlv(body, pos)?;
    if bs_tag != 0x03 || end2 != body.len() || bs_val.is_empty() || bs_val[0] != 0x00 {
        return Err("SPKI missing valid BIT STRING".to_string());
    }
    validate_pkcs1_rsa_der(&bs_val[1..])
}

fn extract_xml_tag<'a>(xml: &'a str, tag: &str) -> Option<&'a str> {
    let open = format!("<{}>", tag);
    let close = format!("</{}>", tag);
    let start = xml.find(&open)? + open.len();
    let end = xml[start..].find(&close)? + start;
    Some(xml[start..end].trim())
}

fn decode_pem_block(text: &str, label: &str) -> Option<Result<Vec<u8>, String>> {
    let begin = format!("-----BEGIN {}-----", label);
    let end = format!("-----END {}-----", label);
    let start = text.find(&begin)? + begin.len();
    let stop = text[start..].find(&end)? + start;
    let body: String = text[start..stop].chars().filter(|c| !c.is_whitespace()).collect();
    Some(
        STANDARD
            .decode(body.as_bytes())
            .map_err(|e| format!("invalid base64 in PEM {}: {}", label, e)),
    )
}

/// Parse an RSA-2048+ public key from `.NET` `<RSAKeyValue>` XML (`manifest_public.xml`), PEM `PUBLIC KEY` (SPKI),
/// or PEM `RSA PUBLIC KEY` (PKCS#1), returning PKCS#1 `RSAPublicKey` DER bytes suitable for `ring`.
pub fn parse_rsa_public_key_der(text: &str) -> Result<Vec<u8>, String> {
    let trimmed = text.trim().trim_start_matches('\u{feff}');
    if trimmed.is_empty() {
        return Err("manifest public key is empty".to_string());
    }
    if trimmed.contains("<RSAKeyValue>") {
        let mod_b64 = extract_xml_tag(trimmed, "Modulus")
            .ok_or_else(|| "RSA XML public key is missing <Modulus>".to_string())?;
        let exp_b64 = extract_xml_tag(trimmed, "Exponent")
            .ok_or_else(|| "RSA XML public key is missing <Exponent>".to_string())?;
        let modulus = STANDARD
            .decode(mod_b64.chars().filter(|c| !c.is_whitespace()).collect::<String>().as_bytes())
            .map_err(|e| format!("RSA XML <Modulus> is not base64: {}", e))?;
        let exponent = STANDARD
            .decode(exp_b64.chars().filter(|c| !c.is_whitespace()).collect::<String>().as_bytes())
            .map_err(|e| format!("RSA XML <Exponent> is not base64: {}", e))?;
        let mut inner = der_integer(&modulus)?;
        inner.extend_from_slice(&der_integer(&exponent)?);
        return validate_pkcs1_rsa_der(&der_sequence(&inner));
    }
    if let Some(res) = decode_pem_block(trimmed, "RSA PUBLIC KEY") {
        return validate_pkcs1_rsa_der(&res?);
    }
    if let Some(res) = decode_pem_block(trimmed, "PUBLIC KEY") {
        return spki_to_pkcs1(&res?);
    }
    Err("unsupported manifest public key format (expected <RSAKeyValue> XML or PEM PUBLIC KEY)".to_string())
}

// ---------------------------------------------------------------- manifest & signature ---------------------------------------

/// Build the exact `dusk-manifest-v1` canonical UTF-8 payload signed by `dusk-server` (`sign_manifest.ps1` / `Updater.cs`).
/// `BTreeMap` iterates keys in Rust `str::cmp` (UTF-8 / ASCII byte order), matching C# `StringComparer.Ordinal`.
pub fn canonical_manifest_payload(
    channel: &str,
    files: &BTreeMap<String, ManifestEntry>,
    removed: &[String],
) -> String {
    let mut out = String::new();
    out.push_str("dusk-manifest-v1\n");
    out.push_str("kind:channel\n");
    out.push_str("channel:");
    out.push_str(channel);
    out.push('\n');
    for (rel, entry) in files {
        out.push_str("file:");
        out.push_str(rel);
        out.push(':');
        out.push_str(&entry.sha256.to_ascii_lowercase());
        out.push(':');
        out.push_str(&entry.size.to_string());
        out.push('\n');
    }
    let mut rem_sorted: Vec<&str> = removed.iter().map(|s| s.as_str()).collect();
    rem_sorted.sort_unstable();
    for rel in rem_sorted {
        out.push_str("removed:");
        out.push_str(rel);
        out.push('\n');
    }
    out
}

/// Verify a channel manifest's RSA-2048 PKCS#1 v1.5 SHA-256 signature against `rsa_pkcs1_der`.
pub fn verify_manifest_signature(
    rsa_pkcs1_der: &[u8],
    channel: &str,
    manifest: &ChannelManifest,
) -> Result<(), String> {
    let sig_b64 = manifest.signature.trim();
    if sig_b64.is_empty() {
        return Err("channel manifest signature is missing".to_string());
    }
    let sig = STANDARD
        .decode(sig_b64.as_bytes())
        .map_err(|e| format!("channel manifest signature is not base64: {}", e))?;
    let payload = canonical_manifest_payload(channel, &manifest.files, &manifest.removed);
    UnparsedPublicKey::new(&RSA_PKCS1_2048_8192_SHA256, rsa_pkcs1_der)
        .verify(payload.as_bytes(), &sig)
        .map_err(|_| "channel manifest signature verification failed".to_string())
}

/// Validate a manifest-supplied relative path so it can never escape `dest_dir`.
pub fn safe_rel_path(rel: &str) -> Result<PathBuf, String> {
    if rel.is_empty() || rel.len() > 260 {
        return Err(format!("invalid manifest path length: {:?}", rel));
    }
    if rel.contains(|c: char| c.is_control() || "\\<>:\"|?*".contains(c)) || rel.starts_with('/') {
        return Err(format!("unsafe manifest path: {:?}", rel));
    }
    let mut out = PathBuf::new();
    for part in rel.split('/') {
        // Windows drops a trailing dot or space, so such a name would be another entry's file ("." and ".." too).
        if part.is_empty() || part.ends_with(['.', ' ']) {
            return Err(format!("unsafe manifest path component in {:?}", rel));
        }
        out.push(part);
    }
    // Double-check using std::path::Path components.
    for comp in out.components() {
        if !matches!(comp, Component::Normal(_)) {
            return Err(format!("non-normal manifest path: {:?}", rel));
        }
    }
    if out.as_os_str().is_empty() {
        return Err("empty manifest path".to_string());
    }
    Ok(out)
}

/// Refuse a manifest that names one file twice, ignoring case as Windows does: installed and removed, two entries, or
/// a file that is also the folder of another.
fn reject_path_conflicts(files: &BTreeMap<String, ManifestEntry>, removed: &[String]) -> Result<(), String> {
    let mut seen = BTreeSet::new();
    for rel in files.keys() {
        if !seen.insert(rel.to_lowercase()) {
            return Err(format!("manifest lists {:?} twice with different case", rel));
        }
    }
    for rel in removed {
        if seen.contains(&rel.to_lowercase()) {
            return Err(format!("manifest lists {:?} as both a file and removed", rel));
        }
    }
    for rel in &seen {
        if rel.match_indices('/').any(|(i, _)| seen.contains(&rel[..i])) {
            return Err(format!("manifest uses a parent of {:?} as a file", rel));
        }
    }
    Ok(())
}

/// Parse JSON returned by `POST /update/manifest`.
pub fn parse_manifest_json(text: &str) -> Result<ChannelManifest, String> {
    let v: serde_json::Value =
        serde_json::from_str(text).map_err(|e| format!("manifest is not JSON: {}", e))?;
    let obj = v.as_object().ok_or_else(|| "manifest root is not a JSON object".to_string())?;
    if obj.get("ok").and_then(|b| b.as_bool()) == Some(false) {
        let err = obj.get("error").and_then(|s| s.as_str()).unwrap_or("server refused manifest");
        return Err(format!("manifest error: {}", clip(err)));
    }
    let version = obj.get("version").and_then(|n| n.as_u64()).unwrap_or(0);
    let published = obj
        .get("published")
        .and_then(|s| s.as_str())
        .unwrap_or("")
        .to_string();
    let signature = obj
        .get("signature")
        .and_then(|s| s.as_str())
        .unwrap_or("")
        .to_string();
    let files_obj = obj
        .get("files")
        .and_then(|f| f.as_object())
        .ok_or_else(|| "manifest is missing 'files' object".to_string())?;
    let mut files = BTreeMap::new();
    for (rel, meta) in files_obj {
        safe_rel_path(rel)?;
        let sha256 = meta
            .get("sha256")
            .and_then(|s| s.as_str())
            .ok_or_else(|| format!("manifest entry {:?} is missing sha256", rel))?;
        let sha256 = normalize_sha256(sha256)
            .ok_or_else(|| format!("manifest entry {:?} has invalid sha256", rel))?;
        let size = meta
            .get("size")
            .and_then(|n| n.as_u64())
            .ok_or_else(|| format!("manifest entry {:?} is missing size", rel))?;
        if size > MAX_FILE_BYTES {
            return Err(format!(
                "manifest entry {:?} size {} exceeds {} byte limit",
                rel, size, MAX_FILE_BYTES
            ));
        }
        files.insert(rel.clone(), ManifestEntry { sha256, size });
    }
    let mut removed = Vec::new();
    if let Some(arr) = obj.get("removed").and_then(|r| r.as_array()) {
        for item in arr {
            let rel = item
                .as_str()
                .ok_or_else(|| "manifest 'removed' contains non-string".to_string())?;
            safe_rel_path(rel)?;
            removed.push(rel.to_string());
        }
    }
    reject_path_conflicts(&files, &removed)?;
    Ok(ChannelManifest {
        version,
        published,
        files,
        removed,
        signature,
    })
}

/// Parse JSON returned by `POST /checkin`.
pub fn parse_checkin_json(text: &str) -> Result<CheckinInfo, String> {
    let v: serde_json::Value =
        serde_json::from_str(text).map_err(|e| format!("checkin response is not JSON: {}", e))?;
    let obj = v
        .as_object()
        .ok_or_else(|| "checkin response is not a JSON object".to_string())?;
    if obj.get("ok").and_then(|b| b.as_bool()) != Some(true) {
        let err = obj.get("error").and_then(|s| s.as_str()).unwrap_or("checkin refused");
        return Err(format!("checkin error: {}", clip(err)));
    }
    let name = obj.get("name").and_then(|s| s.as_str()).unwrap_or("").to_string();
    let console = obj.get("console").and_then(|s| s.as_str()).unwrap_or("").to_string();
    let hours = obj.get("hours").and_then(|n| n.as_u64()).unwrap_or(0);
    let channels = match obj.get("channels") {
        None => None,
        Some(list) => Some(
            list.as_array()
                .and_then(|arr| arr.iter().map(|x| x.as_str().map(str::to_string)).collect::<Option<Vec<String>>>())
                .ok_or_else(|| "checkin 'channels' is not an array of strings".to_string())?,
        ),
    };
    let relays = obj
        .get("relays")
        .and_then(|v| v.as_array())
        .map(|arr| {
            arr.iter()
                .filter_map(|item| {
                    let o = item.as_object()?;
                    let address = o.get("address").and_then(|s| s.as_str())?.trim().to_string();
                    let port = o.get("port").and_then(|n| n.as_u64()).and_then(|p| u16::try_from(p).ok())?;
                    if address.is_empty() || port == 0 {
                        return None;
                    }
                    let name = o.get("name").and_then(|s| s.as_str()).unwrap_or("").trim().to_string();
                    let server_id = o.get("server_id").and_then(|s| s.as_str()).unwrap_or("").trim().to_string();
                    Some(RelayEntry { name, address, port, server_id })
                })
                .collect()
        })
        .unwrap_or_default();
    Ok(CheckinInfo {
        name,
        console,
        hours,
        channels,
        relays,
        update_required: obj.get("update_required").and_then(|s| s.as_str()).map(clip).unwrap_or("").to_string(),
    })
}

// ---------------------------------------------------------------- HTTP / TLS transport ---------------------------------------

/// The start of a server-supplied message, short enough to print.
fn clip(s: &str) -> &str {
    let mut end = s.len().min(MAX_ERROR_BYTES);
    while !s.is_char_boundary(end) {
        end -= 1;
    }
    s[..end].trim()
}

#[derive(Debug)]
struct FixedResolver {
    addrs: Vec<SocketAddr>,
}

impl Resolver for FixedResolver {
    fn resolve(
        &self,
        _uri: &Uri,
        _config: &Config,
        _timeout: NextTimeout,
    ) -> Result<ResolvedSocketAddrs, ureq::Error> {
        let mut out = self.empty();
        for &a in self.addrs.iter().take(16) {
            out.push(a);
        }
        if out.is_empty() {
            return Err(ureq::Error::HostNotFound);
        }
        Ok(out)
    }
}

/// Whether the front door answers `GET /hello` within `cfg.timeout`.
pub(crate) fn answers(cfg: &SyncConfig) -> bool {
    let Ok(ep) = build_endpoint(cfg) else { return false };
    let mut req = ep.agent.get(format!("{}/hello", ep.base_url));
    if let Some(h) = ep.host_header.as_deref() {
        req = req.header("Host", h);
    }
    req.call().is_ok_and(|r| r.status().as_u16() == 200)
}

/// `POST /relaypick`: which relay this PC takes and what it measured (for the server's own overview).
pub(crate) fn report_relay(cfg: &SyncConfig, pings: serde_json::Value, picked: Option<&str>) -> Result<(), String> {
    let ep = build_endpoint(cfg)?;
    post_json(&ep, "/relaypick", &serde_json::json!({ "pass": cfg.pass, "pings": pings, "picked": picked })).map(|_| ())
}

fn load_ca_certs(path: &Path) -> Result<Vec<Certificate<'static>>, String> {
    let bytes = fs::read(path).map_err(|e| format!("could not read CA cert {}: {}", path.display(), e))?;
    if bytes.windows(11).any(|w| w == b"-----BEGIN ") {
        let mut certs = Vec::new();
        for item in parse_pem(&bytes) {
            let item = item.map_err(|e| format!("invalid PEM CA cert {}: {}", path.display(), e))?;
            if let PemItem::Certificate(cert) = item {
                certs.push(cert);
            }
        }
        if certs.is_empty() {
            return Err(format!("PEM file {} contains no certificate", path.display()));
        }
        Ok(certs)
    } else if bytes.len() >= 100 && bytes[0] == 0x30 {
        Ok(vec![Certificate::from_der(&bytes).to_owned()])
    } else {
        Err(format!("CA cert {} is neither PEM nor DER", path.display()))
    }
}

/// A parsed `SyncConfig::server`; `host` has no brackets around an IPv6 literal.
#[derive(Debug, PartialEq, Eq)]
struct ServerAddr {
    plain_http: bool,
    host: String,
    port: u16,
}

fn strip_scheme<'a>(s: &'a str, scheme: &str) -> Option<&'a str> {
    let head = s.get(..scheme.len())?;
    head.eq_ignore_ascii_case(scheme).then(|| &s[scheme.len()..])
}

/// Parse `host`, `host:port`, `[v6]`, `[v6]:port` or a bare IPv6 literal, with an optional `http://` / `https://`.
/// `http://` would send the pass in clear text, so it is accepted for loopback hosts only.
fn parse_server(server: &str) -> Result<ServerAddr, String> {
    let srv = server.trim().trim_end_matches('/');
    if srv.is_empty() {
        return Err("online sync server address is empty".to_string());
    }
    let (plain_http, authority) = match strip_scheme(srv, "http://") {
        Some(rest) => (true, rest),
        None => (false, strip_scheme(srv, "https://").unwrap_or(srv)),
    };
    let bad = || format!("invalid server address {:?} (expected host, host:port or [ipv6]:port)", server);
    if authority.contains(|c: char| c.is_whitespace() || c.is_control() || "/\\?#@".contains(c)) {
        return Err(bad());
    }
    let (host, port) = if let Some(rest) = authority.strip_prefix('[') {
        let (host, tail) = rest.split_once(']').ok_or_else(bad)?;
        host.parse::<Ipv6Addr>().map_err(|_| bad())?;
        let port = if tail.is_empty() { None } else { Some(tail.strip_prefix(':').ok_or_else(bad)?) };
        (host, port)
    } else if authority.parse::<Ipv6Addr>().is_ok() {
        (authority, None)
    } else {
        match authority.split_once(':') {
            Some((host, port)) => (host, Some(port)),
            None => (authority, None),
        }
    };
    if host.is_empty() {
        return Err(bad());
    }
    let port = match port {
        Some(p) => p
            .parse::<u16>()
            .ok()
            .filter(|&p| p != 0)
            .ok_or_else(|| format!("invalid server port in {:?}", server))?,
        None if plain_http => 80,
        None => DEFAULT_PORT,
    };
    let loopback = host.eq_ignore_ascii_case("localhost")
        || host.parse::<Ipv4Addr>() == Ok(Ipv4Addr::LOCALHOST)
        || host.parse::<Ipv6Addr>() == Ok(Ipv6Addr::LOCALHOST);
    if plain_http && !loopback {
        return Err(format!(
            "refusing plaintext http:// server {:?}: only 127.0.0.1, ::1 and localhost may use http://, use https://",
            server
        ));
    }
    Ok(ServerAddr { plain_http, host: host.to_string(), port })
}

/// The TLS SNI / `Host` name, a bare host name because it becomes part of the request URL.
fn checked_host_header(raw: &str) -> Result<String, String> {
    let host = raw.trim();
    if host.is_empty() {
        return Ok(DEFAULT_HOST_HEADER.to_string());
    }
    if host.contains(|c: char| c.is_whitespace() || c.is_control() || ":/\\?#@".contains(c)) {
        return Err(format!("invalid online sync host name {:?} (expected a bare host name)", raw));
    }
    Ok(host.to_string())
}

struct Endpoint {
    agent: ureq::Agent,
    base_url: String,
    host_header: Option<String>,
}

fn build_endpoint(cfg: &SyncConfig) -> Result<Endpoint, String> {
    ensure_crypto_provider();
    let srv = parse_server(&cfg.server)?;
    let host_hdr = checked_host_header(&cfg.host_header)?;
    let builder = ureq::Agent::config_builder()
        .timeout_global(Some(cfg.timeout))
        .http_status_as_error(false)
        .max_redirects(0);

    if srv.plain_http {
        let host = if srv.host.contains(':') { format!("[{}]", srv.host) } else { srv.host };
        return Ok(Endpoint {
            // No proxy: an HTTP_PROXY in the environment would carry the clear-text pass off this machine.
            agent: ureq::Agent::new_with_config(builder.proxy(None).build()),
            base_url: format!("http://{}:{}", host, srv.port),
            host_header: None,
        });
    }

    let addrs: Vec<SocketAddr> = (srv.host.as_str(), srv.port)
        .to_socket_addrs()
        .map_err(|e| format!("could not resolve server {:?}: {}", cfg.server, e))?
        .collect();
    if addrs.is_empty() {
        return Err(format!("server {:?} resolved to no addresses", cfg.server));
    }

    let mut tls_builder = TlsConfig::builder().provider(TlsProvider::Rustls);
    if let Some(ca_path) = cfg.ca_cert.as_deref() {
        let certs = load_ca_certs(ca_path)?;
        tls_builder = tls_builder.root_certs(RootCerts::new_with_certs(&certs));
    }
    let agent = ureq::Agent::with_parts(
        builder.tls_config(tls_builder.build()).build(),
        DefaultConnector::default(),
        FixedResolver { addrs },
    );
    Ok(Endpoint {
        agent,
        base_url: format!("https://{}:{}", host_hdr, srv.port),
        host_header: Some(host_hdr),
    })
}

/// `POST` a JSON body and return the response of a 200; any other status is an error with the start of its body.
fn post_json(ep: &Endpoint, path: &str, body: &serde_json::Value) -> Result<Response<Body>, String> {
    let url = format!("{}{}", ep.base_url, path);
    let mut req = ep.agent.post(&url).header("Content-Type", "application/json");
    if let Some(h) = ep.host_header.as_deref() {
        req = req.header("Host", h);
    }
    let mut resp = req
        .send(body.to_string().as_bytes())
        .map_err(|e| format!("POST {}: {}", path, e))?;
    let status = resp.status().as_u16();
    if status != 200 {
        let mut msg = Vec::new();
        let _ = resp.body_mut().as_reader().take(MAX_ERROR_BYTES as u64).read_to_end(&mut msg);
        return Err(format!("POST {} returned HTTP {}: {}", path, status, clip(&String::from_utf8_lossy(&msg))));
    }
    Ok(resp)
}

fn post_json_text(ep: &Endpoint, path: &str, body: &serde_json::Value) -> Result<String, String> {
    post_json(ep, path, body)?
        .body_mut()
        .read_to_string()
        .map_err(|e| format!("POST {} read body: {}", path, e))
}

/// A temporary file beside its destination, deleted on drop unless it was moved into place.
#[derive(Debug)]
pub(crate) struct TempFile(pub(crate) PathBuf);

impl Drop for TempFile {
    fn drop(&mut self) {
        let _ = fs::remove_file(&self.0);
    }
}

/// Download into a temporary file beside `dest` and verify its size and SHA-256; `dest` itself is not touched.
fn post_json_to_file(
    ep: &Endpoint,
    path: &str,
    body: &serde_json::Value,
    dest: &Path,
    expected: &ManifestEntry,
) -> Result<TempFile, String> {
    let mut resp = post_json(ep, path, body)?;
    if let Some(parent) = dest.parent() {
        fs::create_dir_all(parent)
            .map_err(|e| format!("could not create {}: {}", parent.display(), e))?;
    }
    // Declared before `out`, so an early return closes the file before TempFile deletes it.
    let tmp = TempFile(temp_path_for(dest));
    let mut out = fs::File::create(&tmp.0)
        .map_err(|e| format!("could not create {}: {}", tmp.0.display(), e))?;
    let mut reader = resp.body_mut().as_reader();
    let mut hasher = Sha256::new();
    let mut buf = [0u8; 64 * 1024];
    let mut total: u64 = 0;
    loop {
        let n = reader
            .read(&mut buf)
            .map_err(|e| format!("download read error: {}", e))?;
        if n == 0 {
            break;
        }
        total = total.saturating_add(n as u64);
        if total > MAX_FILE_BYTES || total > expected.size {
            return Err(format!("downloaded file exceeded expected size {} bytes", expected.size));
        }
        hasher.update(&buf[..n]);
        out.write_all(&buf[..n])
            .map_err(|e| format!("write error: {}", e))?;
    }
    out.sync_all().map_err(|e| format!("sync error: {}", e))?;
    drop(out);

    if total != expected.size {
        return Err(format!("size mismatch: got {} bytes, expected {}", total, expected.size));
    }
    let got_sha = hex::encode(hasher.finalize());
    if !got_sha.eq_ignore_ascii_case(&expected.sha256) {
        return Err(format!("SHA-256 mismatch: got {}, expected {}", got_sha, expected.sha256));
    }
    Ok(tmp)
}

fn temp_path_for(dest: &Path) -> PathBuf {
    static NEXT: AtomicU64 = AtomicU64::new(0);
    let mut name = dest
        .file_name()
        .map(|s| s.to_os_string())
        .unwrap_or_default();
    name.push(format!(".tmp.{}.{}", std::process::id(), NEXT.fetch_add(1, Ordering::Relaxed)));
    dest.with_file_name(name)
}

#[cfg(windows)]
fn move_over(from: &Path, to: &Path) -> std::io::Result<()> {
    use std::os::windows::ffi::OsStrExt;
    #[link(name = "kernel32")]
    extern "system" {
        fn MoveFileExW(from: *const u16, to: *const u16, flags: u32) -> i32;
    }
    const MOVEFILE_REPLACE_EXISTING: u32 = 0x1;
    let wide = |p: &Path| p.as_os_str().encode_wide().chain(Some(0)).collect::<Vec<u16>>();
    let (from, to) = (wide(from), wide(to));
    // SAFETY: both buffers are NUL-terminated and outlive the call.
    if unsafe { MoveFileExW(from.as_ptr(), to.as_ptr(), MOVEFILE_REPLACE_EXISTING) } == 0 {
        return Err(std::io::Error::last_os_error());
    }
    Ok(())
}

#[cfg(not(windows))]
fn move_over(from: &Path, to: &Path) -> std::io::Result<()> {
    fs::rename(from, to)
}

/// Move `tmp` over `dest` in one step; on failure an existing `dest` is left as it was.
fn replace_file(tmp: &Path, dest: &Path) -> Result<(), String> {
    move_over(tmp, dest)
        .map_err(|e| format!("could not replace {} (is the game still running?): {}", dest.display(), e))
}

/// Swap every staged file into place and delete `removals`; if one step fails, the finished steps are undone.
pub(crate) fn apply_changes(staged: &[(TempFile, PathBuf)], removals: &[PathBuf]) -> Result<(), String> {
    let mut backups: Vec<(&Path, Option<TempFile>)> = Vec::new();
    for dest in staged.iter().map(|(_, dest)| dest).chain(removals) {
        let backup = if dest.is_file() {
            let bak = TempFile(temp_path_for(dest));
            fs::copy(dest, &bak.0).map_err(|e| format!("could not back up {}: {}", dest.display(), e))?;
            Some(bak)
        } else {
            None
        };
        backups.push((dest.as_path(), backup));
    }

    let mut done = 0;
    let result = (|| -> Result<(), String> {
        for (tmp, dest) in staged {
            replace_file(&tmp.0, dest)?;
            done += 1;
        }
        for dest in removals {
            fs::remove_file(dest).map_err(|e| format!("could not remove {}: {}", dest.display(), e))?;
            done += 1;
        }
        Ok(())
    })();
    let Err(mut why) = result else { return Ok(()) };

    backups.truncate(done);
    for (dest, backup) in backups.into_iter().rev() {
        match backup {
            Some(bak) => {
                if let Err(e) = replace_file(&bak.0, dest) {
                    why.push_str(&format!("; the old file is kept as {}: {}", bak.0.display(), e));
                    std::mem::forget(bak); // (the only copy of the old file: do not delete it)
                }
            }
            None => {
                if let Err(e) = fs::remove_file(dest) {
                    why.push_str(&format!("; could not undo {}: {}", dest.display(), e));
                }
            }
        }
    }
    Err(why)
}

pub(crate) fn file_matches(path: &Path, expected_size: u64, expected_sha256: &str) -> bool {
    let Ok(meta) = fs::metadata(path) else { return false };
    if !meta.is_file() || meta.len() != expected_size {
        return false;
    }
    let Ok(mut f) = fs::File::open(path) else { return false };
    let mut hasher = Sha256::new();
    let mut buf = [0u8; 64 * 1024];
    loop {
        match f.read(&mut buf) {
            Ok(0) => break,
            Ok(n) => hasher.update(&buf[..n]),
            Err(_) => return false,
        }
    }
    hex::encode(hasher.finalize()).eq_ignore_ascii_case(expected_sha256)
}

// ---------------------------------------------------------------- public sync operations -------------------------------------

/// `POST /checkin`.
fn checkin(ep: &Endpoint, pass: &str) -> Result<CheckinInfo, String> {
    parse_checkin_json(&post_json_text(ep, "/checkin", &serde_json::json!({ "pass": pass }))?)
}

/// `POST /checkin` with an optional lobby tag and release label, and what this copy is.
fn checkin_with_lobby(ep: &Endpoint, cfg: &SyncConfig, lobby: &str, release: &str) -> Result<CheckinInfo, String> {
    let mut body = serde_json::json!({ "pass": cfg.pass.trim() });
    for (key, value) in [("launcher", &cfg.launcher), ("plugin", &cfg.plugin)] {
        if !value.is_empty() {
            body[key] = serde_json::Value::String(value.clone());
        }
    }
    if !lobby.trim().is_empty() {
        body["lobby"] = serde_json::Value::String(lobby.trim().to_string());
    }
    if !release.trim().is_empty() {
        body["release"] = serde_json::Value::String(release.trim().to_string());
    }
    parse_checkin_json(&post_json_text(ep, "/checkin", &body)?)
}

/// `POST /guest` for open-beta / guest sign-in (optional username; server assigns `guest-<hex>` if blank).
pub fn guest_signin(cfg: &SyncConfig, username: &str) -> Result<RedeemResult, String> {
    let ep = build_endpoint(cfg)?;
    let mut body = serde_json::json!({});
    let uname = username.trim();
    if !uname.is_empty() {
        body["username"] = serde_json::Value::String(uname.to_string());
    }
    let url = format!("{}/guest", ep.base_url);
    let mut req = ep.agent.post(&url).header("Content-Type", "application/json");
    if let Some(h) = ep.host_header.as_deref() {
        req = req.header("Host", h);
    }
    let mut resp = req
        .send(body.to_string().as_bytes())
        .map_err(|e| format!("POST /guest: {}", e))?;
    let status = resp.status().as_u16();
    let text = resp
        .body_mut()
        .read_to_string()
        .map_err(|e| format!("POST /guest read body: {}", e))?;
    let v: serde_json::Value = serde_json::from_str(&text).unwrap_or(serde_json::Value::Null);
    let obj = v.as_object();
    let need_name = (status == 400 || status == 409)
        && obj.and_then(|o| o.get("need")).and_then(|s| s.as_str()) == Some("username");
    if need_name {
        let err = obj
            .and_then(|o| o.get("error"))
            .and_then(|s| s.as_str())
            .unwrap_or("choose a username (1-24 lowercase letters, digits, _ or -)")
            .to_string();
        return Ok(RedeemResult {
            ok: false,
            need_name: true,
            pass: String::new(),
            name: String::new(),
            error: err,
        });
    }
    if status != 200 || obj.and_then(|o| o.get("ok")).and_then(|b| b.as_bool()) != Some(true) {
        let err = obj
            .and_then(|o| o.get("error"))
            .and_then(|s| s.as_str())
            .map(clip)
            .unwrap_or_else(|| clip(&text));
        return Err(if err.is_empty() {
            format!("POST /guest returned HTTP {}", status)
        } else {
            err.to_string()
        });
    }
    let pass = obj
        .and_then(|o| o.get("pass"))
        .and_then(|s| s.as_str())
        .unwrap_or("")
        .trim()
        .to_string();
    let name = obj
        .and_then(|o| o.get("name"))
        .and_then(|s| s.as_str())
        .unwrap_or("")
        .trim()
        .to_string();
    if pass.is_empty() {
        return Err("server accepted guest sign-in but returned no pass".to_string());
    }
    Ok(RedeemResult {
        ok: true,
        need_name: false,
        pass,
        name,
        error: String::new(),
    })
}

/// `POST /redeem` to turn a one-time invite code into a personal pass.
pub fn redeem_invite(cfg: &SyncConfig, code: &str, username: &str) -> Result<RedeemResult, String> {
    let code = code.trim();
    if code.is_empty() {
        return Err("invite code is empty".to_string());
    }
    let ep = build_endpoint(cfg)?;
    let mut body = serde_json::json!({ "code": code });
    let uname = username.trim();
    if !uname.is_empty() {
        body["username"] = serde_json::Value::String(uname.to_string());
    }
    let url = format!("{}/redeem", ep.base_url);
    let mut req = ep.agent.post(&url).header("Content-Type", "application/json");
    if let Some(h) = ep.host_header.as_deref() {
        req = req.header("Host", h);
    }
    let mut resp = req
        .send(body.to_string().as_bytes())
        .map_err(|e| format!("POST /redeem: {}", e))?;
    let status = resp.status().as_u16();
    let text = resp
        .body_mut()
        .read_to_string()
        .map_err(|e| format!("POST /redeem read body: {}", e))?;
    let v: serde_json::Value = serde_json::from_str(&text).unwrap_or(serde_json::Value::Null);
    let obj = v.as_object();
    let need_name = (status == 400 || status == 409)
        && obj.and_then(|o| o.get("need")).and_then(|s| s.as_str()) == Some("username");
    if need_name {
        let err = obj
            .and_then(|o| o.get("error"))
            .and_then(|s| s.as_str())
            .unwrap_or("choose a username (1-24 lowercase letters, digits, _ or -)")
            .to_string();
        return Ok(RedeemResult {
            ok: false,
            need_name: true,
            pass: String::new(),
            name: String::new(),
            error: err,
        });
    }
    if status != 200 || obj.and_then(|o| o.get("ok")).and_then(|b| b.as_bool()) != Some(true) {
        let err = obj
            .and_then(|o| o.get("error"))
            .and_then(|s| s.as_str())
            .map(clip)
            .unwrap_or_else(|| clip(&text));
        return Err(if err.is_empty() {
            format!("POST /redeem returned HTTP {}", status)
        } else {
            err.to_string()
        });
    }
    let pass = obj
        .and_then(|o| o.get("pass"))
        .and_then(|s| s.as_str())
        .unwrap_or("")
        .trim()
        .to_string();
    let name = obj
        .and_then(|o| o.get("name"))
        .and_then(|s| s.as_str())
        .unwrap_or("")
        .trim()
        .to_string();
    if pass.is_empty() {
        return Err("server accepted invite code but returned no pass".to_string());
    }
    Ok(RedeemResult {
        ok: true,
        need_name: false,
        pass,
        name,
        error: String::new(),
    })
}

/// `user/beta/pass.txt`, readable by this user only where the file system knows that.
pub(crate) fn write_pass(dest_dir: &Path, pass: &str) -> Result<(), String> {
    let ub = dest_dir.join("user").join("beta");
    let mut o = fs::OpenOptions::new();
    o.write(true).create(true).truncate(true);
    #[cfg(unix)]
    std::os::unix::fs::OpenOptionsExt::mode(&mut o, 0o600);
    fs::create_dir_all(&ub)
        .and_then(|_| o.open(ub.join("pass.txt")))
        .and_then(|mut f| f.write_all(format!("{}\n", pass.trim()).as_bytes()))
        .map_err(|e| format!("could not write pass.txt: {}", e))
}

/// Write `user/beta/{pass,name,frontdoor,console,relay,channels}.txt` under `dest_dir` after a good `/checkin`,
/// matching the exact layout `online::plan()` expects (zero PowerShell scripts).
fn write_user_beta_files(dest_dir: &Path, server_addr: &ServerAddr, pass: &str, ci: &CheckinInfo) -> Result<(), String> {
    let ub = dest_dir.join("user").join("beta");
    fs::create_dir_all(&ub).map_err(|e| format!("could not create {}: {}", ub.display(), e))?;
    write_pass(dest_dir, pass)?;
    if !ci.name.is_empty() {
        fs::write(ub.join("name.txt"), format!("{}\n", ci.name.trim()))
            .map_err(|e| format!("could not write name.txt: {}", e))?;
    }
    fs::write(ub.join("frontdoor.txt"), format!("{} {}\n", server_addr.host, server_addr.port))
        .map_err(|e| format!("could not write frontdoor.txt: {}", e))?;
    let cf = ub.join("console.txt");
    if crate::online::hex32(ci.console.trim()) {
        fs::write(&cf, format!("{}\n", ci.console.trim()))
            .map_err(|e| format!("could not write console.txt: {}", e))?;
    } else if cf.is_file() {
        let _ = fs::remove_file(&cf);
    }
    let chf = ub.join("channels.txt");
    if let Some(channels) = ci.channels.as_ref().filter(|c| !c.is_empty()) {
        fs::write(&chf, format!("{}\n", channels.join("\n")))
            .map_err(|e| format!("could not write channels.txt: {}", e))?;
    }
    if let Some(best) = ci.relays.first() {
        let line = if best.server_id.is_empty() {
            format!("{} {}\n", best.address, best.port)
        } else {
            format!("{} {} {}\n", best.address, best.port, best.server_id)
        };
        fs::write(ub.join("relay.txt"), line).map_err(|e| format!("could not write relay.txt: {}", e))?;
    }
    Ok(())
}

/// Native Rust check-in (`POST /checkin`) that refreshes `user/beta/{frontdoor,console,name,relay,channels}.txt`
/// inside `cfg.dest_dir` without calling `beta_signin.ps1`.
pub fn checkin_and_save(cfg: &SyncConfig, lobby: &str) -> Result<CheckinInfo, String> {
    let pass = cfg.pass.trim();
    if pass.is_empty() {
        return Err("online pass is empty".to_string());
    }
    if cfg.dest_dir.as_os_str().is_empty() {
        return Err("online destination folder is empty".to_string());
    }
    let srv = parse_server(&cfg.server)?;
    let ep = build_endpoint(cfg)?;
    let release = crate::online::line_of(&cfg.dest_dir.join("beta").join("release.txt")).unwrap_or_default();
    let ci = match checkin_with_lobby(&ep, cfg, lobby, &release) {
        Err(e) if e.contains(" returned HTTP 403") => {
            let pass_file = cfg.dest_dir.join("user").join("beta").join("pass.txt");
            let refused = cfg.dest_dir.join("user").join("beta").join("pass.txt.refused");
            let _ = fs::rename(&pass_file, &refused);
            return Err("The saved sign-in is no longer accepted. Sign in again on the Online tab.".to_string());
        }
        other => other?,
    };
    write_user_beta_files(&cfg.dest_dir, &srv, pass, &ci)?;
    Ok(ci)
}

/// Full native sign-in + optional RSA-2048 signed channel sync:
/// - If `secret_input` is empty and `cfg.pass` is empty, calls `POST /guest` (open-beta sign-in with optional username).
/// - If `is_invite_code` is true, redeems `secret_input` via `POST /redeem`.
/// - Runs `POST /checkin` and writes `<dest_dir>/user/beta/*.txt`.
/// - If `sync_files` is true and `cfg.pubkey` is non-empty, syncs the signed channel into `cfg.dest_dir`.
pub fn signin_and_sync(
    cfg: &SyncConfig,
    secret_input: &str,
    username: &str,
    is_invite_code: bool,
    sync_files: bool,
) -> Result<SigninSyncOutcome, String> {
    let mut cfg = cfg.clone();
    if !secret_input.trim().is_empty() {
        if is_invite_code {
            let rr = redeem_invite(&cfg, secret_input, username)?;
            if rr.need_name {
                return Err(rr.error);
            }
            cfg.pass = rr.pass;
        } else {
            cfg.pass = secret_input.trim().to_string();
        }
    } else if cfg.pass.trim().is_empty() {
        let rr = guest_signin(&cfg, username)?;
        if rr.need_name {
            return Err(rr.error);
        }
        cfg.pass = rr.pass;
    }
    let ci = checkin_and_save(&cfg, "")?;
    let sync = if sync_files && !cfg.pubkey.trim().is_empty() {
        let has_channel = ci
            .channels
            .as_ref()
            .map(|c| c.iter().any(|x| x == cfg.channel.as_str()))
            .unwrap_or(true);
        if has_channel {
            match sync_channel(&cfg) {
                Ok(rep) => Some(rep),
                // Version-exempt dev/testing IPs return HTTP 409 "keeping local files": keep local files and succeed.
                Err(e) if e.contains("keeping local files") || e.contains("version-exempt") => None,
                Err(e) => return Err(e),
            }
        } else {
            None
        }
    } else {
        None
    };
    Ok(SigninSyncOutcome { checkin: ci, sync })
}

/// `POST /update/manifest` (the signature is not verified here).
fn fetch_manifest(ep: &Endpoint, pass: &str, channel: &str) -> Result<ChannelManifest, String> {
    let body = serde_json::json!({ "pass": pass, "channel": channel });
    parse_manifest_json(&post_json_text(ep, "/update/manifest", &body)?)
}

/// Full signed channel sync:
/// 1. Parse and validate the RSA-2048+ manifest public key.
/// 2. Check in (`POST /checkin`) and confirm channel access.
/// 3. Fetch `POST /update/manifest` and verify its RSA-2048 signature over `dusk-manifest-v1`.
/// 4. Stage every missing or changed file via `POST /update/file`, verifying size and SHA-256 of all of them.
/// 5. Only then swap the staged files into place and remove the files listed in `manifest.removed`.
pub fn sync_channel(cfg: &SyncConfig) -> Result<SyncReport, String> {
    let pass = cfg.pass.trim();
    if pass.is_empty() {
        return Err("online sync pass is empty".to_string());
    }
    if cfg.dest_dir.as_os_str().is_empty() {
        return Err("online sync destination folder is empty".to_string());
    }
    let channel = match cfg.channel.trim() {
        "" => DEFAULT_CHANNEL,
        c => c,
    };
    let pubkey_der = parse_rsa_public_key_der(&cfg.pubkey)?;
    let ep = build_endpoint(cfg)?;

    let ci = checkin(&ep, pass)?;
    if let Some(granted) = ci.channels.as_ref() {
        if !granted.iter().any(|c| c == channel) {
            return Err(format!(
                "account does not have access to channel {:?} (available: {})",
                channel,
                if granted.is_empty() { "none".to_string() } else { granted.join(", ") }
            ));
        }
    }

    let manifest = fetch_manifest(&ep, pass, channel)?;
    verify_manifest_signature(&pubkey_der, channel, &manifest)?;

    fs::create_dir_all(&cfg.dest_dir)
        .map_err(|e| format!("could not create {}: {}", cfg.dest_dir.display(), e))?;

    let mut staged = Vec::new();
    let mut downloaded = Vec::new();
    let mut skipped = Vec::new();
    for (rel, entry) in &manifest.files {
        let dest = cfg.dest_dir.join(safe_rel_path(rel)?);
        if file_matches(&dest, entry.size, &entry.sha256) {
            skipped.push(rel.clone());
            continue;
        }
        let body = serde_json::json!({ "pass": pass, "channel": channel, "path": rel });
        let tmp = post_json_to_file(&ep, "/update/file", &body, &dest, entry)
            .map_err(|e| format!("{}: {}", rel, e))?;
        staged.push((tmp, dest));
        downloaded.push(rel.clone());
    }

    let mut removals = Vec::new();
    let mut removal_keys = std::collections::BTreeSet::new();
    let mut removed = Vec::new();
    for rel in &manifest.removed {
        let dest = cfg.dest_dir.join(safe_rel_path(rel)?);
        if dest.is_file() && removal_keys.insert(rel.to_lowercase()) {
            removals.push(dest);
            removed.push(rel.clone());
        }
    }
    if let Some(g) = cfg.dest_dir.parent().filter(|g| crate::ini::game_running(g)) {
        let shown = if g.as_os_str().is_empty() { Path::new(".") } else { g };
        return Err(format!("the game is running from {}", shown.display()));
    }
    apply_changes(&staged, &removals)?;

    Ok(SyncReport {
        channel: channel.to_string(),
        version: manifest.version,
        downloaded,
        skipped,
        removed,
        checkin: Some(ci),
    })
}

// ---------------------------------------------------------------- unit tests -------------------------------------------------

#[cfg(test)]
mod tests {
    use super::*;
    use std::io::{BufRead, BufReader};
    use std::net::TcpListener;
    use std::thread::{self, JoinHandle};

    // A throwaway RSA-2048 key made with `openssl genrsa`; only its public half and one signature are kept here.
    const SPKI_PEM: &str = "-----BEGIN PUBLIC KEY-----
MIIBIjANBgkqhkiG9w0BAQEFAAOCAQ8AMIIBCgKCAQEAneYGHG/3/BWYCMmjzYTu
uLPjVck1NseelZhE78aOz+fwJlfiy0IAQolGuQStcUBjm1HgG82d+UzMz+P6avYL
R9CMPj5FQ7bUl/K+KWxegH0vxXbwX8L/GQJnnv7rvS1W7Iu1ayESBKb+h75/izfh
FE9mqggOm8MCHrPwVHHaJcEltK4uFnikxNgNPFULhUzMIFdphVYqO8cy2/svCPn4
ReoYwS/qrF0lCnYlQsxMs8Y16OQK7IkPfwIWivgBJeE9swZg5je3cwZpzn+Nn9AH
kZTdq52JMWnv/iCqS+IDXIvlveRzJR1ne7uFI75i5+3Vpn3edaxDwS+iuT8O92Kk
4wIDAQAB
-----END PUBLIC KEY-----
";
    const PKCS1_PEM: &str = "-----BEGIN RSA PUBLIC KEY-----
MIIBCgKCAQEAneYGHG/3/BWYCMmjzYTuuLPjVck1NseelZhE78aOz+fwJlfiy0IA
QolGuQStcUBjm1HgG82d+UzMz+P6avYLR9CMPj5FQ7bUl/K+KWxegH0vxXbwX8L/
GQJnnv7rvS1W7Iu1ayESBKb+h75/izfhFE9mqggOm8MCHrPwVHHaJcEltK4uFnik
xNgNPFULhUzMIFdphVYqO8cy2/svCPn4ReoYwS/qrF0lCnYlQsxMs8Y16OQK7IkP
fwIWivgBJeE9swZg5je3cwZpzn+Nn9AHkZTdq52JMWnv/iCqS+IDXIvlveRzJR1n
e7uFI75i5+3Vpn3edaxDwS+iuT8O92Kk4wIDAQAB
-----END RSA PUBLIC KEY-----
";
    const MODULUS_B64: &str = "neYGHG/3/BWYCMmjzYTuuLPjVck1NseelZhE78aOz+fwJlfiy0IAQolGuQStcUBjm1HgG82d+UzMz+P6avYLR9CMPj5FQ7bUl/K+KWxegH0vxXbwX8L/GQJnnv7rvS1W7Iu1ayESBKb+h75/izfhFE9mqggOm8MCHrPwVHHaJcEltK4uFnikxNgNPFULhUzMIFdphVYqO8cy2/svCPn4ReoYwS/qrF0lCnYlQsxMs8Y16OQK7IkPfwIWivgBJeE9swZg5je3cwZpzn+Nn9AHkZTdq52JMWnv/iCqS+IDXIvlveRzJR1ne7uFI75i5+3Vpn3edaxDwS+iuT8O92Kk4w==";
    /// `openssl dgst -sha256 -sign` over the canonical payload of `signed_manifest()`.
    const SIGNATURE_B64: &str = "Omlc1j6oL8mos8vJ1rBKE2brGUqVhGj7umDI7up+VlU8lx5KhnTyhjq89rzughX/+HDtwTeFwL42EANCU7jFdifwAmZaNrEGUVUHXRo/DALOF8h0nCBdLEsz+xW78egbyteZXkllDmEJJhjsb42CUOpH0/DI2dSg+Vq1RGLpWsPVdeAAdITrQ8nMDpW31BXf/UYq1ADDk9kzoJdGctxNEZ2oC4CTKuoYMwN8p+uVEoxZk5kNwUDEjoPtSC9aviyVRaQAKcebJvcyGz0K2CrvhBzG3aw3t7a+wqhqrmPTCSLZ1Hbw59MwTCLUhuQAudNmw+excjTWKM6PxZAXKdsjjg==";
    const CA_BYTES: &[u8] = b"test ca bytes\n";
    const PLUGIN_BYTES: &[u8] = b"test plugin bytes\n";

    fn xml_key() -> String {
        format!("<RSAKeyValue><Modulus>{}</Modulus><Exponent>AQAB</Exponent></RSAKeyValue>", MODULUS_B64)
    }

    fn entry(bytes: &[u8]) -> ManifestEntry {
        ManifestEntry { sha256: hex::encode(Sha256::digest(bytes)), size: bytes.len() as u64 }
    }

    fn signed_manifest() -> ChannelManifest {
        ChannelManifest {
            version: 7,
            published: "2026-12-20T02:00:00Z".to_string(),
            files: BTreeMap::from([
                ("beta/ca.der".to_string(), entry(CA_BYTES)),
                ("dusk_plugin.dll".to_string(), entry(PLUGIN_BYTES)),
            ]),
            removed: vec!["old/stale.bin".to_string()],
            signature: SIGNATURE_B64.to_string(),
        }
    }

    fn manifest_json(m: &ChannelManifest) -> Vec<u8> {
        let files: serde_json::Map<String, serde_json::Value> = m
            .files
            .iter()
            .map(|(rel, e)| (rel.clone(), serde_json::json!({ "sha256": e.sha256, "size": e.size })))
            .collect();
        serde_json::json!({
            "ok": true, "version": m.version, "published": m.published,
            "files": files, "removed": m.removed, "signature": m.signature,
        })
        .to_string()
        .into_bytes()
    }

    /// Answer `count` HTTP requests on loopback with `reply(path, json body)`; joining returns the paths asked for.
    fn mock_server(
        count: usize,
        reply: impl Fn(&str, &serde_json::Value) -> (u16, Vec<u8>) + Send + 'static,
    ) -> (String, JoinHandle<Vec<String>>) {
        let listener = TcpListener::bind("127.0.0.1:0").unwrap();
        let url = format!("http://{}", listener.local_addr().unwrap());
        let handle = thread::spawn(move || {
            let mut seen = Vec::new();
            for _ in 0..count {
                let (mut stream, _) = listener.accept().unwrap();
                let mut reader = BufReader::new(stream.try_clone().unwrap());
                let mut line = String::new();
                reader.read_line(&mut line).unwrap();
                let mut words = line.split(' ');
                assert_eq!(words.next(), Some("POST"));
                let path = words.next().unwrap().to_string();
                let mut len = 0;
                loop {
                    let mut line = String::new();
                    if reader.read_line(&mut line).unwrap() == 0 || line.trim().is_empty() {
                        break;
                    }
                    if let Some((k, v)) = line.split_once(':') {
                        if k.eq_ignore_ascii_case("content-length") {
                            len = v.trim().parse().unwrap();
                        }
                    }
                }
                let mut body = vec![0u8; len];
                reader.read_exact(&mut body).unwrap();
                let (status, out) = reply(&path, &serde_json::from_slice(&body).unwrap());
                let head = format!(
                    "HTTP/1.1 {} Test\r\nContent-Length: {}\r\nLocation: /elsewhere\r\nConnection: close\r\n\r\n",
                    status,
                    out.len()
                );
                stream.write_all(head.as_bytes()).unwrap();
                stream.write_all(&out).unwrap();
                seen.push(path);
            }
            seen
        });
        (url, handle)
    }

    /// The channel server for `signed_manifest()`, sending `plugin` as the bytes of dusk_plugin.dll.
    fn channel_server(count: usize, plugin: &'static [u8]) -> (String, JoinHandle<Vec<String>>) {
        mock_server(count, move |path, body| {
            assert_eq!(body["pass"], "testpass");
            if path == "/checkin" {
                return (200, br#"{"ok":true,"name":"tester","hours":12,"channels":["pc-online"]}"#.to_vec());
            }
            assert_eq!(body["channel"], "pc-online");
            let out = match (path, body["path"].as_str()) {
                ("/update/manifest", None) => manifest_json(&signed_manifest()),
                ("/update/file", Some("beta/ca.der")) => CA_BYTES.to_vec(),
                ("/update/file", Some("dusk_plugin.dll")) => plugin.to_vec(),
                other => panic!("unexpected request {:?}", other),
            };
            (200, out)
        })
    }

    fn test_cfg(server: String, dest: &Path) -> SyncConfig {
        SyncConfig {
            server,
            pass: "testpass".to_string(),
            pubkey: xml_key(),
            dest_dir: dest.to_path_buf(),
            ..Default::default()
        }
    }

    /// An older install: both channel files differ and the file to remove is there.
    fn old_install(dir: &Path) {
        for (rel, bytes) in [("beta/ca.der", "old ca"), ("dusk_plugin.dll", "old plugin"), ("old/stale.bin", "stale")] {
            let p = dir.join(rel);
            fs::create_dir_all(p.parent().unwrap()).unwrap();
            fs::write(p, bytes).unwrap();
        }
    }

    /// Every file under `dir`, as sorted `/` paths.
    fn tree(dir: &Path) -> Vec<String> {
        fn walk(base: &Path, dir: &Path, out: &mut Vec<String>) {
            for e in fs::read_dir(dir).unwrap() {
                let p = e.unwrap().path();
                if p.is_dir() {
                    walk(base, &p, out);
                } else {
                    out.push(p.strip_prefix(base).unwrap().to_string_lossy().replace('\\', "/"));
                }
            }
        }
        let mut out = Vec::new();
        walk(dir, dir, &mut out);
        out.sort();
        out
    }

    #[test]
    fn canonical_payload_uses_ascii_ordinal_order() {
        let e = |sha: &str, size| ManifestEntry { sha256: sha.repeat(32), size };
        let files = BTreeMap::from([
            ("beta/ca.der".to_string(), e("AA", 847)),
            ("PLAY-BETA.cmd".to_string(), e("BB", 42)),
            ("dusk_plugin.dll".to_string(), e("CC", 3250176)),
        ]);
        let removed = vec!["z.txt".to_string(), "A.txt".to_string()];
        let payload = canonical_manifest_payload("pc-online", &files, &removed);
        let expected = format!(
            "dusk-manifest-v1\n\
             kind:channel\n\
             channel:pc-online\n\
             file:PLAY-BETA.cmd:{}:42\n\
             file:beta/ca.der:{}:847\n\
             file:dusk_plugin.dll:{}:3250176\n\
             removed:A.txt\n\
             removed:z.txt\n",
            "bb".repeat(32),
            "aa".repeat(32),
            "cc".repeat(32),
        );
        assert_eq!(payload, expected);
    }

    #[test]
    fn safe_rel_path_rejects_unsafe_names() {
        assert!(safe_rel_path("dusk_plugin.dll").is_ok());
        assert!(safe_rel_path("beta/ca.der").is_ok());
        for bad in [
            "",
            "/etc/passwd",
            "\\windows\\system32",
            "../escape.dll",
            "beta/../../escape.dll",
            "beta\\ca.der",
            "C:evil.dll",
            "beta//ca.der",
            "./dusk_plugin.dll",
            "a\0b",
            "a\nb",
            "a\u{7f}b",
            "a<b",
            "a>b",
            "a\"b",
            "a|b",
            "a?b",
            "a*b",
            "dusk_plugin.dll.", // (Windows drops a trailing dot or space: the same file as without it)
            "beta /ca.der",
        ] {
            assert!(safe_rel_path(bad).is_err(), "should reject {:?}", bad);
        }
    }

    #[test]
    fn openssl_signed_manifest_verifies() {
        let manifest = signed_manifest();
        let der = parse_rsa_public_key_der(SPKI_PEM).unwrap();
        assert_eq!(parse_rsa_public_key_der(PKCS1_PEM).unwrap(), der);
        assert_eq!(parse_rsa_public_key_der(&xml_key()).unwrap(), der);
        assert_eq!(verify_manifest_signature(&der, "pc-online", &manifest), Ok(()));

        assert!(verify_manifest_signature(&der, "testers", &manifest).is_err());
        let mut tampered = manifest.clone();
        tampered.files.get_mut("dusk_plugin.dll").unwrap().size += 1;
        assert!(verify_manifest_signature(&der, "pc-online", &tampered).is_err());
        let mut tampered = manifest.clone();
        tampered.removed.clear();
        assert!(verify_manifest_signature(&der, "pc-online", &tampered).is_err());
        for bad in [String::new(), STANDARD.encode([0u8; 256])] {
            let forged = ChannelManifest { signature: bad, ..manifest.clone() };
            assert!(verify_manifest_signature(&der, "pc-online", &forged).is_err());
        }
    }

    #[test]
    fn public_key_parser_rejects_bad_keys() {
        let small = format!(
            "<RSAKeyValue><Modulus>{}</Modulus><Exponent>AQAB</Exponent></RSAKeyValue>",
            STANDARD.encode([0x81u8; 128])
        );
        assert!(parse_rsa_public_key_der(&small).unwrap_err().contains("2048"));
        assert!(parse_rsa_public_key_der("").is_err());
        assert!(parse_rsa_public_key_der("not a key").is_err());

        // The last byte of the rsaEncryption OID is at offset 16 of a 2048-bit SPKI.
        let mut spki = decode_pem_block(SPKI_PEM, "PUBLIC KEY").unwrap().unwrap();
        assert!(spki_to_pkcs1(&spki).is_ok());
        spki[16] = 0x0a;
        assert!(spki_to_pkcs1(&spki).unwrap_err().contains("rsaEncryption"));

        assert!(der_read_tlv(&[0x30, 0x84, 0xff, 0xff, 0xff, 0xff, 0x00], 0).is_err());
    }

    #[test]
    fn parse_manifest_rejects_bad_sha_and_paths() {
        let file = |rel: &str| format!(r#""{}":{{"sha256":"{}","size":10}}"#, rel, "a".repeat(64));
        let parse = |files: &[&str], removed: &str| {
            let files: Vec<String> = files.iter().map(|f| file(f)).collect();
            parse_manifest_json(&format!(
                r#"{{"ok":true,"version":1,"files":{{{}}},"removed":[{}]}}"#,
                files.join(","),
                removed
            ))
        };
        assert!(parse(&["a.dll", "beta/b.dll"], r#""c.dll","beta/c.dll""#).is_ok());
        assert!(parse_manifest_json(r#"{"ok":true,"files":{"a.dll":{"sha256":"xyz","size":10}}}"#).is_err());
        assert!(parse(&["../a.dll"], "").is_err());
        assert!(parse(&["a.dll"], r#""../b.dll""#).is_err());
        // The same file twice, whatever its case, or a file that is also another one's folder.
        assert!(parse(&["beta/a.dll"], r#""beta/a.dll""#).unwrap_err().contains("both"));
        assert!(parse(&["beta/a.dll"], r#""Beta/A.DLL""#).unwrap_err().contains("both"));
        assert!(parse(&["a.dll", "A.dll"], "").is_err());
        assert!(parse(&["beta", "Beta/a.dll"], "").is_err());
    }

    #[test]
    fn checkin_json_parses_channels_and_errors() {
        let ci = parse_checkin_json(r#"{"ok":true,"name":"tester","hours":12,"channels":["testers","pc-online"]}"#).unwrap();
        assert_eq!(ci.name, "tester");
        assert_eq!(ci.hours, 12);
        assert_eq!(ci.channels, Some(vec!["testers".to_string(), "pc-online".to_string()]));
        assert_eq!(parse_checkin_json(r#"{"ok":true}"#).unwrap().channels, None);
        assert_eq!(parse_checkin_json(r#"{"ok":true,"channels":[]}"#).unwrap().channels, Some(vec![]));
        for bad in [r#"["pc-online",1]"#, "[null]", "null", r#""pc-online""#, "{}"] {
            let text = format!(r#"{{"ok":true,"channels":{}}}"#, bad);
            assert!(parse_checkin_json(&text).is_err(), "{}", text);
        }

        let err = parse_checkin_json(r#"{"ok":false,"error":"pass not valid"}"#).unwrap_err();
        assert!(err.contains("pass not valid"), "{}", err);
    }

    #[test]
    fn server_addresses_parse() {
        for (text, plain_http, host, port) in [
            ("192.0.2.7", false, "192.0.2.7", 18443),
            ("192.0.2.7:8443", false, "192.0.2.7", 8443),
            ("https://example.com:443/", false, "example.com", 443),
            ("example.com", false, "example.com", 18443),
            ("[::1]", false, "::1", 18443),
            ("[::1]:8443", false, "::1", 8443),
            ("::1", false, "::1", 18443),
            ("2001:db8::5", false, "2001:db8::5", 18443),
            ("http://127.0.0.1:8080", true, "127.0.0.1", 8080),
            ("HTTP://LocalHost:8080/", true, "LocalHost", 8080),
            ("http://[::1]:8080", true, "::1", 8080),
            ("http://localhost", true, "localhost", 80),
        ] {
            assert_eq!(parse_server(text), Ok(ServerAddr { plain_http, host: host.to_string(), port }), "{}", text);
        }
        for bad in [
            "", "https://", ":8443", "host:", "host:x", "host:0", "host:70000", "a:b:c", "[::1", "[::1]8443",
            "[host]:1", "host/path", "user@host", "ho st",
        ] {
            assert!(parse_server(bad).is_err(), "should reject {:?}", bad);
        }
    }

    #[test]
    fn plaintext_http_is_loopback_only() {
        for bad in [
            "http://example.com:8080",
            "HTTP://example.com:8080",
            "http://192.0.2.7:8080",
            "http://[2001:db8::5]:8080",
            "http://localhost.example.com",
            "http://127.0.0.1.example.com:8080",
        ] {
            assert!(parse_server(bad).unwrap_err().contains("refusing plaintext http://"), "{:?}", bad);
        }
        assert!(parse_server("http://localhost@example.com").is_err());
    }

    #[test]
    fn endpoint_urls_and_host_header() {
        let url = |server: &str, host: &str| {
            let cfg = SyncConfig { server: server.to_string(), host_header: host.to_string(), ..Default::default() };
            build_endpoint(&cfg).map(|ep| ep.base_url)
        };
        assert_eq!(url("::1", ""), Ok(format!("https://{}:18443", DEFAULT_HOST_HEADER)));
        assert_eq!(url("127.0.0.1:8443", "play.example"), Ok("https://play.example:8443".to_string()));
        assert_eq!(url("http://[::1]:8080", ""), Ok("http://[::1]:8080".to_string()));
        for bad in ["a:1", "a b", "a/b", "a@b", "a\tb"] {
            assert!(url("127.0.0.1", bad).is_err(), "should reject {:?}", bad);
        }
    }

    #[test]
    fn pem_bundle_loads_every_certificate() {
        let dir = crate::util::TestDir::new("online_sync_ca");
        let path = dir.path().join("ca.pem");
        let block = |bytes: &[u8]| {
            format!("-----BEGIN CERTIFICATE-----\n{}\n-----END CERTIFICATE-----\n", STANDARD.encode(bytes))
        };
        fs::write(&path, format!("# two roots\n{}{}", block(b"first"), block(b"second"))).unwrap();
        let certs = load_ca_certs(&path).unwrap();
        assert_eq!(certs.iter().map(|c| c.der()).collect::<Vec<_>>(), [&b"first"[..], b"second"]);
        fs::write(&path, SPKI_PEM).unwrap();
        assert!(load_ca_certs(&path).unwrap_err().contains("no certificate"));
    }

    #[test]
    fn sync_downloads_removes_then_skips() {
        let (url, server) = channel_server(6, PLUGIN_BYTES);
        let dir = crate::util::TestDir::new("online_sync_full");
        old_install(dir.path());
        let cfg = test_cfg(url, dir.path());

        let rep = sync_channel(&cfg).unwrap();
        assert_eq!(rep.version, 7);
        assert_eq!(rep.downloaded, ["beta/ca.der", "dusk_plugin.dll"]);
        assert!(rep.skipped.is_empty());
        assert_eq!(rep.removed, ["old/stale.bin"]);
        assert_eq!(fs::read(dir.path().join("beta/ca.der")).unwrap(), CA_BYTES);
        assert_eq!(fs::read(dir.path().join("dusk_plugin.dll")).unwrap(), PLUGIN_BYTES);
        assert_eq!(tree(dir.path()), ["beta/ca.der", "dusk_plugin.dll"]);

        let rep = sync_channel(&cfg).unwrap();
        assert!(rep.downloaded.is_empty() && rep.removed.is_empty());
        assert_eq!(rep.skipped, ["beta/ca.der", "dusk_plugin.dll"]);

        assert_eq!(
            server.join().unwrap(),
            ["/checkin", "/update/manifest", "/update/file", "/update/file", "/checkin", "/update/manifest"]
        );
    }

    #[test]
    fn a_bad_download_changes_nothing() {
        for (name, plugin, why) in [
            ("online_sync_tamper", &b"evil plugin bytes\n"[..], "SHA-256 mismatch"),
            ("online_sync_short", b"short", "size mismatch"),
            ("online_sync_long", b"test plugin bytes\nand more", "exceeded expected size"),
        ] {
            // beta/ca.der comes first and is good: it must not be installed without the plugin.
            let (url, server) = channel_server(4, plugin);
            let dir = crate::util::TestDir::new(name);
            old_install(dir.path());
            let err = sync_channel(&test_cfg(url, dir.path())).unwrap_err();
            assert!(err.contains(why), "{}", err);
            assert_eq!(fs::read(dir.path().join("beta/ca.der")).unwrap(), b"old ca");
            assert_eq!(fs::read(dir.path().join("dusk_plugin.dll")).unwrap(), b"old plugin");
            assert_eq!(tree(dir.path()), ["beta/ca.der", "dusk_plugin.dll", "old/stale.bin"]);
            server.join().unwrap();
        }
    }

    #[test]
    fn a_failed_swap_restores_the_finished_ones() {
        let (url, server) = channel_server(4, PLUGIN_BYTES);
        let dir = crate::util::TestDir::new("online_sync_rollback");
        old_install(dir.path());
        // A folder in the plugin's place: its swap fails after beta/ca.der was already replaced.
        let plugin = dir.path().join("dusk_plugin.dll");
        fs::remove_file(&plugin).unwrap();
        fs::create_dir(&plugin).unwrap();
        fs::write(plugin.join("keep"), "x").unwrap();
        let err = sync_channel(&test_cfg(url, dir.path())).unwrap_err();
        assert!(err.contains("could not replace"), "{}", err);
        assert_eq!(fs::read(dir.path().join("beta/ca.der")).unwrap(), b"old ca");
        assert_eq!(tree(dir.path()), ["beta/ca.der", "dusk_plugin.dll/keep", "old/stale.bin"]);
        server.join().unwrap();
    }

    #[cfg(windows)]
    #[test]
    fn a_locked_file_survives_a_failed_replace() {
        use std::os::windows::fs::OpenOptionsExt;
        let dir = crate::util::TestDir::new("online_sync_locked");
        let (tmp, dest) = (dir.path().join("new"), dir.path().join("dusk_plugin.dll"));
        fs::write(&tmp, "new").unwrap();
        fs::write(&dest, "old").unwrap();
        let lock = fs::OpenOptions::new().read(true).share_mode(1).open(&dest).unwrap(); // (FILE_SHARE_READ)
        assert!(replace_file(&tmp, &dest).is_err());
        assert_eq!(fs::read(&dest).unwrap(), b"old");
        drop(lock);
        replace_file(&tmp, &dest).unwrap();
        assert_eq!(fs::read(&dest).unwrap(), b"new");
    }

    #[test]
    fn sync_channel_refuses_ungranted_channel() {
        for channels in [r#"["testers"]"#, "[]"] {
            let (url, server) =
                mock_server(1, move |_, _| (200, format!(r#"{{"ok":true,"channels":{}}}"#, channels).into_bytes()));
            let dir = crate::util::TestDir::new("online_sync_ungranted");
            let err = sync_channel(&test_cfg(url, dir.path())).unwrap_err();
            assert!(err.contains("does not have access to channel"), "{}", err);
            assert_eq!(server.join().unwrap(), ["/checkin"]);
        }
    }

    #[test]
    fn server_errors_are_clipped_and_redirects_not_followed() {
        for status in [500, 307] {
            let (url, server) = mock_server(1, move |_, _| (status, vec![b'x'; 4000]));
            let dir = crate::util::TestDir::new("online_sync_error");
            let err = sync_channel(&test_cfg(url, dir.path())).unwrap_err();
            assert!(err.contains(&format!("HTTP {}", status)), "{}", err);
            assert!(err.len() < MAX_ERROR_BYTES + 100, "{} bytes", err.len());
            server.join().unwrap();
        }
        let long = format!(r#"{{"ok":false,"error":"x{}"}}"#, "\u{e9}".repeat(5000));
        assert!(parse_checkin_json(&long).unwrap_err().len() < MAX_ERROR_BYTES + 100);
        assert!(parse_manifest_json(&long).unwrap_err().len() < MAX_ERROR_BYTES + 100);
    }
}
