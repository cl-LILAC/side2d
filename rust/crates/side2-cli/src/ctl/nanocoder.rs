//! Nanocoder 1.32 reads hooks and MCP from different files. A hook failure
//! can veto a prompt or tool, even when Nanocoder runs outside SIDE2.

use super::HarnessFile;
use serde_json::{json, Value};
use side2_proto::Problem;
use std::{
    env, fs,
    io::{self, Write},
    os::unix::fs::MetadataExt,
    path::{Path, PathBuf},
};

const EVENTS: [(&str, &str); 4] = [
    ("session-start", "idle"),
    ("user-prompt-submit", "working"),
    ("pre-tool-use", "working"),
    ("session-end", "unknown"),
];

fn config_dir() -> Result<PathBuf, Problem> {
    let var = |key| {
        env::var_os(key)
            .filter(|s| !s.is_empty())
            .map(PathBuf::from)
    };
    var("NANOCODER_CONFIG_DIR")
        .or_else(|| {
            var("XDG_CONFIG_HOME")
                .or_else(|| var("HOME").map(|h| h.join(".config")))
                .map(|d| d.join("nanocoder"))
        })
        .filter(|p| p.is_absolute())
        .ok_or_else(|| Problem::invalid("expected an absolute Nanocoder config directory"))
}

// Keep the stable client entry point (including its argv[0] basename) across
// release switches. Never choose a different binary found on the project's PATH.
fn client() -> Result<(String, Vec<&'static str>), Problem> {
    let exe = env::current_exe().map_err(|_| Problem::invalid("cannot locate SIDE2 executable"))?;
    let metadata =
        fs::metadata(&exe).map_err(|_| Problem::invalid("cannot stat SIDE2 executable"))?;
    let installed = env::var_os("HOME").map(|h| PathBuf::from(h).join(".local/bin/side2ctl"));
    let invoked = env::args_os().next().map(PathBuf::from);
    let alias = [installed, invoked, Some(exe.with_file_name("side2ctl"))]
        .into_iter()
        .flatten()
        .find(|p| {
            p.is_absolute()
                && p.file_name().is_some_and(|name| name == "side2ctl")
                && fs::metadata(p)
                    .is_ok_and(|m| m.dev() == metadata.dev() && m.ino() == metadata.ino())
        });
    let (path, prefix) = match alias {
        Some(path) => (path, vec![]),
        None => (exe, vec!["ctl"]),
    };
    Ok((
        path.into_os_string()
            .into_string()
            .map_err(|_| Problem::invalid("non UTF-8 SIDE2 path"))?,
        prefix,
    ))
}

fn object<'a>(parent: &'a mut Value, key: &str) -> Result<&'a mut Value, Problem> {
    if parent.get(key).is_none() {
        parent[key] = json!({});
    }
    if !parent[key].is_object() {
        return Err(Problem::invalid(format!("expected {key} to be an object")));
    }
    Ok(&mut parent[key])
}

fn merge_hooks(root: &mut Value, command: &str) -> Result<Value, Problem> {
    let hooks = object(object(root, "nanocoder")?, "hooks")?;
    // Keep the hook's exit status passive even if the daemon accepts a
    // connection and stops responding. The ordinary RPC deadline exceeds
    // Nanocoder's hook timeout, at which point a hook can veto the action.
    if !side2_core::is_executable_command("/usr/bin/timeout") {
        return Err(Problem::missing("Nanocoder hooks require /usr/bin/timeout"));
    }
    let mut preview = json!({});
    for (event, state) in EVENTS {
        let name = format!("side2-{event}");
        let timeout = if event == "session-end" { 2000 } else { 3000 };
        let report = format!(
            "if [ -n \"${{SIDE2_SESSION_ID:-}}\" ] && [ -n \"${{SIDE2_SOCKET:-}}\" ]; then /usr/bin/timeout 1 {command} --socket \"$SIDE2_SOCKET\" report-agent env --state {state} --source hook --harness nanocoder >/dev/null 2>&1 || :; fi; exit 0"
        );
        let mut entry = json!({"name":name, "command":report, "timeout":timeout});
        let old_state = if event == "session-end" {
            "idle"
        } else {
            state
        };
        let legacy = format!(
            "[ -n \"${{SIDE2_SESSION_ID:-}}\" ] && (side2ctl --socket \"${{SIDE2_SOCKET:-}}\" report-agent \"$SIDE2_SESSION_ID\" --state {old_state} --source hook --harness nanocoder >/dev/null 2>&1 || true)"
        );
        if hooks.get(event).is_none() {
            hooks[event] = json!([]);
        }
        let entries = hooks[event].as_array_mut().ok_or_else(|| {
            Problem::invalid(format!("expected Nanocoder {event} hooks to be an array"))
        })?;
        let mut found = false;
        for current in entries.iter_mut() {
            if current["name"] != name {
                continue;
            }
            if found {
                return Err(Problem::invalid(format!("duplicate {name} hook")));
            }
            if current["command"] == legacy {
                current["command"] = json!(report);
            } else if current["command"] != report {
                return Err(Problem::invalid(format!(
                    "custom {name} hook already exists, leaving settings unchanged"
                )));
            }
            if let Some(ms) = current.get("timeout").and_then(Value::as_u64) {
                if ms <= 1000 {
                    return Err(Problem::invalid(format!(
                        "{name} timeout must exceed the one-second reporting deadline"
                    )));
                }
                entry["timeout"] = json!(ms);
            }
            found = true;
        }
        if !found {
            entries.push(entry.clone());
        }
        preview[event] = json!([entry]);
    }
    Ok(json!({"nanocoder":{"hooks":preview}}))
}

fn merge_mcp<'a>(
    root: &mut Value,
    bin: &str,
    mut args: Vec<&'a str>,
    profile: &'a str,
) -> Result<Value, Problem> {
    args.push("mcp");
    if !profile.is_empty() {
        args.extend(["--profile", profile]);
    }
    let args = json!(args);
    let runtime = env::var("XDG_RUNTIME_DIR")
        .ok()
        .filter(|p| !p.is_empty())
        .unwrap_or_else(|| format!("/run/user/{}", unsafe { libc::geteuid() }));
    let servers = object(root, "mcpServers")?;
    if let Some(old) = servers.get("side2") {
        if (old["command"] != bin && old["command"] != "side2ctl")
            || old["args"] != args
            || old.get("transport").is_some_and(|v| *v != "stdio")
            || old.get("url").is_some()
        {
            return Err(Problem::invalid("a different side2 MCP server or profile already exists, leaving settings unchanged"));
        }
    }
    let entry = object(servers, "side2")?;
    let vars = object(entry, "env")?;
    if vars.get("SIDE2_SESSION_ID").is_some() || vars.get("SIDE2_SOCKET").is_some() {
        return Err(Problem::invalid(
            "remove static SIDE2_SESSION_ID and SIDE2_SOCKET overrides to use per-terminal routing",
        ));
    }
    // An explicit env mapping makes Nanocoder forward the calling terminal's
    // routing variables. Never persist the current session id or socket.
    if vars.get("XDG_RUNTIME_DIR").is_none() {
        vars["XDG_RUNTIME_DIR"] = json!(runtime);
    }
    entry["command"] = json!(bin);
    entry["args"] = args;
    entry["transport"] = json!("stdio");
    if entry.get("toolTimeout").is_none() {
        entry["toolTimeout"] = json!(86_400_000);
    }
    if entry["enabled"] == false {
        eprintln!("warning: existing side2 MCP server remains disabled");
    }
    eprintln!("note: Nanocoder 1.32.0 ignores toolTimeout and limits questions to 60 seconds. timeout controls connection setup.");
    // Don't echo existing env, headers or other credentials, even on dry-run.
    let mut preview = json!({
        "command": bin,
        "args": entry["args"],
        "transport": "stdio",
        "toolTimeout": entry["toolTimeout"].as_u64(),
    });
    if entry["env"]["XDG_RUNTIME_DIR"] == runtime {
        preview["env"] = json!({"XDG_RUNTIME_DIR": runtime});
    }
    if let Some(enabled) = entry["enabled"].as_bool() {
        preview["enabled"] = json!(enabled);
    }
    Ok(json!({"mcpServers":{"side2":preview}}))
}

fn warn_overrides(file: &str, mcp: bool) {
    if mcp
        && ["NANOCODER_MCPSERVERS", "NANOCODER_MCPSERVERS_FILE"]
            .iter()
            .any(|k| env::var_os(k).is_some_and(|v| !v.is_empty()))
    {
        eprintln!("warning: Nanocoder environment settings can override the side2 MCP server");
    }
    // Inspect only a small regular file. Never execute or trust project code.
    let Ok(meta) = fs::symlink_metadata(file) else {
        return;
    };
    if !meta.is_file() || meta.len() > 1024 * 1024 {
        eprintln!("warning: cannot check project {file} for Nanocoder overrides");
        return;
    }
    let Ok(settings) = HarnessFile::open(Path::new(file).to_owned()).and_then(|f| f.json_object())
    else {
        eprintln!("warning: cannot check project {file} for Nanocoder overrides");
        return;
    };
    if mcp && settings["mcpServers"].get("side2").is_some() {
        eprintln!("warning: project .mcp.json can override the global side2 server");
    }
    if !mcp
        && settings["nanocoder"]["hooks"]
            .as_object()
            .is_some_and(|hooks| {
                hooks
                    .values()
                    .any(|entries| entries.as_array().is_some_and(|a| !a.is_empty()))
            })
    {
        eprintln!(
            "warning: valid project agents.config.json hooks replace all global Nanocoder hooks"
        );
    }
}

pub(super) fn install(
    dry_run: bool,
    config_path: String,
    profile: Option<&str>,
) -> Result<i32, Problem> {
    let file = if profile.is_some() {
        ".mcp.json"
    } else {
        "agents.config.json"
    };
    let path = if config_path.is_empty() {
        let dir = config_dir()?;
        if env::current_dir().ok().as_ref() != Some(&dir) {
            warn_overrides(file, profile.is_some());
        }
        dir.join(file)
    } else {
        PathBuf::from(config_path)
    };
    let (bin, prefix) = client()?;
    let settings = HarnessFile::open(path)?;
    let mut root = if settings.contents.is_empty() {
        json!({})
    } else {
        let parsed = side2_core::parse_json_strict(&settings.contents, usize::MAX, 64);
        if !parsed.ok || !parsed.value.is_object() {
            return Err(Problem::invalid(
                "expected a Nanocoder JSON object without duplicate keys",
            ));
        }
        parsed.value
    };
    let original = root.clone();
    let preview = match profile {
        Some(name) => merge_mcp(&mut root, &bin, prefix, name)?,
        None => {
            let mut command = format!("'{}'", bin.replace('\'', "'\\''"));
            if !prefix.is_empty() {
                command.push_str(" ctl");
            }
            merge_hooks(&mut root, &command)?
        }
    };
    let mut out = io::stdout().lock();
    if dry_run {
        writeln!(
            out,
            "# dry-run target: {}\n{preview:#}",
            settings.path.display()
        )
    } else {
        if original != root {
            settings.replace(format!("{root:#}\n").as_bytes())?;
        }
        writeln!(
            out,
            "configured Nanocoder {file} -> {}",
            settings.path.display()
        )
    }
    .map_err(|e| Problem::io(format!("write install summary: {e}")))?;
    Ok(0)
}
