use side2_core::{
    canonicalize_transcript_path, find_transcript, nanocoder_transcript, tail_transcript,
    TranscriptStream, TranscriptWatcher, RECENT_OFFSET,
};
use side2_proto::{TranscriptFind, TranscriptTail};
use std::fs;
use std::os::unix::fs::{symlink, PermissionsExt};
use std::path::PathBuf;

#[test]
fn replay_sanitized_snapshot_and_clear_on_rotation() {
    let mut stream = TranscriptStream::new("nanocoder", "fixture", Default::default());
    let jsonl = br#"{"role":"meta","truncated":true}
{"role":"system","text":"hidden"}
{"role":"user","text":"Hello"}
{"role":"call","name":"read_file","id":"one","arguments":{"path":"hidden"}}
{"role":"tool","id":"one","result":"hidden"}
{"role":"call","name":"run","id":"two"}
{"role":"tool","id":"two","failed":true}
{"role":"assistant","text":"Done","reasoning":"hidden"}
"#;
    let first = stream.ingest_bytes(jsonl, false, false);
    assert!(first.meta.history_truncated);
    assert_eq!(first.entries.len(), 4);
    assert_eq!(first.entries[0].markdown, "Hello");
    assert_eq!(first.entries[1].status, "complete");
    assert_eq!(first.entries[2].status, "failed");
    assert_eq!(first.entries[3].markdown, "Done");
    assert!(!first.to_json().to_string().contains("hidden"));
    let clear = stream.ingest_bytes(b"{\"role\":\"meta\"}\n", true, false);
    assert!(clear.entries.is_empty() && clear.reset);
    assert!(clear.epoch > first.epoch && !clear.meta.history_truncated);
}

#[test]
fn only_private_runtime_projection_for_exact_process() {
    // Set environment only in this integration-test process.
    let pid = std::process::id() as i32;
    let dir = std::env::temp_dir().join(format!("side2-chat-{pid}"));
    fs::create_dir(&dir).unwrap();
    fs::set_permissions(&dir, fs::Permissions::from_mode(0o700)).unwrap();
    std::env::set_var("XDG_RUNTIME_DIR", &dir);
    let root = dir.join("side2-nanocoder");
    fs::create_dir(&root).unwrap();
    fs::set_permissions(&root, fs::Permissions::from_mode(0o700)).unwrap();
    let stat = fs::read_to_string("/proc/self/stat").unwrap();
    let ticks: u64 = stat[stat.rfind(')').unwrap() + 1..]
        .split_whitespace()
        .nth(19)
        .unwrap()
        .parse()
        .unwrap();
    let btime: u64 = fs::read_to_string("/proc/stat")
        .unwrap()
        .lines()
        .find_map(|line| line.strip_prefix("btime "))
        .unwrap()
        .parse()
        .unwrap();
    let start = btime * 1000 + ticks * 1000 / unsafe { libc::sysconf(libc::_SC_CLK_TCK) } as u64;
    let live = root.join(format!("{pid}-{ticks}.jsonl"));
    let guess = TranscriptFind {
        harness: "nanocoder".into(),
        cwd: root.display().to_string(),
        external_session_id: "12345678".into(),
        ..Default::default()
    };
    assert!(find_transcript(&guess, 0).path.is_empty());
    assert!(nanocoder_transcript(pid, start).is_none());
    let private_file = dir.join("secret");
    fs::write(&private_file, b"hidden").unwrap();
    symlink(&private_file, &live).unwrap();
    assert!(nanocoder_transcript(pid, start).is_none());
    assert!(canonicalize_transcript_path(live.to_str().unwrap()).is_err());
    fs::remove_file(&live).unwrap();
    fs::write(&live, b"saved\n").unwrap();
    fs::set_permissions(&live, fs::Permissions::from_mode(0o644)).unwrap();
    assert!(nanocoder_transcript(pid, start).is_none());
    fs::set_permissions(&live, fs::Permissions::from_mode(0o600)).unwrap();
    fs::hard_link(&live, root.join("alias")).unwrap();
    assert!(nanocoder_transcript(pid, start).is_none());
    fs::remove_file(root.join("alias")).unwrap();
    assert!(nanocoder_transcript(pid, start + 1).is_none());
    let found = nanocoder_transcript(pid, start).unwrap().path;
    assert!(found.external_session_id.is_empty());
    assert_eq!(PathBuf::from(&found.path), live);
    for other in [
        "index.json",
        "sessions.json",
        "1-0.jsonl",
        "1-1.jsonl.tmp",
        "../secret",
    ] {
        assert!(canonicalize_transcript_path(root.join(other).to_str().unwrap()).is_err());
    }
    let tail = tail_transcript(&TranscriptTail {
        path: found.path.clone(),
        max_bytes: 100,
        ..Default::default()
    })
    .unwrap();
    assert_eq!(tail.data.0, b"saved\n");
    let mut watcher = TranscriptWatcher::new();
    watcher.watch(4, &found.path, RECENT_OFFSET, 128).unwrap();
    let update = root.join("new");
    fs::write(&update, b"other\n").unwrap();
    fs::set_permissions(&update, fs::Permissions::from_mode(0o600)).unwrap();
    fs::rename(&update, &live).unwrap();
    let changed = watcher.drain();
    assert_eq!(changed.len(), 1);
    assert!(changed[0].1.truncated);
    assert_eq!(changed[0].1.data.0, b"other\n");
    fs::set_permissions(&root, fs::Permissions::from_mode(0o755)).unwrap();
    assert!(nanocoder_transcript(pid, start).is_none());
    assert!(canonicalize_transcript_path(&found.path).is_err());
    fs::remove_dir_all(dir).unwrap();
}
