//! Low-resource native Windows companion binary (`desk_media_sync.exe`) for Desk Media Controller.

mod art;
mod audio;
mod ble;
mod media;
mod timeline;
mod ws;

use std::env;
use std::process;
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::Arc;
use std::thread;
use std::time::{Duration, Instant};

use windows::Win32::System::Com::{CoInitializeEx, CoUninitialize, COINIT_MULTITHREADED};
use windows::Win32::System::Console::SetConsoleCtrlHandler;

use ble::DEFAULT_BLE_NAME;
use media::{ArtUpdate, MediaState, WakeHub, WindowsMediaProvider};
use ws::{
    build_media_json, connect_websocket, discover_controller, sha1, tcp_probe, OP_PING, OP_PONG,
    OP_TEXT,
};

static STOP_FLAG: AtomicBool = AtomicBool::new(false);

unsafe extern "system" fn console_ctrl_handler(_ctrl_type: u32) -> windows::Win32::Foundation::BOOL {
    STOP_FLAG.store(true, Ordering::SeqCst);
    windows::Win32::Foundation::TRUE
}

struct Args {
    host: Option<String>,
    port: u16,
    interval: f64,
    idle_poll: f64,
    ble_name: String,
    no_ble_gate: bool,
    check_ble: bool,
    quiet: bool,
    debug: bool,
}

impl Default for Args {
    fn default() -> Self {
        Self {
            host: None,
            port: 80,
            interval: 1.0,
            idle_poll: 8.0,
            ble_name: DEFAULT_BLE_NAME.to_string(),
            no_ble_gate: false,
            check_ble: false,
            quiet: false,
            debug: false,
        }
    }
}

const USAGE: &str = "\
Usage: desk_media_sync.exe [host] [--port 80] [--interval 1.0] [--idle-poll 8.0]
                           [--ble-name 'Desk Media Ctrl'] [--no-ble-gate]
                           [--check-ble] [--quiet] [--debug]
";

fn parse_args() -> Args {
    let mut args = Args::default();
    let raw: Vec<String> = env::args().skip(1).collect();
    let mut i = 0;
    while i < raw.len() {
        let tok = &raw[i];
        match tok.as_str() {
            "-h" | "--help" => {
                print!("{USAGE}");
                process::exit(0);
            }
            "--no-ble-gate" => args.no_ble_gate = true,
            "--check-ble" => args.check_ble = true,
            "--quiet" => args.quiet = true,
            "--debug" => args.debug = true,
            "--port" | "--interval" | "--idle-poll" | "--ble-name" => {
                if i + 1 >= raw.len() {
                    eprint!("error: {tok} requires a value\n{USAGE}");
                    process::exit(2);
                }
                i += 1;
                let val = &raw[i];
                match tok.as_str() {
                    "--port" => args.port = val.parse().unwrap_or_else(|_| bad_arg(tok, val)),
                    "--interval" => {
                        args.interval = val.parse().unwrap_or_else(|_| bad_arg(tok, val))
                    }
                    "--idle-poll" => {
                        args.idle_poll = val.parse().unwrap_or_else(|_| bad_arg(tok, val))
                    }
                    "--ble-name" => args.ble_name = val.clone(),
                    _ => {}
                }
            }
            _ if tok.starts_with('-') => {
                eprint!("error: unknown option {tok}\n{USAGE}");
                process::exit(2);
            }
            _ if args.host.is_none() => args.host = Some(tok.clone()),
            _ => {
                eprint!("error: unexpected argument {tok}\n{USAGE}");
                process::exit(2);
            }
        }
        i += 1;
    }
    args
}

fn bad_arg(flag: &str, val: &str) -> ! {
    eprintln!("error: invalid value for {flag}: {val}");
    process::exit(2);
}

struct ComGuard(bool);

impl ComGuard {
    fn enter_mta() -> Self {
        // SAFETY: Always use COINIT_MULTITHREADED so WinRT OpenReadAsync() never deadlocks.
        let ok = unsafe { CoInitializeEx(None, COINIT_MULTITHREADED) }.is_ok();
        Self(ok)
    }
}

impl Drop for ComGuard {
    fn drop(&mut self) {
        if self.0 {
            // SAFETY: Balanced with CoInitializeEx on this thread.
            unsafe { CoUninitialize() };
        }
    }
}

fn next_backoff(cur_s: f64, max_idle_s: f64) -> f64 {
    if cur_s < 6.0 && max_idle_s > cur_s {
        6.0f64.min(max_idle_s)
    } else {
        max_idle_s
    }
}

fn sleep_interruptible(secs: f64) {
    let end = Instant::now() + Duration::from_secs_f64(secs.max(0.05));
    while !STOP_FLAG.load(Ordering::Relaxed) {
        let rem = end.saturating_duration_since(Instant::now());
        if rem.is_zero() {
            break;
        }
        thread::sleep(rem.min(Duration::from_millis(200)));
    }
}

fn meta_changed(a: &MediaState, b: &MediaState) -> bool {
    a.title != b.title
        || a.artist != b.artist
        || a.source != b.source
        || a.playing != b.playing
        || a.muted != b.muted
        || a.volume != b.volume
        || a.duration != b.duration
}

fn local_host_label() -> Option<String> {
    let raw = env::var("COMPUTERNAME").ok()?;
    let trimmed = raw.trim();
    if trimmed.is_empty() {
        None
    } else {
        Some(trimmed.chars().take(23).collect())
    }
}

fn run_active_session(args: &Args, host: &str, port: u16) -> Result<(), String> {
    let local_host = local_host_label();
    let start_mono = Instant::now();

    if !args.quiet {
        println!("Connecting to ws://{host}:{port}/ws/media ...");
    }
    let (writer, mut reader) = connect_websocket(host, port, "/ws/media", Duration::from_secs(5))
        .map_err(|e| format!("{e}"))?;
    if !args.quiet {
        println!("Connected! Syncing live media state.");
    }

    // COM guard MUST be declared BEFORE provider so provider drops BEFORE CoUninitialize().
    let _com = ComGuard::enter_mta();
    let wake = WakeHub::new();
    let mut provider = WindowsMediaProvider::new(wake.clone(), start_mono);

    let last_pong_ms = Arc::new(AtomicU64::new(start_mono.elapsed().as_millis() as u64));
    let rx_last_pong = Arc::clone(&last_pong_ms);
    let rx_writer = writer.clone();
    let rx_wake = wake.clone();

    let rx_handle = thread::spawn(move || {
        loop {
            match reader.recv_frame() {
                Ok((OP_PONG, _)) => {
                    rx_last_pong.store(start_mono.elapsed().as_millis() as u64, Ordering::Relaxed);
                }
                Ok((OP_PING, payload)) => {
                    rx_last_pong.store(start_mono.elapsed().as_millis() as u64, Ordering::Relaxed);
                    if rx_writer.send_pong(&payload).is_err() {
                        break;
                    }
                }
                Ok((OP_TEXT, payload)) => {
                    rx_last_pong.store(start_mono.elapsed().as_millis() as u64, Ordering::Relaxed);
                    if payload.windows(8).any(|w| w == b"\"action\"") {
                        rx_wake.schedule_action_wakeups();
                    }
                }
                Ok((ws::OP_CLOSE, _)) => break,
                Ok(_) => {
                    rx_last_pong.store(start_mono.elapsed().as_millis() as u64, Ordering::Relaxed);
                }
                Err(_) => break,
            }
        }
        rx_wake.notify_rx_closed();
    });

    let mut last_sent: Option<MediaState> = None;
    let mut last_pos_sync = Instant::now() - Duration::from_secs(10);
    let mut last_art_hash: Option<[u8; 20]> = None;
    let mut last_ble_check = Instant::now();
    let mut last_ping = Instant::now();

    let mut session_res: Result<(), String> = Ok(());

    while !STOP_FLAG.load(Ordering::Relaxed) {
        if wake.is_rx_closed() {
            session_res = Err("WebSocket closed by peer".to_string());
            break;
        }

        let now = Instant::now();
        if !args.no_ble_gate && now.duration_since(last_ble_check) >= Duration::from_secs(3) {
            last_ble_check = now;
            if !ble::is_ble_connected(&args.ble_name) {
                if !args.quiet {
                    println!("[standby] Bluetooth link dropped -> returning to standby.");
                }
                break;
            }
        }

        if now.duration_since(last_ping) >= Duration::from_secs(8) {
            if let Err(e) = writer.send_ping(b"dmc") {
                session_res = Err(format!("WebSocket send ping failed: {e}"));
                break;
            }
            last_ping = now;
        }

        let now_ms = start_mono.elapsed().as_millis() as u64;
        let pong_ms = last_pong_ms.load(Ordering::Relaxed);
        if now_ms.saturating_sub(pong_ms) > 16_000 {
            session_res = Err("WebSocket ping timeout".to_string());
            break;
        }

        let (state, art_update) = provider.poll(args.debug, args.quiet);

        let should_send = match &last_sent {
            None => true,
            Some(prev) => {
                meta_changed(&state, prev)
                    || (!state.playing && state.position != prev.position)
                    || state.position.abs_diff(prev.position) > 2
                    || now.duration_since(last_pos_sync) >= Duration::from_secs(4)
            }
        };

        if should_send {
            let json = build_media_json(
                &state.title,
                &state.artist,
                state.source,
                state.playing,
                state.position,
                state.duration,
                state.volume,
                state.muted,
                local_host.as_deref(),
            );
            if let Err(e) = writer.send_text(&json) {
                session_res = Err(format!("WebSocket send text failed: {e}"));
                break;
            }
            if last_sent.as_ref().map_or(true, |prev| meta_changed(&state, prev)) && !args.quiet {
                let status = if state.playing { "PLAYING" } else { "PAUSED" };
                let title_disp = if state.title.is_empty() {
                    "(none)"
                } else {
                    state.title.as_str()
                };
                println!(
                    "[sync] {status} | {} | {title_disp} - {} | vol={}% muted={}",
                    state.source,
                    state.artist,
                    state.volume.map(|v| v as i32).unwrap_or(-1),
                    state.muted.unwrap_or(false)
                );
            }
            last_sent = Some(state.clone());
            last_pos_sync = now;
        }

        match art_update {
            ArtUpdate::Unchanged => {}
            ArtUpdate::Clear => {
                if last_art_hash.is_some() {
                    if let Err(e) = writer.send_binary(&[]) {
                        session_res = Err(format!("WebSocket clear art failed: {e}"));
                        break;
                    }
                    if !args.quiet {
                        println!("[art] Cleared artwork");
                    }
                    last_art_hash = None;
                }
            }
            ArtUpdate::Rgb565(rgb565) => {
                let hash = sha1(&rgb565);
                if last_art_hash != Some(hash) {
                    let len = rgb565.len();
                    if let Err(e) = writer.send_binary(&rgb565) {
                        session_res = Err(format!("WebSocket send art failed: {e}"));
                        break;
                    }
                    if !args.quiet {
                        println!("[art] Sent 84x84 RGB565 ({len} B)");
                    }
                    last_art_hash = Some(hash);
                }
            }
        }

        let base_wait_s = if state.playing {
            args.interval.max(0.25)
        } else {
            (args.interval * 2.5).max(2.5)
        };
        let mut wait_dur = Duration::from_secs_f64(base_wait_s);
        let now2 = Instant::now();
        if let Some(next_fast) = wake.next_fast_wake(now2) {
            wait_dur = wait_dur.min(next_fast.saturating_duration_since(now2));
        }
        // Clamp wait so heartbeat (4s), BLE check (3s), and Ctrl+C checks remain punctual.
        wait_dur = wait_dur.min(Duration::from_secs(1));
        wake.wait_timeout(wait_dur);
    }

    writer.close();
    let _ = rx_handle.join();
    drop(provider);
    drop(_com);
    session_res
}

fn main() {
    // SAFETY: valid extern "system" Ctrl handler callback.
    unsafe {
        let _ = SetConsoleCtrlHandler(Some(console_ctrl_handler), true);
    }

    let args = parse_args();
    if args.check_ble {
        process::exit(ble::print_ble_diagnostics(&args.ble_name));
    }

    let pinned_host: Option<String> = args
        .host
        .as_deref()
        .map(str::trim)
        .filter(|h| !h.is_empty() && !h.eq_ignore_ascii_case("auto"))
        .map(|h| h.to_string());
    let mut active_host: Option<String> = pinned_host.clone();
    let mut active_port: u16 = args.port;

    let mut poll_s = 3.0f64;
    let max_idle_s = args.idle_poll.max(2.0);
    let mut last_phase = "";

    while !STOP_FLAG.load(Ordering::Relaxed) {
        let ble_ok = if args.no_ble_gate {
            true
        } else {
            ble::is_ble_connected(&args.ble_name)
        };
        if !ble_ok {
            if last_phase != "wait_ble" && !args.quiet {
                println!(
                    "[standby] Waiting for Bluetooth '{}' (idle poll {:.0}s)...",
                    args.ble_name, max_idle_s
                );
                last_phase = "wait_ble";
            }
            ble::trim_working_set();
            sleep_interruptible(poll_s);
            poll_s = next_backoff(poll_s, max_idle_s);
            continue;
        }

        let mut target: Option<(String, u16)> = None;
        if let Some(ref cur) = active_host {
            if tcp_probe(cur, active_port, Duration::from_millis(600)) {
                target = Some((cur.clone(), active_port));
            }
        }
        if target.is_none() {
            if let Some(ref pinned) = pinned_host {
                if active_host.as_deref() != Some(pinned.as_str())
                    && tcp_probe(pinned, args.port, Duration::from_millis(600))
                {
                    active_host = Some(pinned.clone());
                    active_port = args.port;
                    target = Some((pinned.clone(), args.port));
                }
            }
        }
        if target.is_none() {
            if let Some((disc_ip, disc_port)) = discover_controller(Duration::from_millis(900)) {
                if tcp_probe(&disc_ip, disc_port, Duration::from_millis(600)) {
                    if !args.quiet && active_host.as_deref() != Some(disc_ip.as_str()) {
                        println!("[discover] Found controller at {disc_ip}:{disc_port}");
                    }
                    active_host = Some(disc_ip.clone());
                    active_port = disc_port;
                    target = Some((disc_ip, disc_port));
                }
            }
        }

        let Some((conn_host, conn_port)) = target else {
            if last_phase != "wait_wifi" && !args.quiet {
                let prefix = if args.no_ble_gate {
                    "Waiting"
                } else {
                    "BLE active; discovering"
                };
                match pinned_host.as_deref() {
                    Some(h) => println!("[standby] {prefix} controller (tried {h} + UDP auto-discovery)..."),
                    None => println!("[standby] {prefix} controller via UDP auto-discovery..."),
                }
                last_phase = "wait_wifi";
            }
            ble::trim_working_set();
            let wait_s = if ble_ok { poll_s.min(3.0) } else { poll_s };
            sleep_interruptible(wait_s);
            poll_s = next_backoff(poll_s, max_idle_s);
            continue;
        };

        poll_s = 3.0;
        if let Err(err) = run_active_session(&args, &conn_host, conn_port) {
            if !args.quiet && !STOP_FLAG.load(Ordering::Relaxed) {
                println!("[standby] Disconnected ({err})");
            }
        }
        ble::trim_working_set();
        last_phase = "";
        if !STOP_FLAG.load(Ordering::Relaxed) {
            sleep_interruptible(1.5);
        }
    }

    if !args.quiet {
        println!("\nStopped.");
    }
}
