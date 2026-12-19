// SPDX-License-Identifier: GPL-3.0-only
// Adapted from OneClient 2.14.1 oneclient_polyplus/{session,party,rest,api}.rs.
use crate::native::{Profile, valid_name};
use futures_util::{SinkExt, TryStreamExt};
use reqwest::{Client, Method};
use reqwest_websocket::{Message, Upgrade};
use serde_json::{Value, json};
use std::time::Duration;
use tokio::sync::mpsc::{UnboundedReceiver, UnboundedSender};
use uuid::Uuid;
const BASE: &str = "https://plus.polyfrost.org";
const JOIN: &str = "https://sessionserver.mojang.com/session/minecraft/join";
type Result<T> = std::result::Result<T, String>;
#[derive(Clone, PartialEq, Debug)]
pub enum Action {
    Refresh,
    Create,
    Leave,
    Invite(String),
    CancelInvite(Uuid),
    Friend(String),
    Respond(i32, bool),
    Accept(Uuid),
    Decline(Uuid),
    Outfits,
    Apply(i32),
    Chat(i32, String),
}
#[derive(Default, Clone, PartialEq)]
pub struct Snapshot {
    pub members: Vec<String>,
    pub invites: Vec<(Uuid, String)>,
    pub outgoing: Vec<(Uuid, String)>,
    pub can_invite: bool,
    pub friends: Vec<String>,
    pub requests: Vec<(i32, String)>,
    pub outfits: Vec<(i32, String)>,
    pub chat: Option<i32>,
    pub messages: Vec<String>,
}
pub enum Event {
    Data(Snapshot),
    Notice(String),
}
fn network(_: impl std::fmt::Display) -> String {
    "Could not reach Poly+. Check your connection and try again.".into()
}
fn client() -> Result<Client> {
    Client::builder()
        .user_agent(concat!("PlusMC/", env!("CARGO_PKG_VERSION")))
        .redirect(reqwest::redirect::Policy::none())
        .http1_only()
        .connect_timeout(Duration::from_secs(10))
        .build()
        .map_err(network)
}
async fn response(req: reqwest::RequestBuilder) -> Result<Value> {
    let res = req
        .timeout(Duration::from_secs(15))
        .send()
        .await
        .map_err(network)?;
    if !res.status().is_success() {
        return Err(format!("Lobby request declined ({}).", res.status()));
    }
    let mut bytes = Vec::new();
    let mut stream = res.bytes_stream();
    while let Some(chunk) = stream.try_next().await.map_err(network)? {
        if bytes.len() + chunk.len() > 2_000_000 {
            return Err("Lobby response too large".into());
        }
        bytes.extend_from_slice(&chunk);
    }
    if bytes.is_empty() {
        Ok(Value::Null)
    } else {
        serde_json::from_slice(&bytes).map_err(|_| "Invalid lobby response".into())
    }
}
struct Session<'a> {
    http: Client,
    base: &'a str,
    me: Uuid,
    token: String,
}
fn can_invite(party: &Value, me: Uuid) -> bool {
    let Some(members) = party["members"].as_array() else {
        return false;
    };
    (1..8).contains(&members.len())
        && members.iter().any(|m| uuid(&m["player"]) == Some(me))
        && (uuid(&party["leader"]) == Some(me) || party["settings"]["invite_policy"] == "members")
}
impl<'a> Session<'a> {
    async fn login(p: &Profile, base: &'a str, join: &str) -> Result<Self> {
        if !p.valid() {
            return Err("Sign in again to use Poly+.".into());
        }
        let http = client()?;
        let server_id = hex::encode(rand::random::<[u8; 20]>());
        let id = Uuid::parse_str(&p.id).map_err(|_| "Invalid profile")?;
        response(http.post(join).json(&json!({"accessToken":p.token,"selectedProfile":id.simple().to_string(),"serverId":server_id}))).await?;
        let mut url = reqwest::Url::parse(&format!("{base}/account/login")).map_err(network)?;
        url.query_pairs_mut()
            .append_pair("username", &p.name)
            .append_pair("server_id", &server_id);
        let login = response(http.post(url)).await?;
        let token = login["token"]
            .as_str()
            .filter(|s| !s.is_empty())
            .ok_or("Poly+ sign-in failed.")?
            .to_owned();
        Ok(Self {
            http,
            base,
            token,
            me: id,
        })
    }
    async fn call(&self, method: Method, path: &str, body: Value) -> Result<Value> {
        let mut req = self
            .http
            .request(method, format!("{}{path}", self.base))
            .bearer_auth(&self.token);
        if !body.is_null() {
            req = req.json(&body)
        }
        response(req).await
    }
    async fn get(&self, path: &str) -> Result<Value> {
        self.call(Method::GET, path, Value::Null).await
    }
    async fn action(&self, a: Action, s: &mut Snapshot) -> Result<()> {
        use Action::*;
        let (path, body) = match a {
            Refresh => return self.sync(s).await,
            CancelInvite(id) => {
                self.call(
                    Method::DELETE,
                    &format!("/v1/party/invites/{id}"),
                    Value::Null,
                )
                .await?;
                return self.sync(s).await;
            }
            Invite(_) if !s.can_invite => {
                return Err("You cannot invite players to this party.".into());
            }
            Outfits => {
                let data = self.get("/outfits").await?;
                s.outfits = rows(&data["outfits"])
                    .filter_map(|o| {
                        Some((
                            o["id"].as_i64()?.try_into().ok()?,
                            o["name"].as_str()?.into(),
                        ))
                    })
                    .collect();
                return Ok(());
            }
            Apply(id) => (format!("/outfits/{id}/apply"), Value::Null),
            Create => ("/v1/party".into(), json!({})),
            Leave => ("/v1/party/leave".into(), Value::Null),
            Accept(id) => (
                format!("/v1/party/invites/{id}/accept"),
                json!({"leave_current":false}),
            ),
            Decline(id) => (format!("/v1/party/invites/{id}/decline"), Value::Null),
            Respond(id, accept) => {
                let decision = if accept { "accept" } else { "decline" };
                (format!("/social/requests/{id}/{decision}"), Value::Null)
            }
            Chat(group, text) => {
                if text.trim().is_empty() || text.chars().count() > 512 {
                    return Err("Enter a short message.".into());
                }
                (
                    format!("/groups/{group}/messages"),
                    json!({"content":text,"idempotency_key":Uuid::new_v4()}),
                )
            }
            Invite(ref name) | Friend(ref name) => {
                if !valid_name(name) {
                    return Err("Enter a Minecraft player name.".into());
                }
                let who = self.get(&format!("/players/by-username/{name}")).await?;
                let id = uuid(&who["id"]).ok_or("Player not found")?;
                if matches!(a, Invite(_)) {
                    ("/v1/party/invites".into(), json!({"player":id}))
                } else {
                    (format!("/social/requests/{id}"), Value::Null)
                }
            }
        };
        self.call(Method::POST, &path, body).await?;
        self.sync(s).await
    }
    async fn sync(&self, s: &mut Snapshot) -> Result<()> {
        let party = self.get("/v1/party").await?;
        let incoming = self.get("/v1/party/invites/incoming").await?;
        let outgoing = self.get("/v1/party/invites/outgoing").await?;
        let pending: Vec<_> = rows(&outgoing)
            .filter(|x| {
                !party.is_null() && x["party_id"] == party["id"] && x["status"] == "pending"
            })
            .filter_map(|x| Some((uuid(&x["id"])?, uuid(&x["recipient"])?)))
            .collect();
        let friends = self.get("/v1/social/friends?limit=40").await?;
        let requests = self.get("/v1/social/requests/incoming?limit=40").await?;
        let requests: Vec<(i32, Uuid)> = rows(&requests["items"])
            .filter_map(|x| Some((x["id"].as_i64()?.try_into().ok()?, uuid(&x["player"])?)))
            .collect();
        let members: Vec<_> = rows(&party["members"])
            .filter_map(|x| uuid(&x["player"]))
            .collect();
        let online: Vec<_> = rows(&friends["items"])
            .filter(|x| x["online"] == true)
            .filter_map(|x| uuid(&x["player"]))
            .collect();
        let friends: Vec<_> = rows(&friends["items"])
            .filter_map(|x| uuid(&x["player"]))
            .collect();
        let invites: Vec<_> = rows(&incoming)
            .filter_map(|x| Some((uuid(&x["id"])?, uuid(&x["sender"])?)))
            .collect();
        let ids: Vec<_> = members
            .iter()
            .chain(&friends)
            .chain(invites.iter().map(|x| &x.1))
            .chain(pending.iter().map(|x| &x.1))
            .chain(requests.iter().map(|x| &x.1))
            .take(100)
            .collect();
        let names = if ids.is_empty() {
            Value::Null
        } else {
            self.call(Method::POST, "/players/resolve", json!({"ids":ids}))
                .await?
        };
        let name = |id: Uuid| {
            rows(&names["players"])
                .find(|p| uuid(&p["id"]) == Some(id))
                .and_then(|p| p["username"].as_str())
                .map(String::from)
                .unwrap_or_else(|| id.to_string())
        };
        s.requests = requests
            .into_iter()
            .map(|(id, player)| (id, name(player)))
            .collect();
        s.members = members.into_iter().map(name).collect();
        s.can_invite = can_invite(&party, self.me);
        s.outgoing = pending
            .into_iter()
            .map(|(id, player)| (id, name(player)))
            .collect();
        s.friends = friends
            .into_iter()
            .map(|id| {
                if online.contains(&id) {
                    format!("{} (online)", name(id))
                } else {
                    name(id)
                }
            })
            .collect();
        s.invites = invites
            .into_iter()
            .map(|(id, player)| (id, name(player)))
            .collect();
        let group = party["chat_group_id"]
            .as_i64()
            .and_then(|g| g.try_into().ok());
        if s.chat != group {
            s.messages.clear();
            s.chat = group;
        }
        if let Some(g) = group {
            let history = self.get(&format!("/groups/{g}/messages?limit=12")).await?;
            s.messages = rows(&history)
                .filter_map(|m| {
                    Some(format!(
                        "{}   {}",
                        name(uuid(&m["sender"])?),
                        m["content"].as_str()?
                    ))
                })
                .collect();
        }
        Ok(())
    }
}
fn rows(v: &Value) -> impl Iterator<Item = &Value> {
    v.as_array().into_iter().flatten()
}
fn uuid(v: &Value) -> Option<Uuid> {
    Uuid::parse_str(v.as_str()?).ok()
}
fn relevant(text: &str) -> bool {
    let Ok(v) = serde_json::from_str::<Value>(text) else {
        return false;
    };
    matches!(
        v["type"].as_str(),
        Some(
            "PartyUpdated"
                | "PartyLeft"
                | "PartyInviteReceived"
                | "PartyInviteUpdated"
                | "FriendRemoved"
                | "FriendRequestReceived"
                | "FriendRequestUpdated"
                | "GroupMessageReceived"
                | "GroupMessageDeleted"
                | "GroupMessageEdited"
        )
    )
}
pub async fn connect(
    p: Profile,
    actions: UnboundedReceiver<Action>,
    events: UnboundedSender<Event>,
) -> Result<()> {
    run(p, actions, events, BASE, JOIN).await
}
async fn run(
    p: Profile,
    mut actions: UnboundedReceiver<Action>,
    events: UnboundedSender<Event>,
    base: &str,
    join: &str,
) -> Result<()> {
    let session = Session::login(&p, base, join).await?;
    let mut socket = tokio::time::timeout(Duration::from_secs(15), async {
        session
            .http
            .get(format!("{base}/websocket"))
            .bearer_auth(&session.token)
            .upgrade()
            .send()
            .await
            .map_err(network)?
            .into_websocket()
            .await
            .map_err(network)
    })
    .await
    .map_err(network)??;
    let mut state = Snapshot::default();
    session.sync(&mut state).await?;
    let _ = events.send(Event::Data(state.clone()));
    let mut ping = tokio::time::interval(Duration::from_secs(30));
    loop {
        let a = tokio::select! {
            _=ping.tick()=>{if !p.valid(){return Err("Sign in again to use Poly+.".into())}socket.send(Message::Ping(Default::default())).await.map_err(network)?;continue},
            action=actions.recv()=>match action{Some(a)=>a,None=>return Ok(())},
            frame=socket.try_next()=>match frame.map_err(network)?{Some(Message::Text(t)) if relevant(&t)=>Action::Refresh,Some(Message::Close{..})|None=>return Err("Lobby disconnected. Reconnect to resume.".into()),_=>continue}
        };
        let message = match &a {
            Action::Invite(_) => "Invite sent",
            Action::Friend(_) => "Friend request sent",
            Action::Apply(_) => "Outfit applied on Poly+",
            _ => "",
        };
        match session.action(a, &mut state).await {
            Ok(()) => {
                let _ = events.send(Event::Data(state.clone()));
                if !message.is_empty() {
                    let _ = events.send(Event::Notice(message.into()));
                }
            }
            Err(e) => {
                let _ = events.send(Event::Notice(e));
            }
        }
    }
}
#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn party_invite_permissions() {
        let me = Uuid::new_v4();
        let mut party = json!({"leader":Uuid::new_v4(),"settings":{"invite_policy":"leader"},"members":[{"player":me}]});
        assert!(!can_invite(&Value::Null, me));
        assert!(!can_invite(&party, me));
        party["settings"]["invite_policy"] = json!("members");
        assert!(can_invite(&party, me));
        assert!(!can_invite(&party, Uuid::new_v4()));
        party["leader"] = json!(me);
        party["members"] = json!(vec![json!({"player":me}); 8]);
        assert!(!can_invite(&party, me));
    }
    #[test]
    fn live_events() {
        assert!(relevant(r#"{"type":"PartyInviteReceived"}"#));
        assert!(!relevant("{}"));
        assert!(!relevant("broken"));
    }
}

#[cfg(test)]
#[path = "lobby_test.rs"]
mod integration;
