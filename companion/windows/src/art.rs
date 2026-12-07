//! In-process Windows Imaging Component (WIC) album art decoder/scaler -> 84x84 RGB565.

use std::ptr;

use windows::Win32::Graphics::Imaging::{
    CLSID_WICImagingFactory, GUID_WICPixelFormat32bppRGBA, IWICBitmapSource, IWICImagingFactory,
    WICBitmapDitherTypeNone, WICBitmapInterpolationModeFant, WICBitmapInterpolationModeLinear,
    WICBitmapPaletteTypeCustom, WICDecodeMetadataCacheOnDemand, WICRect,
};
use windows::Win32::System::Com::{CoCreateInstance, CLSCTX_INPROC_SERVER};

pub const ART_W: u32 = 84;
pub const ART_H: u32 = 84;
pub const ART_RGB565_LEN: usize = (ART_W as usize) * (ART_H as usize) * 2;
pub const ART_BG_RGB: (u8, u8, u8) = (26, 32, 48); // #1A2030 card background

/// Alpha-composites 84x84 straight RGBA pixels onto `#1A2030` and packs little-endian RGB565.
pub fn rgba84_to_rgb565(rgba: &[u8]) -> Option<Vec<u8>> {
    if rgba.len() < (ART_W as usize) * (ART_H as usize) * 4 {
        return None;
    }
    let (bg_r, bg_g, bg_b) = (ART_BG_RGB.0 as u16, ART_BG_RGB.1 as u16, ART_BG_RGB.2 as u16);
    let mut out = Vec::with_capacity(ART_RGB565_LEN);
    for px in rgba[..((ART_W as usize) * (ART_H as usize) * 4)].chunks_exact(4) {
        let (mut r, mut g, mut b, a) = (px[0] as u16, px[1] as u16, px[2] as u16, px[3] as u16);
        if a != 255 {
            let inv = 255 - a;
            r = (r * a + bg_r * inv + 127) / 255;
            g = (g * a + bg_g * inv + 127) / 255;
            b = (b * a + bg_b * inv + 127) / 255;
        }
        let val: u16 = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3);
        out.push((val & 0xFF) as u8);
        out.push((val >> 8) as u8);
    }
    Some(out)
}

pub struct WicConverter {
    factory: IWICImagingFactory,
}

impl WicConverter {
    pub fn new() -> Option<Self> {
        // SAFETY: COM MTA is already initialized by caller before constructing WicConverter.
        let factory: IWICImagingFactory =
            unsafe { CoCreateInstance(&CLSID_WICImagingFactory, None, CLSCTX_INPROC_SERVER) }
                .ok()?;
        Some(Self { factory })
    }

    pub fn convert_to_rgb565(&self, raw: &[u8]) -> Option<Vec<u8>> {
        if raw.is_empty() {
            return None;
        }
        unsafe {
            let stream = self.factory.CreateStream().ok()?;
            stream.InitializeFromMemory(raw).ok()?;

            let decoder = self
                .factory
                .CreateDecoderFromStream(&stream, ptr::null(), WICDecodeMetadataCacheOnDemand)
                .ok()?;
            let frame = decoder.GetFrame(0).ok()?;

            let mut w = 0u32;
            let mut h = 0u32;
            frame.GetSize(&mut w, &mut h).ok()?;
            if w == 0 || h == 0 {
                return None;
            }

            let mut source: IWICBitmapSource = frame.into();

            if w != h {
                let side = w.min(h);
                let x = ((w - side) / 2) as i32;
                let y = ((h - side) / 2) as i32;
                let rect = WICRect {
                    X: x,
                    Y: y,
                    Width: side as i32,
                    Height: side as i32,
                };
                let clipper = self.factory.CreateBitmapClipper().ok()?;
                clipper.Initialize(&source, &rect).ok()?;
                source = clipper.into();
            }

            let scaler = self.factory.CreateBitmapScaler().ok()?;
            if scaler
                .Initialize(&source, ART_W, ART_H, WICBitmapInterpolationModeFant)
                .is_err()
            {
                scaler
                    .Initialize(&source, ART_W, ART_H, WICBitmapInterpolationModeLinear)
                    .ok()?;
            }
            let scaled_src: IWICBitmapSource = scaler.into();

            let converter = self.factory.CreateFormatConverter().ok()?;
            converter
                .Initialize(
                    &scaled_src,
                    &GUID_WICPixelFormat32bppRGBA,
                    WICBitmapDitherTypeNone,
                    None,
                    0.0,
                    WICBitmapPaletteTypeCustom,
                )
                .ok()?;

            let stride = ART_W * 4;
            let mut rgba = vec![0u8; (stride * ART_H) as usize];
            converter.CopyPixels(ptr::null(), stride, &mut rgba).ok()?;
            rgba84_to_rgb565(&rgba)
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_rgba84_to_rgb565() {
        let mut rgba = vec![0u8; (ART_W as usize) * (ART_H as usize) * 4];
        // Pixel 0: opaque pure red (255,0,0,255) -> RGB565 0xF800 -> LE [0x00, 0xF8]
        rgba[0] = 255;
        rgba[3] = 255;
        // Pixel 1: opaque pure green (0,255,0,255) -> RGB565 0x07E0 -> LE [0xE0, 0x07]
        rgba[5] = 255;
        rgba[7] = 255;
        // Pixel 2: opaque pure blue (0,0,255,255) -> RGB565 0x001F -> LE [0x1F, 0x00]
        rgba[10] = 255;
        rgba[11] = 255;
        // Pixel 3+: transparent (0,0,0,0) -> #1A2030 = (26,32,48) -> ((26&0xF8)<<8)|((32&0xFC)<<3)|(48>>3) = 0x1800|0x0100|0x0006 = 0x1906 -> LE [0x06, 0x19]

        let out = rgba84_to_rgb565(&rgba).unwrap();
        assert_eq!(out.len(), ART_RGB565_LEN);
        assert_eq!(&out[0..2], &[0x00, 0xF8]);
        assert_eq!(&out[2..4], &[0xE0, 0x07]);
        assert_eq!(&out[4..6], &[0x1F, 0x00]);
        assert_eq!(&out[6..8], &[0x06, 0x19]);
    }
}
