use super::{middleware::AuthenticatedUser, state::AppState};
use crate::error::ServerError;
use axum::extract::{
    Path, State, WebSocketUpgrade,
    ws::{CloseFrame, Message, WebSocket, close_code},
};
use axum::response::Response;
use base64::{Engine, engine::general_purpose::STANDARD};
use serde::{Deserialize, Serialize};
use std::{
    collections::{HashMap, HashSet},
    sync::{Arc, Mutex},
    time::{Duration, SystemTime, UNIX_EPOCH},
};
use tokio::{
    sync::{mpsc, watch},
    time::{self, Instant},
};
use uuid::Uuid;

const MAX_SESSIONS: usize = 256;
const MAX_USER_SESSIONS: usize = 8;
const MAX_SUBSCRIPTIONS: usize = 100;
const MAX_FRAME: usize = 8192;
const QUEUE_SIZE: usize = 64;
const PRESENCE_LIFETIME: Duration = Duration::from_secs(15);
const HEARTBEAT_INTERVAL: Duration = Duration::from_secs(5);
const PONG_TIMEOUT: Duration = Duration::from_secs(20);
const SEND_TIMEOUT: Duration = Duration::from_secs(2);

#[derive(Deserialize)]
#[serde(tag = "type", rename_all = "snake_case", deny_unknown_fields)]
enum Incoming {
    Subscribe {
        document_ids: Vec<Uuid>,
    },
    Presence {
        document_id: Uuid,
        anchor: String,
        head: String,
    },
    PresenceLeave,
}

#[derive(Serialize)]
#[serde(tag = "type", rename_all = "snake_case")]
enum Event {
    Subscribed {
        document_ids: Vec<Uuid>,
    },
    Delta {
        document_id: Uuid,
        delta_id: i64,
    },
    Presence {
        document_id: Uuid,
        participant_id: Uuid,
        name: String,
        anchor: String,
        head: String,
    },
    PresenceLeft {
        document_id: Uuid,
        participant_id: Uuid,
    },
}

struct ActivePresence {
    document: Uuid,
    updated: Instant,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum CloseCause {
    Open,
    Closed,
    AccessRevoked,
}

struct Peer {
    user: Uuid,
    vault: Uuid,
    documents: HashSet<Uuid>,
    outgoing: mpsc::Sender<Arc<Event>>,
    close: watch::Sender<CloseCause>,
    presence: Option<ActivePresence>,
    last_presence: Option<Instant>,
}

impl Peer {
    fn enqueue(&self, event: Arc<Event>) {
        if *self.close.borrow() == CloseCause::Open && self.outgoing.try_send(event).is_err() {
            self.close.send_replace(CloseCause::Closed);
        }
    }
}

#[derive(Default)]
pub(super) struct LiveHub {
    peers: Mutex<HashMap<Uuid, Peer>>,
}

impl LiveHub {
    pub(super) fn shutdown(&self) {
        let peers = self.peers.lock().expect("live peers mutex poisoned");
        for peer in peers.values() {
            peer.close.send_replace(CloseCause::Closed);
        }
    }
    fn register(self: &Arc<Self>, user: Uuid, vault: Uuid) -> Result<Connection, ServerError> {
        let mut peers = self.peers.lock().expect("live peers mutex poisoned");
        if peers.len() >= MAX_SESSIONS
            || peers
                .values()
                .filter(|p| p.user == user && p.vault == vault)
                .count()
                >= MAX_USER_SESSIONS
        {
            return Err(ServerError::RateLimited("Too many live connections".into()));
        }
        let (outgoing, incoming) = mpsc::channel(QUEUE_SIZE);
        let (close, closed) = watch::channel(CloseCause::Open);
        let id = Uuid::new_v4();
        peers.insert(
            id,
            Peer {
                user,
                vault,
                documents: HashSet::new(),
                outgoing,
                close,
                presence: None,
                last_presence: None,
            },
        );
        Ok(Connection {
            registration: Registration {
                hub: self.clone(),
                id,
            },
            events: incoming,
            close: closed,
        })
    }

    pub(super) fn delta(&self, document_id: Uuid, delta_id: i64) {
        let peers = self.peers.lock().expect("live peers mutex poisoned");
        let event = Arc::new(Event::Delta {
            document_id,
            delta_id,
        });
        for peer in peers
            .values()
            .filter(|p| p.documents.contains(&document_id))
        {
            peer.enqueue(event.clone());
        }
    }

    pub(super) fn revoke(&self, vault: Uuid, user: Uuid) {
        let mut peers = self.peers.lock().expect("live peers mutex poisoned");
        let ids: Vec<_> = peers
            .iter()
            .filter_map(|(&id, p)| (p.vault == vault && p.user == user).then_some(id))
            .collect();
        for id in ids {
            disconnect(&mut peers, id, CloseCause::AccessRevoked);
        }
    }

    fn subscribe(&self, id: Uuid, documents: &HashSet<Uuid>) {
        let mut peers = self.peers.lock().expect("live peers mutex poisoned");
        let Some(peer) = peers.get_mut(&id) else {
            return;
        };
        peer.documents.clone_from(documents);
        let vault = peer.vault;
        if let Some(presence) = &peer.presence
            && !documents.contains(&presence.document)
        {
            let document = presence.document;
            peer.presence = None;
            presence_left(&peers, id, vault, document);
        }
    }

    fn presence(&self, id: Uuid, document: Uuid, name: String, anchor: String, head: String) {
        let mut peers = self.peers.lock().expect("live peers mutex poisoned");
        let Some(peer) = peers.get_mut(&id) else {
            return;
        };
        let now = Instant::now();
        if let Some(previous) = peer.last_presence
            && now.duration_since(previous) < Duration::from_millis(40)
        {
            return;
        }
        peer.last_presence = Some(now);
        let vault = peer.vault;
        let event = Arc::new(Event::Presence {
            document_id: document,
            participant_id: id,
            name,
            anchor,
            head,
        });
        let previous = peer.presence.replace(ActivePresence {
            document,
            updated: now,
        });
        if let Some(previous) = previous
            && previous.document != document
        {
            presence_left(&peers, id, vault, previous.document);
        }
        send_to_room(&peers, id, vault, document, event);
    }

    fn leave(&self, id: Uuid, only_if_expired: bool) {
        let mut peers = self.peers.lock().expect("live peers mutex poisoned");
        let Some(peer) = peers.get_mut(&id) else {
            return;
        };
        if let Some(presence) = &peer.presence
            && (!only_if_expired || presence.updated.elapsed() >= PRESENCE_LIFETIME)
        {
            let (vault, document) = (peer.vault, presence.document);
            peer.presence = None;
            presence_left(&peers, id, vault, document);
        }
    }

    fn is_present(&self, participant: Uuid, document: Uuid) -> bool {
        let peers = self.peers.lock().expect("live peers mutex poisoned");
        peers.get(&participant).is_some_and(|peer| {
            *peer.close.borrow() == CloseCause::Open
                && peer.presence.as_ref().is_some_and(|presence| {
                    presence.document == document && presence.updated.elapsed() < PRESENCE_LIFETIME
                })
        })
    }
}

fn send_to_room(
    peers: &HashMap<Uuid, Peer>,
    source: Uuid,
    vault: Uuid,
    document: Uuid,
    event: Arc<Event>,
) {
    for (&id, peer) in peers {
        if id != source && peer.vault == vault && peer.documents.contains(&document) {
            peer.enqueue(event.clone());
        }
    }
}

fn presence_left(peers: &HashMap<Uuid, Peer>, id: Uuid, vault: Uuid, document_id: Uuid) {
    send_to_room(
        peers,
        id,
        vault,
        document_id,
        Arc::new(Event::PresenceLeft {
            document_id,
            participant_id: id,
        }),
    );
}

fn disconnect(peers: &mut HashMap<Uuid, Peer>, id: Uuid, cause: CloseCause) {
    if let Some(peer) = peers.remove(&id) {
        peer.close.send_replace(cause);
        if let Some(presence) = peer.presence {
            presence_left(peers, id, peer.vault, presence.document);
        }
    }
}

struct Registration {
    hub: Arc<LiveHub>,
    id: Uuid,
}
impl Drop for Registration {
    fn drop(&mut self) {
        let mut peers = self.hub.peers.lock().expect("live peers mutex poisoned");
        disconnect(&mut peers, self.id, CloseCause::Closed);
    }
}

struct Connection {
    registration: Registration,
    events: mpsc::Receiver<Arc<Event>>,
    close: watch::Receiver<CloseCause>,
}

pub(super) async fn upgrade(
    State(state): State<AppState>,
    auth: AuthenticatedUser,
    Path(vault): Path<Uuid>,
    socket: WebSocketUpgrade,
) -> Result<Response, ServerError> {
    state
        .db
        .check_vault_permission(vault, auth.user_id, false)?;
    let user = state
        .db
        .get_user_by_id(auth.user_id)?
        .ok_or(ServerError::InvalidToken)?;
    let connection = state.live.register(auth.user_id, vault)?;
    // Removal can commit between the initial authorization and hub registration.
    state
        .db
        .check_vault_permission(vault, auth.user_id, false)?;
    Ok(socket
        .read_buffer_size(MAX_FRAME)
        .write_buffer_size(0)
        .max_write_buffer_size(2 * MAX_FRAME)
        .max_frame_size(MAX_FRAME)
        .max_message_size(MAX_FRAME)
        .on_upgrade(move |socket| {
            session(
                socket,
                Session {
                    state,
                    auth,
                    vault,
                    name: user.username,
                    connection,
                },
            )
        }))
}

struct Session {
    state: AppState,
    auth: AuthenticatedUser,
    vault: Uuid,
    name: String,
    connection: Connection,
}

impl Session {
    fn authorized(&self) -> bool {
        SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .is_ok_and(|now| now.as_secs() <= self.auth.expires_at)
            && self
                .state
                .db
                .check_vault_permission(self.vault, self.auth.user_id, false)
                .is_ok()
            && *self.connection.close.borrow() == CloseCause::Open
    }

    fn can_subscribe(&self, document: Uuid) -> bool {
        self.state
            .db
            .get_document_by_id_authorized(document, self.auth.user_id)
            .is_ok_and(|record| {
                record.is_some_and(|doc| doc.vault_id == self.vault && !doc.deleted)
            })
    }
}

fn valid_anchor(value: &str) -> bool {
    !value.is_empty() && value.len() <= 344 && STANDARD.decode(value).is_ok()
}

async fn session(mut socket: WebSocket, mut client: Session) {
    let mut heartbeat = time::interval(HEARTBEAT_INTERVAL);
    heartbeat.set_missed_tick_behavior(time::MissedTickBehavior::Delay);
    let mut last_pong = Instant::now();
    let mut subscriptions = HashSet::new();
    let id = client.connection.registration.id;
    let hub = client.connection.registration.hub.clone();
    while client.authorized() {
        tokio::select! {
            biased;
            _ = client.connection.close.changed() => break,
            _ = heartbeat.tick() => {
                hub.leave(id, true);
                if last_pong.elapsed() >= PONG_TIMEOUT
                    || !send(&mut socket, Message::Ping(Vec::new().into())).await
                {
                    return;
                }
            }
            incoming = socket.recv() => match incoming {
                Some(Ok(Message::Text(text))) => {
                    if !client.authorized() {
                        break;
                    }
                    match serde_json::from_str(&text) {
                        Ok(Incoming::Subscribe { document_ids }) if document_ids.len() <= MAX_SUBSCRIPTIONS => {
                            subscriptions = document_ids.iter().copied().collect();
                            if !subscriptions.iter().all(|&document| client.can_subscribe(document)) {
                                break;
                            }
                            hub.subscribe(id, &subscriptions);
                            if !send_event(&mut socket, &mut client.connection.close, &Event::Subscribed { document_ids }).await {
                                break;
                            }
                        }
                        Ok(Incoming::Presence { document_id, anchor, head })
                            if subscriptions.contains(&document_id) && client.can_subscribe(document_id)
                                && valid_anchor(&anchor) && valid_anchor(&head) => {
                            hub.presence(id, document_id, client.name.clone(), anchor, head);
                        }
                        Ok(Incoming::PresenceLeave) => hub.leave(id, false),
                        _ => break,
                    }
                }
                Some(Ok(Message::Ping(_))) => {}
                Some(Ok(Message::Pong(_))) => last_pong = Instant::now(),
                Some(Ok(Message::Binary(_))) => break,
                _ => return,
            },
            outgoing = client.connection.events.recv() => {
                let Some(event) = outgoing else { break; };
                if !client.authorized() {
                    break;
                }
                let document_id = match &*event {
                    Event::Delta { document_id, .. } | Event::PresenceLeft { document_id, .. } => document_id,
                    Event::Presence { document_id, participant_id, .. } => {
                        if !hub.is_present(*participant_id, *document_id) || !client.can_subscribe(*document_id) {
                            continue;
                        }
                        document_id
                    }
                    Event::Subscribed { .. } => continue,
                };
                if subscriptions.contains(document_id)
                    && !send_event(&mut socket, &mut client.connection.close, &event).await
                {
                    break;
                }
            }
        }
    }
    let reason = if *client.connection.close.borrow() == CloseCause::AccessRevoked {
        "vault_access_revoked"
    } else {
        "Live session closed"
    };
    send(
        &mut socket,
        Message::Close(Some(CloseFrame {
            code: close_code::POLICY,
            reason: reason.into(),
        })),
    )
    .await;
}

async fn send_event(
    socket: &mut WebSocket,
    close: &mut watch::Receiver<CloseCause>,
    event: &Event,
) -> bool {
    let Ok(text) = serde_json::to_string(event) else {
        return false;
    };
    tokio::select! {
        biased;
        _ = close.changed() => false,
        sent = send(socket, Message::Text(text.into())) => sent,
    }
}

async fn send(socket: &mut WebSocket, message: Message) -> bool {
    time::timeout(SEND_TIMEOUT, socket.send(message))
        .await
        .is_ok_and(|result| result.is_ok())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_full_peer_queue_disconnects_only_that_peer() {
        let hub = Arc::new(LiveHub::default());
        let vault = Uuid::new_v4();
        let document = Uuid::new_v4();
        let slow = hub.register(Uuid::new_v4(), vault).unwrap();
        let mut healthy = hub.register(Uuid::new_v4(), vault).unwrap();
        for peer in [&slow, &healthy] {
            hub.subscribe(peer.registration.id, &HashSet::from([document]));
        }
        for delta in 1..=QUEUE_SIZE as i64 + 1 {
            hub.delta(document, delta);
            assert!(matches!(
                &*healthy.events.try_recv().unwrap(),
                Event::Delta { delta_id, .. } if *delta_id == delta
            ));
        }
        assert_eq!(*slow.close.borrow(), CloseCause::Closed);
        assert_eq!(*healthy.close.borrow(), CloseCause::Open);
        let slow_id = slow.registration.id;
        drop(slow);
        assert!(!hub.peers.lock().unwrap().contains_key(&slow_id));
    }
    #[test]
    fn revocation_reaches_a_full_queue_and_only_the_target_vault() {
        let hub = Arc::new(LiveHub::default());
        let user = Uuid::new_v4();
        let vault = Uuid::new_v4();
        let document = Uuid::new_v4();
        let removed = hub.register(user, vault).unwrap();
        let other_vault = hub.register(user, Uuid::new_v4()).unwrap();
        hub.subscribe(removed.registration.id, &HashSet::from([document]));
        for delta in 1..=QUEUE_SIZE as i64 + 1 {
            hub.delta(document, delta);
        }
        assert_eq!(*removed.close.borrow(), CloseCause::Closed);
        hub.revoke(vault, user);
        assert_eq!(*removed.close.borrow(), CloseCause::AccessRevoked);
        assert_eq!(*other_vault.close.borrow(), CloseCause::Open);
    }
}
