//! SIDE2 Rust multicall binary — Phase 1 daemon + detached holders + Phase 0 checks.

use std::env;
use std::io::Write;
use std::path::PathBuf;
use std::process::ExitCode;
use std::time::Duration;

use mimalloc::MiMalloc;
use side2_crypto::{mesh_ping_client, serve_one_mesh_ping, HostIdentity};
use side2_net::{run_daemon_main, run_holder_main};
use side2_proto::{
    decode, encode, encode_s2f2_frame, pack_frame, unpack_frame, Hello, Message, Packet,
    RequestId, SessionId,
};
use side2_vt::VtTerminal;

#[global_allocator]
static GLOBAL: MiMalloc = MiMalloc;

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
        "phase": 1,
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

fn print_help() {
    println!(
        "SIDE2 (Rust) — unified headless daemon and terminal holder\n\n\
         Usage:\n\
           side2d [daemon] [opts...]        Run headless daemon (default)\n\
           side2d hold [opts...] -- <cmd>   Run detached terminal holder\n\
           side2d --phase0-check            Run built-in wire/VT/crypto self-check"
    );
}

fn main() -> ExitCode {
    let args: Vec<String> = env::args().collect();
    if args.len() < 2 {
        return ExitCode::from(run_daemon_main(&[]) as u8);
    }

    match args[1].as_str() {
        "--help" | "-h" | "help" => {
            print_help();
            ExitCode::SUCCESS
        }
        "daemon" => ExitCode::from(run_daemon_main(&args[2..]) as u8),
        "hold" => ExitCode::from(run_holder_main(&args[2..]) as u8),
        "--phase0-check" => match run_phase0_check() {
            Ok(()) => ExitCode::SUCCESS,
            Err(e) => {
                eprintln!("phase0-check failed: {e}");
                ExitCode::FAILURE
            }
        },
        "--phase0-mesh-ping" => {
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
            match mesh_ping_client(&id, &addr, &peer_fp, Duration::from_secs(10)) {
                Ok(reply) => {
                    println!("{reply}");
                    ExitCode::SUCCESS
                }
                Err(e) => {
                    eprintln!("mesh-ping failed: {e}");
                    ExitCode::FAILURE
                }
            }
        }
        "--phase0-mesh-server" => {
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
            match res {
                Ok(req) => {
                    println!("REQ {req}");
                    ExitCode::SUCCESS
                }
                Err(e) => {
                    eprintln!("mesh-server failed: {e}");
                    ExitCode::FAILURE
                }
            }
        }
        // Default: daemon flags like --socket, --state-dir, --no-holders, etc.
        _ => ExitCode::from(run_daemon_main(&args[1..]) as u8),
    }
}
