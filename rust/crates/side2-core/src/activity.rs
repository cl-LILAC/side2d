//! Read-only activity projection (`daemon/activity.{hpp,cpp}`).
//!
//! Produces the sanitized JSON snapshot served on `<daemon_socket>.activity`
//! and optionally pushed to an HTTPS observer endpoint.

use serde_json::json;
use side2_proto::AgentState;

const MAX_HOSTS: usize = 64;
const MAX_AGENTS: usize = 256;
const MAX_LABEL: usize = 64;

#[derive(Debug, Clone)]
pub struct ActivityHost {
    pub label: String,
    pub online: bool,
}

#[derive(Debug, Clone)]
pub struct ActivitySession {
    pub host: String,
    pub project: String,
    pub task: String,
    pub harness: String,
    pub state: AgentState,
    pub has_prompt: bool,
    pub alive: bool,
}

pub fn sanitize_activity_label(raw: &str) -> String {
    let mut out = String::new();
    let mut prev_space = true;
    for ch in raw.chars() {
        if out.len() >= MAX_LABEL {
            break;
        }
        let ok = ch.is_ascii_alphanumeric()
            || matches!(ch, '.' | '_' | '+' | '-' | '(' | ')');
        if ok {
            out.push(ch);
            prev_space = false;
        } else if ch == ' ' && !prev_space {
            out.push(' ');
            prev_space = true;
        }
    }
    while out.ends_with(' ') {
        out.pop();
    }
    out
}

pub fn activity_json(hosts: &[ActivityHost], sessions: &[ActivitySession]) -> String {
    if hosts.len() > MAX_HOSTS {
        return String::new();
    }

    let mut host_names: Vec<String> = Vec::new();
    let mut offline: usize = 0;
    for h in hosts {
        if !h.online {
            offline += 1;
            continue;
        }
        let label = sanitize_activity_label(&h.label);
        if !label.is_empty() {
            host_names.push(label);
        }
    }

    let mut agents: Vec<serde_json::Value> = Vec::new();
    for s in sessions {
        if !s.alive || s.state == AgentState::Exited {
            continue;
        }
        if !s.has_prompt && s.state == AgentState::Unknown && s.harness.is_empty() {
            continue;
        }
        if agents.len() >= MAX_AGENTS {
            return String::new();
        }

        let host = sanitize_activity_label(&s.host);
        if host.is_empty() {
            continue;
        }
        let mut project = sanitize_activity_label(&s.project);
        if project.is_empty() {
            project = "workspace".to_string();
        }
        let task = sanitize_activity_label(&s.task);

        let (state_str, needs_input) = if s.has_prompt {
            ("blocked", true)
        } else {
            match s.state {
                AgentState::Working => ("working", false),
                AgentState::Blocked => ("blocked", true),
                AgentState::Idle | AgentState::Unknown => ("idle", false),
                AgentState::Exited => continue,
            }
        };

        agents.push(json!({
            "host": host,
            "project": project,
            "task": task,
            "state": state_str,
            "needs_input": needs_input,
        }));
    }

    let doc = json!({
        "hosts": host_names,
        "agents": agents,
        "offline": offline,
    });
    let mut s = serde_json::to_string(&doc).unwrap_or_default();
    s.push('\n');
    s
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn sanitizes_and_filters_sessions() {
        let hosts = vec![
            ActivityHost {
                label: "workstation 1!".into(),
                online: true,
            },
            ActivityHost {
                label: "laptop".into(),
                online: false,
            },
        ];
        let sessions = vec![
            ActivitySession {
                host: "workstation 1!".into(),
                project: "side2d".into(),
                task: "tab\tname".into(),
                harness: "claude".into(),
                state: AgentState::Working,
                has_prompt: false,
                alive: true,
            },
            ActivitySession {
                host: "workstation 1!".into(),
                project: "shell".into(),
                task: "bash".into(),
                harness: String::new(),
                state: AgentState::Unknown,
                has_prompt: false,
                alive: true,
            },
            ActivitySession {
                host: "workstation 1!".into(),
                project: "prompt".into(),
                task: "ask".into(),
                harness: String::new(),
                state: AgentState::Unknown,
                has_prompt: true,
                alive: true,
            },
        ];
        let out = activity_json(&hosts, &sessions);
        let v: serde_json::Value = serde_json::from_str(out.trim()).unwrap();
        assert_eq!(v["hosts"], json!(["workstation 1"]));
        assert_eq!(v["offline"], 1);
        assert_eq!(v["agents"].as_array().unwrap().len(), 2);
        assert_eq!(v["agents"][0]["state"], "working");
        assert_eq!(v["agents"][0]["needs_input"], false);
        assert_eq!(v["agents"][1]["state"], "blocked");
        assert_eq!(v["agents"][1]["needs_input"], true);
    }
}
