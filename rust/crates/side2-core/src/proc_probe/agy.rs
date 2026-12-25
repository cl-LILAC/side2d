//! Antigravity can leave the original presence lock open long after its TUI
//! has shut down. A directory or the latest history item cannot prove a resume.
//! The native CLI keeps stdout and stderr on its own timestamped log. Use only
//! its structured lifecycle records, and only when the log is unambiguous.

use super::{process_start_time_ms, read_tty_proc, ForegroundAgent};
use std::fs::{self, File, OpenOptions};
use std::io::Read;
use std::os::fd::AsRawFd;
use std::os::unix::fs::{MetadataExt, OpenOptionsExt};
use std::path::Path;
use std::time::SystemTime;

const MAX_LOG: u64 = 2 * 1024 * 1024;

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct AgyLog {
    dev: u64,
    ino: u64,
    size: u64,
    modified: SystemTime,
}

impl AgyLog {
    pub fn same_file(&self, other: &Self) -> bool {
        (self.dev, self.ino) == (other.dev, other.ino)
    }

    pub fn read_size(&self) -> u64 {
        if self.size <= MAX_LOG {
            self.size
        } else {
            0
        }
    }

    fn stamp(md: &fs::Metadata) -> Option<Self> {
        (md.is_file()
            && md.nlink() == 1
            && md.uid() == unsafe { libc::geteuid() }
            && md.mode() & 0o022 == 0)
            .then_some(Self {
                dev: md.dev(),
                ino: md.ino(),
                size: md.len(),
                modified: md.modified().ok()?,
            })
    }

    pub fn for_process(pid: i32) -> Option<Self> {
        let fd = format!("/proc/{pid}/fd/1");
        let path = fs::read_link(&fd).ok()?;
        let home = std::env::var_os("HOME")?;
        if path.parent()? != Path::new(&home).join(".gemini/antigravity-cli/log") {
            return None;
        }
        let name = path
            .file_name()?
            .to_str()?
            .strip_prefix("cli-")?
            .strip_suffix(".log")?;
        if name.len() != 15
            || !name.bytes().enumerate().all(|(i, b)| {
                if i == 8 {
                    b == b'_'
                } else {
                    b.is_ascii_digit()
                }
            })
        {
            return None;
        }
        let log = Self::stamp(&fs::metadata(fd).ok()?)?;
        let stderr = Self::stamp(&fs::metadata(format!("/proc/{pid}/fd/2")).ok()?)?;
        (log == stderr && log == Self::stamp(&fs::symlink_metadata(path).ok()?)?).then_some(log)
    }

    pub fn still_open(&self, pid: i32) -> bool {
        [1, 2].iter().all(|fd| {
            fs::metadata(format!("/proc/{pid}/fd/{fd}"))
                .ok()
                .and_then(|m| Self::stamp(&m))
                .as_ref()
                == Some(self)
        })
    }

    /// Read only on a background worker. A truncated log, multiple stream
    /// starts, a partial record or a concurrent write yields no decision.
    pub fn stream(&self, pid: i32) -> Option<AgyStream> {
        if self.read_size() == 0 {
            return None;
        }
        let mut data = String::new();
        let file = OpenOptions::new()
            .read(true)
            .custom_flags(libc::O_NONBLOCK | libc::O_NOCTTY)
            .open(format!("/proc/{pid}/fd/1"))
            .ok()?;
        if self != &Self::stamp(&file.metadata().ok()?)? {
            return None;
        }
        (&file).take(MAX_LOG + 1).read_to_string(&mut data).ok()?;
        if data.len() as u64 != self.size || self != &Self::stamp(&file.metadata().ok()?)? {
            return None;
        }
        parse_stream(&data)
    }
}

pub struct AgyStream {
    pub conversation: String,
    pub stopped: bool,
}

fn record(line: &str) -> Option<(&str, &str)> {
    // I1224 15:49:14.821931     620 conversation_manager.go:2883] ...
    let (header, body) = line.split_once("] ")?;
    let mut header = header.split_ascii_whitespace();
    let date = header.next()?.strip_prefix('I')?;
    let time = header.next()?;
    let _task = header.next()?.parse::<u64>().ok()?;
    let (file, line) = header.next()?.rsplit_once(':')?;
    line.parse::<u32>().ok()?;
    if header.next().is_some()
        || date.len() != 4
        || !date.bytes().all(|b| b.is_ascii_digit())
        || time.len() != 15
        || !time.bytes().enumerate().all(|(i, b)| match i {
            2 | 5 => b == b':',
            8 => b == b'.',
            _ => b.is_ascii_digit(),
        })
    {
        return None;
    }
    Some((file, body))
}

fn parse_stream(log: &str) -> Option<AgyStream> {
    if !log.ends_with('\n') {
        return None;
    }
    let mut stream = None;
    let (mut started, mut shutting_down, mut completed, mut gone) = (false, false, false, false);
    for (file, msg) in log.lines().filter_map(record) {
        if file == "conversation_manager.go" {
            if let Some(id) = msg.strip_prefix("Streaming conversation ") {
                if !super::conversation_uuid(id) || stream.replace(id).is_some() || shutting_down {
                    return None;
                }
            } else if let Some(rest) = msg.strip_prefix("Stream completed for ") {
                if !shutting_down
                    || completed
                    || Some(rest.strip_suffix(", clearing ResponsePending")?) != stream
                {
                    return None;
                }
                completed = true;
            }
        } else if file == "server.go" {
            if let Some(id) = msg.strip_prefix("Starting conversation update stream for ") {
                if Some(id) != stream || started || shutting_down || completed {
                    return None;
                }
                started = true;
            } else if let Some(rest) = msg.strip_prefix("Sending user message to conversation ") {
                if !started
                    || rest.split_ascii_whitespace().next() != stream
                    || shutting_down
                    || completed
                {
                    return None;
                }
            } else if msg == "Language server shutting down" {
                if !started || shutting_down {
                    return None;
                }
                shutting_down = true;
            }
        } else if file == "common.go" && msg == "Terminal gone, shutting down" {
            if gone || !shutting_down || !completed {
                return None;
            }
            gone = true;
        }
    }
    if !started || ((shutting_down || completed) && !gone) {
        return None;
    }
    Some(AgyStream {
        conversation: stream?.to_owned(),
        stopped: gone,
    })
}

fn native_agy_executable(pid: i32) -> Option<()> {
    let exe = fs::read_link(format!("/proc/{pid}/exe")).ok()?;
    let name = exe.file_name()?.to_str()?;
    // In-place CLI upgrades retain the old process as agy.<timestamp>.old.
    if name != "agy" {
        let stamp = name.strip_prefix("agy.")?.strip_suffix(".old")?;
        if stamp.is_empty() || !stamp.bytes().all(|b| b.is_ascii_digit()) {
            return None;
        }
    }
    Some(())
}

fn tty(pid: i32) -> Option<File> {
    let input = format!("/proc/{pid}/fd/0");
    let slave = fs::read_link(&input).ok()?;
    if slave.parent()? != Path::new("/dev/pts") {
        return None;
    }
    OpenOptions::new()
        .read(true)
        .custom_flags(libc::O_NONBLOCK | libc::O_NOCTTY)
        .open(input)
        .ok()
}

impl ForegroundAgent {
    /// A stopped CLI must itself own this terminal, have restored line
    /// editing, and have no outstanding subprocesses. Never close a login
    /// shell that merely launched the CLI or a suspended/background job.
    pub fn agy_terminal_state(&self, stopped: bool) -> bool {
        let pid = self.pid;
        if self.harness != "agy"
            || self.ambiguous
            || pid <= 1
            || self.start_time_ms == 0
            || process_start_time_ms(pid) != self.start_time_ms
            || native_agy_executable(pid).is_none()
        {
            return false;
        }
        let Some(p) = read_tty_proc(pid) else {
            return false;
        };
        if p.stopped
            || p.tty == 0
            || p.group != pid
            || p.foreground != pid
            || (stopped && p.session != pid)
        {
            return false;
        }
        let Some(input) = tty(pid) else { return false };
        let mut attrs = std::mem::MaybeUninit::uninit();
        if unsafe { libc::tcgetattr(input.as_raw_fd(), attrs.as_mut_ptr()) } != 0 {
            return false;
        }
        let flags = unsafe { attrs.assume_init() }.c_lflag & (libc::ICANON | libc::ECHO);
        if !stopped {
            return flags == 0;
        }
        if flags != (libc::ICANON | libc::ECHO) {
            return false;
        }
        let Ok(tasks) = fs::read_dir(format!("/proc/{pid}/task")) else {
            return false;
        };
        for task in tasks {
            let Ok(task) = task else { return false };
            if !fs::read_to_string(task.path().join("children")).is_ok_and(|s| s.trim().is_empty())
            {
                return false;
            }
        }
        true
    }
}
#[cfg(test)]
mod tests {
    use super::parse_stream;

    const ID: &str = "01a295ff-0000-7000-8000-00000000000a";
    const OTHER: &str = "01a295ff-0000-7000-8000-00000000000b";

    fn log() -> [String; 6] {
        let record = |source: &str, msg: &str| {
            format!("I1224 15:49:14.821931     620 {source}.go:2883] {msg}\n")
        };
        [
            record(
                "conversation_manager",
                &format!("Streaming conversation {ID}"),
            ),
            record(
                "server",
                &format!("Starting conversation update stream for {ID}"),
            ),
            record(
                "server",
                &format!("Sending user message to conversation {ID} (items=1, media=0, tags=0)"),
            ),
            record("server", "Language server shutting down"),
            record(
                "conversation_manager",
                &format!("Stream completed for {ID}, clearing ResponsePending"),
            ),
            record("common", "Terminal gone, shutting down"),
        ]
    }

    #[test]
    fn require_one_consistent_stream_and_complete_shutdown() {
        let records = log();
        let live = parse_stream(&records[..3].concat()).unwrap();
        assert_eq!(live.conversation, ID);
        assert!(!live.stopped);
        let dead = parse_stream(&records.concat()).unwrap();
        assert_eq!(dead.conversation, ID);
        assert!(dead.stopped);
        for index in [0, 1, 3, 4, 5] {
            let mut partial = log();
            partial[index].clear();
            assert!(parse_stream(&partial.concat()).is_none(), "{index}");
        }
        for index in [0, 1, 2, 4] {
            let mut mixed = log();
            mixed[index] = mixed[index].replace(ID, OTHER);
            assert!(parse_stream(&mixed.concat()).is_none());
        }
        for (a, b) in [(0, 1), (1, 2), (3, 4), (4, 5)] {
            let mut mixed = log();
            mixed.swap(a, b);
            assert!(parse_stream(&mixed.concat()).is_none());
        }
    }

    #[test]
    fn reject_restarts_partial_records_and_unstructured_output() {
        let records = log();
        let text = records.concat();
        let mut invalid = vec![
            text.trim_end().to_owned(),
            text.replace(ID, "not-a-conversation"),
            text.replace("I1224", "W1224"),
            text.replace("common.go", "unknown.go"),
            text.replace("15:49:14.821931", "timestamp"),
            text.replace(&records[5], "Terminal gone, shutting down\n"),
        ];
        for i in [0, 1, 2, 3, 4, 5] {
            invalid.push(text.clone() + &records[i]);
        }
        for log in invalid {
            assert!(parse_stream(&log).is_none());
        }
    }
}
