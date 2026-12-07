//! In-process WASAPI default render endpoint master volume & mute reader.

use windows::Win32::Media::Audio::Endpoints::IAudioEndpointVolume;
use windows::Win32::Media::Audio::{eMultimedia, eRender, IMMDeviceEnumerator, MMDeviceEnumerator};
use windows::Win32::System::Com::{CoCreateInstance, CLSCTX_INPROC_SERVER};

pub struct WasapiVolume {
    endpoint: Option<IAudioEndpointVolume>,
}

impl WasapiVolume {
    pub fn new() -> Self {
        let mut s = Self { endpoint: None };
        let _ = s.refresh();
        s
    }

    pub fn refresh(&mut self) -> bool {
        // SAFETY: COM MTA is initialized by caller before constructing WasapiVolume.
        let res: windows::core::Result<IAudioEndpointVolume> = (|| unsafe {
            let enumerator: IMMDeviceEnumerator =
                CoCreateInstance(&MMDeviceEnumerator, None, CLSCTX_INPROC_SERVER)?;
            let device = enumerator.GetDefaultAudioEndpoint(eRender, eMultimedia)?;
            device.Activate(CLSCTX_INPROC_SERVER, None)
        })();
        match res {
            Ok(ep) => {
                self.endpoint = Some(ep);
                true
            }
            Err(_) => {
                self.endpoint = None;
                false
            }
        }
    }

    pub fn read(&mut self) -> (Option<u8>, Option<bool>) {
        for attempt in 0..2 {
            if self.endpoint.is_none() && !self.refresh() {
                return (None, None);
            }
            if let Some(ep) = &self.endpoint {
                // SAFETY: valid IAudioEndpointVolume COM pointer.
                let vol_res = unsafe { ep.GetMasterVolumeLevelScalar() };
                let mute_res = unsafe { ep.GetMute() };
                if let (Ok(scalar), Ok(mute_b)) = (vol_res, mute_res) {
                    let pct = (scalar * 100.0).round().clamp(0.0, 100.0) as u8;
                    return (Some(pct), Some(mute_b.as_bool()));
                }
            }
            if attempt == 0 {
                self.endpoint = None;
            }
        }
        (None, None)
    }
}
