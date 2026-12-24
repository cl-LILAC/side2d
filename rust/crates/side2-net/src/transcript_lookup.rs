//! Bounded transcript discovery shared by the WS gateway, native IPC and
//! background agent probes. Only the event loop can bind a discovered ID.
use std::collections::BTreeMap;
use std::os::fd::{OwnedFd, RawFd};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;
use std::time::{Duration, Instant};

use side2_core::{
    enforce_resource, find_transcript_until, nanocoder_transcript, workspace_path, CodexOrigin,
    TranscriptMatch,
};
use side2_proto::{
    ErrorResponse, Message, PaneKind, Problem, RequestId, SessionId, TranscriptFind, TranscriptPath,
};
use side2_vt::wall_now_ms;

use crate::background::Worker;
use crate::holder::ReplyTo;
use crate::server::{DaemonServer, PendingWsTranscriptLookup};
use crate::ws_v2::{find_session_space_id, json_err_response, json_ok_response, map_problem_code};

const MAX_LOOKUPS: usize = 8;

pub(crate) enum LookupClient {
    Web(PendingWsTranscriptLookup),
    Ipc {
        fd: RawFd,
        cookie: u64,
        rid: RequestId,
    },
    Probe,
}

struct Identity {
    epoch: u64,
    created: u64,
    alive: bool,
    harness: String,
    external: String,
    cwd: String,
    start: u64,
    nano_pid: i32,
}

struct Waiting {
    client: LookupClient,
    sid: SessionId,
    identity: Option<Identity>,
    guess: bool,
    bind: bool,
    cancelled: Arc<AtomicBool>,
}

struct Job {
    id: u64,
    query: TranscriptFind,
    observed_cwd: String,
    earliest_ms: u64,
    origin: Option<CodexOrigin>,
    nanocoder: Option<(i32, u64)>,
    deadline: Instant,
    cancelled: Arc<AtomicBool>,
}

// This message may cross a scoped connection. Do not identify the other
// terminal, its directory, or the guessed conversation.
pub(crate) const AMBIGUOUS_CHAT: &str =
    "Cannot verify this shell's saved chat. For a resumed conversation, open the original shell or use Term.";

impl Job {
    fn search(&self) -> Result<TranscriptMatch, Problem> {
        let expired = || self.cancelled.load(Ordering::Relaxed) || Instant::now() >= self.deadline;
        if expired() {
            return Err(Problem::io("transcript lookup timed out"));
        }
        if let Some((pid, start)) = self.nanocoder {
            return Ok(nanocoder_transcript(pid, start).unwrap_or_default());
        }
        let mut matched =
            find_transcript_until(&self.query, self.earliest_ms, self.origin.as_ref(), expired);
        if matched.path.path.is_empty()
            && self.query.external_session_id.is_empty()
            && !self.observed_cwd.is_empty()
            && workspace_path(&self.query.cwd) != workspace_path(&self.observed_cwd)
            && !expired()
        {
            let mut query = self.query.clone();
            query.cwd = self.observed_cwd.clone();
            matched =
                find_transcript_until(&query, self.earliest_ms, self.origin.as_ref(), expired);
        }
        if expired() {
            return Err(Problem::io("transcript lookup timed out"));
        }
        Ok(matched)
    }
}

pub(crate) struct LookupQueue {
    next: u64,
    waiting: BTreeMap<u64, Waiting>,
    worker: Worker<Job, (u64, Result<TranscriptMatch, Problem>)>,
}

impl LookupQueue {
    pub(crate) fn new(wake: &OwnedFd) -> Result<Self, Problem> {
        let worker = Worker::new("transcript-find", wake, MAX_LOOKUPS, |job: Job| {
            (!job.cancelled.load(Ordering::Relaxed)).then(|| (job.id, job.search()))
        })?;
        Ok(Self {
            next: 1,
            waiting: BTreeMap::new(),
            worker,
        })
    }

    fn cancel(&mut self, mut matches: impl FnMut(&Waiting) -> bool) {
        self.waiting.retain(|_, wait| {
            if !matches(wait) {
                return true;
            }
            wait.cancelled.store(true, Ordering::Relaxed);
            false
        });
    }

    pub(crate) fn forget_web_clients(&mut self, ids: &[u64]) {
        self.cancel(
            |w| matches!(&w.client, LookupClient::Web(item) if ids.contains(&item.client_id)),
        );
    }

    pub(crate) fn forget_ipc(&mut self, cookie: u64) {
        self.cancel(
            |w| matches!(w.client, LookupClient::Ipc {cookie: owner, ..} if owner == cookie),
        );
    }
}

impl DaemonServer {
    fn lookup_identity(&mut self, sid: SessionId) -> Option<Identity> {
        let status = self.resolved_status(sid)?;
        let probe = self.probes.get(&sid)?;
        let cwd = if probe.process.cwd.is_empty() {
            &probe.launch_cwd
        } else {
            &probe.process.cwd
        };
        Some(Identity {
            epoch: probe.epoch,
            created: probe.created_ms,
            alive: self.terminals.get(&sid)?.summary.alive,
            harness: status.harness,
            external: status.external_session_id,
            cwd: cwd.clone(),
            nano_pid: if probe.process.harness == "nanocoder" && !probe.process.ambiguous {
                probe.process.pid
            } else {
                0
            },
            start: if matches!(probe.process.harness.as_str(), "codex" | "nanocoder") {
                probe.process.start_time_ms
            } else {
                0
            },
        })
    }

    fn codex_origin(&mut self, sid: SessionId, start_ms: u64, cwd: &str) -> CodexOrigin {
        let mut origin = CodexOrigin {
            start_ms,
            ..Default::default()
        };
        for tab in &self.store.workspace().tabs {
            for node in &tab.nodes {
                if !node.is_split
                    && node.kind == PaneKind::Terminal
                    && node.session_id != sid
                    && !node.keep.external_session_id.is_empty()
                {
                    origin.owned.insert(node.keep.external_session_id.clone());
                }
            }
        }
        let cwd = workspace_path(cwd);
        let others: Vec<_> = self
            .terminals
            .iter()
            .filter_map(|(&other, t)| (other != sid && t.summary.alive).then_some(other))
            .collect();
        for other in others {
            if let Some(ag) = self.lookup_identity(other) {
                if !ag.external.is_empty() {
                    origin.owned.insert(ag.external);
                } else if ag.harness == "codex" && workspace_path(&ag.cwd) == cwd {
                    // Another launcher may still be between fork and exec.
                    // Its creation time can rule a match out, never claim it.
                    origin
                        .competing
                        .push(if ag.start == 0 { ag.created } else { ag.start });
                }
            }
        }
        origin
    }

    pub(crate) fn resume_lookup(
        &mut self,
        fd: RawFd,
        cookie: u64,
        rid: RequestId,
        mut query: TranscriptFind,
        msg: Message,
    ) {
        let sid = query.session_id;
        if let Message::TerminalBlocks(blocks) = msg {
            if !blocks.cwd.is_empty() {
                query.cwd = blocks.cwd;
                if let Some(probe) = self.probes.get_mut(&sid) {
                    if probe.launch_cwd.is_empty() {
                        probe.launch_cwd.clone_from(&query.cwd);
                    }
                }
                match self.queue_lookup(query, LookupClient::Ipc { fd, cookie, rid }) {
                    Ok(()) => return,
                    Err(e) => {
                        self.send_rpc_replies(
                            sid,
                            vec![(
                                ReplyTo::Ipc { fd, cookie, rid },
                                Message::ErrorResponse(ErrorResponse {
                                    code: e.code,
                                    message: e.message,
                                }),
                            )],
                        );
                        return;
                    }
                }
            }
        }
        self.send_rpc_replies(
            sid,
            vec![(
                ReplyTo::Ipc { fd, cookie, rid },
                Message::TranscriptPath(TranscriptPath::default()),
            )],
        );
    }

    pub(crate) fn queue_lookup(
        &mut self,
        mut query: TranscriptFind,
        client: LookupClient,
    ) -> Result<(), Problem> {
        let sid = query.session_id;
        let waiting = &self.lookups.waiting;
        // Reserve capacity for interactive requests and coalesce redundant probes.
        if matches!(client, LookupClient::Probe)
            && (waiting.len() >= MAX_LOOKUPS / 2 || waiting.values().any(|w| w.sid == sid))
        {
            return Ok(());
        }
        if waiting.len() >= MAX_LOOKUPS {
            return Err(Problem::limit("transcript lookup queue full"));
        }
        let mut identity = self.lookup_identity(sid);
        // A launcher's name can identify Codex before exec, leaving the
        // foreground probe cached without a PID or process start time.
        // Refresh it for interactive discovery, including resume IDs.
        if !matches!(client, LookupClient::Probe)
            && query.external_session_id.is_empty()
            && identity.as_ref().is_some_and(|ag| {
                ag.alive
                    && ag.start == 0
                    && ag.external.is_empty()
                    && (query.harness == "codex"
                        || (query.harness.is_empty() && ag.harness == "codex"))
            })
        {
            if let Some(probe) = self.probes.get_mut(&sid) {
                probe.next_probe_ms = 0;
            }
            identity = self.lookup_identity(sid);
        }
        let mut earliest_ms = 0;
        let mut bind = false;
        let mut observed_cwd = String::new();
        let mut origin = None;
        let mut nanocoder = None;
        if let Some(current) = &identity {
            if current.harness == "nanocoder" || query.harness == "nanocoder" {
                // No directory fallback, caller-provided conversation ID, or
                // recovery record may select a Nanocoder chat.
                if !current.alive
                    || current.nano_pid <= 0
                    || current.start == 0
                    || current.harness != "nanocoder"
                    || (!query.harness.is_empty() && query.harness != "nanocoder")
                    || !query.external_session_id.is_empty()
                {
                    return Err(Problem::missing("no active Nanocoder conversation"));
                }
                nanocoder = Some((current.nano_pid, current.start));
            }
            if let Some(p) = self.probes.get(&sid).filter(|p| p.epoch != 0) {
                // A directory match alone cannot identify a replacement agent.
                if (!query.harness.is_empty() && query.harness != current.harness)
                    || (!query.external_session_id.is_empty()
                        && query.external_session_id != current.external)
                    || (current.external.is_empty() && (p.process.ambiguous || current.start == 0))
                {
                    return Err(Problem::missing(
                        "waiting for verified foreground conversation",
                    ));
                }
            }
            if query.harness.is_empty() {
                query.harness.clone_from(&current.harness);
            }
            if query.external_session_id.is_empty() && query.harness == current.harness {
                query.external_session_id.clone_from(&current.external);
            }
            let guess = nanocoder.is_none() && query.external_session_id.is_empty();
            observed_cwd.clone_from(&current.cwd);
            if guess {
                if query.cwd.is_empty() {
                    query.cwd.clone_from(&observed_cwd);
                }
                // Older adopted holders can lack both a launch directory and a
                // readable foreground cwd. Ask that holder without stalling the loop.
                if current.alive && query.cwd.is_empty() {
                    if let LookupClient::Ipc { fd, cookie, rid } = &client {
                        let destination = ReplyTo::LookupCwd {
                            fd: *fd,
                            cookie: *cookie,
                            rid: *rid,
                            query: Box::new(query.clone()),
                        };
                        let blocks = side2_proto::TerminalBlocksRead {
                            session_id: sid,
                            max_blocks: 1,
                        };
                        if self.dispatch_async_holder(
                            destination,
                            &Message::TerminalBlocksRead(blocks),
                        )? {
                            return Ok(());
                        }
                    }
                }
                earliest_ms = current.created.saturating_sub(5000);
                if query.harness == "codex" && current.alive {
                    if !observed_cwd.is_empty() {
                        query.cwd.clone_from(&observed_cwd);
                    }
                    // A missing start must not disable identity checking. The
                    // next probe can retry once the process is identifiable.
                    origin = Some(if current.start == 0 {
                        CodexOrigin::default()
                    } else {
                        self.codex_origin(sid, current.start, &query.cwd)
                    });
                }
            }
            bind = nanocoder.is_none()
                && !matches!(client, LookupClient::Web(_))
                && current.alive
                && current.external.is_empty()
                && (current.harness.is_empty() || current.harness == query.harness)
                && (!guess || workspace_path(&observed_cwd) == workspace_path(&query.cwd));
        }
        let id = self.lookups.next;
        self.lookups.next = id.wrapping_add(1);
        let cancelled = Arc::new(AtomicBool::new(false));
        let guess = nanocoder.is_none() && query.external_session_id.is_empty();
        let job = Job {
            id,
            nanocoder,
            query,
            observed_cwd,
            earliest_ms,
            origin,
            deadline: Instant::now() + Duration::from_secs(2),
            cancelled: cancelled.clone(),
        };
        self.lookups.worker.submit(job)?;
        self.lookups.waiting.insert(
            id,
            Waiting {
                client,
                sid,
                identity,
                guess,
                bind,
                cancelled,
            },
        );
        Ok(())
    }

    fn finish_lookup(
        &mut self,
        wait: &Waiting,
        found: TranscriptMatch,
    ) -> Result<TranscriptPath, Problem> {
        let sid = wait.sid;
        let empty = || Ok(TranscriptPath::default());
        let current = self.lookup_identity(sid);
        let (before, now) = match (&wait.identity, current) {
            (Some(before), Some(now)) => (before, now),
            (None, None) => return Ok(found.path),
            _ => return empty(),
        };
        let path = found.path;
        if path.path.is_empty()
            || before.epoch != now.epoch
            || before.created != now.created
            || before.alive != now.alive
            || before.start != now.start
            || before.nano_pid != now.nano_pid
            || (wait.guess && before.cwd != now.cwd)
            || (before.harness != now.harness && path.harness != now.harness)
            || (before.external != now.external && path.external_session_id != now.external)
        {
            return empty();
        }
        if (wait.bind || wait.guess) && !path.external_session_id.is_empty() {
            let check_cwd = if let Some(ts) = found.timestamp_ms {
                if !self.codex_origin(sid, now.start, &now.cwd).unambiguous(ts) {
                    return empty();
                }
                ""
            } else if wait.guess {
                &now.cwd
            } else {
                ""
            };
            if self.transcript_conflicts(sid, &path.harness, &path.external_session_id, check_cwd) {
                if wait.guess && path.harness == "agy" {
                    return Err(Problem::missing(AMBIGUOUS_CHAT));
                }
                return empty();
            }
            if (wait.bind || found.timestamp_ms.is_some()) && now.alive && now.external.is_empty() {
                let probe = self.probes.entry(sid).or_default();
                probe.discovered_harness.clone_from(&path.harness);
                probe
                    .discovered_external_id
                    .clone_from(&path.external_session_id);
                if probe.epoch != 0 {
                    if let Some(t) = self.terminals.get_mut(&sid) {
                        let _ = t.set_agent_identity(&path.harness, &path.external_session_id);
                    }
                }
                self.publish_agent(sid, false);
            }
        }
        Ok(path)
    }

    pub(crate) fn cancel_pending_ws_transcript_lookups(&mut self, client_id: u64, sid: u64) {
        self.lookups.cancel(|w| {
            let LookupClient::Web(item) = &w.client else {
                return false;
            };
            if item.client_id != client_id || item.sid.0 != sid {
                return false;
            }
            self.ws_v2.send_client_json_if_id(
                &self.ep,
                item.client_fd,
                client_id,
                &json_err_response(&item.req_id, "cancelled", "subscription cancelled"),
            );
            true
        });
    }

    pub(crate) fn poll_lookups(&mut self) {
        while let Some((id, result)) = self.lookups.worker.take() {
            let Some(wait) = self.lookups.waiting.remove(&id) else {
                continue;
            };
            let result = result.and_then(|found| self.finish_lookup(&wait, found));
            match wait.client {
                LookupClient::Probe => {}
                LookupClient::Ipc { fd, cookie, rid } => {
                    let msg = match result {
                        Ok(path) => Message::TranscriptPath(path),
                        Err(e) => Message::ErrorResponse(ErrorResponse {
                            code: e.code,
                            message: e.message,
                        }),
                    };
                    self.send_rpc_replies(wait.sid, vec![(ReplyTo::Ipc { fd, cookie, rid }, msg)]);
                }
                LookupClient::Web(item) => {
                    if !self.ws_v2.client_matches_id(item.client_fd, item.client_id) {
                        continue;
                    }
                    let Some((_, caller)) = self.ws_v2.client_info(item.client_fd) else {
                        continue;
                    };
                    let sid = item.sid;
                    let response = (|| {
                        if caller.expires_at_ms != 0 && wall_now_ms() >= caller.expires_at_ms {
                            return Err(Problem::invalid("permission_denied: token expired"));
                        }
                        let space = find_session_space_id(self.store.workspace(), sid);
                        enforce_resource(&caller, &self.local_host, space, Some(sid.0))?;
                        let found = result?;
                        if found.path.is_empty() {
                            return Err(Problem::missing("no transcript found for session"));
                        }
                        self.install_ws_local_transcript(
                            item.client_id,
                            sid.0,
                            found.harness,
                            found.path,
                            item.from_epoch,
                            item.from_cursor,
                            item.limit,
                        )
                    })();
                    let code = response.as_ref().err().map_or("ok", map_problem_code);
                    let decision = if code == "permission_denied" {
                        "deny"
                    } else {
                        "allow"
                    };
                    self.audit_ws(
                        &caller,
                        &self.local_host.clone(),
                        "transcript.subscribe",
                        "transcript:read",
                        &format!("session:{}", sid.0),
                        decision,
                        code,
                    );
                    let json = match response {
                        Ok(payload) => json_ok_response(&item.req_id, payload),
                        Err(e) => json_err_response(&item.req_id, code, &e.message),
                    };
                    self.ws_v2.send_client_json_if_id(
                        &self.ep,
                        item.client_fd,
                        item.client_id,
                        &json,
                    );
                }
            }
        }
    }
}
