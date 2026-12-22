//! Structured text/JSON logging matching `daemon/log.hpp`.

use std::io::Write;
use std::sync::atomic::{AtomicU8, Ordering};
use std::time::{SystemTime, UNIX_EPOCH};

#[derive(Debug, Clone, Copy, PartialEq, Eq, PartialOrd, Ord)]
#[repr(u8)]
pub enum LogLevel {
    Debug = 0,
    Info = 1,
    Warn = 2,
    Error = 3,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(u8)]
pub enum LogFormat {
    Text = 0,
    Json = 1,
}

static LOG_LEVEL: AtomicU8 = AtomicU8::new(LogLevel::Info as u8);
static LOG_FORMAT: AtomicU8 = AtomicU8::new(LogFormat::Text as u8);

pub fn parse_log_level(raw: &str) -> Result<LogLevel, String> {
    match raw.to_ascii_lowercase().as_str() {
        "debug" => Ok(LogLevel::Debug),
        "info" => Ok(LogLevel::Info),
        "warn" | "warning" => Ok(LogLevel::Warn),
        "error" => Ok(LogLevel::Error),
        _ => Err("expected debug|info|warn|error for log level".into()),
    }
}

pub fn parse_log_format(raw: &str) -> Result<LogFormat, String> {
    match raw.to_ascii_lowercase().as_str() {
        "text" => Ok(LogFormat::Text),
        "json" => Ok(LogFormat::Json),
        _ => Err("expected text|json for log format".into()),
    }
}

pub fn init_log_from_env() {
    if let Ok(v) = std::env::var("SIDE2_LOG_LEVEL") {
        if let Ok(lvl) = parse_log_level(&v) {
            LOG_LEVEL.store(lvl as u8, Ordering::Relaxed);
        }
    }
    if let Ok(v) = std::env::var("SIDE2_LOG_FORMAT") {
        if let Ok(fmt) = parse_log_format(&v) {
            LOG_FORMAT.store(fmt as u8, Ordering::Relaxed);
        }
    }
}

pub fn set_log_level(lvl: LogLevel) {
    LOG_LEVEL.store(lvl as u8, Ordering::Relaxed);
}

pub fn set_log_format(fmt: LogFormat) {
    LOG_FORMAT.store(fmt as u8, Ordering::Relaxed);
}

fn level_str(lvl: LogLevel) -> &'static str {
    match lvl {
        LogLevel::Debug => "debug",
        LogLevel::Info => "info",
        LogLevel::Warn => "warn",
        LogLevel::Error => "error",
    }
}

fn escape_json(s: &str) -> String {
    let mut out = String::with_capacity(s.len());
    for ch in s.chars() {
        match ch {
            '"' => out.push_str("\\\""),
            '\\' => out.push_str("\\\\"),
            '\n' => out.push_str("\\n"),
            '\r' => out.push_str("\\r"),
            '\t' => out.push_str("\\t"),
            c if (c as u32) < 0x20 => {
                out.push_str(&format!("\\u{:04x}", c as u32));
            }
            c => out.push(c),
        }
    }
    out
}

pub fn log_emit(lvl: LogLevel, component: &str, msg: &str) {
    if (lvl as u8) < LOG_LEVEL.load(Ordering::Relaxed) {
        return;
    }
    let ts_ms = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_millis() as u64)
        .unwrap_or(0);
    let line = if LOG_FORMAT.load(Ordering::Relaxed) == LogFormat::Json as u8 {
        format!(
            "{{\"ts_ms\":{},\"level\":\"{}\",\"component\":\"{}\",\"msg\":\"{}\"}}\n",
            ts_ms,
            level_str(lvl),
            escape_json(component),
            escape_json(msg)
        )
    } else {
        let single = msg.replace('\n', "\\n").replace('\r', "\\r");
        format!("[{}] [{}] {}\n", level_str(lvl), component, single)
    };
    let mut err = std::io::stderr().lock();
    let _ = err.write_all(line.as_bytes());
}

pub fn log_info(component: &str, msg: &str) {
    log_emit(LogLevel::Info, component, msg);
}

pub fn log_warn(component: &str, msg: &str) {
    log_emit(LogLevel::Warn, component, msg);
}

pub fn log_error(component: &str, msg: &str) {
    log_emit(LogLevel::Error, component, msg);
}
