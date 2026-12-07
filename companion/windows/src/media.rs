//! WinRT GlobalSystemMediaTransportControls (SMTC) event-driven media provider.

use std::sync::{Arc, Condvar, Mutex};
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

use windows::core::{Interface, HSTRING};
use windows::Foundation::{
    AsyncOperationCompletedHandler, AsyncStatus, EventRegistrationToken, IAsyncOperation,
    IClosable, TypedEventHandler,
};
use windows::Media::Control::{
    CurrentSessionChangedEventArgs, GlobalSystemMediaTransportControlsSession,
    GlobalSystemMediaTransportControlsSessionManager,
    GlobalSystemMediaTransportControlsSessionPlaybackStatus, MediaPropertiesChangedEventArgs,
    PlaybackInfoChangedEventArgs, SessionsChangedEventArgs, TimelinePropertiesChangedEventArgs,
};
use windows::Storage::Streams::{DataReader, IInputStream, IRandomAccessStreamReference};

use crate::art::{rgba84_to_rgb565, WicConverter};
use crate::audio::WasapiVolume;
use crate::timeline::{classify_source, TimelineTracker, TrackKey};

// Windows FILETIME ticks (100ns) between 1601-01-01 and 1970-01-01.
const UNIX_EPOCH_1601_TICKS: i64 = 116_444_736_000_000_000;
const YEAR_2000_UNIX_S: f64 = 946_684_800.0;

#[derive(Clone, Debug)]
pub struct MediaState {
    pub title: String,
    pub artist: String,
    pub source: &'static str,
    pub playing: bool,
    pub position: u32,
    pub duration: u32,
    pub volume: Option<u8>,
    pub muted: Option<bool>,
}

impl Default for MediaState {
    fn default() -> Self {
        Self {
            title: String::new(),
            artist: String::new(),
            source: "none",
            playing: false,
            position: 0,
            duration: 0,
            volume: None,
            muted: None,
        }
    }
}

pub enum ArtUpdate {
    Unchanged,
    Clear,
    Rgb565(Vec<u8>),
}

#[derive(Default)]
struct WakeState {
    woken: bool,
    invalidate_art: bool,
    rebind_session: bool,
    rx_closed: bool,
    fast_wake_at: Vec<Instant>,
}

#[derive(Clone)]
pub struct WakeHub {
    inner: Arc<(Mutex<WakeState>, Condvar)>,
}

impl WakeHub {
    pub fn new() -> Self {
        Self {
            inner: Arc::new((Mutex::new(WakeState::default()), Condvar::new())),
        }
    }

    pub fn notify_event(&self, invalidate_art: bool, rebind_session: bool) {
        let (lock, cv) = &*self.inner;
        if let Ok(mut st) = lock.lock() {
            st.woken = true;
            if invalidate_art {
                st.invalidate_art = true;
            }
            if rebind_session {
                st.rebind_session = true;
            }
            cv.notify_all();
        }
    }

    pub fn notify_rx_closed(&self) {
        let (lock, cv) = &*self.inner;
        if let Ok(mut st) = lock.lock() {
            st.rx_closed = true;
            st.woken = true;
            cv.notify_all();
        }
    }

    pub fn schedule_action_wakeups(&self) {
        let now = Instant::now();
        let (lock, cv) = &*self.inner;
        if let Ok(mut st) = lock.lock() {
            st.fast_wake_at = vec![
                now + Duration::from_millis(80),
                now + Duration::from_millis(300),
            ];
            st.woken = true;
            cv.notify_all();
        }
    }

    pub fn is_rx_closed(&self) -> bool {
        let (lock, _) = &*self.inner;
        lock.lock().map(|st| st.rx_closed).unwrap_or(true)
    }

    pub fn take_invalidate_art(&self) -> bool {
        let (lock, _) = &*self.inner;
        if let Ok(mut st) = lock.lock() {
            let v = st.invalidate_art;
            st.invalidate_art = false;
            v
        } else {
            false
        }
    }

    pub fn take_rebind_session(&self) -> bool {
        let (lock, _) = &*self.inner;
        if let Ok(mut st) = lock.lock() {
            let v = st.rebind_session;
            st.rebind_session = false;
            v
        } else {
            false
        }
    }

    pub fn next_fast_wake(&self, now: Instant) -> Option<Instant> {
        let (lock, _) = &*self.inner;
        if let Ok(mut st) = lock.lock() {
            while let Some(&t) = st.fast_wake_at.first() {
                if now >= t {
                    st.fast_wake_at.remove(0);
                } else {
                    return Some(t);
                }
            }
        }
        None
    }

    pub fn wait_timeout(&self, max_wait: Duration) {
        let (lock, cv) = &*self.inner;
        if let Ok(mut st) = lock.lock() {
            if st.woken || st.rx_closed {
                st.woken = false;
                return;
            }
            if let Ok((mut g, _)) = cv.wait_timeout(st, max_wait) {
                g.woken = false;
            }
        }
    }
}

fn wait_async<T: windows::core::RuntimeType + Clone>(
    op: &IAsyncOperation<T>,
    timeout: Duration,
) -> Option<T> {
    if let Ok(st) = op.Status() {
        if st == AsyncStatus::Completed {
            return op.GetResults().ok();
        }
        if st != AsyncStatus::Started {
            return None;
        }
    }
    let pair = Arc::new((Mutex::new(false), Condvar::new()));
    let pair2 = Arc::clone(&pair);
    let handler = AsyncOperationCompletedHandler::new(move |_sender, _status| {
        let (lock, cv) = &*pair2;
        if let Ok(mut done) = lock.lock() {
            *done = true;
            cv.notify_all();
        }
        Ok(())
    });
    if op.SetCompleted(&handler).is_err() {
        return None;
    }
    let (lock, cv) = &*pair;
    let deadline = Instant::now() + timeout;
    let mut done = lock.lock().ok()?;
    while !*done {
        let rem = deadline.saturating_duration_since(Instant::now());
        if rem.is_zero() {
            return None;
        }
        let (g, res) = cv.wait_timeout(done, rem).ok()?;
        done = g;
        if res.timed_out() && !*done {
            return None;
        }
    }
    op.GetResults().ok()
}

pub struct WindowsMediaProvider {
    manager: Option<GlobalSystemMediaTransportControlsSessionManager>,
    tok_sessions: Option<EventRegistrationToken>,
    tok_current: Option<EventRegistrationToken>,
    ev_session: Option<GlobalSystemMediaTransportControlsSession>,
    ev_app_id: String,
    tok_pb: Option<EventRegistrationToken>,
    tok_props: Option<EventRegistrationToken>,
    tok_tl: Option<EventRegistrationToken>,
    last_playing_app_id: String,
    cached_meta: Option<(String, String, String, &'static str)>,
    timeline: TimelineTracker,
    art_key: Option<TrackKey>,
    art_retry_done: bool,
    volume: WasapiVolume,
    wic: Option<WicConverter>,
    wake: WakeHub,
    start_mono: Instant,
}

impl WindowsMediaProvider {
    pub fn new(wake: WakeHub, start_mono: Instant) -> Self {
        Self {
            manager: None,
            tok_sessions: None,
            tok_current: None,
            ev_session: None,
            ev_app_id: String::new(),
            tok_pb: None,
            tok_props: None,
            tok_tl: None,
            last_playing_app_id: String::new(),
            cached_meta: None,
            timeline: TimelineTracker::new(),
            art_key: None,
            art_retry_done: false,
            volume: WasapiVolume::new(),
            wic: WicConverter::new(),
            wake,
            start_mono,
        }
    }

    fn ensure_smtc(&mut self) -> Option<GlobalSystemMediaTransportControlsSessionManager> {
        if self.manager.is_none() {
            let op = GlobalSystemMediaTransportControlsSessionManager::RequestAsync().ok()?;
            let mgr = wait_async(&op, Duration::from_secs(2))?;

            let w1 = self.wake.clone();
            let h1 = TypedEventHandler::<
                GlobalSystemMediaTransportControlsSessionManager,
                SessionsChangedEventArgs,
            >::new(move |_s, _a| {
                w1.notify_event(false, true);
                Ok(())
            });
            self.tok_sessions = mgr.SessionsChanged(&h1).ok();

            let w2 = self.wake.clone();
            let h2 = TypedEventHandler::<
                GlobalSystemMediaTransportControlsSessionManager,
                CurrentSessionChangedEventArgs,
            >::new(move |_s, _a| {
                w2.notify_event(true, true);
                Ok(())
            });
            self.tok_current = mgr.CurrentSessionChanged(&h2).ok();

            self.manager = Some(mgr);
        }
        self.manager.clone()
    }

    fn detach_session_events(&mut self) {
        if let Some(s) = self.ev_session.take() {
            if let Some(tok) = self.tok_pb.take() {
                let _ = s.RemovePlaybackInfoChanged(tok);
            }
            if let Some(tok) = self.tok_props.take() {
                let _ = s.RemoveMediaPropertiesChanged(tok);
            }
            if let Some(tok) = self.tok_tl.take() {
                let _ = s.RemoveTimelinePropertiesChanged(tok);
            }
        }
        self.ev_app_id.clear();
        self.tok_pb = None;
        self.tok_props = None;
        self.tok_tl = None;
    }

    fn attach_session_events(&mut self, session: Option<&GlobalSystemMediaTransportControlsSession>) {
        let rebind = self.wake.take_rebind_session();
        let new_id = session
            .and_then(|s| s.SourceAppUserModelId().ok())
            .map(|h| h.to_string_lossy())
            .unwrap_or_default();

        if !rebind && self.ev_session.is_some() && session.is_some() && self.ev_app_id == new_id {
            return;
        }
        self.detach_session_events();
        let Some(s) = session.cloned() else {
            return;
        };

        let w1 = self.wake.clone();
        let h_pb = TypedEventHandler::<
            GlobalSystemMediaTransportControlsSession,
            PlaybackInfoChangedEventArgs,
        >::new(move |_s, _a| {
            w1.notify_event(false, false);
            Ok(())
        });
        self.tok_pb = s.PlaybackInfoChanged(&h_pb).ok();

        let w2 = self.wake.clone();
        let h_pr = TypedEventHandler::<
            GlobalSystemMediaTransportControlsSession,
            MediaPropertiesChangedEventArgs,
        >::new(move |_s, _a| {
            w2.notify_event(true, false);
            Ok(())
        });
        self.tok_props = s.MediaPropertiesChanged(&h_pr).ok();

        let w3 = self.wake.clone();
        let h_tl = TypedEventHandler::<
            GlobalSystemMediaTransportControlsSession,
            TimelinePropertiesChangedEventArgs,
        >::new(move |_s, _a| {
            w3.notify_event(false, false);
            Ok(())
        });
        self.tok_tl = s.TimelinePropertiesChanged(&h_tl).ok();

        self.ev_app_id = new_id;
        self.ev_session = Some(s);
    }

    fn pick_session(
        &self,
        mgr: &GlobalSystemMediaTransportControlsSessionManager,
    ) -> Option<GlobalSystemMediaTransportControlsSession> {
        let playing_enum = GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing;
        let cur = mgr.GetCurrentSession().ok();
        if let Some(ref c) = cur {
            if let Ok(pb) = c.GetPlaybackInfo() {
                if pb.PlaybackStatus().ok() == Some(playing_enum) {
                    return cur;
                }
            }
        }

        let mut sessions = Vec::new();
        if let Ok(vec) = mgr.GetSessions() {
            for s in vec {
                sessions.push(s);
            }
        }

        for s in &sessions {
            if let Ok(pb) = s.GetPlaybackInfo() {
                if pb.PlaybackStatus().ok() == Some(playing_enum) {
                    return Some(s.clone());
                }
            }
        }

        if !self.last_playing_app_id.is_empty() {
            for s in &sessions {
                if let Ok(id) = s.SourceAppUserModelId() {
                    if id.to_string_lossy() == self.last_playing_app_id {
                        return Some(s.clone());
                    }
                }
            }
        }

        cur.or_else(|| sessions.into_iter().next())
    }

    fn read_thumbnail(&self, thumb_ref: &IRandomAccessStreamReference) -> Option<Vec<u8>> {
        let op = thumb_ref.OpenReadAsync().ok()?;
        let stream = wait_async(&op, Duration::from_secs(2))?;
        let size = stream.Size().ok()?;
        if size == 0 || size > 4_000_000 {
            if let Ok(c) = stream.cast::<IClosable>() {
                let _ = c.Close();
            }
            return None;
        }
        let in_stream: IInputStream = stream.cast().ok()?;
        let reader = DataReader::CreateDataReader(&in_stream).ok()?;
        let load_op = reader.LoadAsync(size as u32).ok()?;
        let loaded = load_op.get().unwrap_or(0);
        let res = if loaded > 0 {
            let mut buf = vec![0u8; loaded as usize];
            if reader.ReadBytes(&mut buf).is_ok() {
                Some(buf)
            } else {
                None
            }
        } else {
            None
        };
        if let Ok(c) = reader.cast::<IClosable>() {
            let _ = c.Close();
        }
        if let Ok(c) = stream.cast::<IClosable>() {
            let _ = c.Close();
        }
        res
    }

    pub fn poll(&mut self, debug: bool, quiet: bool) -> (MediaState, ArtUpdate) {
        if self.wake.take_invalidate_art() {
            self.art_key = None;
            self.art_retry_done = false;
        }

        let mut state = MediaState::default();
        let (vol, muted) = self.volume.read();
        state.volume = vol;
        state.muted = muted;

        let mut art_out = ArtUpdate::Unchanged;

        let session = {
            let Some(mgr) = self.ensure_smtc() else {
                return (state, art_out);
            };
            self.pick_session(&mgr)
        };
        self.attach_session_events(session.as_ref());

        let Some(session) = session else {
            self.cached_meta = None;
            self.timeline.reset();
            if self.art_key.is_some() {
                self.art_key = None;
                self.art_retry_done = false;
                art_out = ArtUpdate::Clear;
            }
            return (state, art_out);
        };

        let app_id = session
            .SourceAppUserModelId()
            .map(|h| h.to_string_lossy())
            .unwrap_or_default();
        if let Ok(pb) = session.GetPlaybackInfo() {
            state.playing = pb.PlaybackStatus().ok()
                == Some(GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing);
        }
        if state.playing {
            self.last_playing_app_id = app_id.clone();
        }

        let props_opt = session
            .TryGetMediaPropertiesAsync()
            .ok()
            .and_then(|op| wait_async(&op, Duration::from_secs(2)));

        if let Some(ref props) = props_opt {
            state.title = props
                .Title()
                .map(|h: HSTRING| h.to_string_lossy())
                .unwrap_or_default();
            state.artist = props
                .Artist()
                .map(|h: HSTRING| h.to_string_lossy())
                .unwrap_or_default();
            state.source = classify_source(&app_id, &state.title);
            self.cached_meta = Some((
                app_id.clone(),
                state.title.clone(),
                state.artist.clone(),
                state.source,
            ));
        } else if let Some((ref c_app, ref c_title, ref c_artist, c_src)) = self.cached_meta {
            if c_app == &app_id {
                state.title = c_title.clone();
                state.artist = c_artist.clone();
                state.source = c_src;
            }
        }

        let key = TrackKey::new(&app_id, &state.title, &state.artist);
        let now_mono = self.start_mono.elapsed().as_secs_f64();
        let now_utc = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map(|d| d.as_secs_f64())
            .unwrap_or(0.0);

        if let Ok(tl) = session.GetTimelineProperties() {
            let start_t = tl.StartTime().map(|t| t.Duration).unwrap_or(0);
            let end_t = tl.EndTime().map(|t| t.Duration).unwrap_or(0);
            let pos_t = tl.Position().map(|t| t.Duration).unwrap_or(0);
            let dur_f = ((end_t - start_t) as f64) / 10_000_000.0;
            let pos_f = ((pos_t - start_t) as f64) / 10_000_000.0;
            let upd_utc_s = tl.LastUpdatedTime().ok().and_then(|dt| {
                if dt.UniversalTime > UNIX_EPOCH_1601_TICKS {
                    let s = ((dt.UniversalTime - UNIX_EPOCH_1601_TICKS) as f64) / 10_000_000.0;
                    if s > YEAR_2000_UNIX_S {
                        Some(s)
                    } else {
                        None
                    }
                } else {
                    None
                }
            });
            let (p, d) = self.timeline.update(
                key.clone(),
                state.playing,
                pos_f,
                dur_f,
                upd_utc_s,
                now_mono,
                now_utc,
            );
            state.position = p;
            state.duration = d;
            if debug && !quiet {
                let age_str = match upd_utc_s {
                    Some(u) => format!("{:.1}s", now_utc - u),
                    None => "none".to_string(),
                };
                println!(
                    "[dbg] app={app_id:?} play={} raw=({pos_f:.1}/{dur_f:.1}) upd_age={age_str} -> out=({p}/{d})",
                    state.playing
                );
            }
        } else {
            let (p, d) =
                self.timeline
                    .update(key.clone(), state.playing, 0.0, 0.0, None, now_mono, now_utc);
            state.position = p;
            state.duration = d;
        }

        if let Some(ref props) = props_opt {
            let thumb_opt = props.Thumbnail().ok();
            let need_art = (self.art_key.as_ref() != Some(&key))
                || (!self.art_retry_done && thumb_opt.is_some());
            if need_art {
                if let Some(ref wic) = self.wic {
                    let had_prev_art = self.art_key.is_some();
                    self.art_key = Some(key);
                    if let Some(thumb_ref) = thumb_opt {
                        if let Some(raw) = self.read_thumbnail(&thumb_ref) {
                            if let Some(rgb565) = wic.convert_to_rgb565(&raw) {
                                art_out = ArtUpdate::Rgb565(rgb565);
                            } else if had_prev_art {
                                art_out = ArtUpdate::Clear;
                            }
                        } else if had_prev_art {
                            art_out = ArtUpdate::Clear;
                        }
                        self.art_retry_done = true;
                    } else {
                        if had_prev_art {
                            art_out = ArtUpdate::Clear;
                        }
                        self.art_retry_done = false;
                    }
                } else {
                    let _ = rgba84_to_rgb565(&[]);
                }
            }
        }

        (state, art_out)
    }
}

impl Drop for WindowsMediaProvider {
    fn drop(&mut self) {
        self.detach_session_events();
        if let Some(mgr) = self.manager.take() {
            if let Some(tok) = self.tok_sessions.take() {
                let _ = mgr.RemoveSessionsChanged(tok);
            }
            if let Some(tok) = self.tok_current.take() {
                let _ = mgr.RemoveCurrentSessionChanged(tok);
            }
        }
    }
}
