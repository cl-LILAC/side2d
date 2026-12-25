//! Retire the stuck owner of a resumed conversation. No client pairing
//! state, input replay or directory-based choice of a "newest" session.
//! Only Antigravity has a positive shutdown signal for a still-live process.
use super::*;
use crate::background::Worker;
use side2_core::{find_transcript, AgyLog, AutoCloseExited};
use side2_proto::{TranscriptFind, TranscriptTail};

const SCAN_MS: u64 = 3_000;
const MAX_AGENTS: usize = 64;

#[derive(Clone, Debug, PartialEq, Eq)]
struct Agent {
    sid: SessionId,
    process: ForegroundAgent,
    epoch: u64,
}

struct Pair {
    old: Agent,
    new: Agent,
    old_log: AgyLog,
    new_log: AgyLog,
}

impl Pair {
    fn id(&self) -> &str {
        &self.old.process.external_session_id
    }

    // The active CLI can append new messages during the grace period. Its
    // file identity and verified conversation must stay the same. The
    // stopped CLI's file and terminal must remain completely unchanged.
    fn confirms(&self, earlier: &Self) -> bool {
        self.old == earlier.old
            && self.new == earlier.new
            && self.old_log == earlier.old_log
            && self.new_log.same_file(&earlier.new_log)
    }
}

#[derive(Default)]
pub(super) struct ResumeQueue {
    worker: Option<Worker<Vec<Agent>, Vec<Pair>>>,
    next_ms: u64,
    started: Option<u64>,
    previous: Vec<(Pair, u64, Generation)>,
}

// Read potentially large files only off the event loop, and only if a
// directly launched CLI has actually relinquished its TTY. Two CLIs can
// share a diagnostic file when they start within the same second.
fn inspect(agents: Vec<Agent>) -> Vec<Pair> {
    let possible: BTreeSet<_> = agents
        .iter()
        .filter_map(|a| {
            let id = a.process.external_session_id.as_str();
            (!id.is_empty() && a.process.agy_terminal_state(true)).then_some(id)
        })
        .collect();
    if possible.is_empty() {
        return Vec::new();
    }
    let logs: Vec<_> = agents
        .iter()
        .map(|a| AgyLog::for_process(a.process.pid))
        .collect();
    let mut streams = Vec::new();
    let mut budget = 16 * 1024 * 1024u64;
    for (agent, log) in agents.iter().zip(&logs) {
        let Some(log) = log else { continue };
        let id = agent.process.external_session_id.as_str();
        if !id.is_empty() && !possible.contains(id) {
            continue;
        }
        if logs
            .iter()
            .flatten()
            .filter(|other| log.same_file(other))
            .count()
            != 1
        {
            continue;
        }
        // Never select from a partial scan just because another candidate
        // exceeds the aggregate I/O budget.
        let Some(left) = budget.checked_sub(log.read_size()) else {
            return Vec::new();
        };
        budget = left;
        let Some(stream) = log.stream(agent.process.pid) else {
            continue;
        };
        streams.push((agent, log, stream));
    }
    let mut pairs = Vec::new();
    for (old, old_log, stream) in &streams {
        let id = &stream.conversation;
        if !stream.stopped
            || *id != old.process.external_session_id
            || !old.process.agy_terminal_state(true)
        {
            continue;
        }
        let mut others = streams
            .iter()
            .filter(|(a, _, s)| a.sid != old.sid && s.conversation == *id);
        let Some((new, new_log, live)) = others.next() else {
            continue;
        };
        if others.next().is_some()
            || live.stopped
            || new.process.start_time_ms <= old.process.start_time_ms
            || !new.process.agy_terminal_state(false)
            || !compatible(&new.process.external_session_id, id)
        {
            continue;
        }
        let found = find_transcript(
            &TranscriptFind {
                session_id: new.sid,
                harness: "agy".into(),
                external_session_id: id.clone(),
                cwd: new.process.cwd.clone(),
            },
            0,
        );
        if found.external_session_id != *id
            || !tail_transcript(&TranscriptTail {
                path: found.path,
                offset: 0,
                max_bytes: 1,
            })
            .is_ok_and(|chunk| chunk.next_offset == 1)
        {
            continue;
        }
        pairs.push(Pair {
            old: (*old).clone(),
            new: (*new).clone(),
            old_log: (*old_log).clone(),
            new_log: (*new_log).clone(),
        });
    }
    pairs
}

fn compatible(observed: &str, expected: &str) -> bool {
    observed.is_empty() || observed == expected
}

impl DaemonServer {
    pub(crate) fn consolidate_recovery(&mut self) {
        if self.reap.auto_close_exited != AutoCloseExited::Off {
            let live = self
                .terminals
                .iter()
                .filter(|(_, t)| t.summary.alive)
                .map(|(&sid, _)| sid)
                .collect();
            match self
                .store
                .consolidate_pending_resumes(&mut self.pending_recoveries, &live)
            {
                Ok(0) => {}
                Ok(n) => log_info(
                    "recovery",
                    &format!("consolidated {n} duplicate resume entries"),
                ),
                Err(e) => log_warn("recovery", &format!("cannot consolidate recovery: {e}")),
            }
        }
    }

    pub(super) fn queue_resumes(&mut self, now: u64) {
        if self.reap.auto_close_exited == AutoCloseExited::Off
            || self.resumes.started.is_some()
            || now < self.resumes.next_ms
        {
            return;
        }
        self.resumes.next_ms = now.saturating_add(SCAN_MS);
        let agents: Vec<_> = self
            .probes
            .iter()
            .filter(|(sid, p)| {
                p.process.harness == "agy"
                    && self.terminals.get(sid).is_some_and(|t| t.summary.alive)
            })
            .take(MAX_AGENTS + 1)
            .map(|(&sid, p)| Agent {
                sid,
                process: p.process.clone(),
                epoch: p.epoch,
            })
            .collect();
        if !(2..=MAX_AGENTS).contains(&agents.len())
            || agents
                .iter()
                .all(|a| a.process.external_session_id.is_empty())
        {
            self.resumes.previous.clear();
            return;
        }
        if self.resumes.worker.is_none() {
            self.resumes.worker = Worker::new("agy-resume", &self.wakeup_efd, 1, |agents| {
                Some(inspect(agents))
            })
            .ok();
        }
        self.resumes.started = self
            .resumes
            .worker
            .as_ref()
            .is_some_and(|w| w.submit(agents).is_ok())
            .then_some(now);
    }

    pub(super) fn poll_resumes(&mut self) {
        let Some(pairs) = self.resumes.worker.as_ref().and_then(Worker::take) else {
            return;
        };
        let previous = std::mem::take(&mut self.resumes.previous);
        let now = steady_now_ms();
        let Some(started) = self.resumes.started.take() else {
            return;
        };
        if now.saturating_sub(started) >= SCAN_MS {
            return;
        }
        let grace = self
            .reap
            .auto_close_grace_s
            .saturating_mul(1000)
            .max(SCAN_MS);
        for pair in pairs {
            if !self.can_resume(&pair) {
                continue;
            }
            let generation = self.terminals[&pair.old.sid].current_screen().generation;
            let since = previous
                .iter()
                .find(|(p, _, g)| pair.confirms(p) && *g == generation)
                .map_or(now, |(_, since, _)| *since);
            if now.saturating_sub(since) < grace {
                self.resumes.previous.push((pair, since, generation));
                continue;
            }
            self.finish_resume(&pair);
        }
    }

    fn can_resume(&mut self, pair: &Pair) -> bool {
        let id = pair.id();
        if self.reap.auto_close_exited == AutoCloseExited::Off
            || self.terminals.iter().any(|(&sid, t)| {
                sid != pair.old.sid
                    && sid != pair.new.sid
                    && (t.current_agent_status().external_session_id == id
                        || self.probes.get(&sid).is_some_and(|p| {
                            p.process.external_session_id == id
                                || p.discovered_external_id == id
                                || p.published_external_id == id
                        }))
            })
        {
            return false;
        }
        for (agent, log, old) in [
            (&pair.old, &pair.old_log, true),
            (&pair.new, &pair.new_log, false),
        ] {
            let sid = agent.sid;
            if self.submit_pending(sid)
                || self
                    .mcp
                    .pending_prompts
                    .values()
                    .any(|p| p.prompt.session_id == sid)
            {
                return false;
            }
            let Some(t) = self.terminals.get(&sid) else {
                return false;
            };
            if !t.summary.alive || t.raw_fd().is_none() || (old && t.attention) {
                return false;
            }
            if old {
                let root = if t.is_held() {
                    t.raw_fd().map(holder_pty_child).unwrap_or(-1)
                } else {
                    t.local_pid()
                };
                if root != agent.process.pid {
                    return false;
                }
            }
            let raw = t.current_agent_status();
            if !compatible(&raw.harness, "agy")
                || !compatible(&raw.external_session_id, id)
                || (old && matches!(raw.state, AgentState::Working | AgentState::Blocked))
            {
                return false;
            }
            let Some(probe) = self.probes.get_mut(&sid) else {
                return false;
            };
            probe.next_probe_ms = 0;
            let Some(status) = self.resolved_status(sid) else {
                return false;
            };
            let probe = &self.probes[&sid];
            if probe.process != agent.process
                || probe.epoch != agent.epoch
                || !compatible(&status.harness, "agy")
                || !compatible(&status.external_session_id, id)
                || !compatible(&probe.discovered_external_id, id)
                || (old && matches!(status.state, AgentState::Working | AgentState::Blocked))
                || !agent.process.agy_terminal_state(old)
                || !log.still_open(agent.process.pid)
            {
                return false;
            }
        }
        true
    }

    fn finish_resume(&mut self, pair: &Pair) {
        let old = pair.old.sid;
        let sid = pair.new.sid;
        let reg = TerminalSessionRegister {
            session_id: sid,
            harness: "agy".into(),
            external_session_id: pair.id().into(),
            cwd: pair.new.process.cwd.clone(),
        };
        // Keep the original terminal alive on any error. Write the recovery
        // record before closing the holder, including for an orphaned source.
        match self.store.handoff_terminal(old, &reg) {
            Ok(true) => {}
            Ok(false) => return,
            Err(e) => {
                log_warn("resume", &format!("conversation handoff failed: {e}"));
                return;
            }
        }
        self.emit(
            Message::WorkspaceStateUpdated(WorkspaceStateUpdated {
                state: self.store.workspace().clone(),
            }),
            None,
        );
        if self
            .with_holder_write(sid, |t| {
                t.set_agent_identity(&reg.harness, &reg.external_session_id)
            })
            .is_err()
        {
            return;
        }
        if let Some(p) = self.probes.get_mut(&sid) {
            p.discovered_harness = reg.harness;
            p.discovered_external_id = reg.external_session_id;
        }
        self.destroy_terminal(old, ReapPaneAction::None, "conversation_resumed");
        self.publish_agent(sid, false);
        log_info(
            "resume",
            &format!(
                "retired stopped Antigravity terminal {} after resume on {}",
                old.0, sid.0
            ),
        );
    }
}
