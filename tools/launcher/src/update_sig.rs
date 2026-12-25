//! (afterglow) Ed25519 signature over the exact bytes of `afterglow-manifest.json`, so the sha256 the launcher trusts
//! does not come solely from the release feed hosting the asset it describes.
use base64::engine::general_purpose::STANDARD;
use base64::Engine as _;
use ring::signature::{UnparsedPublicKey, ED25519};

/// Built-in update signing keys (raw 32-byte Ed25519 public keys). An empty list refuses every manifest: a build
/// that knows no key installs nothing by signature.
pub const UPDATE_PUBKEYS: &[[u8; 32]] = &[[
    0xf2, 0x5c, 0xda, 0x77, 0x32, 0x63, 0xb1, 0x91,
    0x27, 0x56, 0xde, 0x8b, 0xe2, 0x68, 0x27, 0x2e,
    0x37, 0x4e, 0xff, 0x97, 0xd3, 0x23, 0xc0, 0xda,
    0x0a, 0x63, 0x25, 0x8e, 0xad, 0x64, 0xe4, 0x6f,
]];

/// Verify `sig_b64` (base64 of the 64-byte Ed25519 signature) over `manifest` against the keys built into this binary.
pub fn verify_manifest(manifest: &[u8], sig_b64: &str) -> Result<(), String> {
    verify_with(UPDATE_PUBKEYS, manifest, sig_b64)
}

/// `verify_manifest` against an explicit key list; tests pass a generated key.
pub fn verify_with(keys: &[[u8; 32]], manifest: &[u8], sig_b64: &str) -> Result<(), String> {
    if keys.is_empty() {
        return Err("no update signing key is built in".to_string());
    }
    let sig = STANDARD
        .decode(sig_b64.trim())
        .map_err(|e| format!("update signature is not base64: {}", e))?;
    if sig.len() != 64 {
        return Err(format!("update signature is {} bytes, expected 64", sig.len()));
    }
    for key in keys {
        if UnparsedPublicKey::new(&ED25519, key).verify(manifest, &sig).is_ok() {
            return Ok(());
        }
    }
    Err("update signature does not match any built-in key".to_string())
}

#[cfg(test)]
mod tests {
    use super::*;
    use ring::rand::SystemRandom;
    use ring::signature::{Ed25519KeyPair, KeyPair};

    const MANIFEST: &[u8] = br#"{"version":"0.3.6","channel":"stable","commit_time":1767225600}"#;

    fn signer() -> (Ed25519KeyPair, [u8; 32]) {
        let pkcs8 = Ed25519KeyPair::generate_pkcs8(&SystemRandom::new()).unwrap();
        let pair = Ed25519KeyPair::from_pkcs8(pkcs8.as_ref()).unwrap();
        let mut key = [0u8; 32];
        key.copy_from_slice(pair.public_key().as_ref());
        (pair, key)
    }

    fn sig_of(pair: &Ed25519KeyPair, msg: &[u8]) -> String {
        STANDARD.encode(pair.sign(msg).as_ref())
    }

    #[test]
    fn good_signature_passes() {
        let (pair, key) = signer();
        assert_eq!(verify_with(&[key], MANIFEST, &sig_of(&pair, MANIFEST)), Ok(()));
        assert_eq!(verify_with(&[key], MANIFEST, &(sig_of(&pair, MANIFEST) + "\n")), Ok(()));
    }

    #[test]
    fn flipped_manifest_byte_fails() {
        let (pair, key) = signer();
        let mut tampered = MANIFEST.to_vec();
        tampered[3] ^= 1;
        assert!(verify_with(&[key], &tampered, &sig_of(&pair, MANIFEST)).is_err());
    }

    #[test]
    fn flipped_signature_byte_fails() {
        let (pair, key) = signer();
        let sig = pair.sign(MANIFEST);
        let mut bytes = sig.as_ref().to_vec();
        bytes[0] ^= 1;
        assert!(verify_with(&[key], MANIFEST, &STANDARD.encode(&bytes)).is_err());
    }

    #[test]
    fn wrong_key_fails() {
        let (pair, _) = signer();
        let (_, other) = signer();
        assert!(verify_with(&[other], MANIFEST, &sig_of(&pair, MANIFEST)).is_err());
    }

    #[test]
    fn empty_key_list_fails() {
        let (pair, _) = signer();
        assert_eq!(verify_with(&[], MANIFEST, &sig_of(&pair, MANIFEST)), Err("no update signing key is built in".to_string()));
    }

    #[test]
    fn built_in_key_refuses_a_foreign_key() {
        let (pair, _) = signer();
        assert_eq!(UPDATE_PUBKEYS.len(), 1);
        assert!(verify_manifest(MANIFEST, &sig_of(&pair, MANIFEST)).is_err());
    }

    #[test]
    fn malformed_base64_fails() {
        let (_, key) = signer();
        for bad in ["", "not base64!", "@@@@", "AAAA", "AAAA===="] {
            assert!(verify_with(&[key], MANIFEST, bad).is_err(), "{:?}", bad);
        }
    }

    // Signed by `openssl pkeyutl -sign -rawin` (what CI runs), so openssl's output is what ring accepts.
    #[test]
    fn openssl_signed_manifest_verifies() {
        let mut key = [0u8; 32];
        key.copy_from_slice(&hex_bytes("a49efaa543a58a67f19c75a9cbaa4b451de275c7d677608599d8a8fa66de9f6b"));
        assert_eq!(verify_with(&[key], MANIFEST, "ZQdbgi7nUyUWzBUXh6k76UdrQRz3dAOPQIYRTM15qoBT7yooSbeD03P/CgEXSHQIppaS22kg3KcknhYClmeuCA=="), Ok(()));
    }

    fn hex_bytes(s: &str) -> Vec<u8> {
        (0..s.len()).step_by(2).map(|i| u8::from_str_radix(&s[i..i + 2], 16).unwrap()).collect()
    }
}
