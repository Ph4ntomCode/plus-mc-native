// SPDX-License-Identifier: GPL-3.0-only
//! System-hosted Microsoft sign-in. Only the callback reaches the launcher.
use base64::prelude::{BASE64_URL_SAFE_NO_PAD, Engine};
use reqwest::Url;
use sha2::{Digest, Sha256};
use std::ffi::{CStr, CString, c_char, c_void};
use tokio::sync::oneshot;

pub const REDIRECT: &CStr = c"msauth.dev.plusmc.launcher://auth";
const INVALID: &str = "Invalid Microsoft sign-in response. Please try again.";
const UNAVAILABLE: &str = "Could not open Microsoft sign-in. Try a device code instead.";
type Response = Result<String, String>;
unsafe extern "C" {
    fn popup_start(url: *const c_char, sender: *mut c_void);
    pub fn popup_cancel();
}

// macos.m consumes the boxed sender exactly once on completion, cancellation or startup failure.
#[unsafe(no_mangle)]
unsafe extern "C" fn popup_result(sender: *mut c_void, url: *const c_char, status: i32) {
    let sender = unsafe { Box::from_raw(sender.cast::<oneshot::Sender<Response>>()) };
    let result = match status {
        0 if !url.is_null() => Ok(unsafe { CStr::from_ptr(url) }
            .to_string_lossy()
            .into_owned()),
        1 => Err("Microsoft sign-in cancelled.".into()),
        _ => Err(UNAVAILABLE.into()),
    };
    let _ = sender.send(result);
}

fn authorization(id: &str, state: &str, verifier: &str) -> Url {
    let mut url =
        Url::parse("https://login.microsoftonline.com/consumers/oauth2/v2.0/authorize").unwrap();
    let challenge = BASE64_URL_SAFE_NO_PAD.encode(Sha256::digest(verifier.as_bytes()));
    url.query_pairs_mut().extend_pairs([
        ("client_id", id),
        ("response_type", "code"),
        ("response_mode", "query"),
        ("redirect_uri", REDIRECT.to_str().unwrap()),
        ("scope", "XboxLive.signin"),
        ("prompt", "select_account"),
        ("state", state),
        ("code_challenge_method", "S256"),
        ("code_challenge", &challenge),
    ]);
    url
}
fn callback(url: &str, expected: &str) -> Response {
    let (base, _) = url.split_once('?').ok_or(INVALID)?;
    if base != REDIRECT.to_str().unwrap() || url.contains('#') {
        return Err(INVALID.into());
    }
    let url = Url::parse(url).map_err(|_| INVALID)?;
    let (mut state, mut code, mut denied) = (None, None, false);
    for (key, value) in url.query_pairs() {
        match key.as_ref() {
            "state" if state.is_none() => state = Some(value),
            "code" if code.is_none() && !value.is_empty() => code = Some(value.into_owned()),
            "state" | "code" => return Err(INVALID.into()),
            "error" => denied = true,
            _ => {}
        }
    }
    if state.as_deref() != Some(expected) {
        return Err(INVALID.into());
    }
    if denied {
        return Err("Microsoft did not authorize sign-in.".into());
    }
    code.ok_or_else(|| INVALID.into())
}

pub async fn authorize(id: &str) -> Result<(CString, CString), String> {
    let state = hex::encode(rand::random::<[u8; 32]>());
    let verifier = hex::encode(rand::random::<[u8; 32]>());
    let url = CString::new(authorization(id, &state, &verifier).as_str()).unwrap();
    let (tx, rx) = oneshot::channel::<Response>();
    unsafe { popup_start(url.as_ptr(), Box::into_raw(Box::new(tx)).cast()) };
    let response = rx.await.map_err(|_| UNAVAILABLE)??;
    let code = callback(&response, &state)?;
    Ok((
        CString::new(code).map_err(|_| INVALID)?,
        CString::new(verifier).unwrap(),
    ))
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn pkce_matches_rfc7636() {
        let verifier = "dBjftJeZ4CVP-mB92K27uhbUJU1p1r_wW1gFWFOEjXk";
        let url = authorization("example", "state", verifier);
        assert!(!url.as_str().contains(verifier));
        assert!(
            url.query_pairs().any(|(k, v)| k == "code_challenge"
                && v == "E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM")
        );
    }
    #[test]
    fn callback_is_bound_to_one_attempt() {
        let redirect = REDIRECT.to_str().unwrap();
        assert_eq!(
            callback(&format!("{redirect}?state=ok&code=a%2Bb"), "ok").unwrap(),
            "a+b"
        );
        for tail in [
            "/other?state=ok&code=x",
            "?state=no&code=x",
            "?code=x",
            "?state=ok&code=x&code=y",
            "?state=ok&code=x&error=denied",
            "?state=ok&code=x#fragment",
            "?state=ok&state=no&code=x",
        ] {
            assert!(callback(&format!("{redirect}{tail}"), "ok").is_err());
        }
    }
}
