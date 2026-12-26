//! Reactor latency accounting.
//!
//! Everything the daemon does runs on one epoll thread, so one slow handler
//! delays every terminal and client. This records how long each loop
//! iteration and each named section of it took, warns about slow ones, and
//! backs the read-only `daemon.stats` operation.

use std::collections::BTreeMap;
use std::time::{Duration, Instant};

use serde_json::{json, Value};
use side2_core::log_warn;

/// A section or iteration at or above this is reported as slow.
pub const SLOW_MS: u64 = 20;
const SLOW_US: u64 = SLOW_MS * 1000;
/// At most one warning per interval, so a stalled disk cannot flood the log.
const WARN_INTERVAL: Duration = Duration::from_secs(1);
const WINDOW: Duration = Duration::from_secs(60);
/// Bucket `i` counts durations in `[2^(i-1), 2^i)` microseconds; bucket 0 is zero.
const BUCKETS: usize = 32;

#[derive(Clone, Default)]
struct Histogram {
    buckets: [u64; BUCKETS],
    count: u64,
    max_us: u64,
    slow: u64,
}

impl Histogram {
    fn record(&mut self, us: u64) {
        let idx = (64 - us.leading_zeros() as usize).min(BUCKETS - 1);
        self.buckets[idx] += 1;
        self.count += 1;
        self.max_us = self.max_us.max(us);
        if us >= SLOW_US {
            self.slow += 1;
        }
    }

    /// Upper bound of the bucket holding the given quantile, capped at the
    /// largest value seen.
    fn quantile_us(&self, q: f64) -> u64 {
        if self.count == 0 {
            return 0;
        }
        let rank = ((self.count as f64) * q).ceil().max(1.0) as u64;
        let mut seen = 0u64;
        for (i, n) in self.buckets.iter().enumerate() {
            seen += n;
            if seen >= rank {
                let upper = if i == 0 { 0 } else { 1u64 << i };
                return upper.min(self.max_us);
            }
        }
        self.max_us
    }

    fn to_json(&self) -> Value {
        json!({
            "iterations": self.count,
            "slow_iterations": self.slow,
            "p50_us": self.quantile_us(0.50),
            "p99_us": self.quantile_us(0.99),
            "max_us": self.max_us,
        })
    }
}

#[derive(Clone, Default)]
struct Section {
    count: u64,
    total_us: u64,
    max_us: u64,
    slow: u64,
    /// Operation that was running during the slowest occurrence, if known.
    max_detail: &'static str,
}

pub struct LoopStats {
    started: Instant,
    lifetime: Histogram,
    window: Histogram,
    previous_window: Histogram,
    window_started: Instant,
    sections: BTreeMap<&'static str, Section>,
    detail: &'static str,
    last_warn: Option<Instant>,
    suppressed_warnings: u64,
}

impl Default for LoopStats {
    fn default() -> Self {
        Self::new()
    }
}

impl LoopStats {
    pub fn new() -> Self {
        let now = Instant::now();
        Self {
            started: now,
            lifetime: Histogram::default(),
            window: Histogram::default(),
            previous_window: Histogram::default(),
            window_started: now,
            sections: BTreeMap::new(),
            detail: "",
            last_warn: None,
            suppressed_warnings: 0,
        }
    }

    /// Name the operation now running, so a slow section can say which
    /// request caused it. Cleared when the section is recorded.
    pub fn set_detail(&mut self, detail: &'static str) {
        self.detail = detail;
    }

    /// Record one named section of work that began at `start`.
    pub fn section(&mut self, name: &'static str, start: Instant) {
        let us = start.elapsed().as_micros().min(u64::MAX as u128) as u64;
        let detail = std::mem::take(&mut self.detail);
        let s = self.sections.entry(name).or_default();
        s.count += 1;
        s.total_us = s.total_us.saturating_add(us);
        if us >= s.max_us {
            s.max_us = us;
            s.max_detail = detail;
        }
        if us >= SLOW_US {
            s.slow += 1;
            self.warn(name, detail, us);
        }
    }

    /// Record one whole loop iteration (excluding the time spent waiting in
    /// epoll) that began at `start`.
    pub fn iteration(&mut self, start: Instant) {
        let now = Instant::now();
        let us = now.duration_since(start).as_micros().min(u64::MAX as u128) as u64;
        if now.duration_since(self.window_started) >= WINDOW {
            self.previous_window = std::mem::take(&mut self.window);
            self.window_started = now;
        }
        self.lifetime.record(us);
        self.window.record(us);
    }

    fn warn(&mut self, name: &'static str, detail: &'static str, us: u64) {
        let now = Instant::now();
        if self
            .last_warn
            .is_some_and(|t| now.duration_since(t) < WARN_INTERVAL)
        {
            self.suppressed_warnings += 1;
            return;
        }
        self.last_warn = Some(now);
        let suppressed = std::mem::take(&mut self.suppressed_warnings);
        let op = if detail.is_empty() {
            String::new()
        } else {
            format!(" op={detail}")
        };
        let more = if suppressed == 0 {
            String::new()
        } else {
            format!(" ({suppressed} more slow sections not logged)")
        };
        log_warn(
            "reactor",
            &format!(
                "slow section {name}{op}: {}.{:03} ms{more}",
                us / 1000,
                us % 1000
            ),
        );
    }

    pub fn to_json(&self) -> Value {
        let mut sections: Vec<(&&'static str, &Section)> = self.sections.iter().collect();
        sections.sort_by(|a, b| b.1.max_us.cmp(&a.1.max_us));
        let sections: Vec<Value> = sections
            .into_iter()
            .map(|(name, s)| {
                json!({
                    "name": name,
                    "count": s.count,
                    "total_us": s.total_us,
                    "max_us": s.max_us,
                    "max_op": s.max_detail,
                    "slow": s.slow,
                })
            })
            .collect();
        json!({
            "uptime_ms": self.started.elapsed().as_millis() as u64,
            "slow_threshold_ms": SLOW_MS,
            "loop": self.lifetime.to_json(),
            "last_minute": self.previous_window.to_json(),
            "sections": sections,
        })
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn quantiles_follow_the_recorded_distribution() {
        let mut h = Histogram::default();
        for _ in 0..98 {
            h.record(100);
        }
        h.record(30_000);
        h.record(50_000);
        assert_eq!(h.count, 100);
        assert_eq!(h.slow, 2);
        assert_eq!(h.max_us, 50_000);
        assert_eq!(h.quantile_us(0.50), 128);
        // The 99th value is the 30 ms one; its bucket tops out at 32.768 ms.
        assert_eq!(h.quantile_us(0.99), 32_768);
        assert_eq!(h.quantile_us(1.0), 50_000);
    }

    #[test]
    fn empty_histogram_reports_zero() {
        let h = Histogram::default();
        assert_eq!(h.quantile_us(0.99), 0);
        assert_eq!(h.to_json()["iterations"], 0);
    }

    #[test]
    fn slow_section_is_counted_with_its_operation() {
        let mut stats = LoopStats::new();
        stats.set_detail("workspace.get");
        let start = Instant::now() - Duration::from_millis(25);
        stats.section("ws_v2", start);
        stats.section("ws_v2", Instant::now());
        let doc = stats.to_json();
        let s = &doc["sections"][0];
        assert_eq!(s["name"], "ws_v2");
        assert_eq!(s["count"], 2);
        assert_eq!(s["slow"], 1);
        assert_eq!(s["max_op"], "workspace.get");
    }
}
