//! Versioned C-ABI v1 mirror of `include/edmp/provider_abi.h`, lock-free SPSC audio ring writer,
//! and panic-isolating `ffi_guard` for embedded EDMP Rust music providers.

use std::ffi::{c_char, c_void};
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::sync::atomic::{AtomicU32, AtomicU64, Ordering};

pub const EDMP_PROVIDER_ABI_VERSION: u32 = 1;

/// Opaque handle to a provider instance.
#[repr(C)]
pub struct EdmpProviderHandle {
    _private: [u8; 0],
}

/// Fixed-width result code for all C-ABI calls.
#[repr(transparent)]
#[derive(Copy, Clone, Eq, PartialEq, Debug)]
pub struct EdmpProviderResult(pub u32);

pub const EDMP_PROVIDER_OK: EdmpProviderResult = EdmpProviderResult(0);
pub const EDMP_PROVIDER_ERR_INVALID_ARG: EdmpProviderResult = EdmpProviderResult(1);
pub const EDMP_PROVIDER_ERR_UNSUPPORTED: EdmpProviderResult = EdmpProviderResult(2);
pub const EDMP_PROVIDER_ERR_NOT_AUTHENTICATED: EdmpProviderResult = EdmpProviderResult(3);
pub const EDMP_PROVIDER_ERR_NETWORK: EdmpProviderResult = EdmpProviderResult(4);
pub const EDMP_PROVIDER_ERR_RATE_LIMITED: EdmpProviderResult = EdmpProviderResult(5);
pub const EDMP_PROVIDER_ERR_AUTH_EXPIRED: EdmpProviderResult = EdmpProviderResult(6);
pub const EDMP_PROVIDER_ERR_PANICKED: EdmpProviderResult = EdmpProviderResult(7);
pub const EDMP_PROVIDER_ERR_SHUTTING_DOWN: EdmpProviderResult = EdmpProviderResult(8);
pub const EDMP_PROVIDER_ERR_INTERNAL: EdmpProviderResult = EdmpProviderResult(9);
pub const EDMP_PROVIDER_ERR_TIMEOUT: EdmpProviderResult = EdmpProviderResult(10);

pub type EdmpProviderCapabilities = u64;
pub const EDMP_CAP_SUPPORTS_SEEK: u64 = 1u64 << 0;
pub const EDMP_CAP_SUPPORTS_QUEUE_EDIT: u64 = 1u64 << 1;
pub const EDMP_CAP_SUPPORTS_SEARCH: u64 = 1u64 << 2;
pub const EDMP_CAP_SUPPORTS_LIBRARY: u64 = 1u64 << 3;
pub const EDMP_CAP_SUPPORTS_LYRICS: u64 = 1u64 << 4;
pub const EDMP_CAP_SUPPORTS_ARTWORK: u64 = 1u64 << 5;
pub const EDMP_CAP_SUPPORTS_LIKES: u64 = 1u64 << 6;
pub const EDMP_CAP_SUPPORTS_SPONSORBLOCK: u64 = 1u64 << 7;
pub const EDMP_CAP_SUPPORTS_EQ: u64 = 1u64 << 8;
pub const EDMP_CAP_SUPPORTS_OFFLINE_CACHE: u64 = 1u64 << 9;
pub const EDMP_CAP_SUPPORTS_CONNECT_DEVICE: u64 = 1u64 << 10;

pub const EDMP_REPEAT_OFF: u8 = 0;
pub const EDMP_REPEAT_ALL: u8 = 1;
pub const EDMP_REPEAT_ONE: u8 = 2;

pub const EDMP_LIKE_NONE: u8 = 0;
pub const EDMP_LIKE_LIKED: u8 = 1;
pub const EDMP_LIKE_DISLIKED: u8 = 2;

pub const EDMP_AUTH_UNAUTHENTICATED: u32 = 0;
pub const EDMP_AUTH_PENDING_DEVICE_CODE: u32 = 1;
pub const EDMP_AUTH_PENDING_LOOPBACK: u32 = 2;
pub const EDMP_AUTH_PENDING_TOKEN_INPUT: u32 = 3;
pub const EDMP_AUTH_AUTHENTICATED: u32 = 4;
pub const EDMP_AUTH_EXPIRED: u32 = 5;
pub const EDMP_AUTH_ERROR: u32 = 6;

pub const EDMP_AUTH_METHOD_AUTO: u32 = 0;
pub const EDMP_AUTH_METHOD_DEVICE_CODE: u32 = 1;
pub const EDMP_AUTH_METHOD_LOOPBACK: u32 = 2;
pub const EDMP_AUTH_METHOD_MANUAL_TOKEN: u32 = 3;

pub const EDMP_SEARCH_FILTER_ALL: u32 = 0;
pub const EDMP_SEARCH_FILTER_TRACKS: u32 = 1;
pub const EDMP_SEARCH_FILTER_ALBUMS: u32 = 2;
pub const EDMP_SEARCH_FILTER_ARTISTS: u32 = 3;
pub const EDMP_SEARCH_FILTER_PLAYLISTS: u32 = 4;

pub const EDMP_BROWSE_SECTION_HOME: u32 = 0;
pub const EDMP_BROWSE_SECTION_LIBRARY: u32 = 1;
pub const EDMP_BROWSE_SECTION_PLAYLISTS: u32 = 2;
pub const EDMP_BROWSE_SECTION_LIKED: u32 = 3;
pub const EDMP_BROWSE_SECTION_CUSTOM: u32 = 4;

pub const EDMP_ITEM_TRACK: u32 = 0;
pub const EDMP_ITEM_ALBUM: u32 = 1;
pub const EDMP_ITEM_ARTIST: u32 = 2;
pub const EDMP_ITEM_PLAYLIST: u32 = 3;
pub const EDMP_ITEM_SECTION: u32 = 4;

pub const EDMP_ARTWORK_NONE: u32 = 0;
pub const EDMP_ARTWORK_PNG: u32 = 1;
pub const EDMP_ARTWORK_JPEG: u32 = 2;
pub const EDMP_ARTWORK_RGBA8: u32 = 3;

pub const EDMP_LOG_TRACE: u32 = 0;
pub const EDMP_LOG_DEBUG: u32 = 1;
pub const EDMP_LOG_INFO: u32 = 2;
pub const EDMP_LOG_WARN: u32 = 3;
pub const EDMP_LOG_ERROR: u32 = 4;

pub const EDMP_SETTING_BOOL: u32 = 0;
pub const EDMP_SETTING_INT: u32 = 1;
pub const EDMP_SETTING_FLOAT: u32 = 2;
pub const EDMP_SETTING_ENUM: u32 = 3;
pub const EDMP_SETTING_STRING: u32 = 4;

pub const EDMP_CMD_PLAY: u32 = 0;
pub const EDMP_CMD_PAUSE: u32 = 1;
pub const EDMP_CMD_PLAY_PAUSE: u32 = 2;
pub const EDMP_CMD_STOP: u32 = 3;
pub const EDMP_CMD_NEXT: u32 = 4;
pub const EDMP_CMD_PREV: u32 = 5;
pub const EDMP_CMD_SEEK_MS: u32 = 6;
pub const EDMP_CMD_SET_VOLUME: u32 = 7;
pub const EDMP_CMD_SET_REPEAT: u32 = 8;
pub const EDMP_CMD_SET_SHUFFLE: u32 = 9;
pub const EDMP_CMD_SET_LIKE: u32 = 10;
pub const EDMP_CMD_PLAY_QUEUE_INDEX: u32 = 11;
pub const EDMP_CMD_REMOVE_QUEUE_ITEM: u32 = 12;
pub const EDMP_CMD_MOVE_QUEUE_ITEM: u32 = 13;
pub const EDMP_CMD_CLEAR_QUEUE: u32 = 14;
pub const EDMP_CMD_ENQUEUE_TRACK: u32 = 15;
pub const EDMP_CMD_SEARCH: u32 = 16;
pub const EDMP_CMD_BROWSE: u32 = 17;
pub const EDMP_CMD_PLAY_CATALOG_ITEM: u32 = 18;
pub const EDMP_CMD_BEGIN_AUTH: u32 = 19;
pub const EDMP_CMD_CANCEL_AUTH: u32 = 20;
pub const EDMP_CMD_SUBMIT_TOKEN: u32 = 21;
pub const EDMP_CMD_LOGOUT: u32 = 22;
pub const EDMP_CMD_APPLY_SETTING: u32 = 23;

#[repr(C)]
#[derive(Copy, Clone)]
pub struct EdmpProviderInfo {
    pub struct_size: u32,
    pub abi_version: u32,
    pub id: *const c_char,
    pub display_name: *const c_char,
    pub version: *const c_char,
    pub capabilities_mask: EdmpProviderCapabilities,
}

#[repr(C)]
#[derive(Copy, Clone)]
pub struct EdmpProviderInitConfig {
    pub struct_size: u32,
    pub abi_version: u32,
    pub data_dir_utf8: *const c_char,
    pub locale_utf8: *const c_char,
    pub is_wine_or_proton: u32,
    pub reserved: u32,
}

#[repr(C)]
#[derive(Copy, Clone)]
pub struct EdmpSpscRingDesc {
    pub struct_size: u32,
    pub abi_version: u32,
    pub header: *mut c_void,
    pub samples: *mut f32,
    pub capacity_frames: u32,
    pub channels: u32,
    pub initial_sample_rate: u32,
    pub reserved: u32,
}

#[repr(C)]
#[derive(Copy, Clone)]
pub struct EdmpTrackMetadata {
    pub struct_size: u32,
    pub abi_version: u32,
    pub track_id: *const c_char,
    pub title: *const c_char,
    pub artist: *const c_char,
    pub album: *const c_char,
    pub artwork_id: *const c_char,
    pub duration_ms: u64,
    pub generation: u64,
}

#[repr(C)]
#[derive(Copy, Clone)]
pub struct EdmpPlaybackState {
    pub struct_size: u32,
    pub abi_version: u32,
    pub position_ms: u64,
    pub duration_ms: u64,
    pub is_playing: u8,
    pub repeat_mode: u8,
    pub shuffle: u8,
    pub like_status: u8,
    pub volume: f32,
    pub generation: u64,
}

#[repr(C)]
#[derive(Copy, Clone)]
pub struct EdmpQueueItem {
    pub struct_size: u32,
    pub abi_version: u32,
    pub index: u32,
    pub is_current: u32,
    pub item_id: *const c_char,
    pub title: *const c_char,
    pub artist: *const c_char,
    pub album: *const c_char,
    pub duration_ms: u64,
}

#[repr(C)]
#[derive(Copy, Clone)]
pub struct EdmpSearchItem {
    pub struct_size: u32,
    pub abi_version: u32,
    pub kind: u32,
    pub reserved: u32,
    pub item_id: *const c_char,
    pub title: *const c_char,
    pub subtitle: *const c_char,
    pub duration_ms: u64,
}

#[repr(C)]
#[derive(Copy, Clone)]
pub struct EdmpAuthState {
    pub struct_size: u32,
    pub abi_version: u32,
    pub status: u32,
    pub expires_in_sec: u32,
    pub verification_uri: *const c_char,
    pub user_code: *const c_char,
    pub account_label: *const c_char,
    pub error_message: *const c_char,
}

#[repr(C)]
#[derive(Copy, Clone)]
pub struct EdmpLyricLine {
    pub struct_size: u32,
    pub abi_version: u32,
    pub time_ms: u64,
    pub text_utf8: *const c_char,
}

#[repr(C)]
#[derive(Copy, Clone)]
pub struct EdmpLyricsPayload {
    pub struct_size: u32,
    pub abi_version: u32,
    pub is_synced: u32,
    pub line_count: u32,
    pub line_stride: u32,
    pub reserved: u32,
    pub lines: *const EdmpLyricLine,
    pub source_attribution: *const c_char,
    pub generation: u64,
}

#[repr(C)]
#[derive(Copy, Clone)]
pub struct EdmpArtworkPayload {
    pub struct_size: u32,
    pub abi_version: u32,
    pub format: u32,
    pub width: u32,
    pub height: u32,
    pub reserved: u32,
    pub data: *const u8,
    pub data_len: usize,
    pub generation: u64,
}

#[repr(C)]
#[derive(Copy, Clone)]
pub struct EdmpSettingDesc {
    pub struct_size: u32,
    pub abi_version: u32,
    pub type_: u32,
    pub requires_restart: u32,
    pub key: *const c_char,
    pub label: *const c_char,
    pub current_value_utf8: *const c_char,
    pub min_value: f32,
    pub max_value: f32,
    pub enum_count: u32,
    pub reserved: u32,
    pub enum_labels: *const *const c_char,
}

#[repr(C)]
#[derive(Copy, Clone)]
pub struct EdmpCommand {
    pub struct_size: u32,
    pub abi_version: u32,
    pub type_: u32,
    pub arg_u32_a: u32,
    pub arg_u32_b: u32,
    pub reserved: u32,
    pub arg_u64: u64,
    pub request_generation: u64,
    pub arg_f32: f32,
    pub pad0: u32,
    pub str_arg_a: *const c_char,
    pub str_arg_b: *const c_char,
}

#[repr(C)]
#[derive(Copy, Clone)]
pub struct EdmpHostCallbacks {
    pub struct_size: u32,
    pub abi_version: u32,
    pub user_data: *mut c_void,
    pub now_epoch_ms: Option<unsafe extern "C" fn(user_data: *mut c_void) -> u64>,
    pub on_playback_state:
        Option<unsafe extern "C" fn(user_data: *mut c_void, state: *const EdmpPlaybackState)>,
    pub on_metadata:
        Option<unsafe extern "C" fn(user_data: *mut c_void, meta: *const EdmpTrackMetadata)>,
    pub on_queue: Option<
        unsafe extern "C" fn(
            user_data: *mut c_void,
            items: *const EdmpQueueItem,
            count: u32,
            item_stride: u32,
            queue_generation: u64,
        ),
    >,
    pub on_search_results: Option<
        unsafe extern "C" fn(
            user_data: *mut c_void,
            items: *const EdmpSearchItem,
            count: u32,
            item_stride: u32,
            continuation_token_utf8: *const c_char,
            request_generation: u64,
        ),
    >,
    pub on_browse_results: Option<
        unsafe extern "C" fn(
            user_data: *mut c_void,
            items: *const EdmpSearchItem,
            count: u32,
            item_stride: u32,
            continuation_token_utf8: *const c_char,
            request_generation: u64,
        ),
    >,
    pub on_auth_state:
        Option<unsafe extern "C" fn(user_data: *mut c_void, auth: *const EdmpAuthState)>,
    pub on_lyrics:
        Option<unsafe extern "C" fn(user_data: *mut c_void, lyrics: *const EdmpLyricsPayload)>,
    pub on_artwork:
        Option<unsafe extern "C" fn(user_data: *mut c_void, artwork: *const EdmpArtworkPayload)>,
    pub on_log: Option<
        unsafe extern "C" fn(user_data: *mut c_void, level: u32, message_utf8: *const c_char),
    >,
}

// Host callbacks are thread-safe by ABI contract.
unsafe impl Send for EdmpHostCallbacks {}
unsafe impl Sync for EdmpHostCallbacks {}

#[repr(C)]
#[derive(Copy, Clone)]
pub struct EdmpProviderVTable {
    pub struct_size: u32,
    pub abi_version: u32,
    pub get_info: Option<unsafe extern "C" fn(out_info: *mut EdmpProviderInfo) -> EdmpProviderResult>,
    pub create: Option<
        unsafe extern "C" fn(
            config: *const EdmpProviderInitConfig,
            callbacks: *const EdmpHostCallbacks,
            out_handle: *mut *mut EdmpProviderHandle,
        ) -> EdmpProviderResult,
    >,
    pub attach_ring: Option<
        unsafe extern "C" fn(
            handle: *mut EdmpProviderHandle,
            ring: *const EdmpSpscRingDesc,
        ) -> EdmpProviderResult,
    >,
    pub detach_ring:
        Option<unsafe extern "C" fn(handle: *mut EdmpProviderHandle) -> EdmpProviderResult>,
    pub send_command: Option<
        unsafe extern "C" fn(
            handle: *mut EdmpProviderHandle,
            cmd: *const EdmpCommand,
        ) -> EdmpProviderResult,
    >,
    pub enumerate_settings: Option<
        unsafe extern "C" fn(
            handle: *mut EdmpProviderHandle,
            visitor: Option<unsafe extern "C" fn(ctx: *mut c_void, desc: *const EdmpSettingDesc)>,
            ctx: *mut c_void,
        ) -> EdmpProviderResult,
    >,
    pub destroy: Option<
        unsafe extern "C" fn(
            handle: *mut EdmpProviderHandle,
            process_terminating: u32,
        ) -> EdmpProviderResult,
    >,
}

unsafe impl Sync for EdmpProviderVTable {}

/// Panic-isolating FFI guard: catches any Rust panic before it can unwind across `extern "C"`.
#[inline]
pub fn ffi_guard<F>(f: F) -> EdmpProviderResult
where
    F: FnOnce() -> EdmpProviderResult,
{
    match catch_unwind(AssertUnwindSafe(f)) {
        Ok(res) => res,
        Err(_) => EDMP_PROVIDER_ERR_PANICKED,
    }
}

// ============================================================================
// Binary-compatible 192-byte AudioRingHeader & Lock-Free SPSC Producer
// ============================================================================

pub const AUDIO_RING_MAGIC: u32 = 0x504D_4445; // "EDMP" little-endian
pub const AUDIO_RING_VERSION: u32 = 1;
pub const AUDIO_FLAG_ACTIVE: u32 = 1 << 0;
pub const AUDIO_FLAG_PAUSED: u32 = 1 << 1;

#[repr(C, align(64))]
pub struct AudioRingHeader {
    pub magic: u32,
    pub version: u32,
    pub sample_rate: u32,
    pub channels: u32,
    pub capacity_frames: u32,
    pub flags: AtomicU32,
    pub reserved0: u64,
    pub pad0: [u8; 32],

    pub write_pos: AtomicU64,
    pub producer_heartbeat_ms: AtomicU64,
    pub stream_generation: AtomicU32,
    pub producer_sample_rate: AtomicU32,
    pub pad1: [u8; 40],

    pub read_pos: AtomicU64,
    pub underrun_count: AtomicU64,
    pub overrun_count: AtomicU64,
    pub pad2: [u8; 40],
}

/// Lock-free Single-Producer writer over the host-owned SPSC ring buffer.
pub struct SpscWriter {
    header: *const AudioRingHeader,
    samples: *mut f32,
    capacity_frames: u32,
}

unsafe impl Send for SpscWriter {}
unsafe impl Sync for SpscWriter {}

impl SpscWriter {
    /// # Safety
    /// Caller guarantees `desc` points to a valid, host-owned 192-byte aligned `AudioRingHeader`
    /// and `capacity_frames * 2` interleaved `f32` sample buffer that remains valid until `detach_ring`.
    pub unsafe fn from_desc(desc: &EdmpSpscRingDesc) -> Option<Self> {
        if desc.header.is_null()
            || desc.samples.is_null()
            || desc.channels != 2
            || desc.capacity_frames == 0
            || (desc.capacity_frames & (desc.capacity_frames - 1)) != 0
        {
            return None;
        }
        let header = desc.header as *const AudioRingHeader;
        let hdr = &*header;
        if hdr.magic != AUDIO_RING_MAGIC
            || hdr.version != AUDIO_RING_VERSION
            || hdr.channels != 2
            || hdr.capacity_frames != desc.capacity_frames
        {
            return None;
        }
        Some(Self {
            header,
            samples: desc.samples,
            capacity_frames: desc.capacity_frames,
        })
    }

    #[inline]
    fn header(&self) -> &AudioRingHeader {
        unsafe { &*self.header }
    }

    /// Sets or clears `AUDIO_FLAG_ACTIVE` using atomic RMW (`fetch_or`/`fetch_and`)
    /// so `AUDIO_FLAG_PAUSED` set by `ProviderRegistry` is never overwritten.
    pub fn set_active(&self, active: bool) {
        if active {
            self.header().flags.fetch_or(AUDIO_FLAG_ACTIVE, Ordering::Release);
        } else {
            self.header().flags.fetch_and(!AUDIO_FLAG_ACTIVE, Ordering::Release);
        }
    }

    /// Updates `producer_sample_rate` and increments `stream_generation` (Release) before a new track/seek.
    pub fn signal_track_change(&self, sample_rate: u32) {
        let hdr = self.header();
        hdr.producer_sample_rate.store(sample_rate, Ordering::Relaxed);
        hdr.stream_generation.fetch_add(1, Ordering::Release);
    }

    /// Updates producer heartbeat in Unix epoch milliseconds (same domain as host `current_time_ms`).
    pub fn touch_heartbeat(&self, now_epoch_ms: u64) {
        self.header()
            .producer_heartbeat_ms
            .store(now_epoch_ms, Ordering::Release);
    }

    /// Pushes interleaved stereo float32 frames (L, R) into the SPSC ring.
    /// Returns the number of stereo frames actually written.
    pub fn push_interleaved(&self, interleaved_stereo: &[f32], now_epoch_ms: u64) -> usize {
        let frame_count = interleaved_stereo.len() / 2;
        if frame_count == 0 {
            self.touch_heartbeat(now_epoch_ms);
            return 0;
        }

        let hdr = self.header();
        let cap = self.capacity_frames as usize;
        let mask = cap - 1;

        let w = hdr.write_pos.load(Ordering::Relaxed);
        let r = hdr.read_pos.load(Ordering::Acquire);
        let used = w.saturating_sub(r) as usize;
        let free_frames = cap.saturating_sub(used);

        let to_write = frame_count.min(free_frames);
        if to_write < frame_count {
            hdr.overrun_count
                .fetch_add((frame_count - to_write) as u64, Ordering::Relaxed);
        }

        if to_write > 0 {
            let start = (w as usize) & mask;
            let first_part = to_write.min(cap - start);
            unsafe {
                std::ptr::copy_nonoverlapping(
                    interleaved_stereo.as_ptr(),
                    self.samples.add(start * 2),
                    first_part * 2,
                );
                let second_part = to_write - first_part;
                if second_part > 0 {
                    std::ptr::copy_nonoverlapping(
                        interleaved_stereo.as_ptr().add(first_part * 2),
                        self.samples,
                        second_part * 2,
                    );
                }
            }
            hdr.write_pos.store(w + to_write as u64, Ordering::Release);
        }

        hdr.producer_heartbeat_ms
            .store(now_epoch_ms, Ordering::Release);
        to_write
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::mem::{align_of, offset_of, size_of};

    #[test]
    fn test_audio_ring_header_layout() {
        assert_eq!(size_of::<AudioRingHeader>(), 192);
        assert_eq!(align_of::<AudioRingHeader>(), 64);
        assert_eq!(offset_of!(AudioRingHeader, magic), 0);
        assert_eq!(offset_of!(AudioRingHeader, version), 4);
        assert_eq!(offset_of!(AudioRingHeader, sample_rate), 8);
        assert_eq!(offset_of!(AudioRingHeader, channels), 12);
        assert_eq!(offset_of!(AudioRingHeader, capacity_frames), 16);
        assert_eq!(offset_of!(AudioRingHeader, flags), 20);
        assert_eq!(offset_of!(AudioRingHeader, write_pos), 64);
        assert_eq!(offset_of!(AudioRingHeader, producer_heartbeat_ms), 72);
        assert_eq!(offset_of!(AudioRingHeader, stream_generation), 80);
        assert_eq!(offset_of!(AudioRingHeader, producer_sample_rate), 84);
        assert_eq!(offset_of!(AudioRingHeader, read_pos), 128);
        assert_eq!(offset_of!(AudioRingHeader, underrun_count), 136);
        assert_eq!(offset_of!(AudioRingHeader, overrun_count), 144);
    }

    #[test]
    fn test_abi_structs_header_offsets() {
        macro_rules! check_hdr {
            ($t:ty) => {
                assert_eq!(offset_of!($t, struct_size), 0);
                assert_eq!(offset_of!($t, abi_version), 4);
            };
        }
        check_hdr!(EdmpProviderInfo);
        check_hdr!(EdmpProviderInitConfig);
        check_hdr!(EdmpSpscRingDesc);
        check_hdr!(EdmpTrackMetadata);
        check_hdr!(EdmpPlaybackState);
        check_hdr!(EdmpQueueItem);
        check_hdr!(EdmpSearchItem);
        check_hdr!(EdmpAuthState);
        check_hdr!(EdmpLyricLine);
        check_hdr!(EdmpLyricsPayload);
        check_hdr!(EdmpArtworkPayload);
        check_hdr!(EdmpSettingDesc);
        check_hdr!(EdmpCommand);
        check_hdr!(EdmpHostCallbacks);
        check_hdr!(EdmpProviderVTable);
        assert_eq!(size_of::<EdmpPlaybackState>(), 40);
    }

    #[test]
    fn test_ffi_guard_catches_panic() {
        let res = ffi_guard(|| -> EdmpProviderResult {
            panic!("intentional test panic");
        });
        assert_eq!(res, EDMP_PROVIDER_ERR_PANICKED);
    }

    #[test]
    fn test_spsc_440hz_roundtrip() {
        let cap: u32 = 1024;
        let mut hdr = Box::new(AudioRingHeader {
            magic: AUDIO_RING_MAGIC,
            version: AUDIO_RING_VERSION,
            sample_rate: 48000,
            channels: 2,
            capacity_frames: cap,
            flags: AtomicU32::new(0),
            reserved0: 0,
            pad0: [0; 32],
            write_pos: AtomicU64::new(0),
            producer_heartbeat_ms: AtomicU64::new(0),
            stream_generation: AtomicU32::new(0),
            producer_sample_rate: AtomicU32::new(48000),
            pad1: [0; 40],
            read_pos: AtomicU64::new(0),
            underrun_count: AtomicU64::new(0),
            overrun_count: AtomicU64::new(0),
            pad2: [0; 40],
        });
        let mut samples = vec![0.0f32; (cap as usize) * 2];
        let desc = EdmpSpscRingDesc {
            struct_size: size_of::<EdmpSpscRingDesc>() as u32,
            abi_version: EDMP_PROVIDER_ABI_VERSION,
            header: (&mut *hdr as *mut AudioRingHeader) as *mut c_void,
            samples: samples.as_mut_ptr(),
            capacity_frames: cap,
            channels: 2,
            initial_sample_rate: 48000,
            reserved: 0,
        };

        let writer = unsafe { SpscWriter::from_desc(&desc).expect("valid ring") };
        // Preserve paused bit when toggling active bit via RMW
        hdr.flags.fetch_or(AUDIO_FLAG_PAUSED, Ordering::Release);
        writer.set_active(true);
        assert_eq!(
            hdr.flags.load(Ordering::Acquire),
            AUDIO_FLAG_PAUSED | AUDIO_FLAG_ACTIVE
        );

        let frames = 256usize;
        let mut sine = vec![0.0f32; frames * 2];
        for i in 0..frames {
            let v = (2.0 * std::f32::consts::PI * 440.0 * (i as f32) / 48000.0).sin() * 0.5;
            sine[i * 2] = v;
            sine[i * 2 + 1] = -v;
        }

        let written = writer.push_interleaved(&sine, 1700000000000);
        assert_eq!(written, frames);
        assert_eq!(hdr.write_pos.load(Ordering::Acquire), frames as u64);
        assert_eq!(hdr.producer_heartbeat_ms.load(Ordering::Acquire), 1700000000000);
        assert_eq!(hdr.overrun_count.load(Ordering::Relaxed), 0);
        for i in 0..frames * 2 {
            assert!((samples[i] - sine[i]).abs() < 1e-6);
        }
    }
}
