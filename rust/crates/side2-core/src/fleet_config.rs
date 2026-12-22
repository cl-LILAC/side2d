//! Minimal Lua table-literal parser for `fleet.lua` (`shared/fleet_config.{hpp,cpp}`).
//!
//! No Lua runtime is linked or executed. Parses `return { ... }` or
//! `return { hosts = { ... } }`, ignores comments and unknown fields, and
//! preserves entry order.

use std::path::Path;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct FleetConfigEntry {
    pub id: String,
    pub label: String,
    pub ssh: String,
    pub ssh_fallbacks: Vec<String>,
    pub tailscale: String,
    pub tailscale_host: String,
    pub tailscale_ip: String,
    pub hostname: String,
    pub expected_hostname: String,
    pub auto_connect: bool,
    pub no_tailscale_fallback: bool,
    pub disabled: bool,
}

impl Default for FleetConfigEntry {
    fn default() -> Self {
        Self {
            id: String::new(),
            label: String::new(),
            ssh: String::new(),
            ssh_fallbacks: Vec::new(),
            tailscale: String::new(),
            tailscale_host: String::new(),
            tailscale_ip: String::new(),
            hostname: String::new(),
            expected_hostname: String::new(),
            auto_connect: true,
            no_tailscale_fallback: false,
            disabled: false,
        }
    }
}

#[derive(Debug, Clone)]
enum LuaVal {
    Nil,
    Bool(bool),
    Str(String),
    Table(LuaTable),
}

#[derive(Debug, Clone, Default)]
struct LuaTable {
    entries: Vec<(String, LuaVal)>,
}

impl LuaTable {
    fn get(&self, key: &str) -> Option<&LuaVal> {
        self.entries
            .iter()
            .rev()
            .find(|(k, _)| k == key)
            .map(|(_, v)| v)
    }

    fn has(&self, key: &str) -> bool {
        self.get(key).is_some()
    }
}

struct Parser<'a> {
    src: &'a [u8],
    i: usize,
}

impl<'a> Parser<'a> {
    fn new(src: &'a str) -> Self {
        Self {
            src: src.as_bytes(),
            i: 0,
        }
    }

    fn peek(&self) -> Option<u8> {
        self.src.get(self.i).copied()
    }

    fn skip_ws(&mut self) {
        while self.i < self.src.len() {
            let c = self.src[self.i];
            if c.is_ascii_whitespace() {
                self.i += 1;
                continue;
            }
            if c == b'-' && self.src.get(self.i + 1) == Some(&b'-') {
                self.i += 2;
                if self.src.get(self.i) == Some(&b'[') {
                    let save = self.i;
                    self.i += 1;
                    let mut eq = 0usize;
                    while self.src.get(self.i) == Some(&b'=') {
                        eq += 1;
                        self.i += 1;
                    }
                    if self.src.get(self.i) == Some(&b'[') {
                        self.i += 1;
                        let mut close = Vec::with_capacity(eq + 2);
                        close.push(b']');
                        for _ in 0..eq {
                            close.push(b'=');
                        }
                        close.push(b']');
                        if let Some(pos) = find_subslice(&self.src[self.i..], &close) {
                            self.i += pos + close.len();
                        } else {
                            self.i = self.src.len();
                        }
                        continue;
                    }
                    self.i = save;
                }
                while self.i < self.src.len() && self.src[self.i] != b'\n' {
                    self.i += 1;
                }
                continue;
            }
            break;
        }
    }

    fn match_char(&mut self, c: u8) -> bool {
        self.skip_ws();
        if self.peek() == Some(c) {
            self.i += 1;
            true
        } else {
            false
        }
    }

    fn parse_ident(&mut self) -> Option<String> {
        self.skip_ws();
        let c = self.peek()?;
        if !(c.is_ascii_alphabetic() || c == b'_') {
            return None;
        }
        let start = self.i;
        self.i += 1;
        while let Some(ch) = self.peek() {
            if ch.is_ascii_alphanumeric() || ch == b'_' {
                self.i += 1;
            } else {
                break;
            }
        }
        Some(String::from_utf8_lossy(&self.src[start..self.i]).into_owned())
    }

    fn parse_string(&mut self) -> Option<String> {
        self.skip_ws();
        let q = self.peek()?;
        if q != b'"' && q != b'\'' {
            return None;
        }
        self.i += 1;
        let mut out = Vec::new();
        while self.i < self.src.len() {
            let c = self.src[self.i];
            self.i += 1;
            if c == q {
                return Some(String::from_utf8_lossy(&out).into_owned());
            }
            if c == b'\\' && self.i < self.src.len() {
                let esc = self.src[self.i];
                self.i += 1;
                match esc {
                    b'n' => out.push(b'\n'),
                    b'r' => out.push(b'\r'),
                    b't' => out.push(b'\t'),
                    b'\\' => out.push(b'\\'),
                    b'"' => out.push(b'"'),
                    b'\'' => out.push(b'\''),
                    other => out.push(other),
                }
            } else {
                out.push(c);
            }
        }
        None
    }

    fn parse_long_string(&mut self) -> Option<String> {
        self.skip_ws();
        if self.peek() != Some(b'[') {
            return None;
        }
        let save = self.i;
        self.i += 1;
        let mut eq = 0usize;
        while self.peek() == Some(b'=') {
            eq += 1;
            self.i += 1;
        }
        if self.peek() != Some(b'[') {
            self.i = save;
            return None;
        }
        self.i += 1;
        if self.peek() == Some(b'\n') {
            self.i += 1;
        }
        let mut close = Vec::with_capacity(eq + 2);
        close.push(b']');
        for _ in 0..eq {
            close.push(b'=');
        }
        close.push(b']');
        let pos = find_subslice(&self.src[self.i..], &close)?;
        let s = String::from_utf8_lossy(&self.src[self.i..self.i + pos]).into_owned();
        self.i += pos + close.len();
        Some(s)
    }

    fn parse_number(&mut self) -> Option<String> {
        self.skip_ws();
        let start = self.i;
        if self.peek() == Some(b'-') {
            self.i += 1;
        }
        let mut digits = false;
        while let Some(c) = self.peek() {
            if c.is_ascii_digit() || c == b'.' || c == b'x' || c == b'X' || c.is_ascii_hexdigit() {
                if c.is_ascii_digit() {
                    digits = true;
                }
                self.i += 1;
            } else {
                break;
            }
        }
        if !digits {
            self.i = start;
            return None;
        }
        Some(String::from_utf8_lossy(&self.src[start..self.i]).into_owned())
    }

    fn parse_value(&mut self, depth: usize) -> Option<LuaVal> {
        if depth > 16 {
            return None;
        }
        self.skip_ws();
        let c = self.peek()?;
        if c == b'{' {
            return self.parse_table(depth + 1).map(LuaVal::Table);
        }
        if c == b'"' || c == b'\'' {
            return self.parse_string().map(LuaVal::Str);
        }
        if c == b'[' {
            return self.parse_long_string().map(LuaVal::Str);
        }
        if c.is_ascii_digit() || c == b'-' {
            return self.parse_number().map(LuaVal::Str);
        }
        if let Some(id) = self.parse_ident() {
            return match id.as_str() {
                "true" => Some(LuaVal::Bool(true)),
                "false" => Some(LuaVal::Bool(false)),
                "nil" => Some(LuaVal::Nil),
                _ => {
                    // Skip unknown identifier expressions (e.g. os.getenv(...) or foo.bar)
                    loop {
                        self.skip_ws();
                        if self.peek() == Some(b'.') || self.peek() == Some(b':') {
                            self.i += 1;
                            let _ = self.parse_ident();
                        } else if self.peek() == Some(b'(') {
                            self.skip_balanced(b'(', b')');
                        } else {
                            break;
                        }
                    }
                    Some(LuaVal::Nil)
                }
            };
        }
        None
    }

    fn skip_balanced(&mut self, open: u8, close: u8) {
        if self.peek() != Some(open) {
            return;
        }
        let mut depth = 0usize;
        while self.i < self.src.len() {
            let c = self.src[self.i];
            if c == b'"' || c == b'\'' {
                let _ = self.parse_string();
                continue;
            }
            self.i += 1;
            if c == open {
                depth += 1;
            } else if c == close {
                depth = depth.saturating_sub(1);
                if depth == 0 {
                    break;
                }
            }
        }
    }

    fn parse_table(&mut self, depth: usize) -> Option<LuaTable> {
        if !self.match_char(b'{') {
            return None;
        }
        let mut t = LuaTable::default();
        loop {
            self.skip_ws();
            if self.peek() == Some(b'}') {
                self.i += 1;
                return Some(t);
            }
            if self.i >= self.src.len() {
                return None;
            }

            let mut key = String::new();
            let save = self.i;
            if self.peek() == Some(b'[') {
                // Distinguish `[key] = val` from `[[long string]]`.
                if self.src.get(self.i + 1) != Some(&b'[') && self.src.get(self.i + 1) != Some(&b'=') {
                    self.i += 1;
                    let k = self.parse_string().or_else(|| self.parse_number())?;
                    if !self.match_char(b']') || !self.match_char(b'=') {
                        return None;
                    }
                    key = k;
                }
            } else if let Some(id) = self.parse_ident() {
                self.skip_ws();
                if self.peek() == Some(b'=') {
                    self.i += 1;
                    key = id;
                } else {
                    self.i = save;
                }
            }

            let val = self.parse_value(depth)?;
            t.entries.push((key, val));

            self.skip_ws();
            if self.peek() == Some(b',') || self.peek() == Some(b';') {
                self.i += 1;
            }
        }
    }
}

fn find_subslice(haystack: &[u8], needle: &[u8]) -> Option<usize> {
    if needle.is_empty() {
        return Some(0);
    }
    haystack.windows(needle.len()).position(|w| w == needle)
}

fn as_string(val: Option<&LuaVal>) -> String {
    match val {
        Some(LuaVal::Str(s)) => s.clone(),
        _ => String::new(),
    }
}

fn as_bool(val: Option<&LuaVal>, default_val: bool) -> bool {
    match val {
        Some(LuaVal::Bool(b)) => *b,
        _ => default_val,
    }
}

fn parse_entry(key: &str, t: &LuaTable) -> Option<FleetConfigEntry> {
    let mut e = FleetConfigEntry::default();
    let id = as_string(t.get("id"));
    let name = as_string(t.get("name"));
    e.id = if !id.is_empty() {
        id
    } else if !name.is_empty() {
        name
    } else {
        key.to_string()
    };
    if e.id.is_empty() {
        return None;
    }

    e.label = as_string(t.get("label"));
    if e.label.is_empty() {
        e.label = e.id.clone();
    }
    e.ssh = as_string(t.get("ssh"));
    e.tailscale = as_string(t.get("tailscale"));
    e.tailscale_host = as_string(t.get("tailscale_host"));
    e.tailscale_ip = as_string(t.get("tailscale_ip"));
    e.hostname = as_string(t.get("hostname"));
    e.expected_hostname = as_string(t.get("expected_hostname"));
    e.auto_connect = as_bool(t.get("auto_connect"), true);
    e.no_tailscale_fallback = as_bool(t.get("no_tailscale_fallback"), false);
    e.disabled = as_bool(t.get("disabled"), false);

    if let Some(LuaVal::Table(fbs)) = t.get("ssh_fallbacks") {
        for (_, v) in &fbs.entries {
            if let LuaVal::Str(s) = v {
                if !s.is_empty() {
                    e.ssh_fallbacks.push(s.clone());
                }
            }
        }
    }
    let single_fb = as_string(t.get("ssh_fallback"));
    if !single_fb.is_empty() {
        e.ssh_fallbacks.push(single_fb);
    }
    Some(e)
}

pub fn parse_fleet_config_entries(src: &str) -> Vec<FleetConfigEntry> {
    let mut p = Parser::new(src);
    p.skip_ws();
    let save = p.i;
    if let Some(kw) = p.parse_ident() {
        if kw != "return" {
            p.i = save;
        }
    }
    let Some(root) = p.parse_table(0) else {
        return Vec::new();
    };

    let list_table: &LuaTable = match root.get("hosts").or_else(|| root.get("peers")) {
        Some(LuaVal::Table(t)) => t,
        _ => &root,
    };

    let mut out = Vec::new();
    for (k, v) in &list_table.entries {
        if let LuaVal::Table(sub) = v {
            if sub.has("ssh")
                || sub.has("id")
                || sub.has("name")
                || sub.has("label")
                || sub.has("disabled")
                || !k.is_empty()
            {
                if let Some(e) = parse_entry(k, sub) {
                    out.push(e);
                }
            }
        }
    }
    out
}

pub fn read_fleet_config_file(path: &Path) -> Vec<FleetConfigEntry> {
    match std::fs::read_to_string(path) {
        Ok(src) => parse_fleet_config_entries(&src),
        Err(_) => Vec::new(),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_list_and_hosts_table_with_comments() {
        let src = r#"
-- Fleet hosts
return {
  --[[ multi-line
       comment ]]
  hosts = {
    { id = "chungus2", label = "Chungus 2", ssh = "swatson@192.168.1.50",
      ssh_fallbacks = { "swatson@chungus2.ts.net" }, auto_connect = true },
    bazzite = { ssh = "swatson@bazzite.lan", no_tailscale_fallback = true },
    ["steam-machine"] = { ssh = "steam.lan", disabled = true },
  }
}
"#;
        let entries = parse_fleet_config_entries(src);
        assert_eq!(entries.len(), 3);
        assert_eq!(entries[0].id, "chungus2");
        assert_eq!(entries[0].label, "Chungus 2");
        assert_eq!(entries[0].ssh_fallbacks, vec!["swatson@chungus2.ts.net"]);
        assert!(entries[0].auto_connect);
        assert_eq!(entries[1].id, "bazzite");
        assert!(entries[1].no_tailscale_fallback);
        assert_eq!(entries[2].id, "steam-machine");
        assert!(entries[2].disabled);
    }
}
