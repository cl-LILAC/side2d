//! `side2d` — statically linked musl multicall binary.
//!
//! Dispatches by `argv[0]` basename or subcommand:
//! - `side2ctl` / `side2d ctl ...` -> `side2ctl` CLI & MCP bridge
//! - `side2` / `side2d tui ...` / `side2d ui --tui ...` -> rescue console TUI
//! - `side2d hold ...` -> detached PTY holder
//! - `side2d updater ...` / `side2_updater` -> supervised updater
//! - `side2d --self-check [--checkpoint DIR]` -> inert read-only self-check
//! - `side2d [daemon] [flags...]` -> main daemon server

use std::env;
use std::io::Write;
use std::path::{Path, PathBuf};
use std::process::ExitCode;
use std::time::Duration;

use mimalloc::MiMalloc;
use side2_cli::{run_ctl_main, run_tui_main, run_updater_main};
use side2_core::{default_state, run_self_check, self_check_to_json, SelfCheckOptions};
use side2_crypto::{mesh_ping_client, serve_one_mesh_ping, HostIdentity};
use side2_net::{run_daemon_main, run_exec_shell_main, run_holder_main};
use side2_proto::{
    decode, encode, encode_s2f2_frame, pack_frame, unpack_frame, Hello, Message, Packet,
    RequestId, SessionId,
};
use side2_vt::VtTerminal;

#[global_allocator]
static GLOBAL: MiMalloc = MiMalloc;

fn shifted_args(args: &[String], skip: usize) -> Vec<String> {
    let mut out = Vec::with_capacity(args.len().saturating_sub(skip) + 1);
    out.push(args.first().cloned().unwrap_or_else(|| "side2d".into()));
    if args.len() > skip {
        out.extend_from_slice(&args[skip..]);
    }
    out
}

fn arg_value(args: &[String], flag: &str) -> Option<String> {
    for i in 0..args.len() {
        if args[i] == flag {
            return args.get(i + 1).cloned();
        }
        if let Some(rest) = args[i].strip_prefix(&format!("{flag}=")) {
            return Some(rest.to_string());
        }
    }
    None
}

fn run_phase0_check() -> Result<(), String> {
    let pkt = Packet {
        request_id: RequestId(1),
        message: Message::Hello(Hello {
            version: 7,
            client_name: "golden-client".into(),
        }),
    };
    let wire = encode(&pkt).map_err(|e| e.to_string())?;
    let dec = decode(&wire[4..]).map_err(|e| e.to_string())?;
    if dec != pkt {
        return Err("wire roundtrip mismatch".into());
    }

    let mut vt = VtTerminal::new(SessionId(42), 80, 24).map_err(|e| e.to_string())?;
    vt.write(b"\x1b[1;32mSIDE2-RUST-PHASE0\r\nReady");
    let frame = vt.capture(true).map_err(|e| e.to_string())?;
    let row0 = VtTerminal::plain_text_row(&frame, 0);
    let row1 = VtTerminal::plain_text_row(&frame, 1);
    if row0 != "SIDE2-RUST-PHASE0" || row1 != "Ready" {
        return Err(format!("unexpected VT rows: {row0:?} / {row1:?}"));
    }
    let s2f2 = encode_s2f2_frame(&frame);
    let compact = pack_frame(&frame).map_err(|e| e.to_string())?;
    let unpacked = unpack_frame(&compact).map_err(|e| e.to_string())?;
    if unpacked != frame {
        return Err("compact frame roundtrip mismatch".into());
    }

    let tmp = env::temp_dir().join(format!("side2-p0-{}", side2_crypto::random_hex(6)));
    let id = HostIdentity::load_or_create(&tmp, "phase0-check").map_err(|e| e.to_string())?;
    let sig = id
        .ed25519_sign("phase0", b"ok")
        .map_err(|e| e.to_string())?;
    let sig_ok = HostIdentity::ed25519_verify(&id.public_key_pem, "phase0", b"ok", &sig);
    let _ = std::fs::remove_dir_all(&tmp);
    if !sig_ok {
        return Err("Ed25519 verify failed".into());
    }

    let report = serde_json::json!({
        "ok": true,
        "phase": 3,
        "arch": env::consts::ARCH,
        "wire_variants": Message::VARIANT_COUNT,
        "vt_row0": row0,
        "vt_cursor": [frame.cursor.x, frame.cursor.y],
        "s2f2_bytes": s2f2.len(),
        "fingerprint_prefix": id.short_id(),
    });
    println!("{report}");
    Ok(())
}

fn run_self_check_cli(args: &[String], start_idx: usize) -> i32 {
    let mut checkpoint_dir = default_state();
    let mut require_checkpoint_dir = false;
    let mut i = start_idx;
    while i < args.len() {
        let a = args[i].as_str();
        if a == "--self-check" || a == "self-check" {
            i += 1;
        } else if a == "--require-checkpoint" {
            require_checkpoint_dir = true;
            i += 1;
        } else if let Some(rest) = a.strip_prefix("--checkpoint=") {
            checkpoint_dir = PathBuf::from(rest);
            i += 1;
        } else if let Some(rest) = a.strip_prefix("--state-dir=") {
            checkpoint_dir = PathBuf::from(rest);
            i += 1;
        } else if (a == "--checkpoint" || a == "--state-dir") && i + 1 < args.len() {
            checkpoint_dir = PathBuf::from(&args[i + 1]);
            i += 2;
        } else if a == "--help" || a == "-h" {
            println!("Usage: side2d --self-check [--checkpoint <dir> | --state-dir <dir>] [--require-checkpoint]");
            return 0;
        } else {
            eprintln!("side2d --self-check: unknown or incomplete option: {a}");
            return 1;
        }
    }
    let res = run_self_check(&SelfCheckOptions {
        checkpoint_dir,
        require_checkpoint_dir,
    });
    println!("{}", self_check_to_json(&res));
    if res.ok { 0 } else { 1 }
}

fn is_ctl_subcmd(s: &str) -> bool {
    matches!(
        s,
        "connect"
            | "mcp"
            | "status"
            | "space"
            | "tab"
            | "shell"
            | "run"
            | "read"
            | "send"
            | "interrupt"
            | "register-session"
            | "report-agent"
            | "wait"
            | "hook-install"
            | "mcp-install"
            | "term-list"
            | "term-new"
            | "buf-list"
            | "buf-open"
            | "doctor"
            | "stats"
            | "token"
            | "mesh"
            | "release"
            | "config"
            | "recover-sessions"
            | "activity"
    )
}

fn print_help() {
    println!(
        "SIDE2 (Rust) — unified static headless daemon, CLI, updater, and rescue TUI\n\n\
         Usage:\n\
           side2d [daemon] [opts...]              Run headless daemon (default)\n\
               --ws-v2-listen HOST:PORT [--ws-v2-tls]  Optional TCP listener\n\
               --ws-v2-tls-listen HOST:PORT            Dedicated TLS 1.3 listener\n\
               --ws-v2-tls-cert CHAIN --ws-v2-tls-key KEY  WSS PEM files\n\
               --ws-v2-idle-ping-ms MS                 TCP idle check (120000)\n\
           side2d hold [opts...] -- <cmd>         Run detached terminal holder\n\
           side2d ctl [opts...] <cmd> [args...]   Run side2ctl CLI / MCP bridge\n\
           side2d connect | mcp | status | space | tab | shell | run | read | send |\n\
             interrupt | register-session | doctor | token | mesh | release | config\n\
           side2d tui [opts...]                   Run rescue console TUI\n\
           side2d updater <apply|resume|status>   Run supervised updater\n\
           side2d --self-check [--checkpoint DIR] Run inert read-only self-check\n\n\
         Symlink aliases:\n\
           side2 [opts...]                        Launches console TUI directly\n\
           side2ctl <subcmd> ...                  Runs CLI directly"
    );
}

fn exit_from_i32(code: i32) -> ExitCode {
    ExitCode::from((code & 0xff) as u8)
}

/// The release profile aborts on panic, so the hook is the only chance to
/// record why a daemon or holder died. Holders write this to `holder.log`.
fn install_panic_hook(args: &[String]) {
    let mut role = args
        .first()
        .and_then(|a| Path::new(a).file_name())
        .map(|n| n.to_string_lossy().into_owned())
        .unwrap_or_else(|| "side2d".into());
    if let Some(sub) = args.get(1).filter(|a| !a.starts_with('-')) {
        role.push(' ');
        role.push_str(sub);
        if sub == "hold" {
            if let Some(id) = arg_value(args, "--id") {
                role.push_str(&format!(" session={id}"));
            }
        }
    }
    std::panic::set_hook(Box::new(move |info| {
        let location = info
            .location()
            .map(|l| format!("{}:{}", l.file(), l.line()))
            .unwrap_or_else(|| "unknown location".into());
        let payload = info.payload();
        let message = payload
            .downcast_ref::<&str>()
            .map(|s| s.to_string())
            .or_else(|| payload.downcast_ref::<String>().cloned())
            .unwrap_or_else(|| "non-string panic payload".into());
        let unix_ms = std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .map(|d| d.as_millis())
            .unwrap_or(0);
        side2_core::log_error(
            "panic",
            &format!(
                "{role} pid={} unix_ms={unix_ms} panicked at {location}: {message}",
                std::process::id()
            ),
        );
    }));
}

fn main() -> ExitCode {
    let args: Vec<String> = env::args().collect();
    install_panic_hook(&args);
    let argv0 = args.first().map(|s| s.as_str()).unwrap_or("side2d");
    let prog = Path::new(argv0)
        .file_name()
        .and_then(|n| n.to_str())
        .unwrap_or("side2d");

    if prog == "side2ctl" {
        if let Some(sub) = args.get(1).map(|s| s.as_str()) {
            match sub {
                "tui" => return exit_from_i32(run_tui_main(&shifted_args(&args, 2))),
                "updater" => return exit_from_i32(run_updater_main(&shifted_args(&args, 2))),
                "--self-check" | "self-check" => return exit_from_i32(run_self_check_cli(&args, 2)),
                _ => {}
            }
        }
        return exit_from_i32(run_ctl_main(&args));
    }
    if prog == "side2_updater"
        || prog == "side2-updater"
        || prog == "side2_updater_harness"
    {
        return exit_from_i32(run_updater_main(&args));
    }
    if prog == "side2" {
        let mut fwd = Vec::with_capacity(args.len());
        fwd.push(args.first().cloned().unwrap_or_else(|| "side2".into()));
        for a in args.iter().skip(1) {
            if a == "--tui" {
                continue;
            }
            if a == "--gui" {
                eprintln!("side2: embedded GUI client has been removed (use console TUI without --gui)");
                return ExitCode::from(1);
            }
            fwd.push(a.clone());
        }
        return exit_from_i32(run_tui_main(&fwd));
    }

    let first = args.get(1).map(|s| s.as_str());
    match first {
        Some("--help") | Some("-h") | Some("help") => {
            print_help();
            return ExitCode::SUCCESS;
        }
        Some("hold") => return exit_from_i32(run_holder_main(&args[2..])),
        Some("exec-shell") => return exit_from_i32(run_exec_shell_main(&args[2..])),
        Some("ctl") => return exit_from_i32(run_ctl_main(&shifted_args(&args, 2))),
        Some("updater") => return exit_from_i32(run_updater_main(&shifted_args(&args, 2))),
        Some("tui") => return exit_from_i32(run_tui_main(&shifted_args(&args, 2))),
        Some("ui") => {
            let mut fwd = vec![args.first().cloned().unwrap_or_else(|| "side2d".into())];
            let mut start = 2;
            if args.get(2).map(|s| s.as_str()) == Some("launch") {
                start = 3;
            }
            for a in args.iter().skip(start) {
                if a == "--gui" {
                    eprintln!("side2d: embedded GUI client has been removed (try: side2d tui)");
                    return ExitCode::from(1);
                }
                if a == "--tui" {
                    continue;
                }
                fwd.push(a.clone());
            }
            return exit_from_i32(run_tui_main(&fwd));
        }
        Some("daemon") => return exit_from_i32(run_daemon_main(&args[2..])),
        Some("--self-check") | Some("self-check") => {
            return exit_from_i32(run_self_check_cli(&args, 2))
        }
        Some(sub) if is_ctl_subcmd(sub) => return exit_from_i32(run_ctl_main(&args)),
        Some("--phase0-check") => {
            return match run_phase0_check() {
                Ok(()) => ExitCode::SUCCESS,
                Err(e) => {
                    eprintln!("phase0-check failed: {e}");
                    ExitCode::FAILURE
                }
            };
        }
        Some("--phase0-mesh-ping") => {
            let Some(state_dir) = arg_value(&args, "--state-dir") else {
                eprintln!("missing --state-dir");
                return ExitCode::from(2);
            };
            let Some(addr) = arg_value(&args, "--addr") else {
                eprintln!("missing --addr");
                return ExitCode::from(2);
            };
            let Some(peer_fp) = arg_value(&args, "--peer-fp") else {
                eprintln!("missing --peer-fp");
                return ExitCode::from(2);
            };
            let label = arg_value(&args, "--label").unwrap_or_else(|| "rust-client".into());
            let id = match HostIdentity::load_or_create(PathBuf::from(state_dir), label) {
                Ok(id) => id,
                Err(e) => {
                    eprintln!("load_or_create failed: {e}");
                    return ExitCode::FAILURE;
                }
            };
            return match mesh_ping_client(&id, &addr, &peer_fp, Duration::from_secs(10)) {
                Ok(reply) => {
                    println!("{reply}");
                    ExitCode::SUCCESS
                }
                Err(e) => {
                    eprintln!("mesh-ping failed: {e}");
                    ExitCode::FAILURE
                }
            };
        }
        Some("--phase0-mesh-server") => {
            let Some(state_dir) = arg_value(&args, "--state-dir") else {
                eprintln!("missing --state-dir");
                return ExitCode::from(2);
            };
            let listen = arg_value(&args, "--listen").unwrap_or_else(|| "127.0.0.1:0".into());
            let Some(peer_fp) = arg_value(&args, "--peer-fp") else {
                eprintln!("missing --peer-fp");
                return ExitCode::from(2);
            };
            let label = arg_value(&args, "--label").unwrap_or_else(|| "rust-server".into());
            let id = match HostIdentity::load_or_create(PathBuf::from(state_dir), label) {
                Ok(id) => id,
                Err(e) => {
                    eprintln!("load_or_create failed: {e}");
                    return ExitCode::FAILURE;
                }
            };
            let res = serve_one_mesh_ping(&id, &listen, &peer_fp, |bound| {
                println!("BOUND {bound}");
                let _ = std::io::stdout().flush();
            });
            return match res {
                Ok(req) => {
                    println!("REQ {req}");
                    ExitCode::SUCCESS
                }
                Err(e) => {
                    eprintln!("mesh-server failed: {e}");
                    ExitCode::FAILURE
                }
            };
        }
        _ => {}
    }

    if prog == "side2" {
        return exit_from_i32(run_tui_main(&args));
    }

    exit_from_i32(run_daemon_main(&args[1..]))
}
