// SPDX-License-Identifier: GPL-3.0-only
//! Browse uses the game’s saved servers and the headless signed-pack engine.
use super::{App, Page, Profile, button, line, native, row};
use freya::prelude::*;
use serde::Deserialize;
use serde_json::{Value, json};
use std::{
    ffi::{CStr, CString, c_char},
    path::Path,
    process::Stdio,
};
use tokio::{io::AsyncWriteExt, process::Command};

unsafe extern "C" {
    fn server_store(
        root: *const c_char,
        edit: *const c_char,
        out: *mut c_char,
        size: usize,
    ) -> bool;
    #[cfg(target_os = "macos")]
    fn choose_public_key(out: *mut c_char, size: usize) -> bool;
    #[cfg(target_os = "macos")]
    fn choose_catalog(out: *mut c_char, size: usize) -> bool;
    #[cfg(target_os = "macos")]
    fn choose_catalog_key(out: *mut c_char, size: usize) -> bool;
}
#[derive(Default, Clone, PartialEq, Deserialize)]
pub struct Store {
    cache: String,
    selected: String,
    servers: Vec<Server>,
    revisions: Vec<String>,
    active: String,
}
#[derive(Clone, PartialEq, Deserialize)]
struct Server {
    name: String,
    host: String,
    port: u16,
    #[serde(default)]
    keys: Vec<String>,
    #[serde(default)]
    catalog: String,
    #[serde(default)]
    catalog_key: String,
    #[serde(default)]
    signer: String,
    status: String,
    id: String,
    version: String,
    revision: String,
    required: bool,
}
impl Server {
    fn address(&self) -> String {
        format!("{}:{}", self.host, self.port)
    }
}
impl Store {
    fn selected(&self) -> Option<&Server> {
        self.servers.iter().find(|s| s.address() == self.selected)
    }
    fn load(root: &Path, edit: Option<Value>) -> Result<Self, String> {
        let dir = CString::new(root.as_os_str().as_encoded_bytes()).unwrap();
        let edit = edit.map(|e| CString::new(e.to_string()).unwrap());
        let mut buf = vec![0 as c_char; 1024 * 1024];
        if !unsafe {
            server_store(
                dir.as_ptr(),
                edit.as_ref().map_or(std::ptr::null(), |e| e.as_ptr()),
                buf.as_mut_ptr(),
                buf.len(),
            )
        } {
            return Err("Could not read or update server preferences. Check servers.toml and launcher.toml.".into());
        }
        serde_json::from_slice(unsafe { CStr::from_ptr(buf.as_ptr()) }.to_bytes())
            .map_err(|_| "Invalid server preferences.".into())
    }
}
#[derive(Clone, Copy, PartialEq)]
pub enum Action {
    Check,
    Install,
    InstallApproved,
    Rollback,
    Remove,
}
fn revision(s: &str) -> bool {
    s.len() == 64
        && s.bytes()
            .all(|c| c.is_ascii_hexdigit() && !c.is_ascii_uppercase())
}
fn arguments(
    server: &Server,
    cache: &str,
    action: Action,
    name: &str,
    online: bool,
) -> Result<Vec<String>, String> {
    let mut args = vec![
        "--host".into(),
        server.host.clone(),
        "--port".into(),
        server.port.to_string(),
        "--cache".into(),
        cache.into(),
        "--json".into(),
    ];
    if matches!(
        action,
        Action::Check | Action::Install | Action::InstallApproved
    ) {
        if !native::valid_name(name) {
            return Err("Check your player name in Profile.".into());
        }
        args.extend(["--name".into(), name.into()]);
        if online {
            args.push("--online-stdin".into())
        }
    }
    if !server.catalog.is_empty() {
        args.extend(["--catalog".into(), server.catalog.clone()]);
    }
    if !server.catalog_key.is_empty() {
        args.extend(["--catalog-key".into(), server.catalog_key.clone()]);
    }
    if action != Action::Check {
        for key in &server.keys {
            if !key.is_empty() {
                args.extend(["--key".into(), key.clone()]);
            }
        }
    }
    match action {
        Action::Check => args.extend(["--inspect".into(), "--timeout".into(), "5000".into()]),
        Action::Install | Action::InstallApproved => {
            if server.keys.is_empty() || !revision(&server.revision) || server.status != "online" {
                return Err("Check the offer and choose a trusted key first.".into());
            }
            args.extend([
                "--accept".into(),
                "--expect-revision".into(),
                server.revision.clone(),
            ]);
            if action == Action::InstallApproved {
                args.push("--approve-trust-change".into());
            }
        }
        Action::Rollback => args.push("--rollback".into()),
        Action::Remove => args.push("--remove".into()),
    }
    Ok(args)
}
fn offer(server: &Server, report: &Value) -> Result<Value, String> {
    let invalid = "Invalid server pack offer.";
    if report["offered"] == false {
        return Ok(
            json!({"server":server.address(),"revision":"","id":"","version":"","required":false,"signer":""}),
        );
    }
    let hash = report["revision"]
        .as_str()
        .filter(|v| revision(v))
        .ok_or(invalid)?;
    let packs = report["packs"]
        .as_array()
        .filter(|p| !p.is_empty())
        .ok_or(invalid)?;
    let id = packs[0]["id"]
        .as_str()
        .filter(|v| !v.is_empty())
        .ok_or(invalid)?;
    let mut version = packs[0]["version"].as_str().ok_or(invalid)?.to_string();
    if packs.len() > 1 {
        version.push_str(&format!(" + {} more", packs.len() - 1));
    }
    let required = report["required"].as_bool().ok_or(invalid)?;
    if report["offered"] != true {
        return Err(invalid.into());
    }
    Ok(
        json!({"server":server.address(),"revision":hash,"id":id,"version":version,"required":required,"signer":""}),
    )
}
fn failure_from_report(report: &Value, stderr: &str) -> String {
    let message = report["error"]
        .as_str()
        .or_else(|| report["reason"].as_str())
        .unwrap_or(stderr.trim());
    let message: String = if message.is_empty() {
        "Pack operation failed.".into()
    } else {
        message.chars().take(96).collect()
    };
    if report["error_code"] == "identity_change_required" {
        format!("identity_change_required:{message}")
    } else {
        message
    }
}

fn verified_signers(report: &Value) -> String {
    let mut signers: Vec<String> = Vec::new();
    let add = |signers: &mut Vec<String>, signer: &str| {
        if revision(signer) && !signers.iter().any(|s| s == signer) {
            signers.push(signer.to_string());
        }
    };
    if let Some(list) = report["signers"].as_array() {
        for item in list {
            if let Some(signer) = item["signer"].as_str() {
                add(&mut signers, signer);
            }
        }
    }
    if signers.is_empty() {
        if let Some(signer) = report["signer"].as_str() {
            add(&mut signers, signer);
        }
    }
    signers.join(", ")
}

async fn run(
    server: Server,
    cache: String,
    action: Action,
    offline: String,
    profile: Option<Profile>,
) -> Result<Option<Value>, String> {
    let profile = profile.filter(|_| {
        matches!(
            action,
            Action::Check | Action::Install | Action::InstallApproved
        )
    });
    let name = profile
        .as_ref()
        .map_or(offline.as_str(), |p| p.name.as_str());
    let args = arguments(&server, &cache, action, name, profile.is_some())?;
    let path = std::env::current_exe()
        .map_err(|e| e.to_string())?
        .with_file_name("plusmc-launch");
    if path.is_symlink() || !path.is_file() {
        return Err("Missing bundled pack engine.".into());
    }
    let mut child = Command::new(path)
        .args(args)
        .stdin(if profile.is_some() {
            Stdio::piped()
        } else {
            Stdio::null()
        })
        .stdout(Stdio::piped())
        .stderr(Stdio::piped())
        .kill_on_drop(true)
        .spawn()
        .map_err(|e| e.to_string())?;
    if let Some(p) = profile {
        child
            .stdin
            .take()
            .unwrap()
            .write_all(p.record().as_bytes())
            .await
            .map_err(|_| "Could not pass the online profile.")?;
    }
    let output = child.wait_with_output().await.map_err(|e| e.to_string())?;
    let report: Value = serde_json::from_slice(&output.stdout).unwrap_or_default();
    if !output.status.success() || report["ok"] != true {
        let detail = String::from_utf8_lossy(&output.stderr);
        let mut message = failure_from_report(&report, &detail);
        if message.starts_with("identity_change_required:") {
            let signers = verified_signers(&report);
            if !signers.is_empty() {
                message.push('\n');
                message.push_str(&signers);
            }
        }
        return Err(message);
    }
    match action {
        Action::Check => offer(&server, &report).map(Some),
        Action::Install | Action::InstallApproved
            if report["installed"] != true || report["active"] != server.revision =>
        {
            Err("The pack changed. Check the offer again.".into())
        }
        Action::Install | Action::InstallApproved | Action::Rollback | Action::Remove => {
            let signer = verified_signers(&report);
            Ok(Some(json!({"server":server.address(),"signer":signer})))
        }
    }
}
impl App {
    pub fn reload_mods(mut self, edit: Option<Value>) {
        self.confirm.set(None);
        self.approval_signers.set(Vec::new());
        match Store::load(&native::root(), edit) {
            Ok(store) => self.mods.set(store),
            Err(e) => {
                self.mods.set(Store::default());
                self.status.set(e);
            }
        }
    }
    fn pack(mut self, action: Action) {
        if !self.can_launch() {
            return;
        }
        if matches!(
            action,
            Action::Check | Action::Install | Action::InstallApproved
        ) && self.check_expiry()
        {
            self.go(Page::Profile);
            return;
        }
        let Some(server) = self.mods.peek().selected().cloned() else {
            return;
        };
        if matches!(action, Action::Remove | Action::Rollback)
            && *self.confirm.peek() != Some(action)
        {
            self.confirm.set(Some(action));
            return;
        }
        if action == Action::InstallApproved && *self.confirm.peek() != Some(action) {
            return;
        }
        let cache = self.mods.peek().cache.clone();
        let name = self.name.peek().clone();
        let profile = self.online.peek().clone();
        self.confirm.set(None);
        self.busy.set(true);
        self.status.set(
            match action {
                Action::Check => "Checking server…",
                Action::Install | Action::InstallApproved => "Verifying and installing…",
                _ => "Updating revisions…",
            }
            .into(),
        );
        spawn(async move {
            let result = run(server, cache, action, name, profile).await;
            self.busy.set(false);
            match result {
                Ok(edit) => {
                    self.status.set(
                        match action {
                            Action::Check => "Server checked",
                            Action::Install | Action::InstallApproved => {
                                "Pack verified and installed"
                            }
                            Action::Rollback => "Rolled back",
                            Action::Remove => "Revision removed",
                        }
                        .into(),
                    );
                    self.reload_mods(edit);
                }
                Err(e) => {
                    if let Some(rest) = e.strip_prefix("identity_change_required:") {
                        let (message, signer_text) = rest.split_once('\n').unwrap_or((rest, ""));
                        let candidates: Vec<String> = signer_text
                            .split(", ")
                            .filter(|signer| revision(signer))
                            .map(str::to_string)
                            .collect();
                        self.approval_signers.set(candidates);
                        if action == Action::Install {
                            self.confirm.set(Some(Action::InstallApproved));
                        }
                        self.status.set(message.chars().take(96).collect());
                    } else {
                        self.approval_signers.set(Vec::new());
                        self.status.set(e);
                    }
                }
            }
        });
    }
}
pub fn panel(mut app: App) -> impl IntoElement {
    let store = app.mods.read();
    let ready = app.can_launch();
    let body = rect().width(Size::fill()).spacing(16.);
    let Some(server) = store.selected() else {
        return body
            .child(line(
                "Add a server in the game’s server list, then return here to check for mods.",
                16.,
            ))
            .child(button("Reload servers", move || app.reload_mods(None)).enabled(ready));
    };
    let mut list = rect()
        .width(Size::px(255.))
        .spacing(8.)
        .child(line("Saved servers", 17.));
    for s in &store.servers {
        let address = s.address();
        let selected = address == store.selected;
        let item = button(s.name.chars().take(22).collect::<String>(), move || {
            app.status.set(String::new());
            app.reload_mods(Some(json!({"server":address})))
        })
        .enabled(ready);
        list = list.child(if selected { item.primary() } else { item });
    }
    let addr = server.address();
    let key_addr = addr.clone();
    let catalog_addr = addr.clone();
    let root_addr = addr.clone();
    let mut details = rect()
        .width(Size::flex(1.))
        .spacing(14.)
        .padding(22.)
        .corner_radius(16.)
        .background(Color::from_argb(175, 17, 23, 28))
        .child(line(server.name.clone(), 23.))
        .child(line(addr.clone(), 15.));
    let known = revision(&server.revision) && server.status == "online";
    let installed = known && server.revision == store.active;
    let title = if known {
        format!(
            "{} {}  ·  {}",
            server.id,
            server.version,
            if server.required {
                "Required"
            } else {
                "Optional"
            }
        )
    } else if server.status == "no-content" {
        "This server offers no mods.".into()
    } else {
        "Check this server for a signed pack.".into()
    };
    details = details.child(line(title, 17.));
    if known {
        details = details.child(line(
            format!("Offered revision  ·  {}", &server.revision[..12]),
            14.,
        ));
    }
    let mut actions =
        row().child(button("Check for mods", move || app.pack(Action::Check)).enabled(ready));
    if known && !installed {
        actions = actions.child(
            button(
                if store.active.is_empty() {
                    "Install"
                } else {
                    "Update"
                },
                move || app.pack(Action::Install),
            )
            .primary()
            .enabled(ready && !server.keys.is_empty()),
        );
    }
    details = details.child(actions);
    #[cfg(target_os = "macos")]
    {
        let existing_keys = server.keys.clone();
        details = details.child(
            row().child(
                button("Add trusted key", move || {
                    let mut path = [0 as c_char; 4096];
                    if unsafe { choose_public_key(path.as_mut_ptr(), path.len()) } {
                        let key = unsafe { CStr::from_ptr(path.as_ptr()) }
                            .to_string_lossy()
                            .into_owned();
                        let mut selected = existing_keys.clone();
                        if !selected.iter().any(|k| k == &key) {
                            selected.push(key);
                        }
                        app.reload_mods(Some(json!({"server":key_addr,"keys":selected})));
                    }
                })
                .enabled(ready),
            ),
        );
    }
    {
        let existing_keys = server.keys.clone();
        let keyboard_address = server.address();
        details = details.child(
            row()
                .child(
                    Input::new(app.key_draft)
                        .placeholder("Path to author public key")
                        .width(Size::px(320.)),
                )
                .child(
                    button("Add trusted key", move || {
                        let key = app.key_draft.peek().trim().to_string();
                        if key.is_empty() {
                            return;
                        }
                        let mut selected = existing_keys.clone();
                        if !selected.iter().any(|candidate| candidate == &key) {
                            selected.push(key);
                        }
                        app.key_draft.set(String::new());
                        app.reload_mods(Some(json!({"server":keyboard_address,"keys":selected})));
                    })
                    .enabled(ready),
                ),
        );
    }
    if server.keys.is_empty() {
        details = details.child(line(
            "No trusted author key selected. Get each public key directly from the pack author.",
            14.,
        ));
    } else {
        let address = server.address();
        let key_rows = row()
            .child(line(
                format!("Trusted author keys · {}", server.keys.len()),
                14.,
            ))
            .child(
                button("Clear keys", move || {
                    app.reload_mods(Some(json!({"server":address,"keys":[]})))
                })
                .enabled(ready),
            );
        details = details.child(key_rows);
        for key in &server.keys {
            let name = Path::new(key)
                .file_name()
                .and_then(|s| s.to_str())
                .unwrap_or("trusted key");
            let remaining: Vec<String> =
                server.keys.iter().filter(|k| *k != key).cloned().collect();
            let address = server.address();
            details = details.child(
                row()
                    .child(line(format!("Trusted key · {name}"), 13.))
                    .child(
                        button("Remove", move || {
                            app.reload_mods(Some(json!({"server":address,"keys":remaining})))
                        })
                        .enabled(ready),
                    ),
            );
        }
    }
    #[cfg(target_os = "macos")]
    {
        let catalog_name = Path::new(&server.catalog)
            .file_name()
            .and_then(|s| s.to_str())
            .unwrap_or("No signed catalog selected");
        let mut catalogs = row()
            .child(
                button("Choose catalog", move || {
                    let mut path = [0 as c_char; 4096];
                    if unsafe { choose_catalog(path.as_mut_ptr(), path.len()) } {
                        let catalog = unsafe { CStr::from_ptr(path.as_ptr()) }.to_string_lossy();
                        app.reload_mods(Some(json!({"server":catalog_addr,"catalog":catalog})));
                    }
                })
                .enabled(ready),
            )
            .child(line(catalog_name, 14.));
        if !server.catalog.is_empty() {
            let address = server.address();
            catalogs = catalogs.child(
                button("Clear", move || {
                    app.reload_mods(Some(json!({"server":address,"catalog":""})))
                })
                .enabled(ready),
            );
        }
        details = details.child(catalogs);
        let root_name = Path::new(&server.catalog_key)
            .file_name()
            .and_then(|s| s.to_str())
            .unwrap_or("No catalog root key selected");
        let mut roots = row()
            .child(
                button("Choose root key", move || {
                    let mut path = [0 as c_char; 4096];
                    if unsafe { choose_catalog_key(path.as_mut_ptr(), path.len()) } {
                        let root = unsafe { CStr::from_ptr(path.as_ptr()) }.to_string_lossy();
                        app.reload_mods(Some(json!({"server":root_addr,"catalog_key":root})));
                    }
                })
                .enabled(ready),
            )
            .child(line(root_name, 14.));
        if !server.catalog_key.is_empty() {
            let address = server.address();
            roots = roots.child(
                button("Clear", move || {
                    app.reload_mods(Some(json!({"server":address,"catalog_key":""})))
                })
                .enabled(ready),
            );
        }
        details = details.child(roots);
    }
    let signers: Vec<&str> =
        server
            .signer
            .split(", ")
            .filter(|s| revision(s))
            .fold(Vec::new(), |mut acc, s| {
                if !acc.contains(&s) {
                    acc.push(s);
                }
                acc
            });
    if signers.is_empty() {
        details = details.child(line("Verified signers  ·  Not verified", 15.));
    } else {
        details = details.child(line(
            if signers.len() == 1 {
                "Verified signer".to_string()
            } else {
                format!("Verified signers · {}", signers.len())
            },
            15.,
        ));
        for (index, signer) in signers.iter().enumerate() {
            details = details.child(line(format!("{}. {signer}", index + 1), 13.));
        }
    }
    details = details.child(line(
        if store.active.is_empty() {
            "No active pack".into()
        } else {
            format!("Active revision  ·  {}", &store.active[..12])
        },
        16.,
    ));
    details = details.child(line(
        "Rollback floors protect this local profile. Clearing or deleting the profile/cache resets them.",
        12.,
    ));
    if let Some(action) = *app.confirm.read() {
        let prompt = if action == Action::Remove {
            "Remove this revision?"
        } else if action == Action::InstallApproved {
            "Trust change requires explicit approval. Approve and install?"
        } else {
            "Restore the previous revision?"
        };
        let mut prompt_box = rect().spacing(6.).child(line(prompt, 15.));
        if action == Action::InstallApproved {
            let candidates = app.approval_signers.read();
            if !candidates.is_empty() {
                prompt_box = prompt_box.child(line(
                    format!(
                        "Signer identities in this installation · {}",
                        candidates.len()
                    ),
                    14.,
                ));
                for (index, signer) in candidates.iter().enumerate() {
                    prompt_box = prompt_box.child(line(format!("{}. {signer}", index + 1), 13.));
                }
            }
        }
        details = details.child(
            prompt_box.child(
                row()
                    .child(button("Confirm", move || app.pack(action)).enabled(ready))
                    .child(button("Cancel", move || {
                        app.confirm.set(None);
                        app.approval_signers.set(Vec::new());
                    })),
            ),
        );
    } else if !store.revisions.is_empty() {
        details = details.child(
            row()
                .child(
                    button("Roll back", move || app.pack(Action::Rollback)).enabled(
                        ready
                            && !store.active.is_empty()
                            && store.revisions.len() > 1
                            && !server.keys.is_empty(),
                    ),
                )
                .child(button("Remove", move || app.pack(Action::Remove)).enabled(ready)),
        );
    }
    for hash in &store.revisions {
        if hash != &store.active {
            details = details.child(line(
                format!(
                    "Installed  ·  {}",
                    hash.chars().take(12).collect::<String>()
                ),
                14.,
            ));
        }
    }
    body.child(
        row()
            .width(Size::fill())
            .content(Content::Flex)
            .cross_align(Alignment::Start)
            .spacing(20.)
            .child(list)
            .child(details),
    )
}

#[cfg(test)]
mod tests {
    use super::*;

    // The real-engine and shell-stub tests both install a sibling executable
    // named plusmc-launch beside the test binary; serialize those tests.
    static ENGINE_LOCK: std::sync::Mutex<()> = std::sync::Mutex::new(());

    #[test]
    fn browse_preserves_other_servers_and_requires_a_checked_offer_and_key() {
        let root = std::env::temp_dir().join(uuid::Uuid::new_v4().to_string());
        std::fs::create_dir(&root).unwrap();
        std::fs::write(
            root.join("servers.toml"),
            r#"[[server]]
name = "First"
host = "one.example"
author_key = "/first.key"
[[server]]
name = "Second"
host = "::1"
port = 25566
"#,
        )
        .unwrap();
        let address = "::1:25566";
        let store = Store::load(&root, Some(json!({"server":address}))).unwrap();
        let s = store.selected().unwrap();
        assert_eq!(s.name, "Second");
        let args = arguments(s, &store.cache, Action::Check, "Alex", true).unwrap();
        assert!(args.iter().any(|a| a == "--online-stdin"));
        assert!(args.iter().any(|a| a == "--inspect"));
        assert!(
            !args
                .iter()
                .any(|a| a == "--launch" || a == "--accept" || a == "--view")
        );
        let hash = "a".repeat(64);
        let report = json!({"offered":true,"revision":hash,"required":true,"packs":[{"id":"test","version":"1"}]});
        let checked = Store::load(&root, Some(offer(s, &report).unwrap())).unwrap();
        assert!(
            arguments(
                checked.selected().unwrap(),
                &store.cache,
                Action::Install,
                "Alex",
                false
            )
            .is_err()
        );
        let keyed =
            Store::load(&root, Some(json!({"server":address,"key":"/key file.pub"}))).unwrap();
        assert_eq!(keyed.servers[0].keys, vec!["/first.key"]);
        assert_eq!(keyed.selected().unwrap().keys, vec!["/key file.pub"]);
        let multi = Store::load(
            &root,
            Some(json!({"server":address,"keys":["/key file.pub","/second.pub"]})),
        )
        .unwrap();
        let multi_args = arguments(
            multi.selected().unwrap(),
            &store.cache,
            Action::Install,
            "Alex",
            false,
        )
        .unwrap();
        assert!(
            multi_args
                .windows(2)
                .any(|w| w[0] == "--key" && w[1] == "/key file.pub")
        );
        assert!(
            multi_args
                .windows(2)
                .any(|w| w[0] == "--key" && w[1] == "/second.pub")
        );
        let persisted = Store::load(&root, None).unwrap();
        assert_eq!(
            persisted.selected().unwrap().keys,
            vec!["/key file.pub", "/second.pub"]
        );
        assert!(
            Store::load(
                &root,
                Some(json!({"server":address,"keys":["/dup","/dup"]}))
            )
            .is_err(),
            "duplicate keys must be rejected, not stored ambiguously"
        );
        assert!(
            Store::load(&root, Some(json!({"server":address,"keys":[""]}))).is_err(),
            "empty trusted keys must be rejected"
        );
        let rotated = Store::load(
            &root,
            Some(json!({"server":address,"keys":["/second.pub"]})),
        )
        .unwrap();
        assert_eq!(rotated.selected().unwrap().keys, vec!["/second.pub"]);
        assert_eq!(
            Store::load(&root, None).unwrap().selected().unwrap().keys,
            vec!["/second.pub"]
        );
        let removed = Store::load(&root, Some(json!({"server":address,"keys":[]}))).unwrap();
        assert!(removed.selected().unwrap().keys.is_empty());
        assert!(
            Store::load(&root, None)
                .unwrap()
                .selected()
                .unwrap()
                .keys
                .is_empty()
        );
        let restored = Store::load(
            &root,
            Some(json!({"server":address,"keys":["/key file.pub","/second.pub"]})),
        )
        .unwrap();
        assert_eq!(restored.selected().unwrap().keys.len(), 2);
        let selected = keyed.selected().unwrap();
        let args = arguments(selected, &store.cache, Action::Install, "Alex", false).unwrap();
        assert!(args.ends_with(&[
            "--key".into(),
            "/key file.pub".into(),
            "--accept".into(),
            "--expect-revision".into(),
            hash.clone()
        ]));
        for action in [Action::Rollback, Action::Remove] {
            let args = arguments(selected, &store.cache, action, "Alex", true).unwrap();
            assert!(!args.iter().any(|a| a == "--online-stdin"));
        }
        let cataloged = Store::load(
            &root,
            Some(json!({"server":address,"catalog":"/catalog.json","catalog_key":"/root.pem"})),
        )
        .unwrap();
        let selected = cataloged.selected().unwrap();
        let has = |args: &[String], flag: &str, value: &str| {
            args.iter()
                .position(|a| a == flag)
                .is_some_and(|i| args.get(i + 1).is_some_and(|v| v == value))
        };
        for action in [Action::Install, Action::Rollback, Action::Remove] {
            let args = arguments(selected, &store.cache, action, "Alex", false).unwrap();
            assert!(has(&args, "--catalog", "/catalog.json"));
            assert!(has(&args, "--catalog-key", "/root.pem"));
        }
        let approved = arguments(
            selected,
            &store.cache,
            Action::InstallApproved,
            "Alex",
            false,
        )
        .unwrap();
        assert!(approved.iter().any(|a| a == "--approve-trust-change"));
        let check = arguments(selected, &store.cache, Action::Check, "Alex", true).unwrap();
        assert!(has(&check, "--catalog", "/catalog.json"));
        let signer = "ab".repeat(32);
        let signed = Store::load(&root, Some(json!({"server":address,"signer":signer}))).unwrap();
        assert_eq!(signed.selected().unwrap().signer, signer);
        assert!(offer(selected, &json!({"offered":true,"revision":"invalid"})).is_err());
        assert_eq!(
            failure_from_report(
                &json!({"ok":false,"error":"signer changed","error_code":"identity_change_required"}),
                ""
            ),
            "identity_change_required:signer changed"
        );
        assert_eq!(
            failure_from_report(
                &json!({"ok":false,"error":"catalog revoked this author"}),
                ""
            ),
            "catalog revoked this author"
        );
        assert_eq!(
            failure_from_report(&json!({}), "engine failed"),
            "engine failed"
        );
        let aa = "aa".repeat(32);
        let bb = "bb".repeat(32);
        let cc = "cc".repeat(32);
        assert_eq!(
            verified_signers(&json!({"signers":[{"signer":aa},{"signer":bb},{"signer":aa}]})),
            format!("{aa}, {bb}")
        );
        assert_eq!(
            failure_from_report(&json!({"signer":"cc"}), ""),
            "Pack operation failed."
        );
        assert_eq!(verified_signers(&json!({"signer":cc})), cc);
        assert_eq!(verified_signers(&json!({"signer":"malformed"})), "");
        let cleared = Store::load(
            &root,
            Some(offer(selected, &json!({"offered":false})).unwrap()),
        )
        .unwrap();
        assert!(cleared.selected().unwrap().revision.is_empty());
        assert!(
            arguments(
                cleared.selected().unwrap(),
                &store.cache,
                Action::Install,
                "Alex",
                false
            )
            .is_err()
        );
        std::fs::remove_dir_all(&root).unwrap();
    }

    #[cfg(unix)]
    #[tokio::test]
    async fn run_forwards_catalog_flags_and_handles_approval_and_revocation_replies() {
        use std::os::unix::fs::PermissionsExt;
        let _guard = ENGINE_LOCK.lock().unwrap_or_else(|e| e.into_inner());
        let root = std::env::temp_dir().join(format!("plusmc-run-{}", uuid::Uuid::new_v4()));
        std::fs::create_dir(&root).unwrap();
        let args_file = root.join("args.txt");
        let reply = root.join("reply.json");
        let script = r#"#!/bin/sh
printf '%s\n' "$@" > "__ARGS__"
cat "__REPLY__"
exit __EXIT__
"#
        .replace("__ARGS__", &args_file.to_string_lossy())
        .replace("__REPLY__", &reply.to_string_lossy());
        let engine = std::env::current_exe()
            .unwrap()
            .with_file_name("plusmc-launch");
        std::fs::write(&engine, &script).unwrap();
        std::fs::set_permissions(&engine, std::fs::Permissions::from_mode(0o755)).unwrap();
        let server = Server {
            name: "Test".into(),
            host: "127.0.0.1".into(),
            port: 25565,
            keys: vec!["/author.pub".into(), "/backup.pub".into()],
            catalog: "/catalog.json".into(),
            catalog_key: "/root.pem".into(),
            signer: String::new(),
            status: "online".into(),
            id: "com.example.mod".into(),
            version: "1.0.0".into(),
            revision: "a".repeat(64),
            required: true,
        };
        let write_reply = |body: &Value, exit: u8| {
            std::fs::write(&reply, body.to_string()).unwrap();
            let with_exit = script.replace("__EXIT__", &exit.to_string());
            std::fs::write(&engine, with_exit).unwrap();
            std::fs::set_permissions(&engine, std::fs::Permissions::from_mode(0o755)).unwrap();
        };
        let args = || std::fs::read_to_string(&args_file).unwrap();
        let refusal_candidate = "dd".repeat(32);
        let refusal_candidate_2 = "ee".repeat(32);
        write_reply(
            &json!({
                "ok": false,
                "error": "package 'com.example.mod' signer changed",
                "error_code": "identity_change_required",
                "signers": [
                    {"signer": refusal_candidate},
                    {"signer": refusal_candidate_2},
                    {"signer": "malformed"}
                ]
            }),
            1,
        );
        let refused = run(
            server.clone(),
            "/cache".into(),
            Action::Install,
            "Alex".into(),
            None,
        )
        .await
        .unwrap_err();
        assert!(
            refused.starts_with("identity_change_required:"),
            "{refused}"
        );
        assert!(refused.contains(&refusal_candidate), "{refused}");
        assert!(refused.contains(&refusal_candidate_2), "{refused}");
        assert!(!refused.contains("malformed"), "{refused}");
        let install_args = args();
        assert!(install_args.contains("--catalog\n/catalog.json\n"));
        assert!(install_args.contains("--catalog-key\n/root.pem\n"));
        assert!(!install_args.contains("--approve-trust-change"));
        write_reply(
            &json!({"ok":false,"error":"catalog revoked this author"}),
            1,
        );
        let revoked = run(
            server.clone(),
            "/cache".into(),
            Action::InstallApproved,
            "Alex".into(),
            None,
        )
        .await
        .unwrap_err();
        assert_eq!(revoked, "catalog revoked this author");
        assert!(args().contains("--approve-trust-change"));
        let aa = "aa".repeat(32);
        let bb = "bb".repeat(32);
        let cc = "cc".repeat(32);
        write_reply(
            &json!({
                "ok": true, "installed": true, "active": server.revision,
                "signer": aa, "signers": [{"signer": aa}, {"signer": bb}, {"signer": aa}]
            }),
            0,
        );
        let installed = run(
            server.clone(),
            "/cache".into(),
            Action::InstallApproved,
            "Alex".into(),
            None,
        )
        .await
        .unwrap()
        .unwrap();
        assert_eq!(installed["signer"], format!("{aa}, {bb}"));
        assert!(args().contains("--key\n/author.pub\n--key\n/backup.pub\n"));
        write_reply(&json!({"ok":true,"signer":cc}), 0);
        let rolled = run(
            server,
            "/cache".into(),
            Action::Rollback,
            "Alex".into(),
            None,
        )
        .await
        .unwrap()
        .unwrap();
        assert_eq!(rolled["signer"], cc);
        assert!(args().contains("--rollback"));
        let _ = std::fs::remove_file(&engine);
        std::fs::remove_dir_all(&root).unwrap();
    }

    fn test_binary(env_name: &str, file_name: &str, repo: &Path) -> std::path::PathBuf {
        if let Some(path) = std::env::var_os(env_name) {
            let path = std::path::PathBuf::from(path);
            assert!(
                path.is_file(),
                "{env_name} does not point to a file: {path:?}"
            );
            return path;
        }
        let mut directories = Vec::new();
        if let Some(path) = std::env::var_os("PLUSMC_TEST_BUILD_DIR") {
            directories.push(std::path::PathBuf::from(path));
        }
        directories.push(repo.join("build-fresh"));
        directories.push(repo.join("build"));
        let file_names: &[&str] = if file_name == "plusmc-plugin-greeter" {
            &[file_name, "greeter.so"]
        } else {
            &[file_name]
        };
        for directory in directories {
            for name in file_names {
                for candidate in [directory.join(name), directory.join("src").join(name)] {
                    if candidate.is_file() {
                        return candidate;
                    }
                }
            }
        }
        panic!("cannot find {file_name}: set {env_name} or build the C++ launcher targets");
    }

    #[cfg(unix)]
    #[tokio::test]
    async fn real_engine_multi_signer_install_and_policy() {
        use std::os::unix::fs::PermissionsExt;
        let _guard = ENGINE_LOCK.lock().unwrap_or_else(|e| e.into_inner());
        let repo = Path::new(env!("CARGO_MANIFEST_DIR"))
            .ancestors()
            .nth(2)
            .expect("repository root")
            .to_path_buf();
        let mod_bin = test_binary("PLUSMC_MOD_BIN", "plusmc-mod", &repo);
        let greeter = test_binary("PLUSMC_GREETER_BIN", "greeter.so", &repo);
        let server_bin = test_binary("PLUSMC_SERVER_BIN", "plusmc", &repo);
        let launcher_bin = test_binary("PLUSMC_LAUNCH_BIN", "plusmc-launch", &repo);
        let client_bin = test_binary("PLUSMC_CLIENT_BIN", "plusmc-client", &repo);
        let script = repo.join("tests/rust_real_engine_fixture.py");
        assert!(script.is_file(), "missing fixture script: {script:?}");
        let python = std::env::var_os("PYTHON").unwrap_or_else(|| "python3".into());
        let mut child = tokio::process::Command::new(python)
            .arg(&script)
            .arg(&mod_bin)
            .arg(&greeter)
            .arg(&server_bin)
            .arg(&launcher_bin)
            .arg(&client_bin)
            .stdin(Stdio::piped())
            .stdout(Stdio::piped())
            .stderr(Stdio::piped())
            .spawn()
            .expect("start real-engine fixture");
        let mut stdout = tokio::io::BufReader::new(child.stdout.take().unwrap());
        let mut line = String::new();
        let read = tokio::time::timeout(
            std::time::Duration::from_secs(180),
            tokio::io::AsyncBufReadExt::read_line(&mut stdout, &mut line),
        )
        .await
        .expect("fixture row timed out")
        .expect("read fixture row");
        if read == 0 || line.trim().is_empty() {
            let mut error = String::new();
            if let Some(mut stderr) = child.stderr.take() {
                tokio::io::AsyncReadExt::read_to_string(&mut stderr, &mut error)
                    .await
                    .ok();
            }
            panic!("real-engine fixture produced no JSON: {error}");
        }
        let fixture: Value = serde_json::from_str(line.trim()).expect("fixture JSON");
        let cache = fixture["cache"].as_str().unwrap().to_string();
        let profile = Path::new(&cache).join(fixture["profile"].as_str().unwrap());
        let keys: Vec<String> = fixture["keys"]
            .as_array()
            .unwrap()
            .iter()
            .map(|v| v.as_str().unwrap().to_string())
            .collect();
        assert_eq!(keys.len(), 2);
        let authors: Vec<String> = fixture["authors"]
            .as_array()
            .unwrap()
            .iter()
            .map(|v| v.as_str().unwrap().to_string())
            .collect();
        assert_eq!(authors.len(), 2);
        let fixture_root = Path::new(fixture["root"].as_str().unwrap());
        let malformed_key = fixture_root.join("malformed-author.pem");
        std::fs::write(&malformed_key, "not a public key\n").unwrap();
        let server = Server {
            name: "RealEngine".into(),
            host: fixture["host"].as_str().unwrap().into(),
            port: fixture["port"].as_u64().unwrap() as u16,
            keys: keys.clone(),
            catalog: String::new(),
            catalog_key: String::new(),
            signer: String::new(),
            status: "online".into(),
            id: fixture["packs"][0]["id"].as_str().unwrap().into(),
            version: "1.0.0".into(),
            revision: fixture["revision"].as_str().unwrap().into(),
            required: false,
        };
        // Installing the sibling binary beside the test executable matches
        // the production lookup path in run().
        let sibling = std::env::current_exe()
            .unwrap()
            .with_file_name("plusmc-launch");
        let _ = std::fs::remove_file(&sibling);
        std::fs::copy(&launcher_bin, &sibling).unwrap();
        std::fs::set_permissions(&sibling, std::fs::Permissions::from_mode(0o755)).unwrap();

        // One trusted key must not cover the second package's signer.
        let mut one_key = server.clone();
        one_key.keys = vec![keys[0].clone()];
        let refused = run(one_key, cache.clone(), Action::Install, "Alex".into(), None)
            .await
            .unwrap_err();
        assert!(
            refused.contains("Ed25519 signature does not match"),
            "unexpected one-key failure: {refused}"
        );
        assert!(!profile.join("active").exists());
        // Malformed trusted keys fail closed even beside the valid keys.
        let mut malformed = server.clone();
        malformed
            .keys
            .push(malformed_key.to_string_lossy().into_owned());
        let refused = run(
            malformed,
            cache.clone(),
            Action::Install,
            "Alex".into(),
            None,
        )
        .await
        .unwrap_err();
        assert!(
            refused.contains("invalid trusted public key"),
            "unexpected malformed-key failure: {refused}"
        );
        assert!(!profile.join("active").exists());

        // Both real keys install both packages and persist both signer floors.
        let edit = run(
            server.clone(),
            cache.clone(),
            Action::Install,
            "Alex".into(),
            None,
        )
        .await
        .expect("real engine install")
        .expect("install edit");
        let signer = edit["signer"].as_str().unwrap();
        assert!(signer.contains(&authors[0]), "{signer}");
        assert!(signer.contains(&authors[1]), "{signer}");
        assert_eq!(
            signer.find(&authors[0]),
            signer.rfind(&authors[0]),
            "{signer}"
        );
        assert_eq!(
            signer.find(&authors[1]),
            signer.rfind(&authors[1]),
            "{signer}"
        );
        assert_eq!(
            std::fs::read_to_string(profile.join("active"))
                .unwrap()
                .trim(),
            fixture["revision"].as_str().unwrap()
        );
        let policy: Value = serde_json::from_str(
            &std::fs::read_to_string(profile.join(".plusmc-policy.json")).unwrap(),
        )
        .unwrap();
        let floors = policy["floors"].as_array().unwrap();
        assert_eq!(floors.len(), 2);
        for pack in fixture["packs"].as_array().unwrap() {
            let id = pack["id"].as_str().unwrap();
            let floor = floors
                .iter()
                .find(|floor| floor["id"].as_str() == Some(id))
                .unwrap_or_else(|| panic!("missing floor for {id}"));
            assert_eq!(floor["version"], "1.0.0");
            assert_eq!(floor["signer"], pack["signer"]);
            assert_eq!(floor["sha256"], pack["sha256"]);
        }
        let mut members: Vec<String> = policy["members"]
            .as_array()
            .unwrap()
            .iter()
            .map(|v| v.as_str().unwrap().to_string())
            .collect();
        members.sort();
        assert_eq!(
            members,
            vec![
                "com.example.rust.a".to_string(),
                "com.example.rust.b".to_string()
            ]
        );
        assert!(!profile.join(".plusmc-activation.pending").exists());
        assert!(!profile.join(".plusmc-policy.previous").exists());

        drop(child.stdin.take());
        let status = tokio::time::timeout(std::time::Duration::from_secs(60), child.wait())
            .await
            .expect("fixture cleanup timed out")
            .unwrap();
        assert!(status.success(), "fixture exited with {status}");
        let _ = std::fs::remove_file(&sibling);
    }
}
