// SPDX-License-Identifier: GPL-3.0-only
//! Verify the release before publishing an installer. Installation is manual.
use ed25519_dalek::{Signature, VerifyingKey};
use reqwest::{Client, Url};
use semver::Version;
use serde::Deserialize;
use sha2::{Digest, Sha256};
use std::{
    env::consts::{ARCH, OS},
    fs,
    io::Write,
    time::Duration,
};

type Result<T> = std::result::Result<T, String>;
const INVALID: &str = "Invalid PlusMC release manifest.";
const NETWORK: &str = "Could not download the PlusMC update.";
#[derive(Deserialize)]
struct Envelope {
    manifest: String,
    signature: String,
}
#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct Release {
    product: String,
    version: String,
    target: String,
    url: String,
    size: u64,
    sha256: String,
}
fn verify(data: &[u8], key: &VerifyingKey, feed: &Url) -> Result<Option<Release>> {
    let envelope: Envelope = serde_json::from_slice(data).map_err(|_| INVALID)?;
    let signature = Signature::from_slice(&hex::decode(envelope.signature).map_err(|_| INVALID)?)
        .map_err(|_| INVALID)?;
    key.verify_strict(envelope.manifest.as_bytes(), &signature)
        .map_err(|_| "Invalid PlusMC signature.")?;
    let r: Release = serde_json::from_str(&envelope.manifest).map_err(|_| INVALID)?;
    let url = Url::parse(&r.url).map_err(|_| INVALID)?;
    let version = Version::parse(&r.version).map_err(|_| INVALID)?;
    if r.product != "plusmc"
        || r.target != format!("{OS}-{ARCH}")
        || !version.pre.is_empty()
        || !version.build.is_empty()
        || r.version.len() > 64
        || url.scheme() != "https"
        || url.origin() != feed.origin()
        || !url.path().ends_with(".dmg")
        || !(1..=512 * 1024 * 1024).contains(&r.size)
        || r.sha256.len() != 64
        || hex::decode(&r.sha256).is_err()
    {
        return Err(INVALID.into());
    }
    Ok((version > Version::parse(env!("CARGO_PKG_VERSION")).unwrap()).then_some(r))
}
fn integrity(r: &Release, len: u64, hash: Sha256) -> Result<()> {
    if len != r.size || hex::encode(hash.finalize()) != r.sha256 {
        return Err("Installer failed verification.".into());
    }
    Ok(())
}
async fn download(http: &Client, r: &Release, file: &mut fs::File) -> Result<()> {
    let mut res = http.get(&r.url).send().await.map_err(|_| NETWORK)?;
    if !res.status().is_success() {
        return Err(NETWORK.into());
    }
    let mut len = 0;
    let mut hash = Sha256::new();
    while let Some(chunk) = res.chunk().await.map_err(|_| NETWORK)? {
        len += chunk.len() as u64;
        if len > r.size {
            return Err(INVALID.into());
        }
        hash.update(&chunk);
        file.write_all(&chunk).map_err(|e| e.to_string())?;
    }
    integrity(r, len, hash)?;
    file.sync_all().map_err(|e| e.to_string())
}
pub async fn check() -> Result<String> {
    let (Some(feed), Some(key)) = (
        option_env!("PLUSMC_UPDATE_URL"),
        option_env!("PLUSMC_UPDATE_KEY"),
    ) else {
        return Err("This build has no PlusMC release channel configured.".into());
    };
    let feed = Url::parse(feed).map_err(|_| INVALID)?;
    let key = VerifyingKey::from_bytes(
        &hex::decode(key)
            .map_err(|_| INVALID)?
            .try_into()
            .map_err(|_| INVALID)?,
    )
    .map_err(|_| INVALID)?;
    let http = Client::builder()
        .https_only(true)
        .redirect(reqwest::redirect::Policy::none())
        .timeout(Duration::from_secs(180))
        .build()
        .map_err(|_| NETWORK)?;
    let mut res = http
        .get(feed.clone())
        .timeout(Duration::from_secs(15))
        .send()
        .await
        .map_err(|_| NETWORK)?;
    if !res.status().is_success() {
        return Err(NETWORK.into());
    }
    let mut data = Vec::new();
    while let Some(bytes) = res.chunk().await.map_err(|_| NETWORK)? {
        if data.len() + bytes.len() > 16384 {
            return Err(INVALID.into());
        }
        data.extend_from_slice(&bytes)
    }
    let Some(release) = verify(&data, &key, &feed)? else {
        return Ok("PlusMC is up to date.".into());
    };
    let dir = crate::native::root().join("updates");
    fs::create_dir_all(&dir).map_err(|e| e.to_string())?;
    let temp = dir.join(format!("{}.part", uuid::Uuid::new_v4()));
    let path = dir.join(format!("PlusMC-{}.dmg", release.version));
    let mut file = fs::File::create_new(&temp).map_err(|e| e.to_string())?;
    let result = download(&http, &release, &mut file).await;
    drop(file);
    if let Err(e) = result.and_then(|_| fs::rename(&temp, &path).map_err(|e| e.to_string())) {
        let _ = fs::remove_file(&temp);
        return Err(e);
    }
    let _ = open::that(dir);
    Ok(format!("Verified. Open {} to install.", path.display()))
}
#[cfg(test)]
mod tests {
    use super::*;
    use ed25519_dalek::{Signer, SigningKey};
    use serde_json::json;
    #[test]
    fn release_policy() {
        let key = SigningKey::from_bytes(&[7; 32]);
        let feed = Url::parse("https://example.org/feed").unwrap();
        let base = json!({"product":"plusmc","version":"999.0.0","target":format!("{OS}-{ARCH}"),"url":"https://example.org/installer.dmg","size":3,"sha256":hex::encode(Sha256::digest(b"abc"))});
        let signed = |value: &serde_json::Value| {
            let manifest = value.to_string();
            let signature = hex::encode(key.sign(manifest.as_bytes()).to_bytes());
            json!({"manifest":manifest,"signature":signature})
        };
        let read = |envelope: serde_json::Value| {
            verify(envelope.to_string().as_bytes(), &key.verifying_key(), &feed)
        };
        let r = read(signed(&base)).unwrap().unwrap();
        integrity(&r, 3, Sha256::new_with_prefix(b"abc")).unwrap();
        assert!(integrity(&r, 3, Sha256::new_with_prefix(b"abd")).is_err());
        assert!(integrity(&r, 2, Sha256::new_with_prefix(b"abc")).is_err());
        let mut changed = signed(&base);
        changed["manifest"] = json!("{}");
        assert!(read(changed).is_err());
        for (field, value) in [
            ("url", json!("https://invalid.org/a.dmg")),
            ("target", json!("other")),
            ("size", json!(0)),
            ("product", json!("other")),
        ] {
            let mut data = base.clone();
            data[field] = value;
            assert!(read(signed(&data)).is_err())
        }
        let mut older = base;
        older["version"] = json!("0.0.1");
        assert!(read(signed(&older)).unwrap().is_none());
    }
}
