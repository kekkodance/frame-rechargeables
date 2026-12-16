//! frame-rechargeables-ui - Standalone Steam Frame System Settings UI injector.
//!
//! Zero external crates (Rust std only). Embeds `../inject.js` directly into the
//! binary via `include_str!`. Connects to Steam's built-in local CEF debug port
//! (127.0.0.1:8080, enabled by default in Steam Frame's RUNSTEAM.sh), injects a
//! native "Battery Chemistry" (Alkaline / Ni-MH) dropdown into Settings ->
//! Controller -> Steam Frame Controllers, and persists changes atomically to
//! `~/.config/frame-rechargeables/chemistry`.

use std::env;
use std::fs;
use std::io::{self, Read, Write};
use std::net::{IpAddr, SocketAddr, TcpStream};
use std::path::PathBuf;
use std::sync::atomic::{AtomicU64, Ordering};
use std::thread;
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

const INJECT_JS_TEMPLATE: &str = include_str!("../inject.js");
const BINDING_NAME: &str = "__frameRechargeablesSetChemistry";
const CDP_HOST: &str = "127.0.0.1";
const WS_GUID: &str = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";

fn log(msg: &str) {
    println!("[frame-rechargeables-ui] {}", msg);
    let _ = io::stdout().flush();
}

fn cdp_port() -> u16 {
    env::var("FRAME_RECHARGEABLES_CDP_PORT")
        .ok()
        .and_then(|s| s.parse().ok())
        .unwrap_or(8080)
}

fn config_dir() -> PathBuf {
    if let Ok(xdg) = env::var("XDG_CONFIG_HOME") {
        if !xdg.is_empty() {
            return PathBuf::from(xdg).join("frame-rechargeables");
        }
    }
    if let Ok(home) = env::var("HOME") {
        if !home.is_empty() {
            return PathBuf::from(home).join(".config").join("frame-rechargeables");
        }
    }
    PathBuf::from("/tmp/frame-rechargeables")
}

fn config_file() -> PathBuf {
    config_dir().join("chemistry")
}

fn read_chemistry() -> &'static str {
    match fs::read_to_string(config_file()) {
        Ok(s) => match s.trim().to_ascii_lowercase().as_str() {
            "alkaline" => "alkaline",
            "nimh" | "ni-mh" => "nimh",
            _ => "nimh",
        },
        Err(_) => "nimh",
    }
}

fn write_chemistry(val: &str) -> io::Result<Option<&'static str>> {
    let clean = match val.trim().to_ascii_lowercase().as_str() {
        "alkaline" => "alkaline",
        "nimh" | "ni-mh" => "nimh",
        _ => return Ok(None),
    };
    let dir = config_dir();
    fs::create_dir_all(&dir)?;
    let tmp = dir.join(".chemistry.tmp");
    let dst = dir.join("chemistry");
    {
        let mut f = fs::File::create(&tmp)?;
        f.write_all(clean.as_bytes())?;
        f.write_all(b"\n")?;
        f.sync_all()?;
    }
    fs::rename(&tmp, &dst)?;
    log(&format!("Saved chemistry={} to {}", clean, dst.display()));
    Ok(Some(clean))
}

fn build_inject_script() -> String {
    INJECT_JS_TEMPLATE.replace("__INITIAL_CHEMISTRY__", read_chemistry())
}

/* ---- SHA-1 (RFC 3174) & Base64 (RFC 4648) ---- */

fn sha1(data: &[u8]) -> [u8; 20] {
    let mut h: [u32; 5] = [
        0x6745_2301,
        0xEFCD_AB89,
        0x98BA_DCFE,
        0x1032_5476,
        0xC3D2_E1F0,
    ];

    let bit_len = (data.len() as u64).wrapping_mul(8);
    let mut msg = data.to_vec();
    msg.push(0x80);
    while (msg.len() % 64) != 56 {
        msg.push(0);
    }
    msg.extend_from_slice(&bit_len.to_be_bytes());

    let mut w = [0u32; 80];
    for chunk in msg.as_chunks::<64>().0 {
        for i in 0..16 {
            w[i] = u32::from_be_bytes([
                chunk[i * 4],
                chunk[i * 4 + 1],
                chunk[i * 4 + 2],
                chunk[i * 4 + 3],
            ]);
        }
        for i in 16..80 {
            w[i] = (w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16]).rotate_left(1);
        }

        let [mut a, mut b, mut c, mut d, mut e] = h;
        for (i, &wi) in w.iter().enumerate() {
            let (f, k) = match i {
                0..=19 => ((b & c) | ((!b) & d), 0x5A82_7999u32),
                20..=39 => (b ^ c ^ d, 0x6ED9_EBA1u32),
                40..=59 => ((b & c) | (b & d) | (c & d), 0x8F1B_BCDC_u32),
                _ => (b ^ c ^ d, 0xCA62_C1D6u32),
            };
            let temp = a
                .rotate_left(5)
                .wrapping_add(f)
                .wrapping_add(e)
                .wrapping_add(k)
                .wrapping_add(wi);
            e = d;
            d = c;
            c = b.rotate_left(30);
            b = a;
            a = temp;
        }
        h[0] = h[0].wrapping_add(a);
        h[1] = h[1].wrapping_add(b);
        h[2] = h[2].wrapping_add(c);
        h[3] = h[3].wrapping_add(d);
        h[4] = h[4].wrapping_add(e);
    }

    let mut out = [0u8; 20];
    for (i, word) in h.iter().enumerate() {
        out[i * 4..i * 4 + 4].copy_from_slice(&word.to_be_bytes());
    }
    out
}

fn base64_encode(input: &[u8]) -> String {
    const TABLE: &[u8; 64] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    let mut out = String::with_capacity(input.len().div_ceil(3) * 4);
    for chunk in input.chunks(3) {
        let b0 = chunk[0] as u32;
        let b1 = if chunk.len() > 1 { chunk[1] as u32 } else { 0 };
        let b2 = if chunk.len() > 2 { chunk[2] as u32 } else { 0 };
        let triple = (b0 << 16) | (b1 << 8) | b2;
        out.push(TABLE[((triple >> 18) & 0x3F) as usize] as char);
        out.push(TABLE[((triple >> 12) & 0x3F) as usize] as char);
        out.push(if chunk.len() > 1 {
            TABLE[((triple >> 6) & 0x3F) as usize] as char
        } else {
            '='
        });
        out.push(if chunk.len() > 2 {
            TABLE[(triple & 0x3F) as usize] as char
        } else {
            '='
        });
    }
    out
}

fn next_nonce_bytes() -> [u8; 20] {
    static COUNTER: AtomicU64 = AtomicU64::new(1);
    let nanos = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_nanos())
        .unwrap_or(0);
    let pid = std::process::id();
    let seq = COUNTER.fetch_add(1, Ordering::Relaxed);
    let mut seed = Vec::with_capacity(28);
    seed.extend_from_slice(&nanos.to_le_bytes());
    seed.extend_from_slice(&pid.to_le_bytes());
    seed.extend_from_slice(&seq.to_le_bytes());
    sha1(&seed)
}

/* ---- Minimal recursive-descent JSON parser & string escaper ---- */

const MAX_WS_MESSAGE_LEN: usize = 16 * 1024 * 1024;
const MAX_HTTP_RESPONSE_LEN: u64 = 4 * 1024 * 1024;
const MAX_JSON_DEPTH: usize = 128;
const WS_HEARTBEAT_INTERVAL: Duration = Duration::from_secs(30);
const WS_POLL_INTERVAL: Duration = Duration::from_secs(2);

#[derive(Debug, PartialEq)]
enum Json {
    Other,
    Str(String),
    Arr(Vec<Json>),
    Obj(Vec<(String, Json)>),
}

impl Json {
    fn as_str(&self) -> Option<&str> {
        match self {
            Json::Str(s) => Some(s.as_str()),
            _ => None,
        }
    }

    fn as_arr(&self) -> Option<&[Json]> {
        match self {
            Json::Arr(a) => Some(a.as_slice()),
            _ => None,
        }
    }

    fn get(&self, key: &str) -> Option<&Json> {
        match self {
            Json::Obj(fields) => fields.iter().find(|(k, _)| k == key).map(|(_, v)| v),
            _ => None,
        }
    }
}

struct JsonParser<'a> {
    bytes: &'a [u8],
    pos: usize,
    depth: usize,
}

impl<'a> JsonParser<'a> {
    fn parse(input: &'a str) -> Option<Json> {
        let mut p = Self {
            bytes: input.as_bytes(),
            pos: 0,
            depth: 0,
        };
        p.skip_ws();
        let val = p.parse_value()?;
        p.skip_ws();
        if p.pos != p.bytes.len() {
            return None;
        }
        Some(val)
    }

    fn skip_ws(&mut self) {
        while self.pos < self.bytes.len() {
            match self.bytes[self.pos] {
                b' ' | b'\t' | b'\r' | b'\n' => self.pos += 1,
                _ => break,
            }
        }
    }

    fn peek(&self) -> Option<u8> {
        self.bytes.get(self.pos).copied()
    }

    fn parse_value(&mut self) -> Option<Json> {
        self.skip_ws();
        match self.peek()? {
            b'"' => self.parse_string().map(Json::Str),
            b'{' => self.parse_object(),
            b'[' => self.parse_array(),
            b't' => self.consume_literal(b"true").map(|_| Json::Other),
            b'f' => self.consume_literal(b"false").map(|_| Json::Other),
            b'n' => self.consume_literal(b"null").map(|_| Json::Other),
            b'-' | b'0'..=b'9' => self.parse_number(),
            _ => None,
        }
    }

    fn consume_literal(&mut self, lit: &[u8]) -> Option<()> {
        if self.bytes.get(self.pos..self.pos + lit.len()) == Some(lit) {
            self.pos += lit.len();
            Some(())
        } else {
            None
        }
    }

    fn parse_number(&mut self) -> Option<Json> {
        let start = self.pos;
        if self.peek() == Some(b'-') {
            self.pos += 1;
        }
        while let Some(b) = self.peek() {
            match b {
                b'0'..=b'9' | b'.' | b'e' | b'E' | b'+' | b'-' => self.pos += 1,
                _ => break,
            }
        }
        if self.pos > start {
            Some(Json::Other)
        } else {
            None
        }
    }

    fn parse_hex4(&mut self) -> Option<u16> {
        let slice = self.bytes.get(self.pos..self.pos + 4)?;
        let s = std::str::from_utf8(slice).ok()?;
        let v = u16::from_str_radix(s, 16).ok()?;
        self.pos += 4;
        Some(v)
    }

    fn parse_string(&mut self) -> Option<String> {
        if self.peek() != Some(b'"') {
            return None;
        }
        self.pos += 1;
        let mut out = String::new();
        while self.pos < self.bytes.len() {
            let b = self.bytes[self.pos];
            if b == b'"' {
                self.pos += 1;
                return Some(out);
            }
            if b == b'\\' {
                self.pos += 1;
                let esc = *self.bytes.get(self.pos)?;
                self.pos += 1;
                match esc {
                    b'"' => out.push('"'),
                    b'\\' => out.push('\\'),
                    b'/' => out.push('/'),
                    b'b' => out.push('\x08'),
                    b'f' => out.push('\x0C'),
                    b'n' => out.push('\n'),
                    b'r' => out.push('\r'),
                    b't' => out.push('\t'),
                    b'u' => {
                        let code = self.parse_hex4()?;
                        if (0xD800..=0xDBFF).contains(&code) {
                            let saved = self.pos;
                            if self.bytes.get(self.pos..self.pos + 2) == Some(b"\\u") {
                                self.pos += 2;
                                let low = self.parse_hex4()?;
                                if (0xDC00..=0xDFFF).contains(&low) {
                                    let cp = 0x10000
                                        + (((code as u32 - 0xD800) << 10) | (low as u32 - 0xDC00));
                                    if let Some(ch) = char::from_u32(cp) {
                                        out.push(ch);
                                    }
                                } else {
                                    self.pos = saved;
                                    out.push('\u{FFFD}');
                                }
                            } else {
                                out.push('\u{FFFD}');
                            }
                        } else if let Some(ch) = char::from_u32(code as u32) {
                            out.push(ch);
                        } else {
                            out.push('\u{FFFD}');
                        }
                    }
                    _ => return None,
                }
            } else {
                // Copy UTF-8 chunk up to next quote or backslash
                let start = self.pos;
                while self.pos < self.bytes.len()
                    && self.bytes[self.pos] != b'"'
                    && self.bytes[self.pos] != b'\\'
                {
                    self.pos += 1;
                }
                let s = std::str::from_utf8(&self.bytes[start..self.pos]).ok()?;
                out.push_str(s);
            }
        }
        None
    }

    fn parse_array(&mut self) -> Option<Json> {
        if self.depth >= MAX_JSON_DEPTH {
            return None;
        }
        self.depth += 1;
        self.pos += 1; // '['
        let mut items = Vec::new();
        self.skip_ws();
        if self.peek() == Some(b']') {
            self.pos += 1;
            self.depth -= 1;
            return Some(Json::Arr(items));
        }
        loop {
            items.push(self.parse_value()?);
            self.skip_ws();
            match self.peek()? {
                b',' => self.pos += 1,
                b']' => {
                    self.pos += 1;
                    self.depth -= 1;
                    return Some(Json::Arr(items));
                }
                _ => return None,
            }
        }
    }

    fn parse_object(&mut self) -> Option<Json> {
        if self.depth >= MAX_JSON_DEPTH {
            return None;
        }
        self.depth += 1;
        self.pos += 1; // '{'
        let mut fields = Vec::new();
        self.skip_ws();
        if self.peek() == Some(b'}') {
            self.pos += 1;
            self.depth -= 1;
            return Some(Json::Obj(fields));
        }
        loop {
            self.skip_ws();
            let k = self.parse_string()?;
            self.skip_ws();
            if self.peek() != Some(b':') {
                return None;
            }
            self.pos += 1;
            let v = self.parse_value()?;
            fields.push((k, v));
            self.skip_ws();
            match self.peek()? {
                b',' => self.pos += 1,
                b'}' => {
                    self.pos += 1;
                    self.depth -= 1;
                    return Some(Json::Obj(fields));
                }
                _ => return None,
            }
        }
    }
}

fn json_escape_str(s: &str) -> String {
    let mut out = String::with_capacity(s.len() + 2);
    out.push('"');
    for ch in s.chars() {
        match ch {
            '"' => out.push_str("\\\""),
            '\\' => out.push_str("\\\\"),
            '\x08' => out.push_str("\\b"),
            '\x0C' => out.push_str("\\f"),
            '\n' => out.push_str("\\n"),
            '\r' => out.push_str("\\r"),
            '\t' => out.push_str("\\t"),
            c if (c as u32) < 0x20 => {
                out.push_str(&format!("\\u{:04x}", c as u32));
            }
            c => out.push(c),
        }
    }
    out.push('"');
    out
}

/* ---- Minimal HTTP GET + RFC 6455 WebSocket client ---- */

fn find_header_end(buf: &[u8]) -> Option<usize> {
    buf.windows(4).position(|w| w == b"\r\n\r\n").map(|i| i + 4)
}

fn decode_chunked(body: &[u8]) -> Option<Vec<u8>> {
    let mut out = Vec::new();
    let mut pos = 0;
    while pos < body.len() {
        let crlf = body[pos..].windows(2).position(|w| w == b"\r\n")?;
        let size_line = std::str::from_utf8(&body[pos..pos + crlf]).ok()?;
        let size_hex = size_line.split(';').next()?.trim();
        let chunk_len = usize::from_str_radix(size_hex, 16).ok()?;
        pos = pos.checked_add(crlf)?.checked_add(2)?;
        if chunk_len == 0 {
            if body.get(pos..pos + 2) == Some(b"\r\n")
                || body[pos..].windows(4).any(|w| w == b"\r\n\r\n")
            {
                return Some(out);
            }
            return None;
        }
        let end = pos.checked_add(chunk_len)?;
        if end > body.len() {
            return None;
        }
        out.extend_from_slice(&body[pos..end]);
        pos = end;
        if body.get(pos..pos + 2) != Some(b"\r\n") {
            return None;
        }
        pos += 2;
    }
    None
}

fn parse_content_length(hdr_str: &str) -> Option<usize> {
    for line in hdr_str.lines() {
        if let Some((k, v)) = line.split_once(':') {
            if k.trim().eq_ignore_ascii_case("content-length") {
                return v.trim().parse().ok();
            }
        }
    }
    None
}

fn is_chunked_encoding(hdr_str: &str) -> bool {
    for line in hdr_str.lines() {
        if let Some((k, v)) = line.split_once(':') {
            if k.trim().eq_ignore_ascii_case("transfer-encoding")
                && v.to_ascii_lowercase().contains("chunked")
            {
                return true;
            }
        }
    }
    false
}

fn http_get_localhost(port: u16, path: &str) -> io::Result<String> {
    let addr: SocketAddr = format!("{}:{}", CDP_HOST, port)
        .parse()
        .map_err(|e| io::Error::new(io::ErrorKind::InvalidInput, e))?;
    let mut stream = TcpStream::connect_timeout(&addr, Duration::from_secs(3))?;
    stream.set_read_timeout(Some(Duration::from_secs(3)))?;
    stream.set_write_timeout(Some(Duration::from_secs(3)))?;

    let req = format!(
        "GET {} HTTP/1.1\r\nHost: {}:{}\r\nConnection: close\r\n\r\n",
        path, CDP_HOST, port
    );
    stream.write_all(req.as_bytes())?;

    let mut raw = Vec::new();
    let mut tmp = [0u8; 4096];
    let mut hdr_end_opt: Option<usize> = None;
    let mut content_len: Option<usize> = None;
    let mut is_chunked = false;
    let mut decoded_chunked: Option<Vec<u8>> = None;

    while (raw.len() as u64) < MAX_HTTP_RESPONSE_LEN {
        let n = match stream.read(&mut tmp) {
            Ok(0) => break,
            Ok(n) => n,
            Err(e) if e.kind() == io::ErrorKind::Interrupted => continue,
            Err(e) => return Err(e),
        };
        raw.extend_from_slice(&tmp[..n]);

        if hdr_end_opt.is_none() {
            if let Some(end) = find_header_end(&raw) {
                let hdr_str = String::from_utf8_lossy(&raw[..end]);
                let status_line = hdr_str.lines().next().unwrap_or("");
                let status_code = status_line.split_whitespace().nth(1).unwrap_or("");
                if !status_line.starts_with("HTTP/") || status_code != "200" {
                    return Err(io::Error::new(
                        io::ErrorKind::InvalidData,
                        format!("unexpected HTTP status: {}", status_line),
                    ));
                }
                content_len = parse_content_length(&hdr_str);
                is_chunked = is_chunked_encoding(&hdr_str);
                hdr_end_opt = Some(end);
            }
        }

        if let Some(hdr_end) = hdr_end_opt {
            if is_chunked {
                if let Some(decoded) = decode_chunked(&raw[hdr_end..]) {
                    decoded_chunked = Some(decoded);
                    break;
                }
            } else if let Some(cl) = content_len {
                if cl as u64 > MAX_HTTP_RESPONSE_LEN {
                    return Err(io::Error::new(
                        io::ErrorKind::InvalidData,
                        "HTTP Content-Length too large",
                    ));
                }
                if raw.len() >= hdr_end.saturating_add(cl) {
                    break;
                }
            }
        }
    }

    let hdr_end = hdr_end_opt
        .ok_or_else(|| io::Error::new(io::ErrorKind::InvalidData, "malformed HTTP response"))?;
    let decoded = if is_chunked {
        match decoded_chunked {
            Some(d) => d,
            None => decode_chunked(&raw[hdr_end..]).ok_or_else(|| {
                io::Error::new(io::ErrorKind::InvalidData, "invalid chunked body")
            })?,
        }
    } else if let Some(cl) = content_len {
        let needed = hdr_end.saturating_add(cl);
        if raw.len() < needed {
            return Err(io::Error::new(
                io::ErrorKind::UnexpectedEof,
                "truncated HTTP response",
            ));
        }
        raw[hdr_end..needed].to_vec()
    } else {
        if (raw.len() as u64) >= MAX_HTTP_RESPONSE_LEN {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                "HTTP response too large",
            ));
        }
        raw[hdr_end..].to_vec()
    };
    Ok(String::from_utf8_lossy(&decoded).into_owned())
}

fn parse_ws_url(url: &str) -> Option<(String, u16, String)> {
    let rest = url.strip_prefix("ws://")?;
    let (host_port, path) = match rest.find('/') {
        Some(idx) => (&rest[..idx], &rest[idx..]),
        None => (rest, "/"),
    };
    let (host, port) = match host_port.rfind(':') {
        Some(idx) => (host_port[..idx].to_string(), host_port[idx + 1..].parse().ok()?),
        None => (host_port.to_string(), 80),
    };
    Some((host, port, path.to_string()))
}

struct WebSocket {
    stream: TcpStream,
    buf: Vec<u8>,
    awaiting_pong: bool,
    last_rx: Instant,
    last_ping: Instant,
}

impl WebSocket {
    fn connect(ws_url: &str) -> io::Result<Self> {
        let (host, port, path) = parse_ws_url(ws_url)
            .ok_or_else(|| io::Error::new(io::ErrorKind::InvalidInput, "invalid ws URL"))?;
        let ip: IpAddr = if host.eq_ignore_ascii_case("localhost") {
            IpAddr::from([127, 0, 0, 1])
        } else {
            host.parse()
                .map_err(|e| io::Error::new(io::ErrorKind::InvalidInput, e))?
        };
        if !ip.is_loopback() {
            return Err(io::Error::new(
                io::ErrorKind::PermissionDenied,
                "refusing non-loopback CDP WebSocket target",
            ));
        }
        let addr = SocketAddr::new(ip, port);
        let mut stream = TcpStream::connect_timeout(&addr, Duration::from_secs(5))?;
        stream.set_read_timeout(Some(Duration::from_secs(5)))?;
        stream.set_write_timeout(Some(Duration::from_secs(5)))?;

        let nonce = next_nonce_bytes();
        let key = base64_encode(&nonce[..16]);
        let req = format!(
            "GET {} HTTP/1.1\r\n\
             Host: {}:{}\r\n\
             Upgrade: websocket\r\n\
             Connection: Upgrade\r\n\
             Sec-WebSocket-Key: {}\r\n\
             Sec-WebSocket-Version: 13\r\n\r\n",
            path, host, port, key
        );
        stream.write_all(req.as_bytes())?;

        let mut resp = Vec::new();
        let mut tmp = [0u8; 4096];
        let hdr_end = loop {
            let n = match stream.read(&mut tmp) {
                Ok(n) => n,
                Err(e) if e.kind() == io::ErrorKind::Interrupted => continue,
                Err(e) => return Err(e),
            };
            if n == 0 {
                return Err(io::Error::new(
                    io::ErrorKind::UnexpectedEof,
                    "WS handshake EOF",
                ));
            }
            resp.extend_from_slice(&tmp[..n]);
            if let Some(end) = find_header_end(&resp) {
                break end;
            }
            if resp.len() > 65536 {
                return Err(io::Error::new(
                    io::ErrorKind::InvalidData,
                    "WS handshake too large",
                ));
            }
        };

        let hdr_str = String::from_utf8_lossy(&resp[..hdr_end]);
        let status_line = hdr_str.lines().next().unwrap_or("");
        if !status_line.contains("101") {
            return Err(io::Error::new(
                io::ErrorKind::ConnectionRefused,
                format!("WS handshake rejected: {}", status_line),
            ));
        }

        let expected = base64_encode(&sha1(format!("{}{}", key, WS_GUID).as_bytes()));
        if !hdr_str.contains(&expected) {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                "invalid Sec-WebSocket-Accept",
            ));
        }

        let leftover = resp[hdr_end..].to_vec();
        stream.set_read_timeout(Some(WS_POLL_INTERVAL))?;
        stream.set_write_timeout(Some(Duration::from_secs(10)))?;
        let now = Instant::now();
        Ok(Self {
            stream,
            buf: leftover,
            awaiting_pong: false,
            last_rx: now,
            last_ping: now,
        })
    }

    fn read_exact_buf(&mut self, n: usize) -> io::Result<Vec<u8>> {
        let mut tmp = [0u8; 4096];
        while self.buf.len() < n {
            let read = match self.stream.read(&mut tmp) {
                Ok(r) => r,
                Err(e) if e.kind() == io::ErrorKind::Interrupted => continue,
                Err(e) => return Err(e),
            };
            if read == 0 {
                return Err(io::Error::new(
                    io::ErrorKind::UnexpectedEof,
                    "WebSocket closed",
                ));
            }
            self.buf.extend_from_slice(&tmp[..read]);
        }
        let out: Vec<u8> = self.buf.drain(..n).collect();
        Ok(out)
    }

    fn send_frame(&mut self, opcode: u8, payload: &[u8]) -> io::Result<()> {
        let mask_full = next_nonce_bytes();
        let mask = [mask_full[0], mask_full[1], mask_full[2], mask_full[3]];
        let len = payload.len();

        let mut frame = Vec::with_capacity(len + 14);
        frame.push(0x80 | (opcode & 0x0F));
        if len < 126 {
            frame.push(0x80 | (len as u8));
        } else if len < 65536 {
            frame.push(0x80 | 126);
            frame.extend_from_slice(&(len as u16).to_be_bytes());
        } else {
            frame.push(0x80 | 127);
            frame.extend_from_slice(&(len as u64).to_be_bytes());
        }
        frame.extend_from_slice(&mask);
        for (i, &b) in payload.iter().enumerate() {
            frame.push(b ^ mask[i & 3]);
        }
        self.stream.write_all(&frame)
    }

    fn send_text(&mut self, text: &str) -> io::Result<()> {
        self.send_frame(0x1, text.as_bytes())
    }

    fn recv_text_or_tick(&mut self) -> io::Result<Option<String>> {
        let mut fragments = Vec::new();
        let mut in_text_message = false;
        loop {
            let hdr = match self.read_exact_buf(2) {
                Ok(h) => h,
                Err(e)
                    if (e.kind() == io::ErrorKind::WouldBlock
                        || e.kind() == io::ErrorKind::TimedOut)
                        && self.buf.is_empty()
                        && fragments.is_empty()
                        && !in_text_message =>
                {
                    if self.awaiting_pong {
                        if self.last_ping.elapsed() >= WS_HEARTBEAT_INTERVAL {
                            return Err(io::Error::new(
                                io::ErrorKind::TimedOut,
                                "WebSocket heartbeat timed out",
                            ));
                        }
                    } else if self.last_rx.elapsed() >= WS_HEARTBEAT_INTERVAL {
                        self.awaiting_pong = true;
                        self.last_ping = Instant::now();
                        self.send_frame(0x9, b"hb")?;
                    }
                    return Ok(None);
                }
                Err(e) => return Err(e),
            };
            self.awaiting_pong = false;
            self.last_rx = Instant::now();
            let fin = (hdr[0] & 0x80) != 0;
            let opcode = hdr[0] & 0x0F;
            let masked = (hdr[1] & 0x80) != 0;
            let mut len = (hdr[1] & 0x7F) as u64;
            if len == 126 {
                let ext = self.read_exact_buf(2)?;
                len = u16::from_be_bytes([ext[0], ext[1]]) as u64;
            } else if len == 127 {
                let ext = self.read_exact_buf(8)?;
                len = u64::from_be_bytes([
                    ext[0], ext[1], ext[2], ext[3], ext[4], ext[5], ext[6], ext[7],
                ]);
            }
            if len > MAX_WS_MESSAGE_LEN as u64 {
                return Err(io::Error::new(
                    io::ErrorKind::InvalidData,
                    "WebSocket frame too large",
                ));
            }
            let mask = if masked {
                Some(self.read_exact_buf(4)?)
            } else {
                None
            };
            let mut payload = self.read_exact_buf(len as usize)?;
            if let Some(m) = mask {
                for (i, b) in payload.iter_mut().enumerate() {
                    *b ^= m[i & 3];
                }
            }

            match opcode {
                0x8 => {
                    return Err(io::Error::new(
                        io::ErrorKind::ConnectionReset,
                        "WebSocket peer closed",
                    ));
                }
                0x9 => {
                    // Ping -> Pong
                    self.send_frame(0xA, &payload)?;
                }
                0xA => {} // Pong
                0x1 => {
                    fragments.clear();
                    fragments.extend_from_slice(&payload);
                    if fin {
                        return Ok(Some(String::from_utf8_lossy(&fragments).into_owned()));
                    }
                    in_text_message = true;
                }
                0x0 => {
                    if !in_text_message {
                        continue;
                    }
                    if fragments.len().saturating_add(payload.len()) > MAX_WS_MESSAGE_LEN {
                        return Err(io::Error::new(
                            io::ErrorKind::InvalidData,
                            "WebSocket message too large",
                        ));
                    }
                    fragments.extend_from_slice(&payload);
                    if fin {
                        return Ok(Some(String::from_utf8_lossy(&fragments).into_owned()));
                    }
                }
                0x2 => {
                    fragments.clear();
                    in_text_message = false;
                }
                _ => {}
            }
        }
    }

    #[cfg(test)]
    fn recv_text(&mut self) -> io::Result<String> {
        loop {
            if let Some(text) = self.recv_text_or_tick()? {
                return Ok(text);
            }
        }
    }
}

/* ---- CDP discovery & session loop ---- */

fn find_shared_js_target(port: u16) -> Option<String> {
    let body = http_get_localhost(port, "/json").ok()?;
    let json = JsonParser::parse(&body)?;
    let items = json.as_arr()?;
    for item in items {
        if item.get("title").and_then(Json::as_str) == Some("SharedJSContext") {
            if let Some(url) = item.get("webSocketDebuggerUrl").and_then(Json::as_str) {
                return Some(url.to_string());
            }
        }
    }
    for item in items {
        if item
            .get("title")
            .and_then(Json::as_str)
            .map(|t| t.contains("SharedJSContext"))
            .unwrap_or(false)
        {
            if let Some(url) = item.get("webSocketDebuggerUrl").and_then(Json::as_str) {
                return Some(url.to_string());
            }
        }
    }
    None
}

fn cdp_send(ws: &mut WebSocket, next_id: &mut u64, method: &str, params_json: Option<&str>) -> io::Result<()> {
    let id = *next_id;
    *next_id += 1;
    let msg = match params_json {
        Some(p) => format!(
            "{{\"id\":{},\"method\":{},\"params\":{}}}",
            id,
            json_escape_str(method),
            p
        ),
        None => format!("{{\"id\":{},\"method\":{}}}", id, json_escape_str(method)),
    };
    ws.send_text(&msg)
}

fn config_mtime() -> Option<SystemTime> {
    fs::metadata(config_file()).and_then(|m| m.modified()).ok()
}

fn push_chemistry_to_host(ws: &mut WebSocket, next_id: &mut u64, chem: &str) -> io::Result<()> {
    let expr = format!(
        "window.__frameRechargeablesUpdateFromHost && window.__frameRechargeablesUpdateFromHost({});",
        json_escape_str(chem)
    );
    cdp_send(
        ws,
        next_id,
        "Runtime.evaluate",
        Some(&format!(
            "{{\"expression\":{},\"awaitPromise\":false}}",
            json_escape_str(&expr)
        )),
    )
}

fn run_session(ws_url: &str) -> io::Result<()> {
    log(&format!("Connecting to SharedJSContext: {}", ws_url));
    let mut ws = WebSocket::connect(ws_url)?;
    let mut next_id = 1u64;

    let mut last_chem = read_chemistry();
    let mut last_mtime = config_mtime();
    let mut last_config_poll = Instant::now();
    let script = build_inject_script();
    let script_escaped = json_escape_str(&script);
    let binding_params = format!("{{\"name\":{}}}", json_escape_str(BINDING_NAME));

    cdp_send(&mut ws, &mut next_id, "Runtime.enable", None)?;
    cdp_send(&mut ws, &mut next_id, "Page.enable", None)?;
    cdp_send(&mut ws, &mut next_id, "Runtime.addBinding", Some(&binding_params))?;
    cdp_send(
        &mut ws,
        &mut next_id,
        "Page.addScriptToEvaluateOnNewDocument",
        Some(&format!("{{\"source\":{}}}", script_escaped)),
    )?;
    cdp_send(
        &mut ws,
        &mut next_id,
        "Runtime.evaluate",
        Some(&format!("{{\"expression\":{},\"awaitPromise\":false}}", script_escaped)),
    )?;
    log("Sent Battery Chemistry UI injection commands to SharedJSContext");

    loop {
        let maybe_raw = ws.recv_text_or_tick()?;
        if last_config_poll.elapsed() >= WS_POLL_INTERVAL {
            last_config_poll = Instant::now();
            let mtime = config_mtime();
            if mtime != last_mtime {
                last_mtime = mtime;
                let chem = read_chemistry();
                if chem != last_chem {
                    last_chem = chem;
                    log(&format!("Detected external config change: chemistry={}", chem));
                    push_chemistry_to_host(&mut ws, &mut next_id, chem)?;
                }
            }
        }
        let Some(raw) = maybe_raw else {
            continue;
        };
        let Some(msg) = JsonParser::parse(&raw) else {
            continue;
        };
        let Some(method) = msg.get("method").and_then(Json::as_str) else {
            if let Some(err) = msg.get("error") {
                let err_msg = err
                    .get("message")
                    .and_then(Json::as_str)
                    .unwrap_or("unknown CDP error");
                log(&format!("CDP command error: {}", err_msg));
            } else if let Some(exc) = msg
                .get("result")
                .and_then(|r| r.get("exceptionDetails"))
            {
                let text = exc
                    .get("text")
                    .and_then(Json::as_str)
                    .unwrap_or("uncaught JS exception");
                log(&format!("CDP evaluate exception: {}", text));
            }
            continue;
        };

        if method == "Runtime.bindingCalled" {
            if let Some(params) = msg.get("params") {
                if params.get("name").and_then(Json::as_str) == Some(BINDING_NAME) {
                    if let Some(payload) = params.get("payload").and_then(Json::as_str) {
                        match write_chemistry(payload) {
                            Ok(Some(saved)) => {
                                last_chem = saved;
                                last_mtime = config_mtime();
                            }
                            Ok(None) => {}
                            Err(e) => log(&format!("Error saving chemistry: {}", e)),
                        }
                    }
                }
            }
        } else if method == "Runtime.consoleAPICalled" {
            if let Some(args) = msg
                .get("params")
                .and_then(|p| p.get("args"))
                .and_then(Json::as_arr)
            {
                let first = args
                    .first()
                    .and_then(|a| a.get("value"))
                    .and_then(Json::as_str);
                if first == Some("[frame-rechargeables-ui]") {
                    let parts: Vec<&str> = args
                        .iter()
                        .skip(1)
                        .filter_map(|a| {
                            a.get("value")
                                .and_then(Json::as_str)
                                .or_else(|| a.get("description").and_then(Json::as_str))
                        })
                        .collect();
                    if !parts.is_empty() {
                        log(&format!("[js] {}", parts.join(" ")));
                    }
                }
            }
        } else if method == "Page.loadEventFired" {
            let chem = read_chemistry();
            last_chem = chem;
            last_mtime = config_mtime();
            last_config_poll = Instant::now();
            let reload_script = json_escape_str(&build_inject_script());
            cdp_send(&mut ws, &mut next_id, "Runtime.addBinding", Some(&binding_params))?;
            cdp_send(
                &mut ws,
                &mut next_id,
                "Runtime.evaluate",
                Some(&format!("{{\"expression\":{},\"awaitPromise\":false}}", reload_script)),
            )?;
        } else if method == "Runtime.executionContextCreated" {
            let chem = read_chemistry();
            last_chem = chem;
            last_mtime = config_mtime();
            last_config_poll = Instant::now();
            cdp_send(&mut ws, &mut next_id, "Runtime.addBinding", Some(&binding_params))?;
            push_chemistry_to_host(&mut ws, &mut next_id, chem)?;
        }
    }
}

fn main() {
    let port = cdp_port();
    if !config_file().exists() {
        let _ = write_chemistry("nimh");
    }

    log(&format!(
        "Starting UI injector daemon v{} (CDP {}:{}, config {})",
        env!("CARGO_PKG_VERSION"),
        CDP_HOST,
        port,
        config_file().display()
    ));

    loop {
        if let Some(ws_url) = find_shared_js_target(port) {
            if let Err(e) = run_session(&ws_url) {
                log(&format!("CDP session ended ({}); reconnecting in 3s...", e));
            }
        }
        thread::sleep(Duration::from_secs(3));
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::net::TcpListener;

    #[test]
    fn test_sha1_and_ws_accept_rfc6455() {
        // RFC 6455 Section 1.3 official test vector
        let key = "dGhlIHNhbXBsZSBub25jZQ==";
        let accept = base64_encode(&sha1(format!("{}{}", key, WS_GUID).as_bytes()));
        assert_eq!(accept, "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");
    }

    #[test]
    fn test_json_parser_cdp_targets_and_binding() {
        let targets = r#"[
            {"title": "Other", "webSocketDebuggerUrl": "ws://127.0.0.1:8080/devtools/page/1"},
            {"title": "SharedJSContext", "webSocketDebuggerUrl": "ws://127.0.0.1:8080/devtools/page/2"}
        ]"#;
        let parsed = JsonParser::parse(targets).expect("parse targets");
        let arr = parsed.as_arr().expect("array");
        assert_eq!(arr.len(), 2);
        assert_eq!(
            arr[1].get("webSocketDebuggerUrl").and_then(Json::as_str),
            Some("ws://127.0.0.1:8080/devtools/page/2")
        );

        let event = r#"{"method":"Runtime.bindingCalled","params":{"name":"__frameRechargeablesSetChemistry","payload":"alkaline","executionContextId":1}}"#;
        let ev = JsonParser::parse(event).expect("parse event");
        assert_eq!(ev.get("method").and_then(Json::as_str), Some("Runtime.bindingCalled"));
        assert_eq!(
            ev.get("params").and_then(|p| p.get("payload")).and_then(Json::as_str),
            Some("alkaline")
        );
    }

    #[test]
    fn test_embedded_inject_js_valid() {
        let script = INJECT_JS_TEMPLATE.replace("__INITIAL_CHEMISTRY__", "nimh");
        assert!(!script.contains("__INITIAL_CHEMISTRY__"));
        assert!(script.contains("#Settings_Controller_Battery"));
        assert!(script.contains("bIsLeftController"));
        assert!(script.contains("dropDownControlRef"));
        assert!(script.contains("Battery Chemistry"));
    }

    #[test]
    fn test_websocket_loopback_handshake_ping_and_extended_frame() {
        let listener = TcpListener::bind("127.0.0.1:0").expect("bind");
        let port = listener.local_addr().unwrap().port();

        let server = thread::spawn(move || {
            let (mut conn, _) = listener.accept().expect("accept");
            let mut req_buf = [0u8; 4096];
            let n = conn.read(&mut req_buf).expect("read req");
            let req = String::from_utf8_lossy(&req_buf[..n]);
            let key = req
                .lines()
                .find_map(|l| l.strip_prefix("Sec-WebSocket-Key:"))
                .expect("key")
                .trim()
                .to_string();
            let accept = base64_encode(&sha1(format!("{}{}", key, WS_GUID).as_bytes()));
            let resp = format!(
                "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: {}\r\n\r\n",
                accept
            );
            conn.write_all(resp.as_bytes()).expect("write resp");

            // Read client masked frame
            let mut hdr = [0u8; 2];
            conn.read_exact(&mut hdr).expect("hdr");
            let len = (hdr[1] & 0x7F) as usize;
            let mut mask = [0u8; 4];
            conn.read_exact(&mut mask).expect("mask");
            let mut payload = vec![0u8; len];
            conn.read_exact(&mut payload).expect("payload");
            for (i, b) in payload.iter_mut().enumerate() {
                *b ^= mask[i & 3];
            }
            assert_eq!(String::from_utf8(payload).unwrap(), r#"{"id":1,"method":"Runtime.enable"}"#);

            // Send Ping, expect Pong
            conn.write_all(&[0x89, 2, b'o', b'k']).expect("ping");
            let mut phdr = [0u8; 2];
            conn.read_exact(&mut phdr).expect("pong hdr");
            assert_eq!(phdr[0] & 0x0F, 0xA);
            let mut pmask = [0u8; 4];
            conn.read_exact(&mut pmask).expect("pong mask");
            let mut ppay = [0u8; 2];
            conn.read_exact(&mut ppay).expect("pong pay");
            for (i, b) in ppay.iter_mut().enumerate() {
                *b ^= pmask[i & 3];
            }
            assert_eq!(&ppay, b"ok");

            // Send >125-byte server frame (16-bit extended length)
            let pad = "x".repeat(200);
            let msg = format!(
                r#"{{"method":"Runtime.bindingCalled","params":{{"name":"__frameRechargeablesSetChemistry","payload":"alkaline","pad":"{}"}}}}"#,
                pad
            );
            let mut out = vec![0x81, 126];
            out.extend_from_slice(&(msg.len() as u16).to_be_bytes());
            out.extend_from_slice(msg.as_bytes());
            conn.write_all(&out).expect("send msg");
        });

        let mut ws = WebSocket::connect(&format!("ws://127.0.0.1:{}/devtools/page/TEST", port))
            .expect("connect");
        ws.send_text(r#"{"id":1,"method":"Runtime.enable"}"#)
            .expect("send");
        let got = ws.recv_text().expect("recv");
        let parsed = JsonParser::parse(&got).expect("parse");
        assert_eq!(
            parsed
                .get("params")
                .and_then(|p| p.get("payload"))
                .and_then(Json::as_str),
            Some("alkaline")
        );
        server.join().expect("server thread");
    }

    #[test]
    fn test_http_get_keepalive_content_length() {
        let listener = TcpListener::bind("127.0.0.1:0").expect("bind");
        let port = listener.local_addr().unwrap().port();
        let body = r#"[{"title":"SharedJSContext","webSocketDebuggerUrl":"ws://127.0.0.1:8080/devtools/page/1"}]"#;
        let body_owned = body.to_string();

        let server = thread::spawn(move || {
            let (mut conn, _) = listener.accept().expect("accept");
            let mut req_buf = [0u8; 1024];
            let _ = conn.read(&mut req_buf);
            let resp = format!(
                "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: {}\r\n\r\n{}",
                body_owned.len(),
                body_owned
            );
            conn.write_all(resp.as_bytes()).expect("write");
            // Keep socket open (simulating Chromium DevTools keep-alive) until client closes
            let mut drain = [0u8; 64];
            let _ = conn.read(&mut drain);
        });

        let got = http_get_localhost(port, "/json").expect("http_get_localhost");
        assert_eq!(got, body);
        server.join().expect("server thread");
    }

    #[test]
    fn test_decode_chunked_embedded_terminator_and_overflow() {
        let payload = b"hello 0\r\n\r\n world";
        let encoded = format!("{:x}\r\n{}\r\n0\r\n\r\n", payload.len(), std::str::from_utf8(payload).unwrap());
        assert_eq!(decode_chunked(encoded.as_bytes()), Some(payload.to_vec()));
        // Incomplete chunked stream must return None
        assert_eq!(decode_chunked(b"5\r\nhello\r\n"), None);
        // Overflowing chunk length must return None cleanly
        assert_eq!(decode_chunked(b"ffffffffffffffff\r\nabc\r\n0\r\n\r\n"), None);
    }

    #[test]
    fn test_http_get_rejects_non_200_and_huge_content_length() {
        let listener = TcpListener::bind("127.0.0.1:0").expect("bind");
        let port = listener.local_addr().unwrap().port();
        let server = thread::spawn(move || {
            let (mut conn, _) = listener.accept().expect("accept");
            let mut req_buf = [0u8; 1024];
            let _ = conn.read(&mut req_buf);
            conn.write_all(b"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n")
                .expect("write 404");

            let (mut conn2, _) = listener.accept().expect("accept 2");
            let _ = conn2.read(&mut req_buf);
            conn2
                .write_all(b"HTTP/1.1 200 OK\r\nContent-Length: 18446744073709551615\r\n\r\n")
                .expect("write huge cl");
        });

        assert!(http_get_localhost(port, "/json").is_err());
        assert!(http_get_localhost(port, "/json").is_err());
        server.join().expect("server thread");
    }

    #[test]
    fn test_websocket_ignores_fragmented_binary_before_text() {
        let listener = TcpListener::bind("127.0.0.1:0").expect("bind");
        let port = listener.local_addr().unwrap().port();

        let server = thread::spawn(move || {
            let (mut conn, _) = listener.accept().expect("accept");
            let mut req_buf = [0u8; 4096];
            let n = conn.read(&mut req_buf).expect("read req");
            let req = String::from_utf8_lossy(&req_buf[..n]);
            let key = req
                .lines()
                .find_map(|l| l.strip_prefix("Sec-WebSocket-Key:"))
                .expect("key")
                .trim()
                .to_string();
            let accept = base64_encode(&sha1(format!("{}{}", key, WS_GUID).as_bytes()));
            let resp = format!(
                "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: {}\r\n\r\n",
                accept
            );
            conn.write_all(resp.as_bytes()).expect("write resp");

            // Fragmented binary message (0x02 fin=0, then 0x80 fin=1 continuation)
            conn.write_all(&[0x02, 3, 1, 2, 3]).expect("bin start");
            conn.write_all(&[0x80, 2, 4, 5]).expect("bin cont");
            // Valid text message
            conn.write_all(&[0x81, 2, b'o', b'k']).expect("text");
        });

        let mut ws = WebSocket::connect(&format!("ws://127.0.0.1:{}/devtools/page/TEST", port))
            .expect("connect");
        assert_eq!(ws.recv_text().expect("recv"), "ok");
        server.join().expect("server thread");
    }
}
