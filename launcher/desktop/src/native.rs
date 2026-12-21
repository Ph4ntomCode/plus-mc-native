// SPDX-License-Identifier: GPL-3.0-only
use freya::elements::image::ImageHandle;
use std::{
    env,
    ffi::{CStr, CString, c_char, c_void},
    path::PathBuf,
    process::Stdio,
    time::{SystemTime, UNIX_EPOCH},
};
use tokio::{io::AsyncWriteExt, process::Command};
unsafe extern "C" {
    fn woodland_pixels(out: *mut u8, night: bool);
    fn fox_pixels(out: *mut u8);
    fn set_preferences(
        path: *const c_char,
        name: *const c_char,
        night: bool,
        client_id: *const c_char,
    ) -> bool;
    fn begin_login(id: *const c_char) -> *mut c_void;
    fn login_step(
        login: *mut c_void,
        out: *mut c_char,
        code: *const c_char,
        verifier: *const c_char,
        redirect: *const c_char,
    ) -> i32;
    fn end_login(login: *mut c_void);
}

pub fn art(night: Option<bool>) -> ImageHandle {
    render(night, false)
}
pub fn dim_art(night: bool) -> ImageHandle {
    render(Some(night), true)
}
fn render(night: Option<bool>, dim: bool) -> ImageHandle {
    let (w, h) = if night.is_some() {
        (320, 216)
    } else {
        (16, 16)
    };
    let mut bytes = vec![0; (w * h * 4) as usize];
    // Both C++ renderers fill exactly width * height RGBA pixels.
    unsafe {
        if let Some(night) = night {
            woodland_pixels(bytes.as_mut_ptr(), night)
        } else {
            fox_pixels(bytes.as_mut_ptr())
        }
    }
    // Preserve contrast under labels even when a scroll view changes layers.
    if dim {
        for pixel in bytes.chunks_exact_mut(4) {
            for (channel, base) in pixel.iter_mut().zip([17_u16, 23, 28]) {
                *channel = ((u16::from(*channel) + 5 * base) / 6) as u8;
            }
        }
    }
    ImageHandle::from_rgba(w, h, bytes.into(), skia_safe::AlphaType::Unpremul).unwrap()
}
pub fn root() -> PathBuf {
    PathBuf::from(env::var_os("HOME").expect("HOME is required")).join(".plusmc")
}
fn settings() -> PathBuf {
    root().join("launcher.toml")
}
pub fn preferences() -> (String, bool, String) {
    let data = std::fs::read_to_string(settings()).unwrap_or_default();
    let prefs = toml::from_str::<toml::Table>(&data).unwrap_or_default();
    let value = |k: &str| prefs.get(k).and_then(|v| v.as_str());
    (
        value("offline_name").unwrap_or("Alex").into(),
        matches!(value("theme"), Some("shallow-blue" | "horizon")),
        value("microsoft_client_id").unwrap_or_default().into(),
    )
}
pub fn valid_name(name: &str) -> bool {
    (1..=16).contains(&name.len()) && name.bytes().all(|c| c.is_ascii_alphanumeric() || c == b'_')
}
pub fn save(name: &str, night: bool) -> Result<(), String> {
    if !valid_name(name) {
        return Err("Use 1–16 letters, numbers or underscores.".into());
    }
    let path = CString::new(settings().as_os_str().as_encoded_bytes()).unwrap();
    let name = CString::new(name).unwrap();
    if unsafe { set_preferences(path.as_ptr(), name.as_ptr(), night, std::ptr::null()) } {
        Ok(())
    } else {
        Err("Could not save launcher.toml. Check the file and its permissions.".into())
    }
}
pub fn managed_id() -> Option<String> {
    env::var("PLUSMC_MICROSOFT_CLIENT_ID")
        .ok()
        .filter(|s| !s.is_empty())
        .or_else(|| {
            option_env!("PLUSMC_MICROSOFT_CLIENT_ID")
                .filter(|s| !s.is_empty())
                .map(String::from)
        })
}
pub fn application_id(input: &str) -> Result<String, String> {
    uuid::Uuid::parse_str(input.trim())
        .ok()
        .filter(|id| !id.is_nil())
        .map(|id| id.to_string())
        .ok_or_else(|| "Enter the public application ID in UUID format.".into())
}
pub fn save_id(input: &str) -> Result<String, String> {
    let value = if input.trim().is_empty() {
        String::new()
    } else {
        application_id(input)?
    };
    let path = CString::new(settings().as_os_str().as_encoded_bytes()).unwrap();
    let id = CString::new(value.as_str()).unwrap();
    if unsafe { set_preferences(path.as_ptr(), std::ptr::null(), false, id.as_ptr()) } {
        Ok(value)
    } else {
        Err("Could not save the application ID in launcher.toml.".into())
    }
}
#[derive(Clone, PartialEq)]
pub struct Profile {
    pub name: String,
    pub id: String,
    expires: u64,
    pub token: String,
}
impl Profile {
    pub(crate) fn parse(line: &str) -> Option<Self> {
        let mut fields = line.split_whitespace();
        let profile = Self {
            name: fields.next()?.into(),
            id: fields.next()?.into(),
            expires: fields.next()?.parse().ok()?,
            token: fields.next()?.into(),
        };
        (fields.next().is_none()
            && valid_name(&profile.name)
            && uuid::Uuid::parse_str(&profile.id).is_ok())
        .then_some(profile)
    }
    pub fn valid(&self) -> bool {
        self.expires
            > SystemTime::now()
                .duration_since(UNIX_EPOCH)
                .unwrap_or_default()
                .as_secs()
    }
    pub(crate) fn record(&self) -> String {
        format!(
            "{} {} {} {}\n",
            self.name, self.id, self.expires, self.token
        )
    }
}
struct Login(*mut c_void);
impl Drop for Login {
    fn drop(&mut self) {
        unsafe { end_login(self.0) }
    }
}
#[derive(Clone, PartialEq)]
pub struct Challenge {
    pub code: String,
    pub url: String,
}
pub fn login(
    id: String,
    events: tokio::sync::mpsc::UnboundedSender<Challenge>,
    grant: Option<(CString, CString)>,
) -> Result<Profile, String> {
    let id = application_id(&id)?;
    let id = CString::new(id).map_err(|_| "Invalid application ID")?;
    let handle = Login(unsafe { begin_login(id.as_ptr()) });
    if handle.0.is_null() {
        return Err("Cannot start sign-in".into());
    }
    let mut sent = false;
    while !events.is_closed() {
        let mut buf = [0 as c_char; 16384];
        let null = std::ptr::null();
        #[cfg(target_os = "macos")]
        let redirect = crate::popup::REDIRECT.as_ptr();
        #[cfg(not(target_os = "macos"))]
        let redirect = null;
        let (code, verifier) = grant
            .as_ref()
            .map_or((null, null), |(c, v)| (c.as_ptr(), v.as_ptr()));
        let delay = unsafe { login_step(handle.0, buf.as_mut_ptr(), code, verifier, redirect) };
        let line = unsafe { CStr::from_ptr(buf.as_ptr()) }
            .to_string_lossy()
            .into_owned();
        if delay < 0 {
            return Err(if line.is_empty() {
                "Sign-in failed".into()
            } else {
                line
            });
        }
        if delay == 0 {
            return Profile::parse(&line)
                .filter(Profile::valid)
                .ok_or("Invalid profile".into());
        }
        if !sent {
            let (code, url) = line
                .split_once(' ')
                .ok_or("Invalid Microsoft sign-in response")?;
            events
                .send(Challenge {
                    code: code.into(),
                    url: url.into(),
                })
                .map_err(|_| "Sign-in cancelled")?;
            sent = true;
        }
        for _ in 0..delay.saturating_mul(5) {
            if events.is_closed() {
                return Err("Sign-in cancelled".into());
            }
            std::thread::sleep(std::time::Duration::from_millis(200));
        }
    }
    Err("Sign-in cancelled".into())
}
#[derive(Clone, Copy, PartialEq)]
pub enum Target {
    Title,
    Multiplayer,
}
fn args(target: Target, name: &str, online: bool) -> Vec<String> {
    let mut args = [
        "--window",
        "--launcher-menu",
        "--name",
        name,
        "--launcher-settings",
    ]
    .map(String::from)
    .to_vec();
    args.push(settings().to_string_lossy().into_owned());
    if target == Target::Multiplayer {
        args.extend(["--menu-screen".into(), "multiplayer".into()]);
    }
    if online {
        args.push("--online-stdin".into());
    }
    args
}
pub async fn run(target: Target, offline: String, profile: Option<Profile>) -> Result<(), String> {
    if profile.as_ref().is_some_and(|p| !p.valid()) {
        return Err("Your profile expired. Sign in again.".into());
    }
    let name = profile
        .as_ref()
        .map_or(offline.as_str(), |p| p.name.as_str());
    if !valid_name(name) {
        return Err("Check your player name in Profile.".into());
    }
    let exe = "plusmc-client";
    let path = env::current_exe()
        .map_err(|e| e.to_string())?
        .with_file_name(exe);
    if path.is_symlink() || !path.is_file() {
        return Err(format!("Missing bundled {exe}"));
    }
    let mut command = Command::new(path);
    command.args(args(target, name, profile.is_some()));
    #[cfg(debug_assertions)]
    if profile.is_none()
        && env::var_os("PLUSMC_SMOKE_CLIENT").is_some()
        && let Some(dir) = env::var_os("PLUSMC_SCREENSHOT_DIR")
    {
        command
            .args(["--frames", "5", "--cache"])
            .arg(PathBuf::from(dir).join("index"));
        if target == Target::Title {
            command.arg("--multiplayer-smoke");
        }
    }
    let mut child = command
        .stdin(if profile.is_some() {
            Stdio::piped()
        } else {
            Stdio::null()
        })
        .spawn()
        .map_err(|e| e.to_string())?;
    if let Some(p) = profile {
        child
            .stdin
            .take()
            .unwrap()
            .write_all(p.record().as_bytes())
            .await
            .map_err(|e| e.to_string())?;
    }
    let status = child.wait().await.map_err(|e| e.to_string())?;
    if status.success() {
        Ok(())
    } else {
        Err(format!(
            "{exe} closed with {status}. Check the installed game profile."
        ))
    }
}
#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn public_id_and_offline_preferences_are_independent() {
        let file = env::temp_dir().join(format!("plusmc-{}.toml", uuid::Uuid::new_v4()));
        let path = CString::new(file.as_os_str().as_encoded_bytes()).unwrap();
        let id = c"12345678-abcd-4567-abcd-0123456789ab";
        let write_id = |value: &CStr| unsafe {
            set_preferences(path.as_ptr(), std::ptr::null(), false, value.as_ptr())
        };
        let read = || {
            std::fs::read_to_string(&file)
                .unwrap()
                .parse::<toml::Table>()
                .unwrap()
        };
        assert!(write_id(id));
        assert!(unsafe {
            set_preferences(path.as_ptr(), c"Nova".as_ptr(), true, std::ptr::null())
        });
        assert_eq!(read()["microsoft_client_id"].as_str(), id.to_str().ok());
        assert!(write_id(c""));
        let prefs = read();
        assert!(!prefs.contains_key("microsoft_client_id"));
        assert_eq!(prefs["theme"].as_str(), Some("shallow-blue"));
        assert_eq!(prefs["offline_name"].as_str(), Some("Nova"));
        std::fs::remove_file(file).unwrap();
    }
    #[test]
    fn dispatch() {
        let title = args(Target::Title, "Alex", false);
        assert!(title.iter().any(|a| a == "--launcher-menu"));
        assert!(
            !title
                .iter()
                .any(|a| matches!(a.as_str(), "--connect" | "--menu-screen" | "--online-stdin"))
        );
        assert!(args(Target::Multiplayer, "Alex", true).ends_with(&[
            "--menu-screen".into(),
            "multiplayer".into(),
            "--online-stdin".into()
        ]));
    }
    #[test]
    fn identity() {
        assert!(application_id("00000000-0000-0000-0000-000000000000").is_err());
        assert!(application_id("invalid").is_err());
        assert_eq!(
            application_id(" 12345678123412341234123456789abc ").unwrap(),
            "12345678-1234-1234-1234-123456789abc"
        );
        assert!(
            !Profile::parse("Alex 12345678123412341234123456789abc 1 test")
                .unwrap()
                .valid()
        );
        assert!(!valid_name("a b"));
        assert!(!valid_name("--name"));
        assert!(valid_name("Alex_5"));
        assert!(Profile::parse("Alex bad 123 xyz").is_none());
    }
}
