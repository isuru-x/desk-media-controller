//! Source classification and monotonic per-track timeline tracker.
//! Mirrors `companion/media_sync_agent.py` Stage 1 behavior.

pub const MAX_DURATION_S: f64 = 86399.0;

#[derive(Clone, PartialEq, Eq, Debug)]
pub struct TrackKey {
    pub app_id: String,
    pub title: String,
    pub artist: String,
}

impl TrackKey {
    pub fn new(app_id: &str, title: &str, artist: &str) -> Self {
        Self {
            app_id: app_id.to_string(),
            title: title.to_string(),
            artist: artist.to_string(),
        }
    }
}

pub fn classify_source(app_id: &str, title: &str) -> &'static str {
    let low = app_id.trim().to_ascii_lowercase();
    if low.contains("spotify") {
        return "spotify";
    }
    let title_low = title.to_ascii_lowercase();
    if low.contains("youtube")
        || low.contains("ytmusic")
        || low.contains("music.youtube")
        || title_low.contains("music.youtube")
    {
        return "youtube_music";
    }
    const BROWSERS: [&str; 14] = [
        "chrome",
        "msedge",
        "edge",
        "firefox",
        "brave",
        "opera",
        "vivaldi",
        "arc",
        "safari",
        "webkit",
        "chromium",
        "orion",
        "mozilla",
        "company.thebrowser",
    ];
    if BROWSERS.iter().any(|b| low.contains(b)) || low.contains("_crx_") {
        return "youtube_music";
    }
    // Windows browser AUMID hashes (e.g., 16 lowercase hex chars like F0DC299D809B9700)
    if low
        .split_whitespace()
        .any(|tok| tok.len() == 16 && tok.bytes().all(|b| b.is_ascii_hexdigit()))
    {
        return "youtube_music";
    }
    "none"
}

pub struct TimelineTracker {
    track_key: Option<TrackKey>,
    playing: bool,
    dur_s: u32,
    pos_f: f64,
    anchor_mono: f64,
    track_start_mono: f64,
    last_resume_utc: f64,
    last_raw_pos: f64,
    last_raw_upd: Option<f64>,
}

impl Default for TimelineTracker {
    fn default() -> Self {
        Self::new()
    }
}

impl TimelineTracker {
    pub fn new() -> Self {
        Self {
            track_key: None,
            playing: false,
            dur_s: 0,
            pos_f: 0.0,
            anchor_mono: 0.0,
            track_start_mono: 0.0,
            last_resume_utc: 0.0,
            last_raw_pos: 0.0,
            last_raw_upd: None,
        }
    }

    pub fn reset(&mut self) {
        self.track_key = None;
        self.playing = false;
        self.dur_s = 0;
        self.pos_f = 0.0;
        self.anchor_mono = 0.0;
        self.track_start_mono = 0.0;
        self.last_resume_utc = 0.0;
        self.last_raw_pos = 0.0;
        self.last_raw_upd = None;
    }

    pub fn update(
        &mut self,
        track_key: TrackKey,
        playing: bool,
        raw_pos_s: f64,
        raw_dur_s: f64,
        raw_upd_utc_s: Option<f64>,
        now_mono: f64,
        now_utc: f64,
    ) -> (u32, u32) {
        let raw_pos_s = raw_pos_s.max(0.0);
        let valid_dur = raw_dur_s > 0.0 && raw_dur_s <= MAX_DURATION_S;

        if self.track_key.as_ref() != Some(&track_key) {
            self.track_key = Some(track_key);
            self.dur_s = if valid_dur {
                raw_dur_s.round() as u32
            } else {
                0
            };
            self.playing = playing;
            self.track_start_mono = now_mono;
            self.last_resume_utc = if playing { now_utc } else { 0.0 };

            let mut est = raw_pos_s;
            if playing {
                if let Some(upd) = raw_upd_utc_s {
                    let delta = now_utc - upd;
                    if (0.0..3600.0).contains(&delta)
                        && (self.dur_s == 0 || raw_pos_s + delta <= self.dur_s as f64 + 5.0)
                    {
                        est += delta;
                    }
                }
            }
            if self.dur_s > 0 {
                est = est.min(self.dur_s as f64);
            }
            self.pos_f = est.max(0.0);
            self.anchor_mono = now_mono;
            self.last_raw_pos = raw_pos_s;
            self.last_raw_upd = raw_upd_utc_s;
            return (self.pos_f as u32, self.dur_s);
        }

        let upd_age = raw_upd_utc_s.map(|u| now_utc - u);
        let is_fresh = matches!(upd_age, Some(a) if (-5.0..=3.0).contains(&a));

        // 1. Snapshot & duration integrity guard on same track (both paused and playing)
        let mut snapshot_corrupt = false;
        let mut dur_settled = false;

        if valid_dur && raw_pos_s > raw_dur_s + 5.0 {
            snapshot_corrupt = true;
        } else if self.dur_s == 0 {
            if valid_dur {
                self.dur_s = raw_dur_s.round() as u32;
            }
        } else if !valid_dur {
            snapshot_corrupt = true;
        } else {
            let new_dur = raw_dur_s.round() as u32;
            let tol = 5u32.max((0.10 * self.dur_s as f64) as u32);
            if new_dur.abs_diff(self.dur_s) <= tol {
                self.dur_s = new_dur;
            } else if playing
                && is_fresh
                && ((now_mono - self.track_start_mono <= 3.0 && raw_pos_s <= 5.0)
                    || (self.dur_s < 15 && new_dur >= 15 && raw_pos_s <= new_dur as f64 + 1.0))
            {
                self.dur_s = new_dur;
                let fresh_age = match upd_age {
                    Some(a) if a > 0.0 => a,
                    _ => 0.0,
                };
                self.pos_f = (raw_pos_s + fresh_age).clamp(0.0, self.dur_s as f64);
                dur_settled = true;
            } else {
                snapshot_corrupt = true;
            }
        }

        if dur_settled {
            if !self.playing && playing {
                self.last_resume_utc = now_utc;
            }
            self.anchor_mono = now_mono;
            self.playing = playing;
            self.last_raw_pos = raw_pos_s;
            self.last_raw_upd = raw_upd_utc_s;
            return (self.pos_f as u32, self.dur_s);
        }

        // 2. Advance local playback clock for elapsed wall time while previously playing
        if self.playing {
            self.pos_f += (now_mono - self.anchor_mono).max(0.0);
        }
        self.anchor_mono = now_mono;
        if !self.playing && playing {
            self.last_resume_utc = now_utc;
        }

        // Reject corrupt snapshots (e.g. Chromium MSE buffer EndTime jumps) without altering raw anchors
        if snapshot_corrupt {
            self.playing = playing;
            if self.pos_f < 0.0 {
                self.pos_f = 0.0;
            }
            if self.dur_s > 0 && self.pos_f > self.dur_s as f64 {
                self.pos_f = self.dur_s as f64;
            }
            return (self.pos_f as u32, self.dur_s);
        }

        // 3. Reconcile against raw OS timeline snapshot without snapping on stale timestamps
        let raw_pos_changed = (raw_pos_s - self.last_raw_pos).abs() >= 1.5;
        let raw_upd_changed = match (raw_upd_utc_s, self.last_raw_upd) {
            (Some(u), Some(prev)) => (u - prev).abs() >= 0.5,
            (Some(_), None) => true,
            _ => false,
        };

        let mut candidate = raw_pos_s;
        if playing {
            if let (Some(u), Some(age)) = (raw_upd_utc_s, upd_age) {
                if is_fresh && age > 0.0 && u >= self.last_resume_utc - 0.5 {
                    candidate += age;
                }
            }
        }

        if self.playing && !playing {
            // PLAYING -> PAUSED: only accept small fresh drift adjustments; block bogus jumps
            let small_drift = (raw_pos_s - self.pos_f).abs() <= 5.0;
            if small_drift
                && ((is_fresh && raw_pos_changed && raw_upd_changed)
                    || (raw_upd_utc_s.is_none() && raw_pos_changed))
            {
                self.pos_f = raw_pos_s;
            }
        } else if !self.playing && playing {
            // PAUSED -> PLAYING: require BOTH fresh timestamp AND changed raw position
            // (blocks Spotify's paused-state LastUpdatedTime heartbeat with unchanged pos)
            if (is_fresh && raw_pos_changed && raw_upd_changed)
                || (raw_upd_utc_s.is_none() && raw_pos_changed)
            {
                self.pos_f = candidate;
            }
        } else if !playing {
            // Steady-state PAUSED: only accept genuine seeks
            if raw_pos_changed && (raw_upd_utc_s.is_none() || (is_fresh && raw_upd_changed)) {
                self.pos_f = raw_pos_s;
            }
        } else {
            // Steady-state PLAYING: seek / explicit fresh timeline jump only
            match raw_upd_utc_s {
                None => {
                    if raw_pos_changed && (raw_pos_s - self.pos_f).abs() >= 2.5 {
                        self.pos_f = raw_pos_s;
                    }
                }
                Some(u) => {
                    if is_fresh
                        && raw_pos_changed
                        && raw_upd_changed
                        && u >= self.last_resume_utc - 0.5
                    {
                        self.pos_f = candidate;
                    }
                }
            }
        }

        self.playing = playing;
        self.last_raw_pos = raw_pos_s;
        self.last_raw_upd = raw_upd_utc_s;

        if self.pos_f < 0.0 {
            self.pos_f = 0.0;
        }
        if self.dur_s > 0 && self.pos_f > self.dur_s as f64 {
            self.pos_f = self.dur_s as f64;
        }

        (self.pos_f as u32, self.dur_s)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_classify_source() {
        assert_eq!(classify_source("SpotifyAB.SpotifyMusic_zpdnekdrzrea0!Spotify", "Song"), "spotify");
        assert_eq!(classify_source("F0DC299D809B9700", "Take My Breath"), "youtube_music");
        assert_eq!(classify_source("chrome.exe", "Anything"), "youtube_music");
        assert_eq!(classify_source("msedge.exe", "Something"), "youtube_music");
        assert_eq!(classify_source("com.unknown.player", "music.youtube.com - Mix"), "youtube_music");
        assert_eq!(classify_source("VLC.exe", "Movie"), "none");
        assert_eq!(classify_source("", ""), "none");
    }

    #[test]
    fn test_timeline_pause_resume_and_bogus_dur() {
        let mut t = TimelineTracker::new();
        let k = TrackKey::new("F0DC299D809B9700", "Track A", "Artist");

        // Initial playback at raw pos=10, upd=998 when now_utc=1000 -> est=12, dur=200
        let (p, d) = t.update(k.clone(), true, 10.0, 200.0, Some(998.0), 100.0, 1000.0);
        assert_eq!((p, d), (12, 200));

        // 20s later: playing locally -> 32s; OS still reports stale (pos=10, upd=998)
        let (p, d) = t.update(k.clone(), true, 10.0, 200.0, Some(998.0), 120.0, 1020.0);
        assert_eq!((p, d), (32, 200));

        // Pause at t_mono=125 -> advances +5s to 37s, freezes despite stale OS pos=10 & bogus dur=10
        let (p, d) = t.update(k.clone(), false, 10.0, 10.0, Some(998.0), 125.0, 1025.0);
        assert_eq!((p, d), (37, 200));

        // Stay paused 10s later -> still 37/200 even if dur becomes 0
        let (p, d) = t.update(k.clone(), false, 10.0, 0.0, Some(998.0), 135.0, 1035.0);
        assert_eq!((p, d), (37, 200));

        // Resume with stale OS timestamp -> stays at 37 (no snap back to 10!)
        let (p, d) = t.update(k.clone(), true, 10.0, 200.0, Some(998.0), 136.0, 1036.0);
        assert_eq!((p, d), (37, 200));

        // User seeks forward to 120s with fresh upd=1040
        let (p, d) = t.update(k.clone(), true, 120.0, 200.0, Some(1040.0), 140.0, 1040.0);
        assert_eq!((p, d), (120, 200));

        // Track changes -> resets to new track position
        let k2 = TrackKey::new("F0DC299D809B9700", "Track B", "Artist");
        let (p, d) = t.update(k2, true, 0.0, 180.0, Some(1045.0), 145.0, 1045.0);
        assert_eq!((p, d), (0, 180));
    }

    #[test]
    fn test_chromium_mse_corrupt_pause_and_resume() {
        let mut t = TimelineTracker::new();
        let k = TrackKey::new("F0DC299D809B9700", "Raindance", "Dave & Tems");

        // Playing at 80s of a 219s track
        assert_eq!(t.update(k.clone(), true, 80.0, 219.0, Some(1000.0), 100.0, 1000.0), (80, 219));

        // Pause triggers fresh MSE buffer jump: Pos=602.87 / End=679.48 -> must stay 80 / 219
        assert_eq!(
            t.update(k.clone(), false, 602.87, 679.48, Some(1000.5), 100.0, 1000.5),
            (80, 219)
        );

        // Resume still carrying corrupt MSE 602.87 / 679.48 -> must keep 219 duration and tick 81, 82
        assert_eq!(
            t.update(k.clone(), true, 602.87, 679.48, Some(1005.0), 105.0, 1005.0),
            (80, 219)
        );
        assert_eq!(
            t.update(k.clone(), true, 602.87, 679.48, Some(1005.0), 106.0, 1006.0),
            (81, 219)
        );
        assert_eq!(
            t.update(k.clone(), true, 602.87, 679.48, Some(1005.0), 107.0, 1007.0),
            (82, 219)
        );

        // When browser recovers with real 85 / 219 fresh snapshot -> reconciles cleanly
        assert_eq!(
            t.update(k, true, 85.0, 219.0, Some(1008.0), 108.0, 1008.0),
            (85, 219)
        );
    }

    #[test]
    fn test_spotify_paused_upd_heartbeat_no_snapback() {
        let mut t = TimelineTracker::new();
        let k = TrackKey::new("SpotifyAB.SpotifyMusic_zpdnekdrzrea0!Spotify", "Mirror", "Lil Wayne");

        // Starts at raw_pos=17, plays locally to 45s
        assert_eq!(t.update(k.clone(), true, 17.0, 228.0, Some(1000.0), 100.0, 1000.0), (17, 228));
        assert_eq!(t.update(k.clone(), true, 17.0, 228.0, Some(1000.0), 128.0, 1028.0), (45, 228));

        // Pause -> stays 45
        assert_eq!(t.update(k.clone(), false, 17.0, 228.0, Some(1028.0), 128.0, 1028.0), (45, 228));

        // Spotify re-stamps LastUpdatedTime every ~4.5s while paused with unchanged raw_pos=17
        assert_eq!(t.update(k.clone(), false, 17.0, 228.0, Some(1032.5), 133.0, 1033.0), (45, 228));
        assert_eq!(t.update(k.clone(), false, 17.0, 228.0, Some(1037.0), 138.0, 1038.0), (45, 228));

        // Resume with fresh upd but unchanged raw_pos=17 -> must NOT snap back to 17!
        assert_eq!(t.update(k.clone(), true, 17.0, 228.0, Some(1040.0), 140.0, 1040.0), (45, 228));
        assert_eq!(t.update(k, true, 17.0, 228.0, Some(1040.0), 142.0, 1042.0), (47, 228));
    }

    #[test]
    fn test_long_pause_no_stale_extrapolation() {
        let mut t = TimelineTracker::new();
        let k = TrackKey::new("chrome.exe", "Song", "Artist");

        assert_eq!(t.update(k.clone(), true, 20.0, 240.0, Some(1000.0), 100.0, 1000.0), (20, 240));
        assert_eq!(t.update(k.clone(), true, 20.0, 240.0, Some(1000.0), 110.0, 1010.0), (30, 240));
        assert_eq!(t.update(k.clone(), false, 30.0, 240.0, Some(1010.0), 110.0, 1010.0), (30, 240));

        // Paused for 120s, then resumed while OS still reports upd=1010 -> must NOT jump +120s
        assert_eq!(t.update(k.clone(), true, 30.0, 240.0, Some(1010.0), 230.0, 1130.0), (30, 240));
        assert_eq!(t.update(k, true, 30.0, 240.0, Some(1010.0), 233.0, 1133.0), (33, 240));
    }

    #[test]
    fn test_pause_rejects_wild_pos_jump_same_dur() {
        let mut t = TimelineTracker::new();
        let k = TrackKey::new("F0DC299D809B9700", "Track", "Artist");

        assert_eq!(t.update(k.clone(), true, 75.0, 228.0, Some(1000.0), 100.0, 1000.0), (75, 228));
        assert_eq!(t.update(k.clone(), true, 75.0, 228.0, Some(1000.0), 105.0, 1005.0), (80, 228));

        // Pause emits bogus fresh jump 180 / 228 (diff = 100s > 5s) -> rejected, stays at 80
        assert_eq!(t.update(k.clone(), false, 180.0, 228.0, Some(1005.0), 105.0, 1005.0), (80, 228));
        assert_eq!(t.update(k, false, 180.0, 228.0, Some(1007.0), 107.0, 1007.0), (80, 228));
    }

    #[test]
    fn test_track_change_delayed_timeline_settle() {
        let mut t = TimelineTracker::new();
        let k1 = TrackKey::new("F0DC299D809B9700", "Track 1", "Artist");
        let k2 = TrackKey::new("F0DC299D809B9700", "Track 2", "Artist");

        assert_eq!(t.update(k1, true, 218.0, 219.0, Some(1000.0), 100.0, 1000.0), (218, 219));

        // New track title arrives while SMTC still briefly holds previous track's 218 / 219
        assert_eq!(t.update(k2.clone(), true, 218.0, 219.0, Some(1000.0), 101.0, 1001.0), (219, 219));

        // 0.4s later real 0.3 / 300 arrives fresh -> settles cleanly to 0 / 300
        assert_eq!(t.update(k2.clone(), true, 0.3, 300.0, Some(1001.4), 101.4, 1001.4), (0, 300));
        assert_eq!(t.update(k2, true, 0.3, 300.0, Some(1001.4), 103.4, 1003.4), (2, 300));
    }

    #[test]
    fn test_paused_and_playing_seeks() {
        let mut t = TimelineTracker::new();
        let k = TrackKey::new("SpotifyAB.SpotifyMusic_zpdnekdrzrea0!Spotify", "Song", "Artist");

        assert_eq!(t.update(k.clone(), true, 10.0, 200.0, Some(1000.0), 100.0, 1000.0), (10, 200));
        assert_eq!(t.update(k.clone(), false, 15.0, 200.0, Some(1005.0), 105.0, 1005.0), (15, 200));

        // Seek while paused to 95s (fresh) -> updates immediately
        assert_eq!(t.update(k.clone(), false, 95.0, 200.0, Some(1010.0), 110.0, 1010.0), (95, 200));

        // Seek while playing to 150s (fresh, 0.5s old) -> snaps cleanly to 150
        assert_eq!(t.update(k.clone(), true, 95.0, 200.0, Some(1012.0), 112.0, 1012.0), (95, 200));
        assert_eq!(t.update(k, true, 150.0, 200.0, Some(1014.5), 115.0, 1015.0), (150, 200));
    }
}
