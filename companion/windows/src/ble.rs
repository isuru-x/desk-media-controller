//! Windows BLE connection gate via SetupAPI (`BTHLE` + `DEVPKEY_Device_IsConnected`)
//! and Process Working Set trimming via `psapi::EmptyWorkingSet`.

use std::ffi::c_void;

use windows::core::{w, GUID, PCWSTR};
use windows::Win32::Devices::DeviceAndDriverInstallation::{
    SetupDiDestroyDeviceInfoList, SetupDiEnumDeviceInfo, SetupDiGetClassDevsW,
    SetupDiGetDevicePropertyW, SetupDiGetDeviceRegistryPropertyW, DIGCF_ALLCLASSES, DIGCF_PRESENT,
    HDEVINFO, SPDRP_DEVICEDESC, SPDRP_FRIENDLYNAME, SP_DEVINFO_DATA,
};
use windows::Win32::Devices::Properties::{DEVPROPKEY, DEVPROPTYPE};
use windows::Win32::Foundation::HWND;
use windows::Win32::System::ProcessStatus::EmptyWorkingSet;
use windows::Win32::System::Threading::GetCurrentProcess;

pub const DEFAULT_BLE_NAME: &str = "Desk Media Ctrl";

// DEVPKEY_Device_IsConnected: {83DA6326-97A6-4088-9453-A1923F573B29}, pid 15
const DEVPKEY_IS_CONNECTED: DEVPROPKEY = DEVPROPKEY {
    fmtid: GUID::from_u128(0x83DA6326_97A6_4088_9453_A1923F573B29),
    pid: 15,
};

struct DevInfoGuard(HDEVINFO);

impl Drop for DevInfoGuard {
    fn drop(&mut self) {
        if !self.0.is_invalid() && self.0 .0 != 0 {
            // SAFETY: handle obtained from SetupDiGetClassDevsW.
            unsafe {
                let _ = SetupDiDestroyDeviceInfoList(self.0);
            }
        }
    }
}

fn decode_utf16_z(bytes: &[u8]) -> String {
    let mut u16s = Vec::with_capacity(bytes.len() / 2);
    for pair in bytes.chunks_exact(2) {
        let v = u16::from_le_bytes([pair[0], pair[1]]);
        if v == 0 {
            break;
        }
        u16s.push(v);
    }
    String::from_utf16_lossy(&u16s).trim().to_string()
}

pub fn list_ble_devices() -> Vec<(String, bool)> {
    // SAFETY: Standard SetupAPI enumeration of BTHLE device nodes.
    let Ok(hdev) = (unsafe {
        SetupDiGetClassDevsW(
            None,
            PCWSTR(w!("BTHLE").as_ptr()),
            HWND::default(),
            DIGCF_ALLCLASSES | DIGCF_PRESENT,
        )
    }) else {
        return Vec::new();
    };
    if hdev.is_invalid() || hdev.0 == 0 {
        return Vec::new();
    }
    let _guard = DevInfoGuard(hdev);

    let mut out = Vec::new();
    let mut dd = SP_DEVINFO_DATA {
        cbSize: std::mem::size_of::<SP_DEVINFO_DATA>() as u32,
        ..Default::default()
    };
    let mut name_buf = [0u8; 512];
    let mut idx = 0u32;

    while unsafe { SetupDiEnumDeviceInfo(hdev, idx, &mut dd) }.is_ok() {
        idx += 1;
        let mut name = String::new();
        for prop in [SPDRP_FRIENDLYNAME, SPDRP_DEVICEDESC] {
            let mut req_sz = 0u32;
            let mut reg_ty = 0u32;
            if unsafe {
                SetupDiGetDeviceRegistryPropertyW(
                    hdev,
                    &dd,
                    prop,
                    Some(&mut reg_ty),
                    Some(&mut name_buf),
                    Some(&mut req_sz),
                )
            }
            .is_ok()
            {
                let parsed = decode_utf16_z(&name_buf[..name_buf.len().min(req_sz as usize)]);
                if !parsed.is_empty() {
                    name = parsed;
                    break;
                }
            }
        }
        if name.is_empty() {
            continue;
        }

        let mut ptype = DEVPROPTYPE(0);
        let mut conn_byte = [0u8; 1];
        let mut req_sz = 0u32;
        let ok = unsafe {
            SetupDiGetDevicePropertyW(
                hdev,
                &dd,
                &DEVPKEY_IS_CONNECTED,
                &mut ptype,
                Some(&mut conn_byte),
                Some(&mut req_sz),
                0,
            )
        }
        .is_ok();
        out.push((name, ok && conn_byte[0] != 0));
    }

    out
}

pub fn is_ble_connected(target_name: &str) -> bool {
    let target = target_name.trim().to_ascii_lowercase();
    if target.is_empty() {
        return true;
    }
    list_ble_devices()
        .into_iter()
        .any(|(name, conn)| conn && name.to_ascii_lowercase().contains(&target))
}

pub fn print_ble_diagnostics(target_name: &str) -> i32 {
    let target = target_name.trim();
    let target_low = target.to_ascii_lowercase();
    println!("Platform: win32 (native) | Looking for BLE device: '{target}'");
    let devs = list_ble_devices();
    if devs.is_empty() {
        println!("No Windows BTHLE devices found (is Bluetooth on and paired?).");
    }
    let mut matched = false;
    for (name, conn) in &devs {
        let tag = if *conn { "CONNECTED" } else { "disconnected" };
        let is_match = !target_low.is_empty() && name.to_ascii_lowercase().contains(&target_low);
        if is_match && *conn {
            matched = true;
        }
        let mark = if is_match { " <-- MATCH" } else { "" };
        println!("  - {name:?}: {tag}{mark}");
    }
    println!(
        "Result: {}",
        if matched || target_low.is_empty() {
            "CONNECTED"
        } else {
            "NOT CONNECTED"
        }
    );
    if matched || target_low.is_empty() {
        0
    } else {
        1
    }
}

pub fn trim_working_set() {
    // SAFETY: GetCurrentProcess() returns pseudo-handle -1 valid for EmptyWorkingSet.
    unsafe {
        let _ = EmptyWorkingSet(GetCurrentProcess());
    }
}

#[allow(dead_code)]
fn _unused(_p: *const c_void) {}
