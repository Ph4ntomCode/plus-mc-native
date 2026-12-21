// SPDX-License-Identifier: GPL-3.0-only
use super::*;
use std::{
    io::{BufRead, BufReader, Read, Write},
    net::TcpListener,
};
use tokio::sync::mpsc::unbounded_channel;
use tungstenite::handshake::server::{Request, Response};

fn mock(listener: TcpListener, id: Uuid) {
    let mut server_id = String::new();
    let mut socket = None;
    let mut party = false;
    let mut invited = false;
    let mut outgoing = false;
    let mut accepted = false;
    let mut pending = true;
    let mut sent = false;
    let mut refreshed = false;
    loop {
        let (mut tcp, _) = listener.accept().unwrap();
        tcp.set_read_timeout(Some(Duration::from_secs(8))).unwrap();
        let mut peek = [0; 64];
        let n = tcp.peek(&mut peek).unwrap();
        if peek[..n].starts_with(b"GET /websocket") {
            socket = Some(
                tungstenite::accept_hdr(tcp, |request: &Request, response: Response| {
                    assert_eq!(request.headers()["authorization"], "Bearer lobby-test");
                    Ok(response)
                })
                .unwrap(),
            );
            continue;
        }
        let mut reader = BufReader::new(&mut tcp);
        let mut first = String::new();
        reader.read_line(&mut first).unwrap();
        let mut headers = String::new();
        let mut length = 0;
        loop {
            let mut line = String::new();
            assert!(reader.read_line(&mut line).unwrap() > 0);
            if line.trim().is_empty() {
                break;
            }
            let lower = line.to_lowercase();
            if let Some(size) = lower.strip_prefix("content-length:") {
                length = size.trim().parse().unwrap()
            }
            headers.push_str(&lower);
        }
        let mut body = vec![0; length];
        reader.read_exact(&mut body).unwrap();
        let data: Value = if length == 0 {
            Value::Null
        } else {
            serde_json::from_slice(&body).unwrap()
        };
        if !first.starts_with("POST /join ") {
            assert!(!data.to_string().contains("game-test"));
            assert!(!headers.contains("game-test"));
        }
        if socket.is_some() {
            assert!(headers.contains("authorization: bearer lobby-test"))
        } else {
            assert!(!headers.contains("authorization:"))
        }
        let path = first.trim_end().strip_suffix(" HTTP/1.1").unwrap();
        let reply = match path {
            "POST /join" => {
                assert_eq!(data["accessToken"], "game-test");
                assert_eq!(data["selectedProfile"], id.simple().to_string());
                server_id = data["serverId"].as_str().unwrap().into();
                assert_eq!(server_id.len(), 40);
                Value::Null
            }
            p if p == format!("POST /account/login?username=Alex&server_id={server_id}") => {
                json!({"token":"lobby-test"})
            }
            "GET /v1/party" if !party => Value::Null,
            "GET /v1/party" => {
                json!({"id":id,"leader":id,"members":[{"player":id}],"chat_group_id":7})
            }
            "GET /v1/party/invites/outgoing" if outgoing => {
                json!([{"id":id,"party_id":id,"recipient":id,"status":"pending"},{"id":id,"party_id":Uuid::new_v4(),"recipient":id,"status":"pending"}])
            }
            "GET /v1/party/invites/outgoing" => json!([]),
            p if p == format!("DELETE /v1/party/invites/{id}") => {
                assert!(outgoing);
                outgoing = false;
                Value::Null
            }
            "GET /v1/party/invites/incoming" => {
                if invited && !accepted {
                    json!([{"id":id,"sender":id}])
                } else {
                    json!([])
                }
            }
            "GET /v1/social/friends?limit=40" => json!({"items":[{"player":id,"online":true}]}),
            "GET /v1/social/requests/incoming?limit=40" if pending => {
                json!({"items":[{"player":id,"id":42}]})
            }
            "GET /v1/social/requests/incoming?limit=40" => json!({"items":[]}),
            "POST /social/requests/42/accept" => {
                pending = false;
                Value::Null
            }
            "POST /players/resolve" => json!({"players":[{"id":id,"username":"Alex"}]}),
            "POST /v1/party" => {
                party = true;
                json!({})
            }
            "GET /players/by-username/Alex" => json!({"id":id}),
            "POST /v1/party/invites" => {
                assert_eq!(data["player"], id.to_string());
                invited = true;
                outgoing = true;
                json!({})
            }
            p if p == format!("POST /v1/party/invites/{id}/accept") => {
                assert_eq!(data["leave_current"], false);
                accepted = true;
                json!({})
            }
            "POST /groups/7/messages" => {
                assert_eq!(data["content"], "Hello");
                assert!(uuid(&data["idempotency_key"]).is_some());
                sent = true;
                json!({})
            }
            "GET /groups/7/messages?limit=12" if sent => json!([{"sender":id,"content":"Hello"}]),
            "GET /groups/7/messages?limit=12" => json!([]),
            "GET /outfits" => json!({"outfits":[{"id":3,"name":"Winter"}]}),
            _ => panic!("Unexpected {path}"),
        };
        let (status, text) = if reply.is_null() {
            ("204 No Content", String::new())
        } else {
            ("200 OK", reply.to_string())
        };
        let end = String::from_utf8(vec![13, 10]).unwrap();
        write!(
            tcp,
            "HTTP/1.1 {status}{end}Content-Length: {}{end}Connection: close{end}{end}{text}",
            text.len()
        )
        .unwrap();
        if path == "GET /outfits" {
            break;
        }
        if path == "POST /players/resolve" && !refreshed {
            refreshed = true;
            socket
                .as_mut()
                .unwrap()
                .send(tungstenite::Message::Text(
                    json!({"type":"PartyUpdated"}).to_string().into(),
                ))
                .unwrap();
        }
    }
}
#[tokio::test]
async fn hosted_protocol_on_loopback() {
    let listener = TcpListener::bind("127.0.0.1:0").unwrap();
    let base = format!("http://{}", listener.local_addr().unwrap());
    let id = Uuid::new_v4();
    let thread = std::thread::spawn(move || mock(listener, id));
    let profile = Profile::parse(&format!("Alex {id} 9999999999 game-test")).unwrap();
    let (tx, rx) = unbounded_channel();
    let (out, mut events) = unbounded_channel();
    let worker =
        tokio::spawn(async move { run(profile, rx, out, &base, &format!("{base}/join")).await });
    async fn next(events: &mut UnboundedReceiver<Event>) -> Snapshot {
        loop {
            match tokio::time::timeout(Duration::from_secs(12), events.recv())
                .await
                .unwrap()
                .unwrap()
            {
                Event::Data(s) => return s,
                Event::Notice(s) => assert_eq!(s, "Invite sent"),
            }
        }
    }
    assert!(next(&mut events).await.members.is_empty());
    let snapshot = next(&mut events).await;
    assert_eq!(snapshot.friends, ["Alex (online)"]);
    assert_eq!(snapshot.requests, [(42, "Alex".to_owned())]);
    tx.send(Action::Respond(42, true)).unwrap();
    assert!(next(&mut events).await.requests.is_empty());
    tx.send(Action::Create).unwrap();
    assert_eq!(next(&mut events).await.members, ["Alex"]);
    tx.send(Action::Invite("Alex".into())).unwrap();
    assert_eq!(next(&mut events).await.outgoing, [(id, "Alex".to_owned())]);
    tx.send(Action::CancelInvite(id)).unwrap();
    let snapshot = next(&mut events).await;
    assert!(snapshot.outgoing.is_empty());
    assert_eq!(snapshot.invites, [(id, "Alex".to_owned())]);
    tx.send(Action::Accept(id)).unwrap();
    assert!(next(&mut events).await.invites.is_empty());
    tx.send(Action::Chat(7, "Hello".into())).unwrap();
    assert_eq!(next(&mut events).await.messages, ["Alex   Hello"]);
    tx.send(Action::Outfits).unwrap();
    assert_eq!(next(&mut events).await.outfits, [(3, "Winter".to_owned())]);
    worker.abort();
    thread.join().unwrap();
}
