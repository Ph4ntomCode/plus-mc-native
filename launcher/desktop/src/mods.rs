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
    key: String,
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
    if matches!(action, Action::Check | Action::Install | Action::InstallApproved) {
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
    if action != Action::Check && !server.key.is_empty() {
        args.extend(["--key".into(), server.key.clone()]);
    }
    match action {
        Action::Check => args.extend(["--inspect".into(), "--timeout".into(), "5000".into()]),
        Action::Install | Action::InstallApproved => {
            if server.key.is_empty() || !revision(&server.revision) || server.status != "online" {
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
    let mut signers: Vec<&str> = Vec::new();
    if let Some(list) = report["signers"].as_array() {
        for item in list {
            if let Some(signer) = item["signer"].as_str() {
                if !signer.is_empty() && !signers.contains(&signer) {
                    signers.push(signer);
                }
            }
        }
    }
    if signers.is_empty() {
        if let Some(signer) = report["signer"].as_str() {
            if !signer.is_empty() {
                signers.push(signer);
            }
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
    let profile = profile.filter(|_| matches!(action, Action::Check | Action::Install | Action::InstallApproved));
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
        return Err(failure_from_report(&report, &detail));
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
        if matches!(action, Action::Check | Action::Install | Action::InstallApproved)
            && self.check_expiry()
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
        if action == Action::InstallApproved && *self.confirm.peek() != Some(action)
        {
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
                            Action::Install | Action::InstallApproved => "Pack verified and installed",
                            Action::Rollback => "Rolled back",
                            Action::Remove => "Revision removed",
                        }
                        .into(),
                    );
                    self.reload_mods(edit);
                }
                Err(e) => {
                    if let Some(message) = e.strip_prefix("identity_change_required:") {
                        if action == Action::Install {
                            self.confirm.set(Some(Action::InstallApproved));
                        }
                        self.status.set(message.chars().take(96).collect());
                    } else {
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
            .enabled(ready && !server.key.is_empty()),
        );
    }
    details = details.child(actions);
    #[cfg(target_os = "macos")]
    {
        let key_name = Path::new(&server.key)
            .file_name()
            .and_then(|s| s.to_str())
            .unwrap_or("No trusted author key selected");
        let mut keys = row()
            .child(
                button("Choose key", move || {
                    let mut path = [0 as c_char; 4096];
                    if unsafe { choose_public_key(path.as_mut_ptr(), path.len()) } {
                        let key = unsafe { CStr::from_ptr(path.as_ptr()) }.to_string_lossy();
                        app.reload_mods(Some(json!({"server":key_addr,"key":key})));
                    }
                })
                .enabled(ready),
            )
            .child(line(key_name, 14.));
        if !server.key.is_empty() {
            let address = server.address();
            keys = keys.child(
                button("Clear", move || {
                    app.reload_mods(Some(json!({"server":address,"key":""})))
                })
                .enabled(ready),
            );
        }
        details = details.child(keys);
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
    if server.key.is_empty() {
        details = details.child(line(
            "Get the public key directly from the pack author before installing.",
            14.,
        ));
    }
    let signer_text = if server.signer.is_empty() {
        "Verified signer  ·  Not verified".to_string()
    } else {
        let signers: Vec<&str> = server
            .signer
            .split(", ")
            .filter(|s| !s.is_empty())
            .collect();
        if signers.len() > 1 {
            format!(
                "Verified signers  ·  {} (+{} more)",
                signers[0].chars().take(16).collect::<String>(),
                signers.len() - 1
            )
        } else {
            format!(
                "Verified signer  ·  {}",
                signers[0].chars().take(16).collect::<String>()
            )
        }
    };
    details = details.child(line(signer_text, 15.));
    details = details.child(line(
        if store.active.is_empty() {
            "No active pack".into()
        } else {
            format!("Active revision  ·  {}", &store.active[..12])
        },
        16.,
    ));
    if let Some(action) = *app.confirm.read() {
        let prompt = if action == Action::Remove {
            "Remove this revision?"
        } else if action == Action::InstallApproved {
            "Trust change requires explicit approval. Approve and install?"
        } else {
            "Restore the previous revision?"
        };
        details = details.child(
            row()
                .child(line(prompt, 15.))
                .child(button("Confirm", move || app.pack(action)).enabled(ready))
                .child(button("Cancel", move || app.confirm.set(None))),
        );
    } else if !store.revisions.is_empty() {
        details = details.child(
            row()
                .child(
                    button("Roll back", move || app.pack(Action::Rollback)).enabled(
                        ready
                            && !store.active.is_empty()
                            && store.revisions.len() > 1
                            && !server.key.is_empty(),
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
        assert_eq!(keyed.servers[0].key, "/first.key");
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
        let approved =
            arguments(selected, &store.cache, Action::InstallApproved, "Alex", false).unwrap();
        assert!(approved.iter().any(|a| a == "--approve-trust-change"));
        let check = arguments(selected, &store.cache, Action::Check, "Alex", true).unwrap();
        assert!(has(&check, "--catalog", "/catalog.json"));
        let signer = "ab".repeat(32);
        let signed = Store::load(
            &root,
            Some(json!({"server":address,"signer":signer})),
        )
        .unwrap();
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
        assert_eq!(failure_from_report(&json!({}), "engine failed"), "engine failed");
        assert_eq!(
            verified_signers(&json!({"signers":[{"signer":"aa"},{"signer":"bb"},{"signer":"aa"}]})),
            "aa, bb"
        );
        assert_eq!(
            failure_from_report(&json!({"signer":"cc"}), ""),
            "Pack operation failed."
        );
        assert_eq!(verified_signers(&json!({"signer":"cc"})), "cc");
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
            key: "/author.pub".into(),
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
        write_reply(
            &json!({"ok":false,"error":"package 'com.example.mod' signer changed","error_code":"identity_change_required"}),
            1,
        );
        let refused = run(server.clone(), "/cache".into(), Action::Install, "Alex".into(), None)
            .await
            .unwrap_err();
        assert!(refused.starts_with("identity_change_required:"), "{refused}");
        let install_args = args();
        assert!(install_args.contains("--catalog\n/catalog.json\n"));
        assert!(install_args.contains("--catalog-key\n/root.pem\n"));
        assert!(!install_args.contains("--approve-trust-change"));
        write_reply(
            &json!({"ok":false,"error":"catalog revoked this author"}),
            1,
        );
        let revoked = run(server.clone(), "/cache".into(), Action::InstallApproved, "Alex".into(), None)
            .await
            .unwrap_err();
        assert_eq!(revoked, "catalog revoked this author");
        assert!(args().contains("--approve-trust-change"));
        write_reply(
            &json!({
                "ok": true, "installed": true, "active": server.revision,
                "signer": "aa", "signers": [{"signer": "aa"}, {"signer": "bb"}, {"signer": "aa"}]
            }),
            0,
        );
        let installed = run(server.clone(), "/cache".into(), Action::InstallApproved, "Alex".into(), None)
            .await
            .unwrap()
            .unwrap();
        assert_eq!(installed["signer"], "aa, bb");
        write_reply(&json!({"ok":true,"signer":"cc"}), 0);
        let rolled = run(server, "/cache".into(), Action::Rollback, "Alex".into(), None)
            .await
            .unwrap()
            .unwrap();
        assert_eq!(rolled["signer"], "cc");
        assert!(args().contains("--rollback"));
        let _ = std::fs::remove_file(&engine);
        std::fs::remove_dir_all(&root).unwrap();
    }
}
