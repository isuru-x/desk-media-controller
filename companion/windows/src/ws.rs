//! Pure-Rust RFC6455 WebSocket client, SHA-1, Base64, and compact JSON serializer.
//! Zero third-party network/crypto/serde crates required.

use std::io::{self, Read, Write};
use std::net::{Ipv4Addr, Shutdown, SocketAddrV4, TcpStream, ToSocketAddrs, UdpSocket};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

const WS_GUID: &str = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
const MAX_FRAME_LEN: usize = 1024 * 1024;
pub const DISCOVERY_PORT: u16 = 42100;
const DISCOVERY_REQ: &[u8] = b"DMC_DISCOVER_V1";

pub const OP_TEXT: u8 = 0x1;
pub const OP_BIN: u8 = 0x2;
pub const OP_CLOSE: u8 = 0x8;
pub const OP_PING: u8 = 0x9;
pub const OP_PONG: u8 = 0xA;

pub fn sha1(data: &[u8]) -> [u8; 20] {
    let mut h0: u32 = 0x67452301;
    let mut h1: u32 = 0xEFCDAB89;
    let mut h2: u32 = 0x98BADCFE;
    let mut h3: u32 = 0x10325476;
    let mut h4: u32 = 0xC3D2E1F0;

    let bit_len = (data.len() as u64).wrapping_mul(8);
    let mut msg = Vec::with_capacity(((data.len() + 9 + 63) / 64) * 64);
    msg.extend_from_slice(data);
    msg.push(0x80);
    while (msg.len() % 64) != 56 {
        msg.push(0);
    }
    msg.extend_from_slice(&bit_len.to_be_bytes());

    for chunk in msg.chunks_exact(64) {
        let mut w = [0u32; 80];
        for (i, word) in chunk.chunks_exact(4).enumerate() {
            w[i] = u32::from_be_bytes([word[0], word[1], word[2], word[3]]);
        }
        for i in 16..80 {
            w[i] = (w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16]).rotate_left(1);
        }

        let (mut a, mut b, mut c, mut d, mut e) = (h0, h1, h2, h3, h4);
        for (i, &wi) in w.iter().enumerate() {
            let (f, k) = match i {
                0..=19 => ((b & c) | ((!b) & d), 0x5A827999u32),
                20..=39 => (b ^ c ^ d, 0x6ED9EBA1u32),
                40..=59 => ((b & c) | (b & d) | (c & d), 0x8F1BBCDCu32),
                _ => (b ^ c ^ d, 0xCA62C1D6u32),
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

        h0 = h0.wrapping_add(a);
        h1 = h1.wrapping_add(b);
        h2 = h2.wrapping_add(c);
        h3 = h3.wrapping_add(d);
        h4 = h4.wrapping_add(e);
    }

    let mut out = [0u8; 20];
    out[0..4].copy_from_slice(&h0.to_be_bytes());
    out[4..8].copy_from_slice(&h1.to_be_bytes());
    out[8..12].copy_from_slice(&h2.to_be_bytes());
    out[12..16].copy_from_slice(&h3.to_be_bytes());
    out[16..20].copy_from_slice(&h4.to_be_bytes());
    out
}

pub fn base64_encode(data: &[u8]) -> String {
    const TABLE: &[u8; 64] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    let mut out = String::with_capacity(((data.len() + 2) / 3) * 4);
    for chunk in data.chunks(3) {
        let b0 = chunk[0] as u32;
        let b1 = if chunk.len() > 1 { chunk[1] as u32 } else { 0 };
        let b2 = if chunk.len() > 2 { chunk[2] as u32 } else { 0 };
        let n = (b0 << 16) | (b1 << 8) | b2;
        out.push(TABLE[((n >> 18) & 63) as usize] as char);
        out.push(TABLE[((n >> 12) & 63) as usize] as char);
        out.push(if chunk.len() > 1 {
            TABLE[((n >> 6) & 63) as usize] as char
        } else {
            '='
        });
        out.push(if chunk.len() > 2 {
            TABLE[(n & 63) as usize] as char
        } else {
            '='
        });
    }
    out
}

pub fn random_bytes(buf: &mut [u8]) {
    #[cfg(windows)]
    {
        use windows::Win32::Security::Cryptography::{
            BCryptGenRandom, BCRYPT_USE_SYSTEM_PREFERRED_RNG,
        };
        // SAFETY: passing valid slice pointer/len to system RNG.
        if unsafe { BCryptGenRandom(None, buf, BCRYPT_USE_SYSTEM_PREFERRED_RNG) }.is_ok() {
            return;
        }
    }
    // Fallback if system RNG ever failed
    let t = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|d| d.as_nanos())
        .unwrap_or(0x1234_5678_9ABC_DEF0);
    let mut s = (t as u64) ^ ((std::process::id() as u64) << 32) ^ 0x9E37_79B9_7F4A_7C15;
    for b in buf.iter_mut() {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        *b = (s & 0xFF) as u8;
    }
}

pub fn escape_json_str(s: &str, out: &mut String) {
    use std::fmt::Write;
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
                let _ = write!(out, "\\u{:04x}", c as u32);
            }
            c => out.push(c),
        }
    }
    out.push('"');
}

pub fn build_media_json(
    title: &str,
    artist: &str,
    source: &str,
    playing: bool,
    position: u32,
    duration: u32,
    volume: Option<u8>,
    muted: Option<bool>,
    host_name: Option<&str>,
) -> String {
    use std::fmt::Write;
    let mut out = String::with_capacity(192 + title.len() + artist.len());
    out.push_str("{\"title\":");
    escape_json_str(title, &mut out);
    out.push_str(",\"artist\":");
    escape_json_str(artist, &mut out);
    out.push_str(",\"source\":");
    escape_json_str(source, &mut out);
    let _ = write!(
        out,
        ",\"playing\":{},\"position\":{},\"duration\":{}",
        playing, position, duration
    );
    if let Some(v) = volume {
        let _ = write!(out, ",\"volume\":{}", v);
    }
    if let Some(m) = muted {
        let _ = write!(out, ",\"muted\":{}", m);
    }
    if let Some(h) = host_name {
        if !h.is_empty() {
            out.push_str(",\"host\":");
            escape_json_str(h, &mut out);
        }
    }
    out.push('}');
    out
}

pub fn compute_accept_key(client_key: &str) -> String {
    let mut combined = Vec::with_capacity(client_key.len() + WS_GUID.len());
    combined.extend_from_slice(client_key.as_bytes());
    combined.extend_from_slice(WS_GUID.as_bytes());
    base64_encode(&sha1(&combined))
}

pub fn pack_client_frame(opcode: u8, payload: &[u8]) -> Vec<u8> {
    let mut mask = [0u8; 4];
    random_bytes(&mut mask);
    pack_client_frame_with_mask(opcode, payload, mask)
}

pub fn pack_client_frame_with_mask(opcode: u8, payload: &[u8], mask: [u8; 4]) -> Vec<u8> {
    let n = payload.len();
    let extra = if n < 126 {
        2
    } else if n <= 0xFFFF {
        4
    } else {
        10
    };
    let mut out = Vec::with_capacity(extra + 4 + n);
    out.push(0x80 | (opcode & 0x0F));
    if n < 126 {
        out.push(0x80 | (n as u8));
    } else if n <= 0xFFFF {
        out.push(0x80 | 126);
        out.extend_from_slice(&(n as u16).to_be_bytes());
    } else {
        out.push(0x80 | 127);
        out.extend_from_slice(&(n as u64).to_be_bytes());
    }
    out.extend_from_slice(&mask);
    for (i, &b) in payload.iter().enumerate() {
        out.push(b ^ mask[i & 3]);
    }
    out
}

pub fn tcp_probe(host: &str, port: u16, timeout: Duration) -> bool {
    let Ok(addrs) = (host, port).to_socket_addrs() else {
        return false;
    };
    for addr in addrs {
        if let Ok(sock) = TcpStream::connect_timeout(&addr, timeout) {
            let _ = sock.shutdown(Shutdown::Both);
            return true;
        }
    }
    false
}

fn json_extract_string<'a>(json: &'a str, key: &str) -> Option<&'a str> {
    let pat = format!("\"{key}\"");
    let kpos = json.find(&pat)?;
    let after_key = &json[(kpos + pat.len())..];
    let colon = after_key.find(':')?;
    let val_start = after_key[(colon + 1)..].trim_start();
    if !val_start.starts_with('"') {
        return None;
    }
    let inner = &val_start[1..];
    let end = inner.find('"')?;
    Some(&inner[..end])
}

fn json_extract_u16(json: &str, key: &str) -> Option<u16> {
    let pat = format!("\"{key}\"");
    let kpos = json.find(&pat)?;
    let after_key = &json[(kpos + pat.len())..];
    let colon = after_key.find(':')?;
    let digits: String = after_key[(colon + 1)..]
        .trim_start()
        .chars()
        .take_while(|c| c.is_ascii_digit())
        .collect();
    digits.parse().ok()
}

pub fn parse_discovery_reply(text: &str) -> Option<(String, u16)> {
    if json_extract_string(text, "app")? != "desk_media_controller" {
        return None;
    }
    let ip = json_extract_string(text, "ip")?.trim();
    if ip.parse::<Ipv4Addr>().is_err() {
        return None;
    }
    let port = json_extract_u16(text, "port").filter(|&p| p > 0).unwrap_or(80);
    Some((ip.to_string(), port))
}

fn enumerate_ipv4_broadcasts() -> Vec<(Ipv4Addr, Ipv4Addr)> {
    use windows::Win32::Networking::WinSock::{
        closesocket, WSACleanup, WSAIoctl, WSASocketW, WSAStartup, AF_INET, IFF_BROADCAST,
        IFF_LOOPBACK, IFF_UP, INTERFACE_INFO, IPPROTO_UDP, SOCK_DGRAM, WSADATA,
    };
    const SIO_GET_INTERFACE_LIST: u32 = 0x4004_747F;

    let mut out = Vec::new();
    // SAFETY: Standard Winsock interface enumeration via SIO_GET_INTERFACE_LIST.
    unsafe {
        let mut wsa = WSADATA::default();
        if WSAStartup(0x0202, &mut wsa) != 0 {
            return out;
        }
        if let Ok(sock) = WSASocketW(AF_INET.0 as i32, SOCK_DGRAM.0, IPPROTO_UDP.0, None, 0, 0) {
            let mut infos = [INTERFACE_INFO::default(); 32];
            let mut bytes_ret = 0u32;
            let res = WSAIoctl(
                sock,
                SIO_GET_INTERFACE_LIST,
                None,
                0,
                Some(infos.as_mut_ptr() as *mut _),
                std::mem::size_of_val(&infos) as u32,
                &mut bytes_ret,
                None,
                None,
            );
            if res == 0 {
                let count = (bytes_ret as usize) / std::mem::size_of::<INTERFACE_INFO>();
                for info in infos.iter().take(count) {
                    let flags = info.iiFlags;
                    if (flags & IFF_UP) == 0 || (flags & IFF_LOOPBACK) != 0 {
                        continue;
                    }
                    let addr_in = info.iiAddress.AddressIn;
                    if addr_in.sin_family != AF_INET {
                        continue;
                    }
                    let ip_u32 = u32::from_be(addr_in.sin_addr.S_un.S_addr);
                    let mask_u32 = u32::from_be(info.iiNetmask.AddressIn.sin_addr.S_un.S_addr);
                    let bcast_u32 = if (flags & IFF_BROADCAST) != 0 && mask_u32 != 0 {
                        (ip_u32 & mask_u32) | !mask_u32
                    } else {
                        u32::from(Ipv4Addr::BROADCAST)
                    };
                    let ip = Ipv4Addr::from(ip_u32);
                    let bcast = Ipv4Addr::from(bcast_u32);
                    if !ip.is_unspecified() && !out.iter().any(|&(a, _)| a == ip) {
                        out.push((ip, bcast));
                    }
                }
            }
            let _ = closesocket(sock);
        }
        let _ = WSACleanup();
    }
    out
}

pub fn discover_controller(timeout: Duration) -> Option<(String, u16)> {
    let mut ifaces = enumerate_ipv4_broadcasts();
    if ifaces.is_empty() {
        ifaces.push((Ipv4Addr::UNSPECIFIED, Ipv4Addr::BROADCAST));
    }

    let mut sockets = Vec::with_capacity(ifaces.len());
    for (local_ip, bcast_ip) in ifaces {
        if let Ok(sock) = UdpSocket::bind(SocketAddrV4::new(local_ip, 0)) {
            let _ = sock.set_broadcast(true);
            let _ = sock.set_read_timeout(Some(Duration::from_millis(60)));
            let _ = sock.send_to(DISCOVERY_REQ, SocketAddrV4::new(bcast_ip, DISCOVERY_PORT));
            if bcast_ip != Ipv4Addr::BROADCAST {
                let _ = sock.send_to(
                    DISCOVERY_REQ,
                    SocketAddrV4::new(Ipv4Addr::BROADCAST, DISCOVERY_PORT),
                );
            }
            sockets.push((sock, bcast_ip));
        }
    }
    if sockets.is_empty() {
        return None;
    }

    let start = Instant::now();
    let mut resent = false;
    let mut buf = [0u8; 512];

    while start.elapsed() < timeout {
        if !resent && start.elapsed() >= Duration::from_millis(350) {
            resent = true;
            for (sock, bcast_ip) in &sockets {
                let _ = sock.send_to(DISCOVERY_REQ, SocketAddrV4::new(*bcast_ip, DISCOVERY_PORT));
            }
        }
        for (sock, _) in &sockets {
            if let Ok((n, _)) = sock.recv_from(&mut buf) {
                if let Ok(text) = std::str::from_utf8(&buf[..n]) {
                    if let Some(found) = parse_discovery_reply(text) {
                        return Some(found);
                    }
                }
            }
        }
    }
    None
}

#[derive(Clone)]
pub struct WsWriter {
    tx: Arc<Mutex<TcpStream>>,
}

impl WsWriter {
    pub fn send_frame(&self, opcode: u8, payload: &[u8]) -> io::Result<()> {
        let frame = pack_client_frame(opcode, payload);
        let mut guard = self
            .tx
            .lock()
            .map_err(|_| io::Error::new(io::ErrorKind::Other, "ws lock poisoned"))?;
        guard.write_all(&frame)?;
        guard.flush()
    }

    pub fn send_text(&self, text: &str) -> io::Result<()> {
        self.send_frame(OP_TEXT, text.as_bytes())
    }

    pub fn send_binary(&self, data: &[u8]) -> io::Result<()> {
        self.send_frame(OP_BIN, data)
    }

    pub fn send_ping(&self, payload: &[u8]) -> io::Result<()> {
        self.send_frame(OP_PING, payload)
    }

    pub fn send_pong(&self, payload: &[u8]) -> io::Result<()> {
        self.send_frame(OP_PONG, payload)
    }

    pub fn close(&self) {
        let _ = self.send_frame(OP_CLOSE, &[]);
        if let Ok(guard) = self.tx.lock() {
            let _ = guard.shutdown(Shutdown::Both);
        }
    }
}

pub struct WsReader {
    stream: TcpStream,
    rx_buf: Vec<u8>,
    rx_pos: usize,
}

impl WsReader {
    fn compact(&mut self) {
        if self.rx_pos > 0 {
            self.rx_buf.drain(..self.rx_pos);
            self.rx_pos = 0;
        }
    }

    fn read_exact_bytes(&mut self, n: usize) -> io::Result<Vec<u8>> {
        while (self.rx_buf.len() - self.rx_pos) < n {
            self.compact();
            let mut tmp = [0u8; 4096];
            match self.stream.read(&mut tmp) {
                Ok(0) => {
                    return Err(io::Error::new(
                        io::ErrorKind::UnexpectedEof,
                        "WebSocket closed by peer",
                    ))
                }
                Ok(k) => self.rx_buf.extend_from_slice(&tmp[..k]),
                Err(e) if e.kind() == io::ErrorKind::Interrupted => continue,
                Err(e) => return Err(e),
            }
        }
        let start = self.rx_pos;
        let end = start + n;
        let out = self.rx_buf[start..end].to_vec();
        self.rx_pos = end;
        if self.rx_pos == self.rx_buf.len() {
            self.rx_buf.clear();
            self.rx_pos = 0;
        }
        Ok(out)
    }

    pub fn recv_frame(&mut self) -> io::Result<(u8, Vec<u8>)> {
        let h = self.read_exact_bytes(2)?;
        let opcode = h[0] & 0x0F;
        let masked = (h[1] & 0x80) != 0;
        let len7 = (h[1] & 0x7F) as usize;
        let length = match len7 {
            126 => {
                let ext = self.read_exact_bytes(2)?;
                u16::from_be_bytes([ext[0], ext[1]]) as usize
            }
            127 => {
                let ext = self.read_exact_bytes(8)?;
                let v = u64::from_be_bytes([
                    ext[0], ext[1], ext[2], ext[3], ext[4], ext[5], ext[6], ext[7],
                ]);
                if v > MAX_FRAME_LEN as u64 {
                    return Err(io::Error::new(
                        io::ErrorKind::InvalidData,
                        "Oversized WebSocket frame",
                    ));
                }
                v as usize
            }
            n => n,
        };
        if length > MAX_FRAME_LEN {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                "Oversized WebSocket frame",
            ));
        }

        let mask = if masked {
            Some(self.read_exact_bytes(4)?)
        } else {
            None
        };
        let mut payload = if length > 0 {
            self.read_exact_bytes(length)?
        } else {
            Vec::new()
        };
        if let Some(m) = mask {
            for (i, b) in payload.iter_mut().enumerate() {
                *b ^= m[i & 3];
            }
        }
        Ok((opcode, payload))
    }
}

pub fn connect_websocket(
    host: &str,
    port: u16,
    path: &str,
    timeout: Duration,
) -> io::Result<(WsWriter, WsReader)> {
    let addrs = (host, port).to_socket_addrs()?;
    let mut last_err = io::Error::new(io::ErrorKind::NotConnected, "No address resolved");
    let mut stream_opt = None;
    for addr in addrs {
        match TcpStream::connect_timeout(&addr, timeout) {
            Ok(s) => {
                stream_opt = Some(s);
                break;
            }
            Err(e) => last_err = e,
        }
    }
    let mut stream = stream_opt.ok_or(last_err)?;
    let _ = stream.set_nodelay(true);
    let _ = stream.set_read_timeout(Some(timeout));
    let _ = stream.set_write_timeout(Some(timeout));

    let mut nonce = [0u8; 16];
    random_bytes(&mut nonce);
    let key = base64_encode(&nonce);
    let expected_accept = compute_accept_key(&key);
    let host_hdr = if port == 80 {
        host.to_string()
    } else {
        format!("{host}:{port}")
    };

    let req = format!(
        "GET {path} HTTP/1.1\r\n\
         Host: {host_hdr}\r\n\
         Upgrade: websocket\r\n\
         Connection: Upgrade\r\n\
         Sec-WebSocket-Key: {key}\r\n\
         Sec-WebSocket-Version: 13\r\n\r\n"
    );
    stream.write_all(req.as_bytes())?;
    stream.flush()?;

    let mut rx_buf = Vec::with_capacity(512);
    let header_end;
    loop {
        let mut tmp = [0u8; 1024];
        let n = stream.read(&mut tmp)?;
        if n == 0 {
            return Err(io::Error::new(
                io::ErrorKind::UnexpectedEof,
                "EOF during WebSocket handshake",
            ));
        }
        rx_buf.extend_from_slice(&tmp[..n]);
        if let Some(pos) = rx_buf.windows(4).position(|w| w == b"\r\n\r\n") {
            header_end = pos;
            break;
        }
        if rx_buf.len() > 8192 {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                "Oversized WebSocket handshake response",
            ));
        }
    }

    let hdr_str = String::from_utf8_lossy(&rx_buf[..header_end]);
    let mut lines = hdr_str.split("\r\n");
    let status_line = lines.next().unwrap_or("");
    if !status_line.contains("101") {
        return Err(io::Error::new(
            io::ErrorKind::ConnectionRefused,
            format!("WebSocket upgrade rejected: {status_line}"),
        ));
    }

    let mut got_accept = String::new();
    for line in lines {
        if let Some((k, v)) = line.split_once(':') {
            if k.trim().eq_ignore_ascii_case("sec-websocket-accept") {
                got_accept = v.trim().to_string();
                break;
            }
        }
    }
    if got_accept != expected_accept {
        return Err(io::Error::new(
            io::ErrorKind::InvalidData,
            "Invalid Sec-WebSocket-Accept header",
        ));
    }

    let leftover = rx_buf[(header_end + 4)..].to_vec();
    // Set longer read timeout for blocking RX reader loop (ping timeout handles real liveness).
    let _ = stream.set_read_timeout(Some(Duration::from_secs(20)));
    let rx_stream = stream.try_clone()?;

    let writer = WsWriter {
        tx: Arc::new(Mutex::new(stream)),
    };
    let reader = WsReader {
        stream: rx_stream,
        rx_buf: leftover,
        rx_pos: 0,
    };
    Ok((writer, reader))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_sha1_vectors() {
        let empty = sha1(b"");
        assert_eq!(
            empty,
            [
                0xda, 0x39, 0xa3, 0xee, 0x5e, 0x6b, 0x4b, 0x0d, 0x32, 0x55, 0xbf, 0xef, 0x95, 0x60,
                0x18, 0x90, 0xaf, 0xd8, 0x07, 0x09
            ]
        );
        let abc = sha1(b"abc");
        assert_eq!(
            abc,
            [
                0xa9, 0x99, 0x3e, 0x36, 0x47, 0x06, 0x81, 0x6a, 0xba, 0x3e, 0x25, 0x71, 0x78, 0x50,
                0xc2, 0x6c, 0x9c, 0xd0, 0xd8, 0x9d
            ]
        );
    }

    #[test]
    fn test_rfc6455_accept_key() {
        assert_eq!(
            compute_accept_key("dGhlIHNhbXBsZSBub25jZQ=="),
            "s3pPLMBiTxaQ9kYGzzhZRbK+xOo="
        );
    }

    #[test]
    fn test_build_media_json_escaping() {
        let j = build_media_json(
            "Hello \"World\"\nLine2\\x",
            "Artist\tA",
            "spotify",
            true,
            12,
            240,
            Some(50),
            Some(false),
            Some("MyPC"),
        );
        assert_eq!(
            j,
            "{\"title\":\"Hello \\\"World\\\"\\nLine2\\\\x\",\"artist\":\"Artist\\tA\",\"source\":\"spotify\",\"playing\":true,\"position\":12,\"duration\":240,\"volume\":50,\"muted\":false,\"host\":\"MyPC\"}"
        );
    }

    #[test]
    fn test_pack_client_frame_roundtrip() {
        let mask = [0x37, 0xFA, 0x21, 0x3D];
        let payload = b"Hello";
        let frame = pack_client_frame_with_mask(OP_TEXT, payload, mask);
        assert_eq!(frame[0], 0x81);
        assert_eq!(frame[1], 0x85);
        assert_eq!(&frame[2..6], &mask);
        let mut decoded = Vec::new();
        for (i, &b) in frame[6..].iter().enumerate() {
            decoded.push(b ^ mask[i & 3]);
        }
        assert_eq!(decoded, payload);

        // Medium frame (>=126 bytes -> 16-bit extended length)
        let big = vec![0xABu8; 300];
        let frame2 = pack_client_frame_with_mask(OP_BIN, &big, mask);
        assert_eq!(frame2[0], 0x82);
        assert_eq!(frame2[1], 0xFE);
        assert_eq!(u16::from_be_bytes([frame2[2], frame2[3]]), 300);
        assert_eq!(frame2.len(), 4 + 4 + 300);
    }

    #[test]
    fn test_parse_discovery_reply() {
        let valid = r#"{"app":"desk_media_controller","ip":"192.168.43.112","port":80,"ssid":"Pixel Hotspot"}"#;
        assert_eq!(
            parse_discovery_reply(valid),
            Some(("192.168.43.112".to_string(), 80))
        );
        let alt_port = r#"{"app":"desk_media_controller","ip":"10.0.0.55","port":8080}"#;
        assert_eq!(
            parse_discovery_reply(alt_port),
            Some(("10.0.0.55".to_string(), 8080))
        );
        assert_eq!(parse_discovery_reply(r#"{"app":"other","ip":"1.2.3.4"}"#), None);
        assert_eq!(parse_discovery_reply(r#"{"app":"desk_media_controller","ip":"bad"}"#), None);
    }
}
