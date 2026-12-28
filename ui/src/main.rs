//! frame-rechargeables-ui - Standalone Steam Frame System Settings UI injector.
//!
//! Zero external crates (Rust std only). Embeds `../inject.js` directly into the
//! binary via `include_str!`. Connects to Steam's built-in local CEF debug port
//! (127.0.0.1:8080, enabled by default in Steam Frame's RUNSTEAM.sh), injects a
//! native "Battery Chemistry" (Alkaline / Ni-MH) dropdown into Settings ->
//! Controller -> Steam Frame Controllers, and persists changes atomically to
//! `~/.config/frame-rechargeables/chemistry`.

use std::cmp::Ordering as CmpOrdering;
use std::env;
use std::fs;
use std::io::{self, Read, Write};
use std::net::{IpAddr, SocketAddr, TcpStream};
use std::path::{Path, PathBuf};
use std::process::Command;
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::{Arc, Mutex};
use std::thread;
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

const INJECT_JS_TEMPLATE: &str = include_str!("../inject.js");
const BINDING_NAME: &str = "__frameRechargeablesSetChemistry";
const BINDING_APPLY_UPDATE: &str = "__frameRechargeablesApplyUpdate";
const BINDING_NOTIF_DISPATCHED: &str = "__frameRechargeablesNotifDispatched";
const BINDING_MIGRATION_PROMPTED: &str = "__frameRechargeablesMigrationPrompted";
const BINDING_LAUNCH_MIGRATION: &str = "__frameRechargeablesLaunchMigration";
const DEFAULT_REPO: &str = "kekkodance/frame-rechargeables";
const UPDATER_UNIT: &str = "frame-rechargeables-updater.service";
const CDP_HOST: &str = "127.0.0.1";
const STEAM_UI_ORIGIN: &str = "https://steamloopback.host";
const WS_GUID: &str = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
const UPDATE_INITIAL_DELAY: Duration = Duration::from_secs(15);
const UPDATE_RETRY_DELAY: Duration = Duration::from_secs(60);
const UPDATE_RETRY_MAX_DELAY: Duration = Duration::from_secs(3600);
const UPDATE_CHECK_INTERVAL: Duration = Duration::from_secs(24 * 3600);
const UPDATE_SLEEP_GRANULARITY: Duration = Duration::from_secs(15 * 60);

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

fn notified_version_file() -> PathBuf {
    config_dir().join("notified_version")
}

fn migration_prompted_file() -> PathBuf {
    config_dir().join("migration_prompted")
}

fn is_migration_prompted() -> bool {
    migration_prompted_file().exists()
}

fn write_migration_prompted() -> io::Result<()> {
    write_atomic_file(&migration_prompted_file(), ".migration_prompted.tmp", "1\n")
}

fn migrate_script_path() -> PathBuf {
    if let Ok(home) = env::var("HOME") {
        if !home.is_empty() {
            return PathBuf::from(home)
                .join(".local/share/frame-rechargeables/migrate-to-cornice.sh");
        }
    }
    PathBuf::from("/tmp/migrate-to-cornice.sh")
}

fn launch_migration_konsole() -> Result<(), String> {
    let script = migrate_script_path();
    if !script.is_file() {
        return Err("Migration script is missing.".into());
    }
    let display = env::var("DISPLAY").unwrap_or_else(|_| ":0".to_string());
    let status = Command::new("systemd-run")
        .args([
            "--user",
            "--collect",
            "--no-block",
            "--unit=frame-rechargeables-migrate.service",
            &format!("--setenv=DISPLAY={display}"),
            "/usr/bin/konsole",
            "--separate",
            "-e",
            "/bin/sh",
        ])
        .arg(&script)
        .status()
        .map_err(|e| format!("Could not launch Konsole: {e}"))?;
    if !status.success() {
        return Err(format!("Konsole launch exited with {status}"));
    }
    Ok(())
}

fn is_valid_repo(s: &str) -> bool {
    let Some((owner, name)) = s.split_once('/') else {
        return false;
    };
    if owner.is_empty() || name.is_empty() || name.contains('/') {
        return false;
    }
    let ok_part = |p: &str| {
        !p.contains("..")
            && p != "."
            && p.bytes()
                .all(|b| b.is_ascii_alphanumeric() || matches!(b, b'-' | b'_' | b'.'))
    };
    ok_part(owner) && ok_part(name)
}

fn update_repo() -> String {
    env::var("FRAME_RECHARGEABLES_REPO")
        .ok()
        .filter(|s| is_valid_repo(s))
        .or_else(|| {
            let repo = fs::read_to_string(config_dir().join("release-repo")).ok()?;
            is_valid_repo(repo.trim()).then(|| repo.trim().to_owned())
        })
        .unwrap_or_else(|| DEFAULT_REPO.to_string())
        .to_ascii_lowercase()
}

fn write_atomic_file(dst: &Path, tmp_name: &str, contents: &str) -> io::Result<()> {
    let dir = dst
        .parent()
        .ok_or_else(|| io::Error::new(io::ErrorKind::InvalidInput, "missing parent dir"))?;
    fs::create_dir_all(dir)?;
    let suffix = random_hex_16().map_err(io::Error::other)?;
    let tmp = dir.join(format!("{tmp_name}.{suffix}"));
    let mut f = fs::OpenOptions::new().write(true).create_new(true).open(&tmp)?;
    let result = (|| {
        f.write_all(contents.as_bytes())?;
        f.sync_all()?;
        drop(f);
        fs::rename(&tmp, dst)
    })();
    if result.is_err() {
        let _ = fs::remove_file(&tmp);
    }
    result
}

fn read_notified_version() -> Option<String> {
    fs::read_to_string(notified_version_file())
        .ok()
        .map(|s| s.trim().to_string())
        .filter(|s| !s.is_empty())
}

fn write_notified_version(tag: &str) -> io::Result<()> {
    write_atomic_file(
        &notified_version_file(),
        ".notified_version.tmp",
        &format!("{}\n", tag),
    )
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
    let dst = config_file();
    write_atomic_file(&dst, ".chemistry.tmp", &format!("{}\n", clean))?;
    log(&format!("Saved chemistry={} to {}", clean, dst.display()));
    Ok(Some(clean))
}

fn build_inject_script() -> String {
    let digest = sha1(INJECT_JS_TEMPLATE.as_bytes());
    let mut hash_hex = String::with_capacity(16);
    for b in &digest[..8] {
        use std::fmt::Write as _;
        let _ = write!(&mut hash_hex, "{:02x}", b);
    }
    let script_id = format!("{}-{}", env!("CARGO_PKG_VERSION"), hash_hex);
    INJECT_JS_TEMPLATE
        .replace("__INITIAL_CHEMISTRY__", read_chemistry())
        .replace("__SCRIPT_ID__", &script_id)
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
const WS_HEARTBEAT_INTERVAL: Duration = Duration::from_secs(60);
const WS_POLL_IDLE_INTERVAL: Duration = Duration::from_secs(5);
const WS_POLL_UPDATING_INTERVAL: Duration = Duration::from_secs(2);

#[derive(Debug, PartialEq)]
enum Json {
    Other,
    Uint(u64),
    Bool(bool),
    Str(String),
    Arr(Vec<Json>),
    Obj(Vec<(String, Json)>),
}

impl Json {
    fn as_bool(&self) -> Option<bool> {
        match self {
            Json::Bool(b) => Some(*b),
            _ => None,
        }
    }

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

    fn as_u64(&self) -> Option<u64> {
        match self {
            Json::Uint(n) => Some(*n),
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
            b't' => self.consume_literal(b"true").map(|_| Json::Bool(true)),
            b'f' => self.consume_literal(b"false").map(|_| Json::Bool(false)),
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
        let text = std::str::from_utf8(self.bytes.get(start..self.pos)?).ok()?;
        Some(text.parse().map(Json::Uint).unwrap_or(Json::Other))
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
                if (hdr_end as u64).saturating_add(cl as u64) > MAX_HTTP_RESPONSE_LEN {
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
    if path.bytes().any(|b| b <= 0x20 || b == 0x7F) {
        return None;
    }
    let (host, port) = if let Some(after_bracket) = host_port.strip_prefix('[') {
        let end_bracket = after_bracket.find(']')?;
        let host = after_bracket[..end_bracket].to_string();
        let tail = &after_bracket[end_bracket + 1..];
        let port = if tail.is_empty() {
            80
        } else {
            tail.strip_prefix(':')?.parse().ok()?
        };
        (host, port)
    } else {
        match host_port.rfind(':') {
            Some(idx) => (host_port[..idx].to_string(), host_port[idx + 1..].parse().ok()?),
            None => (host_port.to_string(), 80),
        }
    };
    Some((host, port, path.to_string()))
}

struct WebSocket {
    stream: TcpStream,
    buf: Vec<u8>,
    awaiting_pong: bool,
    last_rx: Instant,
    last_ping: Instant,
    read_timeout: Duration,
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
        let host_hdr = if host.contains(':') {
            format!("[{}]", host)
        } else {
            host.clone()
        };
        let req = format!(
            "GET {} HTTP/1.1\r\n\
             Host: {}:{}\r\n\
             Upgrade: websocket\r\n\
             Connection: Upgrade\r\n\
             Sec-WebSocket-Key: {}\r\n\
             Sec-WebSocket-Version: 13\r\n\r\n",
            path, host_hdr, port, key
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
        if status_line.split_whitespace().nth(1) != Some("101") {
            return Err(io::Error::new(
                io::ErrorKind::ConnectionRefused,
                format!("WS handshake rejected: {}", status_line),
            ));
        }

        let expected = base64_encode(&sha1(format!("{}{}", key, WS_GUID).as_bytes()));
        let accept_ok = hdr_str.lines().skip(1).any(|line| {
            line.split_once(':').is_some_and(|(k, v)| {
                k.trim().eq_ignore_ascii_case("sec-websocket-accept") && v.trim() == expected
            })
        });
        if !accept_ok {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                "invalid Sec-WebSocket-Accept",
            ));
        }

        let leftover = resp[hdr_end..].to_vec();
        stream.set_read_timeout(Some(WS_POLL_IDLE_INTERVAL))?;
        stream.set_write_timeout(Some(Duration::from_secs(10)))?;
        let now = Instant::now();
        Ok(Self {
            stream,
            buf: leftover,
            awaiting_pong: false,
            last_rx: now,
            last_ping: now,
            read_timeout: WS_POLL_IDLE_INTERVAL,
        })
    }

    fn set_poll_interval(&mut self, dur: Duration) -> io::Result<()> {
        if self.read_timeout != dur {
            self.stream.set_read_timeout(Some(dur))?;
            self.read_timeout = dur;
        }
        Ok(())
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

fn is_steam_ui_url(url: &str) -> bool {
    url == STEAM_UI_ORIGIN || url.strip_prefix(STEAM_UI_ORIGIN).is_some_and(|path| path.starts_with('/'))
}

fn select_steam_target(body: &str, port: u16) -> Option<String> {
    let json = JsonParser::parse(body)?;
    let items = json.as_arr()?;
    let mut matches = items.iter().filter_map(|item| {
        if item.get("title")?.as_str()? != "SharedJSContext" || item.get("type")?.as_str()? != "page"
            || !is_steam_ui_url(item.get("url")?.as_str()?) {
            return None;
        }
        let url = item.get("webSocketDebuggerUrl")?.as_str()?;
        let (host, target_port, path) = parse_ws_url(url)?;
        (target_port == port && matches!(host.as_str(), "127.0.0.1" | "localhost" | "::1") &&
            path.strip_prefix("/devtools/page/").is_some_and(|id| !id.is_empty()))
            .then_some(url)
    });
    let target = matches.next()?;
    matches.next().is_none().then(|| target.to_owned())
}

fn find_shared_js_target(port: u16) -> Option<String> {
    let body = http_get_localhost(port, "/json").ok()?;
    select_steam_target(&body, port)
}

fn cdp_send(
    ws: &mut WebSocket,
    next_id: &mut u64,
    method: &str,
    params_json: Option<&str>,
) -> io::Result<u64> {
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
    ws.send_text(&msg)?;
    Ok(id)
}

fn evaluate(ws: &mut WebSocket, next_id: &mut u64, context: u64, expression: &str) -> io::Result<u64> {
    cdp_send(
        ws,
        next_id,
        "Runtime.evaluate",
        Some(&format!(
            "{{\"contextId\":{},\"expression\":{},\"returnByValue\":true}}",
            context,
            json_escape_str(expression)
        )),
    )
}

fn push_chemistry_to_host(ws: &mut WebSocket, next_id: &mut u64, context: u64, chem: &str) -> io::Result<()> {
    let expr = format!(
        "window.__frameRechargeablesUpdateFromHost && window.__frameRechargeablesUpdateFromHost({});",
        json_escape_str(chem)
    );
    evaluate(ws, next_id, context, &expr).map(|_| ())
}

/* ---- SemVer & background update checker / verified updater ---- */

#[derive(Debug, Clone, PartialEq, Eq)]
enum PreIdent {
    Num(u64),
    Str(String),
}

impl Ord for PreIdent {
    fn cmp(&self, other: &Self) -> CmpOrdering {
        match (self, other) {
            (PreIdent::Num(a), PreIdent::Num(b)) => a.cmp(b),
            (PreIdent::Num(_), PreIdent::Str(_)) => CmpOrdering::Less,
            (PreIdent::Str(_), PreIdent::Num(_)) => CmpOrdering::Greater,
            (PreIdent::Str(a), PreIdent::Str(b)) => a.cmp(b),
        }
    }
}

impl PartialOrd for PreIdent {
    fn partial_cmp(&self, other: &Self) -> Option<CmpOrdering> {
        Some(self.cmp(other))
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
struct SemVer {
    major: u64,
    minor: u64,
    patch: u64,
    pre: Vec<PreIdent>,
}

impl SemVer {
    fn parse(raw: &str) -> Option<Self> {
        let s = raw.trim();
        let s = s.strip_prefix('v').or_else(|| s.strip_prefix('V')).unwrap_or(s);
        let no_build = s.split_once('+').map(|(a, _)| a).unwrap_or(s);
        let (core, pre_opt) = match no_build.split_once('-') {
            Some((c, p)) => (c, Some(p)),
            None => (no_build, None),
        };
        let mut parts = core.split('.');
        let major = parts.next()?.parse::<u64>().ok()?;
        let minor = parts.next()?.parse::<u64>().ok()?;
        let patch = parts.next()?.parse::<u64>().ok()?;
        if parts.next().is_some() {
            return None;
        }
        let mut pre = Vec::new();
        if let Some(pre_str) = pre_opt {
            if pre_str.is_empty() {
                return None;
            }
            for id in pre_str.split('.') {
                if id.is_empty() {
                    return None;
                }
                if id.bytes().all(|b| b.is_ascii_digit()) {
                    pre.push(PreIdent::Num(id.parse::<u64>().ok()?));
                } else {
                    pre.push(PreIdent::Str(id.to_string()));
                }
            }
        }
        Some(Self {
            major,
            minor,
            patch,
            pre,
        })
    }

    fn is_prerelease(&self) -> bool {
        !self.pre.is_empty()
    }
}

impl Ord for SemVer {
    fn cmp(&self, other: &Self) -> CmpOrdering {
        (self.major, self.minor, self.patch)
            .cmp(&(other.major, other.minor, other.patch))
            .then_with(|| match (self.pre.is_empty(), other.pre.is_empty()) {
                (true, true) => CmpOrdering::Equal,
                (true, false) => CmpOrdering::Greater,
                (false, true) => CmpOrdering::Less,
                (false, false) => self.pre.cmp(&other.pre),
            })
    }
}

impl PartialOrd for SemVer {
    fn partial_cmp(&self, other: &Self) -> Option<CmpOrdering> {
        Some(self.cmp(other))
    }
}

fn is_valid_release_tag(tag: &str) -> bool {
    tag.starts_with('v')
        && tag.len() >= 2
        && tag.len() <= 64
        && tag
            .bytes()
            .all(|b| b.is_ascii_alphanumeric() || matches!(b, b'.' | b'-' | b'_'))
        && SemVer::parse(tag).is_some()
}

#[derive(Debug, Clone, PartialEq, Eq)]
struct AvailableUpdate {
    tag: String,
    is_prerelease: bool,
    force_notify: bool,
}

struct SharedUpdateState {
    available: Mutex<Option<AvailableUpdate>>,
    legacy_reload_requested: AtomicBool,
}

impl SharedUpdateState {
    fn new() -> Self {
        Self {
            available: Mutex::new(None),
            legacy_reload_requested: AtomicBool::new(false),
        }
    }

    fn available(&self) -> Option<AvailableUpdate> {
        self.available.lock().ok().and_then(|g| g.clone())
    }
}

fn select_best_release_from_json(
    json_body: &str,
    current: &SemVer,
    include_prereleases: bool,
) -> Option<AvailableUpdate> {
    let parsed = JsonParser::parse(json_body)?;
    let items = parsed.as_arr()?;
    let mut best: Option<(SemVer, AvailableUpdate)> = None;
    for item in items {
        if item.get("draft").and_then(Json::as_bool) == Some(true) {
            continue;
        }
        let Some(tag) = item.get("tag_name").and_then(Json::as_str) else {
            continue;
        };
        if !is_valid_release_tag(tag) {
            continue;
        }
        let Some(ver) = SemVer::parse(tag) else {
            continue;
        };
        let is_pre = item
            .get("prerelease")
            .and_then(Json::as_bool)
            .unwrap_or_else(|| ver.is_prerelease())
            || ver.is_prerelease();
        if is_pre && !include_prereleases {
            continue;
        }
        if ver <= *current {
            continue;
        }
        let is_better = match &best {
            Some((best_ver, _)) => ver > *best_ver,
            None => true,
        };
        if is_better {
            best = Some((
                ver,
                AvailableUpdate {
                    tag: tag.to_string(),
                    is_prerelease: is_pre,
                    force_notify: false,
                },
            ));
        }
    }
    best.map(|(_, upd)| upd)
}

fn check_for_update() -> Result<Option<AvailableUpdate>, String> {
    if env::var("FRAME_RECHARGEABLES_NO_UPDATE_CHECK").as_deref() == Ok("1") {
        return Ok(None);
    }
    if let Ok(test_tag) = env::var("FRAME_RECHARGEABLES_TEST_UPDATE") {
        let trimmed = test_tag.trim();
        if is_valid_release_tag(trimmed) {
            let is_pre = SemVer::parse(trimmed)
                .map(|v| v.is_prerelease())
                .unwrap_or(false);
            return Ok(Some(AvailableUpdate {
                tag: trimmed.to_string(),
                is_prerelease: is_pre,
                force_notify: true,
            }));
        }
    }

    let current = SemVer::parse(env!("CARGO_PKG_VERSION"))
        .ok_or_else(|| "invalid package version".to_string())?;
    let include_prereleases = current.is_prerelease();
    let repo = update_repo();

    if include_prereleases {
        let url = format!("https://api.github.com/repos/{}/releases?per_page=15", repo);
        let out = Command::new("curl")
            .args([
                "-fsSL",
                "--proto",
                "=https",
                "--tlsv1.2",
                "--connect-timeout",
                "10",
                "--max-time",
                "20",
                "-H",
                "Accept: application/vnd.github+json",
                "-H",
                "User-Agent: frame-rechargeables-ui",
                &url,
            ])
            .output()
            .map_err(|e| format!("failed to run curl: {}", e))?;
        if !out.status.success() {
            return Err(format!("GitHub releases API query failed ({})", out.status));
        }
        let body = String::from_utf8_lossy(&out.stdout);
        Ok(select_best_release_from_json(&body, &current, true))
    } else {
        let url = format!("https://github.com/{}/releases/latest", repo);
        let out = Command::new("curl")
            .args([
                "-fsSLI",
                "--proto",
                "=https",
                "--tlsv1.2",
                "--connect-timeout",
                "10",
                "--max-time",
                "20",
                "-o",
                "/dev/null",
                "-w",
                "%{url_effective}",
                &url,
            ])
            .output()
            .map_err(|e| format!("failed to run curl: {}", e))?;
        if !out.status.success() {
            return Err(format!("GitHub latest release check failed ({})", out.status));
        }
        let eff = String::from_utf8_lossy(&out.stdout);
        let eff_trimmed = eff.trim();
        let expected_prefix = format!("https://github.com/{}/releases/tag/", repo);
        if !eff_trimmed
            .to_ascii_lowercase()
            .starts_with(&expected_prefix.to_ascii_lowercase())
        {
            return Ok(None);
        }
        let tag = &eff_trimmed[expected_prefix.len()..];
        if !is_valid_release_tag(tag) {
            return Ok(None);
        }
        let Some(ver) = SemVer::parse(tag) else {
            return Ok(None);
        };
        if !ver.is_prerelease() && ver > current {
            Ok(Some(AvailableUpdate {
                tag: tag.to_string(),
                is_prerelease: false,
                force_notify: false,
            }))
        } else {
            Ok(None)
        }
    }
}

fn sleep_wall_clock(target: Duration) {
    let wall_start = SystemTime::now();
    let mono_start = Instant::now();
    loop {
        let wall_elapsed = SystemTime::now()
            .duration_since(wall_start)
            .unwrap_or(Duration::ZERO);
        let mono_elapsed = mono_start.elapsed();
        let elapsed = wall_elapsed.max(mono_elapsed);
        if elapsed >= target {
            break;
        }
        let remaining = target - elapsed;
        thread::sleep(remaining.min(UPDATE_SLEEP_GRANULARITY));
    }
}

fn spawn_update_checker(state: Arc<SharedUpdateState>) {
    if env::var("FRAME_RECHARGEABLES_NO_UPDATE_CHECK").as_deref() == Ok("1") {
        return;
    }
    thread::spawn(move || {
        let is_test = env::var("FRAME_RECHARGEABLES_TEST_UPDATE")
            .map(|s| !s.trim().is_empty())
            .unwrap_or(false);
        if !is_test {
            thread::sleep(UPDATE_INITIAL_DELAY);
        }
        let mut retry_delay = UPDATE_RETRY_DELAY;
        loop {
            match check_for_update() {
                Ok(Some(upd)) => {
                    log(&format!(
                        "Update available: {} (current v{}, prerelease={})",
                        upd.tag,
                        env!("CARGO_PKG_VERSION"),
                        upd.is_prerelease
                    ));
                    if let Ok(mut guard) = state.available.lock() {
                        *guard = Some(upd);
                    }
                    retry_delay = UPDATE_RETRY_DELAY;
                    sleep_wall_clock(UPDATE_CHECK_INTERVAL);
                }
                Ok(None) => {
                    if let Ok(mut guard) = state.available.lock() {
                        *guard = None;
                    }
                    retry_delay = UPDATE_RETRY_DELAY;
                    sleep_wall_clock(UPDATE_CHECK_INTERVAL);
                }
                Err(e) => {
                    log(&format!(
                        "Update check failed (retrying in {}s): {}",
                        retry_delay.as_secs(),
                        e
                    ));
                    sleep_wall_clock(retry_delay);
                    retry_delay = (retry_delay * 2).min(UPDATE_RETRY_MAX_DELAY);
                }
            }
        }
    });
}

fn random_hex_16() -> Result<String, String> {
    let mut bytes = [0u8; 16];
    #[cfg(unix)]
    {
        let mut f = fs::File::open("/dev/urandom")
            .map_err(|e| format!("failed to open /dev/urandom: {}", e))?;
        f.read_exact(&mut bytes)
            .map_err(|e| format!("failed to read /dev/urandom: {}", e))?;
    }
    #[cfg(not(unix))]
    {
        let nonce = next_nonce_bytes();
        bytes.copy_from_slice(&nonce[..16]);
    }
    let mut hex = String::with_capacity(32);
    for b in bytes {
        use std::fmt::Write as _;
        let _ = write!(&mut hex, "{:02x}", b);
    }
    Ok(hex)
}

fn create_secure_temp_dir(base: &Path, prefix: &str) -> Result<PathBuf, String> {
    let builder = {
        #[cfg(unix)]
        {
            use std::os::unix::fs::DirBuilderExt;
            let mut b = fs::DirBuilder::new();
            b.mode(0o700);
            b
        }
        #[cfg(not(unix))]
        {
            fs::DirBuilder::new()
        }
    };
    for _ in 0..16 {
        let suffix = random_hex_16()?;
        let candidate = base.join(format!("{}-{}", prefix, suffix));
        match builder.create(&candidate) {
            Ok(()) => return Ok(candidate),
            Err(e) if e.kind() == io::ErrorKind::AlreadyExists => continue,
            Err(e) => return Err(format!("failed to create temp dir: {}", e)),
        }
    }
    Err("failed to create unique temp dir after retries".to_string())
}

fn find_sha256sum_line<'a>(sums_text: &'a str, filename: &str) -> Option<&'a str> {
    let mut matching = sums_text.lines().filter(|line| {
        let bytes = line.as_bytes();
        bytes.len() > 66 && bytes[..64].iter().all(|b| b.is_ascii_hexdigit())
            && bytes[64] == b' ' && matches!(bytes[65], b' ' | b'*') && &line[66..] == filename
    });
    let line = matching.next()?;
    matching.next().is_none().then_some(line)
}

fn extract_installer_error(err_log_path: &Path, status: std::process::ExitStatus) -> String {
    if let Ok(text) = fs::read_to_string(err_log_path) {
        if let Some(last_line) = text.lines().rev().find(|l| !l.trim().is_empty()) {
            let trimmed = last_line.trim();
            let cleaned = trimmed
                .strip_prefix("[frame-rechargeables] ERROR:")
                .or_else(|| trimmed.strip_prefix("[frame-rechargeables]"))
                .unwrap_or(trimmed)
                .trim();
            if !cleaned.is_empty() {
                return cleaned.to_string();
            }
        }
    }
    format!("Update installer failed ({}).", status)
}

#[derive(Clone, Debug, PartialEq, Eq)]
struct UpdateStatus {
    phase: String,
    tag: String,
    message: String,
}

impl UpdateStatus {
    fn new(phase: &str, tag: &str, message: &str) -> Self {
        Self {
            phase: phase.into(),
            tag: tag.into(),
            message: message.into(),
        }
    }

    fn path() -> PathBuf {
        config_dir().join("update-status")
    }

    fn read() -> Option<Self> {
        let text = fs::read_to_string(Self::path()).ok()?;
        Self::parse(&text)
    }

    fn parse(text: &str) -> Option<Self> {
        let mut lines = text.splitn(3, '\n');
        let phase = lines.next()?;
        let tag = lines.next()?;
        if !matches!(phase, "updating" | "installing" | "complete" | "error")
            || !is_valid_release_tag(tag)
        {
            return None;
        }
        Some(Self::new(phase, tag, lines.next().unwrap_or_default()))
    }

    fn write(&self) -> io::Result<()> {
        write_atomic_file(
            &Self::path(),
            ".update-status",
            &format!("{}\n{}\n{}", self.phase, self.tag, self.message),
        )
    }

    fn active(&self) -> bool {
        matches!(self.phase.as_str(), "updating" | "installing")
    }
}

fn report_update(phase: &str, tag: &str, message: &str) -> Result<(), String> {
    UpdateStatus::new(phase, tag, message)
        .write()
        .map_err(|e| format!("Could not save update status: {e}"))
}

fn updater_is_running() -> Option<bool> {
    let output = Command::new("systemctl")
        .args(["--user", "show", "-p", "ActiveState", "--value", UPDATER_UNIT])
        .output()
        .ok()?;
    match String::from_utf8_lossy(&output.stdout).trim() {
        "activating" | "active" | "reloading" | "deactivating" => Some(true),
        "inactive" | "failed" => Some(false),
        _ => None,
    }
}

fn current_update_status() -> Option<UpdateStatus> {
    let status = UpdateStatus::read()?;
    let old_enough = fs::metadata(UpdateStatus::path())
        .and_then(|m| m.modified())
        .ok()
        .and_then(|mtime| mtime.elapsed().ok())
        .is_some_and(|age| age >= Duration::from_secs(5));
    if status.active() && old_enough && updater_is_running() == Some(false)
        && UpdateStatus::read().as_ref() == Some(&status)
    {
        let interrupted = UpdateStatus::new(
            "error",
            &status.tag,
            "The updater stopped before recording a result. Try again.",
        );
        let _ = interrupted.write();
        return Some(interrupted);
    }
    Some(status)
}

fn operation_lock_path() -> io::Result<PathBuf> {
    let home = env::var_os("HOME")
        .filter(|p| !p.is_empty())
        .ok_or_else(|| io::Error::other("HOME is unset"))?;
    Ok(PathBuf::from(home).join(".local/state/frame-rechargeables/operation.lock"))
}

fn launch_update(tag: &str) -> Result<(), String> {
    if updater_is_running() == Some(true) {
        return Err("An update is already in progress.".into());
    }
    let lock = operation_lock_path().map_err(|e| e.to_string())?;
    let binary = env::current_exe().map_err(|e| e.to_string())?;
    report_update("updating", tag, "")?;
    let mut cmd = Command::new("systemd-run");
    cmd.args([
        "--user",
        "--collect",
        "--expand-environment=no",
        &format!("--unit={UPDATER_UNIT}"),
        "--property=Type=exec",
        "--property=RuntimeMaxSec=12min",
        "--property=RuntimeDirectory=frame-rechargeables-updater",
        "--property=RuntimeDirectoryMode=0700",
        &format!("--setenv=FRAME_RECHARGEABLES_REPO={}", update_repo()),
    ]);
    if let Some(xdg) = env::var_os("XDG_CONFIG_HOME") {
        let mut setting = std::ffi::OsString::from("--setenv=XDG_CONFIG_HOME=");
        setting.push(xdg);
        cmd.arg(setting);
    }
    let result = cmd
        .args([
            "/bin/sh",
            "-ec",
            "exec 9>>\"$1\"\nflock -n 9\nexec \"$2\" --update-worker \"$3\"",
            "_",
        ])
        .arg(&lock)
        .arg(&binary)
        .arg(tag)
        .output();
    let failure = match result {
        Ok(output) if output.status.success() => return Ok(()),
        Ok(output) => format!(
            "Could not start the updater: {}",
            String::from_utf8_lossy(&output.stderr).trim()
        ),
        Err(e) => format!("Could not start the updater: {e}"),
    };
    report_update("error", tag, &failure)?;
    Err(failure)
}

fn run_verified_update(tag: &str, tmp_dir: &Path) -> Result<(), String> {
    let repo = update_repo();
    let base = format!("https://github.com/{repo}/releases/download/{tag}");
    let sums_path = tmp_dir.join("SHA256SUMS.txt");
    let signature = tmp_dir.join("SHA256SUMS.txt.sig");
    let install_path = tmp_dir.join("install.sh");
    let err_log_path = tmp_dir.join("install.err");
    let public_key = config_dir().join("release-signing.pub");
    let key = fs::read_to_string(&public_key)
        .map_err(|_| "No trusted release key is installed.".to_string())?;
    let key = key.trim();
    if key.lines().count() != 1 || !key.starts_with("ssh-ed25519 ") {
        return Err("The trusted release public key is invalid.".into());
    }
    let signers = tmp_dir.join("allowed_signers");
    fs::write(&signers, format!("frame-rechargeables {key}\n")).map_err(|e| e.to_string())?;

    for (name, dst) in [
        ("SHA256SUMS.txt", &sums_path),
        ("SHA256SUMS.txt.sig", &signature),
        ("install.sh", &install_path),
    ] {
        let url = format!("{base}/{name}");
        let status = Command::new("curl")
            .args([
                "-fsSL",
                "--proto",
                "=https",
                "--tlsv1.2",
                "--connect-timeout",
                "15",
                "--max-time",
                "60",
                &url,
                "-o",
            ])
            .arg(dst)
            .status()
            .map_err(|e| format!("failed to run curl for {name}: {e}"))?;
        if !status.success() {
            return Err(format!("failed to download {name} for {tag}"));
        }
    }

    let manifest = fs::File::open(&sums_path).map_err(|e| e.to_string())?;
    let verified = Command::new("ssh-keygen")
        .args([
            "-Y", "verify", "-I", "frame-rechargeables",
            "-n", "frame-rechargeables-release", "-f",
        ])
        .arg(&signers)
        .arg("-s")
        .arg(&signature)
        .stdin(manifest)
        .status()
        .map_err(|e| format!("Could not verify the release signature: {e}"))?;
    if !verified.success() {
        return Err("Release signature verification failed.".into());
    }
    let sums_text = fs::read_to_string(&sums_path).map_err(|e| e.to_string())?;
    let release_header = format!("# frame-rechargeables {repo} {tag}");
    if sums_text.lines().next() != Some(release_header.as_str()) {
        return Err("The signed manifest identifies a different repository or version.".into());
    }
    let sum_line = find_sha256sum_line(&sums_text, "install.sh")
        .ok_or_else(|| format!("SHA256SUMS.txt for {tag} needs exactly one install.sh entry."))?;
    fs::write(tmp_dir.join("verify.sha256"), format!("{sum_line}\n")).map_err(|e| e.to_string())?;

    let verify_status = Command::new("sha256sum")
        .args(["-c", "verify.sha256"])
        .current_dir(tmp_dir)
        .status()
        .map_err(|e| format!("failed to run sha256sum: {e}"))?;
    if !verify_status.success() {
        return Err("SHA-256 verification failed for install.sh".to_string());
    }
    report_update("installing", tag, "")?;

    let err_log = fs::File::create(&err_log_path).map_err(|e| e.to_string())?;
    let status = Command::new("/bin/sh")
        .arg(&install_path)
        .stderr(err_log)
        .env("FRAME_RECHARGEABLES_REPO", &repo)
        .env("FRAME_RECHARGEABLES_VERSION", tag)
        .env("FRAME_RECHARGEABLES_RELEASE_KEY", &public_key)
        .env("FRAME_RECHARGEABLES_AUTO_RESTART", "1")
        .env("FRAME_RECHARGEABLES_NO_RESTART", "0")
        .env("NO_COLOR", "1")
        .status()
        .map_err(|e| format!("Could not run the installer: {e}"))?;
    if !status.success() {
        return Err(extract_installer_error(&err_log_path, status));
    }
    Ok(())
}

#[cfg(unix)]
fn inherited_operation_lock() -> io::Result<bool> {
    use std::os::unix::fs::MetadataExt;
    let lock = fs::metadata(operation_lock_path()?)?;
    let fd = fs::metadata("/proc/self/fd/9")?;
    Ok(lock.dev() == fd.dev() && lock.ino() == fd.ino()
        && Command::new("flock").args(["-n", "9"]).status()?.success())
}

#[cfg(not(unix))]
fn inherited_operation_lock() -> io::Result<bool> {
    Ok(false)
}

fn update_worker(tag: &str) -> Result<(), String> {
    if !is_valid_release_tag(tag) || !inherited_operation_lock().unwrap_or(false) {
        return Err("The updater needs a valid release tag and the shared operation lock.".into());
    }
    let runtime = env::var_os("RUNTIME_DIRECTORY")
        .map(PathBuf::from)
        .unwrap_or_else(env::temp_dir);
    let result = create_secure_temp_dir(&runtime, "release").and_then(|dir| {
        let result = run_verified_update(tag, &dir);
        if let Err(e) = fs::remove_dir_all(&dir) {
            log(&format!("Failed to remove {}: {e}", dir.display()));
        }
        result
    });
    match result {
        Ok(()) => report_update("complete", tag, ""),
        Err(e) => {
            report_update("error", tag, &e)?;
            Err(e)
        }
    }
}

#[derive(Debug)]
struct UpdateOffer {
    release: AvailableUpdate,
    token: String,
    used: bool,
    notified: bool,
}

fn push_update_offer(
    ws: &mut WebSocket,
    next_id: &mut u64,
    context: u64,
    offer: Option<&UpdateOffer>,
) -> io::Result<()> {
    let args = offer.map_or_else(|| "null".to_owned(), |offer| format!(
        "{}, {}, {}, {}, {}",
        json_escape_str(&offer.release.tag),
        json_escape_str(env!("CARGO_PKG_VERSION")),
        offer.release.is_prerelease,
        json_escape_str(&offer.token),
        !offer.notified,
    ));
    let expr = format!("window.__frameRechargeablesNotifyUpdate?.({args});");
    evaluate(ws, next_id, context, &expr).map(|_| ())
}

fn push_update_status(
    ws: &mut WebSocket,
    next_id: &mut u64,
    context: u64,
    status: Option<&UpdateStatus>,
) -> io::Result<()> {
    let args = status.map_or_else(|| "null".to_owned(), |status| format!(
        "{}, {}, {}", json_escape_str(&status.phase), json_escape_str(&status.tag), json_escape_str(&status.message)
    ));
    let expr = format!("window.__frameRechargeablesOnUpdateStatus?.({args});");
    evaluate(ws, next_id, context, &expr).map(|_| ())
}

fn push_migration_state(
    ws: &mut WebSocket,
    next_id: &mut u64,
    context: u64,
    available: bool,
    prompted: bool,
) -> io::Result<()> {
    let expr = format!(
        "window.__frameRechargeablesSetMigration?.({}, {});",
        available, prompted
    );
    evaluate(ws, next_id, context, &expr).map(|_| ())
}

struct SteamContext {
    id: u64,
    first_binding_request: u64,
    injection_request: u64,
    ready: bool,
    refresh: bool,
    chemistry: &'static str,
    offer: Option<UpdateOffer>,
    status: Option<UpdateStatus>,
    migration_available: bool,
    migration_prompted: bool,
}

impl SteamContext {
    fn inject(ws: &mut WebSocket, next_id: &mut u64, id: u64) -> io::Result<Self> {
        let first_binding_request = *next_id;
        for binding in [
            BINDING_NAME,
            BINDING_APPLY_UPDATE,
            BINDING_NOTIF_DISPATCHED,
            BINDING_MIGRATION_PROMPTED,
            BINDING_LAUNCH_MIGRATION,
        ] {
            let params = format!("{{\"name\":{},\"executionContextId\":{id}}}", json_escape_str(binding));
            cdp_send(ws, next_id, "Runtime.addBinding", Some(&params))?;
        }
        let injection_request = evaluate(ws, next_id, id, &build_inject_script())?;
        Ok(Self {
            id, first_binding_request, injection_request, ready: false, refresh: true,
            chemistry: read_chemistry(), offer: None, status: None,
            migration_available: false, migration_prompted: true,
        })
    }

    fn sync(&mut self, ws: &mut WebSocket, next_id: &mut u64, available: Option<AvailableUpdate>) -> io::Result<()> {
        let chemistry = read_chemistry();
        if self.refresh || chemistry != self.chemistry {
            push_chemistry_to_host(ws, next_id, self.id, chemistry)?;
            self.chemistry = chemistry;
        }

        let status = current_update_status();
        let available = available.filter(|release| {
            !status.as_ref().is_some_and(|s| s.tag == release.tag && s.phase == "complete")
        });
        let changed = self.offer.as_ref().map(|offer| &offer.release) != available.as_ref();
        let retry = self.offer.as_ref().is_some_and(|offer| {
            offer.used && status.as_ref().is_some_and(|s| s.tag == offer.release.tag && s.phase == "error")
        });
        if changed || retry {
            self.offer = available.map(|release| -> io::Result<_> {
                let notified = !release.force_notify && read_notified_version().as_deref() == Some(release.tag.as_str());
                let token = random_hex_16().map_err(io::Error::other)?;
                Ok(UpdateOffer { release, token, used: false, notified })
            }).transpose()?;
        }
        if self.refresh || changed || retry {
            push_update_offer(ws, next_id, self.id, self.offer.as_ref())?;
        }
        if self.refresh || status != self.status {
            push_update_status(ws, next_id, self.id, status.as_ref())?;
            self.status = status;
        }
        let migration_available = migrate_script_path().is_file();
        let migration_prompted = is_migration_prompted();
        if self.refresh
            || migration_available != self.migration_available
            || migration_prompted != self.migration_prompted
        {
            push_migration_state(ws, next_id, self.id, migration_available, migration_prompted)?;
            self.migration_available = migration_available;
            self.migration_prompted = migration_prompted;
        }
        self.refresh = false;
        Ok(())
    }

    fn handle_binding(&mut self, ws: &mut WebSocket, next_id: &mut u64, params: &Json, state: &SharedUpdateState) -> io::Result<()> {
        if !self.ready || params.get("executionContextId").and_then(Json::as_u64) != Some(self.id) {
            return Ok(());
        }
        let Some(payload) = params.get("payload").and_then(Json::as_str) else { return Ok(()); };
        match params.get("name").and_then(Json::as_str) {
            Some(BINDING_NAME) => match write_chemistry(payload) {
                Ok(Some(saved)) => self.chemistry = saved,
                Ok(None) => {}
                Err(e) => {
                    log(&format!("Error saving chemistry: {e}"));
                    push_chemistry_to_host(ws, next_id, self.id, read_chemistry())?;
                }
            },
            Some(BINDING_NOTIF_DISPATCHED) => {
                if let Some(offer) = self.offer.as_mut().filter(|o| o.release.tag == payload && !o.notified) {
                    offer.notified = true;
                    if !offer.release.force_notify {
                        if let Err(e) = write_notified_version(payload) { log(&format!("Could not record notification: {e}")); }
                    }
                }
            }
            Some(BINDING_APPLY_UPDATE) => {
                let Some((tag, token)) = payload.split_once(' ') else { return Ok(()); };
                let Some(offer) = self.offer.as_mut().filter(|o| !o.used && o.release.tag == tag && o.token == token)
                    else { return Ok(()); };
                if state.available().as_ref() != Some(&offer.release) { return Ok(()); }
                offer.used = true;
                if let Err(e) = launch_update(tag) {
                    offer.used = false;
                    let error = UpdateStatus::new("error", tag, &e);
                    push_update_status(ws, next_id, self.id, Some(&error))?;
                    log(&e);
                }
                self.refresh = true;
            }
            Some(BINDING_MIGRATION_PROMPTED) => {
                if let Err(e) = write_migration_prompted() {
                    log(&format!("Could not save migration prompt state: {e}"));
                } else {
                    self.migration_prompted = true;
                }
            }
            Some(BINDING_LAUNCH_MIGRATION) => {
                if let Err(e) = launch_migration_konsole() {
                    log(&format!("Fallback Konsole launch failed: {e}"));
                }
            }
            _ => {}
        }
        Ok(())
    }
}

fn main_world_id(params: &Json, root_frame: &str) -> Option<u64> {
    let context = params.get("context")?;
    let aux = context.get("auxData")?;
    if context.get("origin")?.as_str()? == STEAM_UI_ORIGIN
        && aux.get("isDefault")?.as_bool()? && aux.get("frameId")?.as_str()? == root_frame {
        context.get("id")?.as_u64()
    } else {
        None
    }
}

fn run_session(ws_url: &str, state: &SharedUpdateState) -> io::Result<()> {
    log(&format!("Connecting to SharedJSContext: {ws_url}"));
    let mut ws = WebSocket::connect(ws_url)?;
    ws.set_poll_interval(WS_POLL_UPDATING_INTERVAL)?;
    let mut next_id = 1;
    cdp_send(&mut ws, &mut next_id, "Page.enable", None)?;
    let frame_request = cdp_send(&mut ws, &mut next_id, "Page.getFrameTree", None)?;
    let mut root_frame = String::new();
    let mut context: Option<SteamContext> = None;
    let mut last_poll = Instant::now();
    let mut last_ready = Instant::now();
    let mut reload_requested = None;

    loop {
        if let Some(ctx) = context.as_mut() {
            if ctx.ready && (ctx.refresh || last_poll.elapsed() >= WS_POLL_UPDATING_INTERVAL) {
                ctx.sync(&mut ws, &mut next_id, state.available())?;
                last_poll = Instant::now();
            }
        }
        if context.as_ref().is_some_and(|ctx| ctx.ready) {
            last_ready = Instant::now();
        } else if last_ready.elapsed() >= Duration::from_secs(30) {
            return Err(io::Error::new(io::ErrorKind::TimedOut, "SteamUI main context was not ready"));
        }
        let Some(raw) = ws.recv_text_or_tick()? else { continue; };
        let Some(msg) = JsonParser::parse(&raw) else { continue; };
        if let Some(request) = msg.get("id").and_then(Json::as_u64) {
            if request == frame_request {
                root_frame = msg.get("result").and_then(|r| r.get("frameTree"))
                    .and_then(|tree| tree.get("frame")).and_then(|frame| frame.get("id"))
                    .and_then(Json::as_str).filter(|id| !id.is_empty())
                    .ok_or_else(|| io::Error::other("CDP did not identify a main frame"))?.to_owned();
                cdp_send(&mut ws, &mut next_id, "Runtime.enable", None)?;
            } else if Some(request) == reload_requested && msg.get("error").is_some() {
                return Err(io::Error::other("SteamUI could not reload its legacy injection"));
            } else if let Some(ctx) = context.as_mut() {
                if (ctx.first_binding_request..ctx.injection_request).contains(&request) && msg.get("error").is_some() {
                    return Err(io::Error::other("CDP could not bind to the SteamUI main context"));
                }
                if request == ctx.injection_request {
                    match msg.get("result").and_then(|r| r.get("result")).and_then(|r| r.get("value")).and_then(Json::as_str) {
                        Some("ready") => {
                            ctx.ready = true;
                            log("Injected Battery Chemistry UI into the SteamUI main context");
                        }
                        Some("legacy") if !state.legacy_reload_requested.swap(true, Ordering::AcqRel) => {
                            reload_requested = Some(cdp_send(&mut ws, &mut next_id, "Page.reload", None)?);
                        }
                        Some("legacy") => return Err(io::Error::other("Restart Steam to replace its legacy Battery Chemistry UI")),
                        _ => return Err(io::Error::other("SteamUI rejected the Battery Chemistry injection")),
                    }
                }
            }
            continue;
        }

        match msg.get("method").and_then(Json::as_str) {
            Some("Runtime.executionContextCreated") => {
                if let Some(id) = msg.get("params").and_then(|p| main_world_id(p, &root_frame)) {
                    if !root_frame.is_empty() && context.as_ref().is_none_or(|ctx| ctx.id != id) {
                        context = Some(SteamContext::inject(&mut ws, &mut next_id, id)?);
                    }
                }
            }
            Some("Runtime.executionContextsCleared") => context = None,
            Some("Runtime.executionContextDestroyed") => {
                let destroyed = msg.get("params").and_then(|p| p.get("executionContextId")).and_then(Json::as_u64);
                if context.as_ref().is_some_and(|ctx| Some(ctx.id) == destroyed) { context = None; }
            }
            Some("Page.frameNavigated") => {
                if let Some(frame) = msg.get("params").and_then(|p| p.get("frame")).filter(|f| f.get("parentId").is_none()) {
                    if let Some(id) = frame.get("id").and_then(Json::as_str).filter(|id| *id != root_frame) {
                        root_frame = id.to_owned();
                        context = None;
                    }
                }
            }
            Some("Page.loadEventFired") => {
                if let Some(ctx) = context.as_mut() { ctx.refresh = true; }
            }
            Some("Runtime.bindingCalled") => {
                if let (Some(ctx), Some(params)) = (context.as_mut(), msg.get("params")) {
                    ctx.handle_binding(&mut ws, &mut next_id, params, state)?;
                }
            }
            Some("Runtime.consoleAPICalled") => {
                if let Some(args) = msg.get("params").and_then(|p| p.get("args")).and_then(Json::as_arr) {
                    if args.first().and_then(|a| a.get("value")).and_then(Json::as_str) == Some("[frame-rechargeables-ui]") {
                        let parts: Vec<_> = args.iter().skip(1).filter_map(|a| {
                            a.get("value").or_else(|| a.get("description")).and_then(Json::as_str)
                        }).collect();
                        if !parts.is_empty() { log(&format!("[js] {}", parts.join(" "))); }
                    }
                }
            }
            _ => {}
        }
    }
}

fn main() {
    if let [_, mode, tag] = env::args().collect::<Vec<_>>().as_slice() {
        if mode == "--update-worker" {
            if let Err(e) = update_worker(tag) {
                log(&e);
                std::process::exit(1);
            }
            return;
        }
    }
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

    let update_state = Arc::new(SharedUpdateState::new());
    spawn_update_checker(Arc::clone(&update_state));

    loop {
        if let Some(ws_url) = find_shared_js_target(port) {
            if let Err(e) = run_session(&ws_url, &update_state) {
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
        let script = build_inject_script();
        assert!(!script.contains("__INITIAL_CHEMISTRY__"));
        assert!(!script.contains("__SCRIPT_ID__"));
        assert!(script.contains("#Settings_Controller_Battery"));
        assert!(script.contains("bIsLeftController"));
        assert!(script.contains("dropDownControlRef"));
        assert!(script.contains("Battery Chemistry"));
        assert!(script.contains("#Notification_SystemUpdateAvailable_Title"));
        assert!(script.contains("__frameRechargeablesNotifyUpdate"));
        assert!(script.contains("__frameRechargeablesApplyUpdate"));
        assert!(script.contains("__frameRechargeablesNotifDispatched"));
        assert!(script.contains("__frameRechargeablesMigrationPrompted"));
        assert!(script.contains("__frameRechargeablesLaunchMigration"));
        assert!(script.contains("__frameRechargeablesSetMigration"));
        assert!(script.contains("Switch to Cornice"));
        assert!(script.contains("__frameRechargeablesDispose"));
        assert!(script.contains("bEnableInReducedUI"));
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

    #[test]
    fn test_semver_ordering_and_prereleases() {
        let v015 = SemVer::parse("v0.1.5").unwrap();
        let rc2 = SemVer::parse("v0.1.6-rc.2").unwrap();
        let rc10 = SemVer::parse("v0.1.6-rc.10").unwrap();
        let v016 = SemVer::parse("0.1.6").unwrap();
        let next_rc = SemVer::parse("v0.1.7-rc.1").unwrap();

        assert!(!v015.is_prerelease());
        assert!(rc2.is_prerelease());
        assert!(v015 < rc2);
        assert!(rc2 < rc10);
        assert!(rc10 < v016);
        assert!(v016 < next_rc);

        assert!(is_valid_release_tag("v0.1.6-rc.5"));
        assert!(is_valid_release_tag("v1.2.3"));
        assert!(!is_valid_release_tag("0.1.6"));
        assert!(!is_valid_release_tag("v0.1.6;rm -rf /"));
    }

    #[test]
    fn test_release_selection_stable_vs_prerelease() {
        let releases = r#"[
            {"tag_name": "v0.1.7-rc.1", "draft": false, "prerelease": true},
            {"tag_name": "v0.1.6-rc.6", "draft": false, "prerelease": true},
            {"tag_name": "v0.1.6-rc.5", "draft": false, "prerelease": true},
            {"tag_name": "v0.1.6", "draft": true, "prerelease": false},
            {"tag_name": "v0.1.5", "draft": false, "prerelease": false}
        ]"#;

        // Stable user on 0.1.5 ignores prereleases and drafts
        let stable_cur = SemVer::parse("0.1.5").unwrap();
        assert_eq!(select_best_release_from_json(releases, &stable_cur, false), None);

        // Prerelease user on 0.1.6-rc.5 receives the newest non-draft prerelease (v0.1.7-rc.1)
        let pre_cur = SemVer::parse("0.1.6-rc.5").unwrap();
        let picked = select_best_release_from_json(releases, &pre_cur, true).unwrap();
        assert_eq!(picked.tag, "v0.1.7-rc.1");
        assert!(picked.is_prerelease);

        // Prerelease user on 0.1.6-rc.5 also gets promoted to final stable 0.1.6 once published
        let with_stable = r#"[
            {"tag_name": "v0.1.6", "draft": false, "prerelease": false},
            {"tag_name": "v0.1.6-rc.5", "draft": false, "prerelease": true}
        ]"#;
        let promoted = select_best_release_from_json(with_stable, &pre_cur, true).unwrap();
        assert_eq!(promoted.tag, "v0.1.6");
        assert!(!promoted.is_prerelease);
    }

    #[test]
    fn test_create_secure_temp_dir() {
        let dir1 = create_secure_temp_dir(&env::temp_dir(), "frame-rechargeables-test").expect("dir1");
        let dir2 = create_secure_temp_dir(&env::temp_dir(), "frame-rechargeables-test").expect("dir2");
        assert_ne!(dir1, dir2);
        assert!(dir1.is_dir());
        assert!(dir2.is_dir());
        #[cfg(unix)]
        {
            use std::os::unix::fs::PermissionsExt;
            let mode = fs::metadata(&dir1).unwrap().permissions().mode() & 0o777;
            assert_eq!(mode, 0o700);
        }
        let _ = fs::remove_dir_all(&dir1);
        let _ = fs::remove_dir_all(&dir2);
    }

    #[test]
    fn test_repo_validation_ws_url_and_manifest_entries() {
        assert!(is_valid_repo("kekkodance/frame-rechargeables"));
        assert!(is_valid_repo("user-1/repo.name_2"));
        assert!(!is_valid_repo("noslash"));
        assert!(!is_valid_repo("/leading"));
        assert!(!is_valid_repo("trailing/"));
        assert!(!is_valid_repo("a/b/c"));
        assert!(!is_valid_repo("a/../b"));

        assert_eq!(
            parse_ws_url("ws://127.0.0.1:8080/devtools/page/1"),
            Some(("127.0.0.1".to_string(), 8080, "/devtools/page/1".to_string()))
        );
        assert_eq!(
            parse_ws_url("ws://[::1]:8080/devtools/page/2"),
            Some(("::1".to_string(), 8080, "/devtools/page/2".to_string()))
        );
        assert_eq!(
            parse_ws_url("ws://[::1]/devtools/page/3"),
            Some(("::1".to_string(), 80, "/devtools/page/3".to_string()))
        );
        assert_eq!(parse_ws_url("ws://127.0.0.1:8080/bad\r\npath"), None);
        assert_eq!(parse_ws_url("ws://127.0.0.1:8080/bad path"), None);

        let sums = "# comment mentioning install.sh\n\
            0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef  install.sh\n\
            fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210 *uninstall.sh\n";
        assert!(find_sha256sum_line(sums, "install.sh").unwrap().starts_with("01234567"));
        assert!(find_sha256sum_line(sums, "uninstall.sh").unwrap().starts_with("fedcba98"));
        assert_eq!(find_sha256sum_line("# comment install.sh\n", "install.sh"), None);

        assert_eq!(find_sha256sum_line(&format!("{sums}{sums}"), "install.sh"), None);
    }

    #[test]
    fn test_durable_update_status_requires_a_phase_and_tag() {
        let installing = UpdateStatus::parse("installing\nv0.2.2\n").unwrap();
        assert!(installing.active());
        let error = UpdateStatus::parse("error\nv0.2.2\nRestart failed.").unwrap();
        assert!(!error.active());
        assert_eq!(error, UpdateStatus::new("error", "v0.2.2", "Restart failed."));
        assert_eq!(UpdateStatus::parse("success\nv0.2.2\n"), None);
        assert_eq!(UpdateStatus::parse("complete\nlatest\n"), None);
    }

    #[test]
    fn test_cdp_target_and_main_world_must_match() {
        let target = r#"[{"type":"page","title":"SharedJSContext","url":"https://steamloopback.host/routes/library/home","webSocketDebuggerUrl":"ws://127.0.0.1:8080/devtools/page/123"}]"#;
        assert!(select_steam_target(target, 8080).is_some());
        assert!(select_steam_target(target, 8081).is_none());
        assert!(select_steam_target(&target.replace("steamloopback.host", "steamloopback.host.invalid"), 8080).is_none());

        let context = r#"{"context":{"id":17,"origin":"https://steamloopback.host","auxData":{"isDefault":true,"frameId":"root"}}}"#;
        let main_world = |input, frame| main_world_id(&JsonParser::parse(input).unwrap(), frame);
        assert_eq!(main_world(context, "root"), Some(17));
        assert_eq!(main_world(context, "child"), None);
        assert_eq!(main_world(&context.replace("true", "false"), "root"), None);
    }
}
