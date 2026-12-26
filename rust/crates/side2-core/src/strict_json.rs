//! Strict RFC 8259 JSON parser with duplicate-key rejection, maximum byte
//! size, and maximum container nesting depth enforcement (`mesh_config.cpp` &
//! `release.cpp`).

use serde_json::{Map, Number, Value};

#[derive(Debug, Clone)]
pub struct StrictJsonParseResult {
    pub ok: bool,
    pub duplicate_key: bool,
    pub depth_exceeded: bool,
    pub size_exceeded: bool,
    pub error: String,
    pub value: Value,
}

impl Default for StrictJsonParseResult {
    fn default() -> Self {
        Self {
            ok: false,
            duplicate_key: false,
            depth_exceeded: false,
            size_exceeded: false,
            error: String::new(),
            value: Value::Null,
        }
    }
}

enum ParseErr {
    DuplicateKey(String),
    DepthExceeded(usize),
    Syntax(String),
}

struct JsonParser<'a> {
    src: &'a str,
    bytes: &'a [u8],
    pos: usize,
    max_depth: usize,
}

impl<'a> JsonParser<'a> {
    fn new(input: &'a str, max_depth: usize) -> Self {
        Self {
            src: input,
            bytes: input.as_bytes(),
            pos: 0,
            max_depth,
        }
    }

    fn peek(&self) -> Option<u8> {
        self.bytes.get(self.pos).copied()
    }

    fn skip_ws(&mut self) {
        while let Some(b) = self.peek() {
            if matches!(b, b' ' | b'\t' | b'\r' | b'\n') {
                self.pos += 1;
            } else {
                break;
            }
        }
    }

    fn parse_value(&mut self, depth: usize) -> Result<Value, ParseErr> {
        self.skip_ws();
        let b = self
            .peek()
            .ok_or_else(|| ParseErr::Syntax("unexpected end of JSON".into()))?;
        match b {
            b'{' => self.parse_object(depth + 1),
            b'[' => self.parse_array(depth + 1),
            b'"' => self.parse_string().map(Value::String),
            b't' => self.parse_literal(b"true", Value::Bool(true)),
            b'f' => self.parse_literal(b"false", Value::Bool(false)),
            b'n' => self.parse_literal(b"null", Value::Null),
            b'-' | b'0'..=b'9' => self.parse_number(),
            _ => Err(ParseErr::Syntax(format!(
                "unexpected byte '{}' at offset {}",
                b as char, self.pos
            ))),
        }
    }

    fn parse_literal(&mut self, lit: &[u8], val: Value) -> Result<Value, ParseErr> {
        if self.bytes.get(self.pos..self.pos + lit.len()) == Some(lit) {
            self.pos += lit.len();
            Ok(val)
        } else {
            Err(ParseErr::Syntax(format!(
                "invalid literal at offset {}",
                self.pos
            )))
        }
    }

    fn parse_object(&mut self, depth: usize) -> Result<Value, ParseErr> {
        if depth > self.max_depth {
            return Err(ParseErr::DepthExceeded(self.max_depth));
        }
        self.pos += 1; // '{'
        self.skip_ws();
        let mut map = Map::new();
        if self.peek() == Some(b'}') {
            self.pos += 1;
            return Ok(Value::Object(map));
        }
        loop {
            self.skip_ws();
            if self.peek() != Some(b'"') {
                return Err(ParseErr::Syntax(format!(
                    "expected string key at offset {}",
                    self.pos
                )));
            }
            let key = self.parse_string()?;
            if map.contains_key(&key) {
                return Err(ParseErr::DuplicateKey(key));
            }
            self.skip_ws();
            if self.peek() != Some(b':') {
                return Err(ParseErr::Syntax(format!(
                    "expected ':' at offset {}",
                    self.pos
                )));
            }
            self.pos += 1;
            let val = self.parse_value(depth)?;
            map.insert(key, val);
            self.skip_ws();
            match self.peek() {
                Some(b',') => {
                    self.pos += 1;
                }
                Some(b'}') => {
                    self.pos += 1;
                    return Ok(Value::Object(map));
                }
                _ => {
                    return Err(ParseErr::Syntax(format!(
                        "expected ',' or '}}' at offset {}",
                        self.pos
                    )));
                }
            }
        }
    }

    fn parse_array(&mut self, depth: usize) -> Result<Value, ParseErr> {
        if depth > self.max_depth {
            return Err(ParseErr::DepthExceeded(self.max_depth));
        }
        self.pos += 1; // '['
        self.skip_ws();
        let mut arr = Vec::new();
        if self.peek() == Some(b']') {
            self.pos += 1;
            return Ok(Value::Array(arr));
        }
        loop {
            let val = self.parse_value(depth)?;
            arr.push(val);
            self.skip_ws();
            match self.peek() {
                Some(b',') => {
                    self.pos += 1;
                }
                Some(b']') => {
                    self.pos += 1;
                    return Ok(Value::Array(arr));
                }
                _ => {
                    return Err(ParseErr::Syntax(format!(
                        "expected ',' or ']' at offset {}",
                        self.pos
                    )));
                }
            }
        }
    }

    fn parse_hex4(&mut self) -> Result<u16, ParseErr> {
        let slice = self
            .bytes
            .get(self.pos..self.pos + 4)
            .ok_or_else(|| ParseErr::Syntax("truncated \\u escape".into()))?;
        let s = std::str::from_utf8(slice)
            .map_err(|_| ParseErr::Syntax("invalid \\u escape".into()))?;
        let v = u16::from_str_radix(s, 16)
            .map_err(|_| ParseErr::Syntax("invalid hex in \\u escape".into()))?;
        self.pos += 4;
        Ok(v)
    }

    fn parse_string(&mut self) -> Result<String, ParseErr> {
        self.pos += 1; // '"'
        let mut out = String::new();
        while self.pos < self.bytes.len() {
            let b = self.bytes[self.pos];
            if b == b'"' {
                self.pos += 1;
                return Ok(out);
            }
            if b < 0x20 {
                return Err(ParseErr::Syntax("unescaped control character in JSON string".into()));
            }
            if b == b'\\' {
                self.pos += 1;
                let esc = self
                    .peek()
                    .ok_or_else(|| ParseErr::Syntax("truncated escape".into()))?;
                self.pos += 1;
                match esc {
                    b'"' => out.push('"'),
                    b'\\' => out.push('\\'),
                    b'/' => out.push('/'),
                    b'b' => out.push('\u{0008}'),
                    b'f' => out.push('\u{000c}'),
                    b'n' => out.push('\n'),
                    b'r' => out.push('\r'),
                    b't' => out.push('\t'),
                    b'u' => {
                        let u1 = self.parse_hex4()?;
                        if (0xD800..=0xDBFF).contains(&u1) {
                            if self.bytes.get(self.pos..self.pos + 2) != Some(b"\\u") {
                                return Err(ParseErr::Syntax("unpaired high surrogate".into()));
                            }
                            self.pos += 2;
                            let u2 = self.parse_hex4()?;
                            if !(0xDC00..=0xDFFF).contains(&u2) {
                                return Err(ParseErr::Syntax("invalid low surrogate".into()));
                            }
                            let cp = 0x10000
                                + (((u1 as u32) - 0xD800) << 10)
                                + ((u2 as u32) - 0xDC00);
                            let ch = char::from_u32(cp)
                                .ok_or_else(|| ParseErr::Syntax("invalid surrogate pair".into()))?;
                            out.push(ch);
                        } else if (0xDC00..=0xDFFF).contains(&u1) {
                            return Err(ParseErr::Syntax("unpaired low surrogate".into()));
                        } else {
                            let ch = char::from_u32(u1 as u32)
                                .ok_or_else(|| ParseErr::Syntax("invalid unicode scalar".into()))?;
                            out.push(ch);
                        }
                    }
                    _ => {
                        return Err(ParseErr::Syntax(format!(
                            "invalid escape sequence '\\{}'",
                            esc as char
                        )));
                    }
                }
            } else {
                // Copy the run of plain text up to the next quote, escape or
                // control character in one step. The input is a `str`, and
                // those are all ASCII, so the run ends on a character
                // boundary and needs no further validation.
                let start = self.pos;
                while self.pos < self.bytes.len() {
                    let c = self.bytes[self.pos];
                    if c == b'"' || c == b'\\' || c < 0x20 {
                        break;
                    }
                    self.pos += 1;
                }
                out.push_str(&self.src[start..self.pos]);
            }
        }
        Err(ParseErr::Syntax("unterminated JSON string".into()))
    }

    fn parse_number(&mut self) -> Result<Value, ParseErr> {
        let start = self.pos;
        if self.peek() == Some(b'-') {
            self.pos += 1;
        }
        match self.peek() {
            Some(b'0') => {
                self.pos += 1;
            }
            Some(b'1'..=b'9') => {
                self.pos += 1;
                while matches!(self.peek(), Some(b'0'..=b'9')) {
                    self.pos += 1;
                }
            }
            _ => return Err(ParseErr::Syntax("invalid JSON number".into())),
        }
        let mut is_float = false;
        if self.peek() == Some(b'.') {
            is_float = true;
            self.pos += 1;
            if !matches!(self.peek(), Some(b'0'..=b'9')) {
                return Err(ParseErr::Syntax("invalid JSON fractional number".into()));
            }
            while matches!(self.peek(), Some(b'0'..=b'9')) {
                self.pos += 1;
            }
        }
        if matches!(self.peek(), Some(b'e' | b'E')) {
            is_float = true;
            self.pos += 1;
            if matches!(self.peek(), Some(b'+' | b'-')) {
                self.pos += 1;
            }
            if !matches!(self.peek(), Some(b'0'..=b'9')) {
                return Err(ParseErr::Syntax("invalid JSON exponent".into()));
            }
            while matches!(self.peek(), Some(b'0'..=b'9')) {
                self.pos += 1;
            }
        }
        let slice = std::str::from_utf8(&self.bytes[start..self.pos])
            .map_err(|_| ParseErr::Syntax("invalid number".into()))?;
        if !is_float {
            if slice.starts_with('-') {
                if let Ok(i) = slice.parse::<i64>() {
                    return Ok(Value::Number(Number::from(i)));
                }
            } else if let Ok(u) = slice.parse::<u64>() {
                return Ok(Value::Number(Number::from(u)));
            }
        }
        let f: f64 = slice
            .parse()
            .map_err(|_| ParseErr::Syntax("invalid float number".into()))?;
        if !f.is_finite() {
            return Err(ParseErr::Syntax("non-finite float in JSON".into()));
        }
        let num = Number::from_f64(f)
            .ok_or_else(|| ParseErr::Syntax("non-finite float in JSON".into()))?;
        Ok(Value::Number(num))
    }
}

pub fn parse_json_strict(
    input: &str,
    max_bytes: usize,
    max_depth: usize,
) -> StrictJsonParseResult {
    let mut res = StrictJsonParseResult::default();
    if input.len() > max_bytes {
        res.size_exceeded = true;
        res.error = format!("JSON payload exceeds maximum size ({max_bytes} bytes)");
        return res;
    }
    if input.is_empty() {
        res.error = "empty JSON payload".to_string();
        return res;
    }
    let mut parser = JsonParser::new(input, max_depth);
    match parser.parse_value(0) {
        Ok(val) => {
            parser.skip_ws();
            if parser.pos != parser.bytes.len() {
                res.error = format!("trailing characters at offset {}", parser.pos);
                return res;
            }
            res.ok = true;
            res.value = val;
            res
        }
        Err(ParseErr::DuplicateKey(k)) => {
            res.duplicate_key = true;
            res.error = format!("duplicate JSON key: '{k}'");
            res
        }
        Err(ParseErr::DepthExceeded(d)) => {
            res.depth_exceeded = true;
            res.error = format!("JSON nesting depth exceeds maximum ({d})");
            res
        }
        Err(ParseErr::Syntax(e)) => {
            res.error = e;
            res
        }
    }
}

pub fn validate_json_no_duplicate_keys(raw: &str) -> Result<(), String> {
    let res = parse_json_strict(raw, usize::MAX, 32);
    if res.ok {
        Ok(())
    } else {
        Err(res.error)
    }
}

/// Produce canonical compact JSON with sorted object keys at every nesting level
/// (matching `nlohmann::json::dump()`).
pub fn canonical_json_string(val: &Value) -> String {
    fn write_val(v: &Value, out: &mut String) {
        match v {
            Value::Object(map) => {
                out.push('{');
                let mut keys: Vec<&String> = map.keys().collect();
                keys.sort();
                for (i, k) in keys.iter().enumerate() {
                    if i > 0 {
                        out.push(',');
                    }
                    out.push_str(&serde_json::to_string(k).unwrap_or_else(|_| "\"\"".into()));
                    out.push(':');
                    write_val(&map[*k], out);
                }
                out.push('}');
            }
            Value::Array(arr) => {
                out.push('[');
                for (i, el) in arr.iter().enumerate() {
                    if i > 0 {
                        out.push(',');
                    }
                    write_val(el, out);
                }
                out.push(']');
            }
            other => {
                out.push_str(&serde_json::to_string(other).unwrap_or_else(|_| "null".into()));
            }
        }
    }
    let mut out = String::new();
    write_val(val, &mut out);
    out
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn rejects_duplicate_keys_and_excess_depth() {
        let r = parse_json_strict(r#"{"a":1,"a":2}"#, 1024, 12);
        assert!(!r.ok);
        assert!(r.duplicate_key);

        let r2 = parse_json_strict("[[[[1]]]]", 1024, 3);
        assert!(!r2.ok);
        assert!(r2.depth_exceeded);

        let r3 = parse_json_strict(r#"{"z":1,"a":{"d":4,"b":2}}"#, 1024, 12);
        assert!(r3.ok);
        assert_eq!(
            canonical_json_string(&r3.value),
            r#"{"a":{"b":2,"d":4},"z":1}"#
        );
    }

    #[test]
    fn strings_decode_like_serde_json() {
        for text in [
            r#""""#,
            r#""plain""#,
            r#""caf\u00e9 \ud83d\ude00 tab\there \"quoted\" back\\slash""#,
            "\"multi-byte \u{e9} \u{4e16}\u{754c} \u{1f600} right before the quote \u{1f600}\"",
            r#""\/\b\f\n\r""#,
        ] {
            let r = parse_json_strict(text, 1 << 20, 4);
            assert!(r.ok, "{text}: {}", r.error);
            let expected: Value = serde_json::from_str(text).unwrap();
            assert_eq!(r.value, expected, "{text}");
        }
        for bad in ["\"unterminated", "\"line\nbreak\"", r#""\x""#, r#""\ud800""#, r#""\udc00""#] {
            assert!(!parse_json_strict(bad, 1 << 20, 4).ok, "{bad}");
        }
    }

    #[test]
    fn a_long_string_parses_in_linear_time() {
        // 4 MiB took minutes when each character re-validated the rest of
        // the input.
        let body = "x\u{e9}".repeat(4 << 20 >> 1);
        let text = format!("{{\"data\":\"{body}\"}}");
        let started = std::time::Instant::now();
        let r = parse_json_strict(&text, 16 << 20, 4);
        assert!(r.ok, "{}", r.error);
        assert_eq!(r.value["data"].as_str().unwrap().len(), body.len());
        assert!(started.elapsed() < std::time::Duration::from_secs(2), "{:?}", started.elapsed());
    }
}
