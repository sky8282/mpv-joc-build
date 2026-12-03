use std::cell::RefCell;
use std::ffi::CStr;
use std::os::raw::c_char;

use joc_core::sofa_binaural::head_rotation;
use joc_core::stream::{BinauralProfile, Mode, Stream, StreamConfig, StreamInfo};

mod embedded_hrtf {
    include!(concat!(env!("OUT_DIR"), "/embedded_hrtf.rs"));
}

/// macOS 次级 pthread 默认栈仅 512KB；joc-core 内部 QMF/Binaural 结构体
/// 含数 MB 定长数组，初始化与重置在 16MB 临时线程栈上完成可彻底杜绝栈溢出。
const BIG_STACK_BYTES: usize = 16 * 1024 * 1024;

/// 15 个对象三维坐标 (45) + 16 路 RMS 电平 (16) + 听者位置 (3) = 64 floats
pub const SCENE_FLOATS: usize = 15 * 3 + 16 + 3;

thread_local! {
    static LAST_ERROR: RefCell<Vec<u8>> = const { RefCell::new(Vec::new()) };
}

fn set_error(message: impl Into<String>) {
    let text = message.into();
    LAST_ERROR.with(|slot| {
        let mut buf = slot.borrow_mut();
        buf.clear();
        buf.reserve(text.len() + 1);
        for b in text.bytes() {
            buf.push(if b == 0 { b' ' } else { b });
        }
        buf.push(0);
    });
}

fn report(error: impl core::fmt::Display) -> i32 {
    set_error(error.to_string());
    -1
}

fn run_on_big_stack<T, F>(f: F) -> Result<T, String>
where
    T: Send + 'static,
    F: FnOnce() -> T + Send + 'static,
{
    let handle = std::thread::Builder::new()
        .name("joc-native-stack".into())
        .stack_size(BIG_STACK_BYTES)
        .spawn(f)
        .map_err(|e| format!("failed to spawn big-stack thread: {e}"))?;
    handle
        .join()
        .map_err(|_| "big-stack thread panicked".to_string())
}

struct SendStreamPtr(*mut Stream);
unsafe impl Send for SendStreamPtr {}

#[no_mangle]
pub extern "C" fn joc_version() -> u32 {
    2
}

#[no_mangle]
pub extern "C" fn joc_error_ptr() -> *const u8 {
    LAST_ERROR.with(|slot| {
        let buf = slot.borrow();
        if buf.is_empty() {
            b"\0".as_ptr()
        } else {
            buf.as_ptr()
        }
    })
}

#[no_mangle]
pub extern "C" fn joc_error_len() -> usize {
    LAST_ERROR.with(|slot| slot.borrow().len().saturating_sub(1))
}

#[no_mangle]
pub extern "C" fn joc_last_error_cstr() -> *const c_char {
    joc_error_ptr() as *const c_char
}

fn open_with_bytes(
    mode: u32,
    gain_db: f64,
    profile: u32,
    object_delay: u32,
    tail_seconds: f64,
    hrtf: Option<Vec<u8>>,
    speaker_layout: String,
) -> *mut Stream {
    let profile = match profile {
        0 => BinauralProfile::Near,
        2 => BinauralProfile::Far,
        _ => BinauralProfile::Mid,
    };
    let stream_mode = match mode {
        1 => Mode::Binaural,
        2 => Mode::Objects16,
        _ => Mode::Speaker,
    };
    let config = StreamConfig {
        mode: stream_mode,
        speaker_layout,
        gain_db,
        object_delay_samples: object_delay,
        tail_seconds,
        binaural_profile: profile,
        hrtf,
    };

    match run_on_big_stack(move || Stream::new(config).map(Box::new).map_err(|e| e.to_string())) {
        Ok(Ok(stream)) => Box::into_raw(stream),
        Ok(Err(error)) | Err(error) => {
            set_error(error);
            std::ptr::null_mut()
        }
    }
}

unsafe fn parse_layout_arg(layout: *const c_char) -> Result<String, ()> {
    if layout.is_null() {
        return Ok(String::from("2.0"));
    }
    let Ok(s) = CStr::from_ptr(layout).to_str() else {
        set_error("invalid UTF-8 in layout");
        return Err(());
    };
    let trimmed = s.trim();
    if trimmed.is_empty() {
        Ok(String::from("2.0"))
    } else {
        Ok(trimmed.to_string())
    }
}

#[no_mangle]
pub unsafe extern "C" fn joc_open_ex(
    mode: u32,
    gain_db: f64,
    profile: u32,
    object_delay: u32,
    tail_seconds: f64,
    hrtf: *const u8,
    hrtf_len: usize,
    layout: *const c_char,
) -> *mut Stream {
    let Ok(speaker_layout) = parse_layout_arg(layout) else {
        return std::ptr::null_mut();
    };
    let hrtf_bytes = if hrtf.is_null() || hrtf_len == 0 {
        None
    } else {
        Some(std::slice::from_raw_parts(hrtf, hrtf_len).to_vec())
    };
    open_with_bytes(
        mode,
        gain_db,
        profile,
        object_delay,
        tail_seconds,
        hrtf_bytes,
        speaker_layout,
    )
}

#[no_mangle]
pub unsafe extern "C" fn joc_open(
    mode: u32,
    gain_db: f64,
    profile: u32,
    object_delay: u32,
    tail_seconds: f64,
    hrtf: *const u8,
    hrtf_len: usize,
) -> *mut Stream {
    joc_open_ex(
        mode,
        gain_db,
        profile,
        object_delay,
        tail_seconds,
        hrtf,
        hrtf_len,
        std::ptr::null(),
    )
}

#[no_mangle]
pub unsafe extern "C" fn joc_open_file_ex(
    mode: u32,
    gain_db: f64,
    profile: u32,
    object_delay: u32,
    tail_seconds: f64,
    hrtf_path: *const c_char,
    layout: *const c_char,
) -> *mut Stream {
    let Ok(speaker_layout) = parse_layout_arg(layout) else {
        return std::ptr::null_mut();
    };
    let hrtf_bytes = if mode == 1 {
        let query = if hrtf_path.is_null() {
            ""
        } else {
            let Ok(path_str) = CStr::from_ptr(hrtf_path).to_str() else {
                set_error("invalid UTF-8 in hrtf_path");
                return std::ptr::null_mut();
            };
            path_str.trim()
        };

        if !query.is_empty() && std::path::Path::new(query).is_file() {
            match std::fs::read(query) {
                Ok(bytes) => Some(bytes),
                Err(err) => {
                    set_error(format!("failed to read HRTF file '{query}': {err}"));
                    return std::ptr::null_mut();
                }
            }
        } else if let Some((_name, bytes)) = embedded_hrtf::lookup_embedded_hrtf(Some(query)) {
            Some(bytes.to_vec())
        } else {
            let available = embedded_hrtf::embedded_hrtf_names();
            if available.is_empty() {
                set_error(format!("HRTF '{query}' not found and no embedded .jochrtf files were compiled in"));
            } else {
                set_error(format!("HRTF '{query}' not found; available embedded HRTFs: {available}"));
            }
            return std::ptr::null_mut();
        }
    } else {
        None
    };

    open_with_bytes(
        mode,
        gain_db,
        profile,
        object_delay,
        tail_seconds,
        hrtf_bytes,
        speaker_layout,
    )
}

#[no_mangle]
pub unsafe extern "C" fn joc_open_file(
    mode: u32,
    gain_db: f64,
    profile: u32,
    object_delay: u32,
    tail_seconds: f64,
    hrtf_path: *const c_char,
) -> *mut Stream {
    joc_open_file_ex(
        mode,
        gain_db,
        profile,
        object_delay,
        tail_seconds,
        hrtf_path,
        std::ptr::null(),
    )
}

#[no_mangle]
pub unsafe extern "C" fn joc_close(stream: *mut Stream) {
    if !stream.is_null() {
        drop(Box::from_raw(stream));
    }
}

#[no_mangle]
pub unsafe extern "C" fn joc_reset(stream: *mut Stream) -> i32 {
    if stream.is_null() {
        return report("null stream");
    }
    let ptr = SendStreamPtr(stream);
    match run_on_big_stack(move || {
        let ptr = ptr;
        (*ptr.0).reset();
    }) {
        Ok(()) => 0,
        Err(error) => report(error),
    }
}

#[no_mangle]
pub unsafe extern "C" fn joc_push_eac3(stream: *mut Stream, data: *const u8, len: usize) -> i32 {
    let Some(stream) = stream.as_mut() else {
        return report("null stream");
    };
    if data.is_null() && len > 0 {
        return report("null eac3 buffer");
    }
    let bytes = if len == 0 {
        &[]
    } else {
        std::slice::from_raw_parts(data, len)
    };
    match stream.push_eac3(bytes) {
        Ok(()) => 0,
        Err(error) => report(error),
    }
}

#[no_mangle]
pub unsafe extern "C" fn joc_push_pcm(
    stream: *mut Stream,
    pcm: *const f32,
    frames: usize,
    channels: usize,
) -> i32 {
    let Some(stream) = stream.as_mut() else {
        return report("null stream");
    };
    if pcm.is_null() && frames > 0 {
        return report("null pcm buffer");
    }
    let total = frames.saturating_mul(channels);
    let samples = if total == 0 {
        &[]
    } else {
        std::slice::from_raw_parts(pcm, total)
    };
    match stream.push_pcm(samples, channels) {
        Ok(()) => 0,
        Err(error) => report(error),
    }
}

#[no_mangle]
pub unsafe extern "C" fn joc_output_channels(stream: *const Stream) -> u32 {
    stream.as_ref().map_or(0, |s| s.info().output_channels)
}

#[no_mangle]
pub unsafe extern "C" fn joc_chmap_cstr(stream: *const Stream) -> *const c_char {
    let Some(stream) = stream.as_ref() else {
        return b"\0".as_ptr() as *const c_char;
    };
    let bytes: &[u8] = match stream.chmap() {
        "fl-fr" => b"fl-fr\0",
        "fl-fr-lfe" => b"fl-fr-lfe\0",
        "fl-fr-fc-lfe" => b"fl-fr-fc-lfe\0",
        "5.1" => b"5.1\0",
        "5.1(side)" => b"5.1(side)\0",
        "7.1" => b"7.1\0",
        "fl-fr-fc-lfe-bl-br-tfl-tfr" => b"fl-fr-fc-lfe-bl-br-tfl-tfr\0",
        "fl-fr-fc-lfe-bl-br-tfl-tfr-tbl-tbr" => b"fl-fr-fc-lfe-bl-br-tfl-tfr-tbl-tbr\0",
        "fl-fr-fc-lfe-bl-br-sl-sr-tfl-tfr" => b"fl-fr-fc-lfe-bl-br-sl-sr-tfl-tfr\0",
        "fl-fr-fc-lfe-bl-br-sl-sr-tfl-tfr-tbl-tbr" => b"fl-fr-fc-lfe-bl-br-sl-sr-tfl-tfr-tbl-tbr\0",
        "fl-fr-fc-lfe-bl-br-sl-sr-flc-frc-tfl-tfr-tbl-tbr" => b"fl-fr-fc-lfe-bl-br-sl-sr-flc-frc-tfl-tfr-tbl-tbr\0",
        "fl-fr-fc-lfe-bl-br-sl-sr-flc-frc-tfl-tfr-tsl-tsr-tbl-tbr" => b"fl-fr-fc-lfe-bl-br-sl-sr-flc-frc-tfl-tfr-tsl-tsr-tbl-tbr\0",
        _ => b"\0",
    };
    bytes.as_ptr() as *const c_char
}

#[no_mangle]
pub unsafe extern "C" fn joc_pull(stream: *mut Stream, out: *mut f32, max_frames: usize) -> i32 {
    let Some(stream) = stream.as_mut() else {
        return report("null stream");
    };
    if out.is_null() && max_frames > 0 {
        return report("null output buffer");
    }
    let chs = stream.info().output_channels as usize;
    let total = max_frames.saturating_mul(chs);
    let buffer = if total == 0 {
        &mut []
    } else {
        std::slice::from_raw_parts_mut(out, total)
    };
    match stream.pull(buffer, max_frames) {
        Ok(count) => count as i32,
        Err(error) => report(error),
    }
}

#[no_mangle]
pub unsafe extern "C" fn joc_set_gain(stream: *mut Stream, gain_db: f64) -> i32 {
    match stream.as_mut() {
        Some(stream) => {
            stream.set_gain_db(gain_db);
            0
        }
        None => report("null stream"),
    }
}

#[no_mangle]
pub unsafe extern "C" fn joc_set_controls(
    stream: *mut Stream,
    yaw: f64,
    pitch: f64,
    roll: f64,
    x: f64,
    y: f64,
    z: f64,
    focus: f64,
    height: f64,
    gains: *const f32,
) -> i32 {
    let Some(stream) = stream.as_mut() else {
        return report("null stream");
    };
    if let Some(mut controls) = stream.controls() {
        let finite = |value: f64| if value.is_finite() { value } else { 0.0 };
        controls.head = head_rotation(finite(yaw), finite(pitch), finite(roll));
        controls.walk = [finite(x), finite(y), finite(z)];
        controls.focus = focus;
        controls.height = height;
        if !gains.is_null() {
            for (slot, value) in controls
                .gains
                .iter_mut()
                .zip(std::slice::from_raw_parts(gains, 16))
            {
                *slot = f64::from(*value);
            }
        }
        stream.set_controls(&controls);
        return 0;
    }
    if !gains.is_null() {
        let mut obj_gains = [1.0f64; 16];
        for (slot, value) in obj_gains
            .iter_mut()
            .zip(std::slice::from_raw_parts(gains, 16))
        {
            *slot = f64::from(*value);
        }
        stream.set_object_gains(&obj_gains);
    }
    0
}

#[no_mangle]
pub unsafe extern "C" fn joc_scene(stream: *mut Stream, out: *mut f32) -> i32 {
    let Some(stream) = stream.as_mut() else {
        return report("null stream");
    };
    if out.is_null() {
        return report("null scene buffer");
    }
    let out = std::slice::from_raw_parts_mut(out, SCENE_FLOATS);
    if let (Some(scene), Some(controls)) = (stream.take_scene(), stream.controls()) {
        for (index, position) in scene.positions.iter().enumerate() {
            for axis in 0..3 {
                out[index * 3 + axis] = position[axis] as f32;
            }
        }
        for (index, level) in scene.levels.iter().enumerate() {
            out[45 + index] = *level as f32;
        }
        for axis in 0..3 {
            out[61 + axis] = controls.walk[axis] as f32;
        }
        return 1;
    }
    if let Some((positions, levels)) = stream.take_speaker_scene() {
        for (index, position) in positions.iter().enumerate() {
            for axis in 0..3 {
                out[index * 3 + axis] = position[axis] as f32;
            }
        }
        for (index, level) in levels.iter().enumerate() {
            out[45 + index] = *level as f32;
        }
        out[61] = 0.0;
        out[62] = 0.0;
        out[63] = 0.0;
        return 1;
    }
    0
}

#[no_mangle]
pub unsafe extern "C" fn joc_flush_pending(stream: *mut Stream) -> i32 {
    match stream.as_mut() {
        Some(stream) => match stream.flush_pending() {
            Ok(()) => 0,
            Err(error) => report(error),
        },
        None => report("null stream"),
    }
}

#[no_mangle]
pub unsafe extern "C" fn joc_buffered(stream: *mut Stream) -> i32 {
    stream
        .as_ref()
        .map_or(0, |stream| stream.buffered_frames() as i32)
}

#[no_mangle]
pub unsafe extern "C" fn joc_flush(stream: *mut Stream) -> i32 {
    match stream.as_mut() {
        Some(stream) => match stream.flush() {
            Ok(()) => 0,
            Err(error) => report(error),
        },
        None => report("null stream"),
    }
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct JocStatus {
    pub frames_in: u64,
    pub frames_out: u64,
    pub samples_in: u64,
    pub samples_out: u64,
    pub output_channels: u32,
    pub missing_joc_frames: u32,
    pub objects_clamped_frames: u32,
    pub chanmap_pair_mismatch_frames: u32,
    pub bed_mask_mismatch_frames: u32,
    pub oamd_payloads: u32,
    pub peak: f64,
    pub over_unity: u64,
    pub non_finite: u64,
    pub ended: u32,
    pub buffered_frames: u32,
    pub tail_capacity: u32,
}

fn status_of(info: StreamInfo) -> JocStatus {
    JocStatus {
        frames_in: info.frames_in,
        frames_out: info.frames_out,
        samples_in: info.samples_in,
        samples_out: info.samples_out,
        output_channels: info.output_channels,
        missing_joc_frames: info.missing_joc_frames as u32,
        objects_clamped_frames: info.objects_clamped_frames as u32,
        chanmap_pair_mismatch_frames: info.chanmap_pair_mismatch_frames as u32,
        bed_mask_mismatch_frames: info.bed_mask_mismatch_frames as u32,
        oamd_payloads: info.oamd_payloads as u32,
        peak: info.peak,
        over_unity: info.over_unity,
        non_finite: info.non_finite,
        ended: u32::from(info.ended),
        buffered_frames: 0,
        tail_capacity: 0,
    }
}

#[no_mangle]
pub unsafe extern "C" fn joc_status(stream: *mut Stream, out: *mut JocStatus) -> i32 {
    let Some(stream) = stream.as_ref() else {
        return report("null stream");
    };
    let Some(out) = out.as_mut() else {
        return report("null status");
    };
    let mut status = status_of(stream.info());
    status.buffered_frames = stream.buffered_frames() as u32;
    status.tail_capacity = stream.tail_capacity();
    *out = status;
    0
}