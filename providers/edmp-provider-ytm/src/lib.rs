//! Embedded headless YouTube Music (`ytm-rs`) staticlib provider implementing EDMP C-ABI v1.

pub mod cache;
pub mod innertube;
pub mod lyrics;
pub mod redaction;
pub mod sponsorblock;
pub mod vault;

use std::ffi::{c_char, c_void, CStr, CString};
use std::io::Cursor;
use std::path::PathBuf;
use std::sync::atomic::{AtomicBool, AtomicPtr, AtomicU64, Ordering};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

use edmp_dsp::{DspChain, EqPreset};
use edmp_provider_abi::*;
use symphonia::core::audio::SampleBuffer;
use symphonia::core::codecs::DecoderOptions;
use symphonia::core::formats::FormatOptions;
use symphonia::core::io::MediaSourceStream;
use symphonia::core::meta::MetadataOptions;
use symphonia::core::probe::Hint;
use tokio::sync::mpsc;

use crate::cache::AudioDiskCache;
use crate::innertube::{CatalogItem, InnerTubeClient, StoredAuth};
use crate::sponsorblock::SkipSegment;
use crate::vault::{CredentialVault, VaultCredentials};

const PROVIDER_ID: &[u8] = b"ytm\0";
const PROVIDER_NAME: &[u8] = b"YouTube Music (ytm-rs)\0";
const PROVIDER_VERSION: &[u8] = b"0.1.0\0";

const YTM_CAPABILITIES: u64 = EDMP_CAP_SUPPORTS_SEEK
    | EDMP_CAP_SUPPORTS_QUEUE_EDIT
    | EDMP_CAP_SUPPORTS_SEARCH
    | EDMP_CAP_SUPPORTS_LIBRARY
    | EDMP_CAP_SUPPORTS_LYRICS
    | EDMP_CAP_SUPPORTS_ARTWORK
    | EDMP_CAP_SUPPORTS_LIKES
    | EDMP_CAP_SUPPORTS_SPONSORBLOCK
    | EDMP_CAP_SUPPORTS_EQ
    | EDMP_CAP_SUPPORTS_OFFLINE_CACHE;

#[derive(Clone, Debug)]
struct YtmSettings {
    loudness_norm: bool,
    eq_preset: EqPreset,
    sponsorblock: bool,
    cache_max_mb: u64,
    oauth_client_id: String,
}

impl Default for YtmSettings {
    fn default() -> Self {
        Self {
            loudness_norm: true,
            eq_preset: EqPreset::Flat,
            sponsorblock: true,
            cache_max_mb: 256,
            oauth_client_id: String::new(),
        }
    }
}

#[derive(Clone, Debug)]
struct QueueEntry {
    item_id: String,
    title: String,
    artist: String,
    album: String,
    duration_ms: u64,
}

enum CommandMsg {
    Play,
    Pause,
    PlayPause,
    Stop,
    Next,
    Prev,
    SeekMs(u64),
    SetRepeat(u8),
    SetShuffle(bool),
    SetLike(u8),
    PlayQueueIndex(u32),
    RemoveQueueItem(u32),
    MoveQueueItem(u32, u32),
    ClearQueue,
    EnqueueTrack(String),
    Search {
        query: String,
        filter: u32,
        gen: u64,
    },
    Browse {
        section: u32,
        item_id: String,
        gen: u64,
    },
    PlayCatalogItem(String),
    BeginAuth(u32),
    CancelAuth,
    SubmitToken(String),
    Logout,
    ApplySetting {
        key: String,
        value: String,
    },
    AttachRing(SpscWriter),
    DetachRing,
}

struct PlaybackRuntime {
    queue: Vec<QueueEntry>,
    current_index: Option<usize>,
    is_playing: bool,
    repeat_mode: u8,
    shuffle: bool,
    like_status: u8,
    position_ms: u64,
    duration_ms: u64,
    playback_gen: u64,
    meta_gen: u64,
    queue_gen: u64,
    lyrics_gen: u64,
    artwork_gen: u64,
}

impl Default for PlaybackRuntime {
    fn default() -> Self {
        Self {
            queue: Vec::new(),
            current_index: None,
            is_playing: false,
            repeat_mode: EDMP_REPEAT_OFF,
            shuffle: false,
            like_status: EDMP_LIKE_NONE,
            position_ms: 0,
            duration_ms: 0,
            playback_gen: 0,
            meta_gen: 0,
            queue_gen: 0,
            lyrics_gen: 0,
            artwork_gen: 0,
        }
    }
}

struct ActiveRingHandle {
    writer: SpscWriter,
}

struct ProviderState {
    shutdown_requested: Arc<AtomicBool>,
    ring_detach_requested: Arc<AtomicBool>,
    decoder_running: Arc<AtomicBool>,
    ring_active_ptr: Arc<AtomicPtr<AudioRingHeader>>,
    cmd_tx: mpsc::Sender<CommandMsg>,
    settings: Arc<Mutex<YtmSettings>>,
    callbacks: Arc<EdmpHostCallbacks>,
    runtime: Mutex<Option<tokio::runtime::Runtime>>,
    decoder_thread: Mutex<Option<std::thread::JoinHandle<()>>>,
    decode_stop: Arc<AtomicBool>,
}

fn host_now_epoch_ms(cb: &EdmpHostCallbacks) -> u64 {
    if let Some(f) = cb.now_epoch_ms {
        return unsafe { f(cb.user_data) };
    }
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_millis() as u64)
        .unwrap_or(0)
}

fn host_log(cb: &EdmpHostCallbacks, level: u32, msg: &str) {
    if let Some(f) = cb.on_log {
        let sanitized = redaction::redact_log_message(msg);
        if let Ok(cstr) = CString::new(sanitized) {
            unsafe { f(cb.user_data, level, cstr.as_ptr()) };
        }
    }
}

fn emit_playback_state(cb: &EdmpHostCallbacks, pb: &mut PlaybackRuntime) {
    pb.playback_gen += 1;
    if let Some(f) = cb.on_playback_state {
        let state = EdmpPlaybackState {
            struct_size: std::mem::size_of::<EdmpPlaybackState>() as u32,
            abi_version: EDMP_PROVIDER_ABI_VERSION,
            position_ms: pb.position_ms,
            duration_ms: pb.duration_ms,
            is_playing: u8::from(pb.is_playing),
            repeat_mode: pb.repeat_mode,
            shuffle: u8::from(pb.shuffle),
            like_status: pb.like_status,
            volume: 1.0,
            generation: pb.playback_gen,
        };
        unsafe { f(cb.user_data, &state) };
    }
}

fn emit_metadata(
    cb: &EdmpHostCallbacks,
    pb: &mut PlaybackRuntime,
    track_id: &str,
    title: &str,
    artist: &str,
    album: &str,
    artwork_id: &str,
    duration_ms: u64,
) {
    pb.meta_gen += 1;
    let Some(f) = cb.on_metadata else {
        return;
    };
    let c_id = CString::new(track_id).unwrap_or_default();
    let c_title = CString::new(title).unwrap_or_default();
    let c_artist = CString::new(artist).unwrap_or_default();
    let c_album = CString::new(album).unwrap_or_default();
    let c_art = CString::new(artwork_id).unwrap_or_default();
    let meta = EdmpTrackMetadata {
        struct_size: std::mem::size_of::<EdmpTrackMetadata>() as u32,
        abi_version: EDMP_PROVIDER_ABI_VERSION,
        track_id: c_id.as_ptr(),
        title: c_title.as_ptr(),
        artist: c_artist.as_ptr(),
        album: c_album.as_ptr(),
        artwork_id: c_art.as_ptr(),
        duration_ms,
        generation: pb.meta_gen,
    };
    unsafe { f(cb.user_data, &meta) };
}

fn emit_queue(cb: &EdmpHostCallbacks, pb: &mut PlaybackRuntime) {
    pb.queue_gen += 1;
    let Some(f) = cb.on_queue else {
        return;
    };
    let mut cstrings: Vec<(CString, CString, CString, CString)> = Vec::with_capacity(pb.queue.len());
    for entry in &pb.queue {
        cstrings.push((
            CString::new(entry.item_id.as_str()).unwrap_or_default(),
            CString::new(entry.title.as_str()).unwrap_or_default(),
            CString::new(entry.artist.as_str()).unwrap_or_default(),
            CString::new(entry.album.as_str()).unwrap_or_default(),
        ));
    }
    let mut items: Vec<EdmpQueueItem> = Vec::with_capacity(pb.queue.len());
    for (idx, (entry, cs)) in pb.queue.iter().zip(cstrings.iter()).enumerate() {
        items.push(EdmpQueueItem {
            struct_size: std::mem::size_of::<EdmpQueueItem>() as u32,
            abi_version: EDMP_PROVIDER_ABI_VERSION,
            index: idx as u32,
            is_current: u32::from(pb.current_index == Some(idx)),
            item_id: cs.0.as_ptr(),
            title: cs.1.as_ptr(),
            artist: cs.2.as_ptr(),
            album: cs.3.as_ptr(),
            duration_ms: entry.duration_ms,
        });
    }
    unsafe {
        f(
            cb.user_data,
            if items.is_empty() {
                std::ptr::null()
            } else {
                items.as_ptr()
            },
            items.len() as u32,
            std::mem::size_of::<EdmpQueueItem>() as u32,
            pb.queue_gen,
        );
    }
}

fn emit_catalog_results(
    cb: &EdmpHostCallbacks,
    is_browse: bool,
    catalog: &[CatalogItem],
    request_generation: u64,
) {
    let func = if is_browse {
        cb.on_browse_results
    } else {
        cb.on_search_results
    };
    let Some(f) = func else {
        return;
    };
    let mut cstrings: Vec<(CString, CString, CString)> = Vec::with_capacity(catalog.len());
    for c in catalog {
        cstrings.push((
            CString::new(c.item_id.as_str()).unwrap_or_default(),
            CString::new(c.title.as_str()).unwrap_or_default(),
            CString::new(c.subtitle.as_str()).unwrap_or_default(),
        ));
    }
    let mut items: Vec<EdmpSearchItem> = Vec::with_capacity(catalog.len());
    for (c, cs) in catalog.iter().zip(cstrings.iter()) {
        items.push(EdmpSearchItem {
            struct_size: std::mem::size_of::<EdmpSearchItem>() as u32,
            abi_version: EDMP_PROVIDER_ABI_VERSION,
            kind: c.kind,
            reserved: 0,
            item_id: cs.0.as_ptr(),
            title: cs.1.as_ptr(),
            subtitle: cs.2.as_ptr(),
            duration_ms: c.duration_ms,
        });
    }
    let empty = CString::new("").unwrap_or_default();
    unsafe {
        f(
            cb.user_data,
            if items.is_empty() {
                std::ptr::null()
            } else {
                items.as_ptr()
            },
            items.len() as u32,
            std::mem::size_of::<EdmpSearchItem>() as u32,
            empty.as_ptr(),
            request_generation,
        );
    }
}

fn emit_auth_state(
    cb: &EdmpHostCallbacks,
    status: u32,
    expires_in_sec: u32,
    verification_uri: &str,
    user_code: &str,
    account_label: &str,
    error_message: &str,
) {
    let Some(f) = cb.on_auth_state else {
        return;
    };
    let c_uri = CString::new(verification_uri).unwrap_or_default();
    let c_code = CString::new(user_code).unwrap_or_default();
    let c_acct = CString::new(account_label).unwrap_or_default();
    let c_err = CString::new(redaction::redact_log_message(error_message)).unwrap_or_default();
    let auth = EdmpAuthState {
        struct_size: std::mem::size_of::<EdmpAuthState>() as u32,
        abi_version: EDMP_PROVIDER_ABI_VERSION,
        status,
        expires_in_sec,
        verification_uri: c_uri.as_ptr(),
        user_code: c_code.as_ptr(),
        account_label: c_acct.as_ptr(),
        error_message: c_err.as_ptr(),
    };
    unsafe { f(cb.user_data, &auth) };
}

fn emit_lyrics(
    cb: &EdmpHostCallbacks,
    pb: &mut PlaybackRuntime,
    res: &lyrics::LyricsResult,
) {
    pb.lyrics_gen += 1;
    let Some(f) = cb.on_lyrics else {
        return;
    };
    let c_texts: Vec<CString> = res
        .lines
        .iter()
        .map(|l| CString::new(l.text.as_str()).unwrap_or_default())
        .collect();
    let lines: Vec<EdmpLyricLine> = res
        .lines
        .iter()
        .zip(c_texts.iter())
        .map(|(l, cs)| EdmpLyricLine {
            struct_size: std::mem::size_of::<EdmpLyricLine>() as u32,
            abi_version: EDMP_PROVIDER_ABI_VERSION,
            time_ms: l.time_ms,
            text_utf8: cs.as_ptr(),
        })
        .collect();
    let c_src = CString::new(res.source_attribution.as_str()).unwrap_or_default();
    let payload = EdmpLyricsPayload {
        struct_size: std::mem::size_of::<EdmpLyricsPayload>() as u32,
        abi_version: EDMP_PROVIDER_ABI_VERSION,
        is_synced: u32::from(res.is_synced),
        line_count: lines.len() as u32,
        line_stride: std::mem::size_of::<EdmpLyricLine>() as u32,
        reserved: 0,
        lines: if lines.is_empty() {
            std::ptr::null()
        } else {
            lines.as_ptr()
        },
        source_attribution: c_src.as_ptr(),
        generation: pb.lyrics_gen,
    };
    unsafe { f(cb.user_data, &payload) };
}

fn emit_artwork(
    cb: &EdmpHostCallbacks,
    pb: &mut PlaybackRuntime,
    format: u32,
    bytes: &[u8],
) {
    pb.artwork_gen += 1;
    let Some(f) = cb.on_artwork else {
        return;
    };
    let payload = EdmpArtworkPayload {
        struct_size: std::mem::size_of::<EdmpArtworkPayload>() as u32,
        abi_version: EDMP_PROVIDER_ABI_VERSION,
        format,
        width: 0,
        height: 0,
        reserved: 0,
        data: if bytes.is_empty() {
            std::ptr::null()
        } else {
            bytes.as_ptr()
        },
        data_len: bytes.len(),
        generation: pb.artwork_gen,
    };
    unsafe { f(cb.user_data, &payload) };
}

#[inline]
fn frames_to_ms(frames: u64, sample_rate: u32) -> u64 {
    if sample_rate == 0 {
        return 0;
    }
    ((frames as u128).saturating_mul(1000) / (sample_rate as u128)) as u64
}

#[inline]
fn ms_to_frames(ms: u64, sample_rate: u32) -> u64 {
    ((ms as u128).saturating_mul(sample_rate as u128) / 1000) as u64
}

fn next_track_index_on_eof(
    current_index: Option<usize>,
    queue_len: usize,
    repeat_mode: u8,
) -> Option<usize> {
    if queue_len == 0 {
        return None;
    }
    if repeat_mode == EDMP_REPEAT_ONE {
        return current_index.filter(|&idx| idx < queue_len);
    }
    match current_index {
        Some(cur) if cur + 1 < queue_len => Some(cur + 1),
        Some(_) if repeat_mode == EDMP_REPEAT_ALL => Some(0),
        _ => None,
    }
}

#[allow(clippy::too_many_arguments)]
fn spawn_decode_loop(
    audio_bytes: Vec<u8>,
    mime_hint: String,
    loudness_db: Option<f32>,
    skip_segments: Vec<SkipSegment>,
    ring: Arc<Mutex<Option<ActiveRingHandle>>>,
    callbacks: Arc<EdmpHostCallbacks>,
    settings: Arc<Mutex<YtmSettings>>,
    decoder_running: Arc<AtomicBool>,
    decode_stop: Arc<AtomicBool>,
    decode_paused: Arc<AtomicBool>,
    decode_seek_ms: Arc<AtomicU64>,
    decode_position_ms: Arc<AtomicU64>,
    decode_finished: Arc<AtomicBool>,
    ring_detach_requested: Arc<AtomicBool>,
    shutdown_requested: Arc<AtomicBool>,
) -> std::thread::JoinHandle<()> {
    decode_stop.store(false, Ordering::Release);
    decode_seek_ms.store(u64::MAX, Ordering::Release);
    decode_position_ms.store(0, Ordering::Release);
    decode_finished.store(false, Ordering::Release);
    decoder_running.store(true, Ordering::Release);

    std::thread::Builder::new()
        .name("edmp-ytm-decode".to_string())
        .spawn(move || {
            struct Guard(Arc<AtomicBool>);
            impl Drop for Guard {
                fn drop(&mut self) {
                    self.0.store(false, Ordering::Release);
                }
            }
            let _guard = Guard(decoder_running);

            let is_adts = audio_bytes.len() >= 7
                && audio_bytes[0] == 0xFF
                && (audio_bytes[1] & 0xF6) == 0xF0;
            if is_adts || mime_hint.contains("aac") {
                decode_adts_aac_loop(
                    &audio_bytes,
                    loudness_db,
                    &skip_segments,
                    &ring,
                    &callbacks,
                    &settings,
                    &decode_stop,
                    &decode_paused,
                    &decode_seek_ms,
                    &decode_position_ms,
                    &decode_finished,
                    &ring_detach_requested,
                    &shutdown_requested,
                );
                return;
            }

            let mut hint = Hint::new();
            if mime_hint.contains("webm") {
                hint.with_extension("webm");
            } else if mime_hint.contains("mp4") || mime_hint.contains("m4a") {
                hint.with_extension("m4a");
            } else if mime_hint.contains("ogg") {
                hint.with_extension("ogg");
            } else if mime_hint.contains("mpeg") {
                hint.with_extension("mp3");
            }

            let mss = MediaSourceStream::new(Box::new(Cursor::new(audio_bytes)), Default::default());
            let probed = match symphonia::default::get_probe().format(
                &hint,
                mss,
                &FormatOptions::default(),
                &MetadataOptions::default(),
            ) {
                Ok(p) => p,
                Err(e) => {
                    host_log(&callbacks, EDMP_LOG_ERROR, &format!("symphonia probe failed: {e}"));
                    return;
                }
            };

            let mut format = probed.format;
            let Some(track) = format
                .tracks()
                .iter()
                .find(|t| {
                    t.codec_params.codec != symphonia::core::codecs::CODEC_TYPE_NULL
                        && t.codec_params.sample_rate.is_some()
                })
                .or_else(|| format.default_track())
            else {
                host_log(&callbacks, EDMP_LOG_ERROR, "No audio track in stream");
                return;
            };
            let track_id = track.id;
            let sample_rate = track.codec_params.sample_rate.unwrap_or(48_000);
            let time_base = track.codec_params.time_base;
            let mut decoder = match symphonia::default::get_codecs()
                .make(&track.codec_params, &DecoderOptions::default())
            {
                Ok(d) => d,
                Err(e) => {
                    host_log(&callbacks, EDMP_LOG_ERROR, &format!("symphonia decoder init failed: {e}"));
                    return;
                }
            };

            let mut dsp = DspChain::new(sample_rate);
            if let Ok(st) = settings.lock() {
                dsp.normalize_enabled = st.loudness_norm;
                dsp.eq.set_preset(st.eq_preset);
            }
            dsp.set_track_loudness(loudness_db);

            if let Ok(guard) = ring.lock() {
                if let Some(ref handle) = *guard {
                    handle.writer.signal_track_change(sample_rate);
                    handle.writer.set_active(true);
                }
            }

            let mut sample_buf: Option<SampleBuffer<f32>> = None;
            let mut stereo_buf: Vec<f32> = Vec::with_capacity(4096);
            let mut frames_decoded: u64 = 0;
            let mut reached_eof = false;

            loop {
                if decode_stop.load(Ordering::Acquire)
                    || ring_detach_requested.load(Ordering::Acquire)
                    || shutdown_requested.load(Ordering::Acquire)
                {
                    break;
                }

                if decode_paused.load(Ordering::Acquire) {
                    if let Ok(guard) = ring.lock() {
                        if let Some(ref handle) = *guard {
                            handle.writer.touch_heartbeat(host_now_epoch_ms(&callbacks));
                        }
                    }
                    std::thread::sleep(Duration::from_millis(15));
                    continue;
                }

                let seek_req = decode_seek_ms.swap(u64::MAX, Ordering::AcqRel);
                if seek_req != u64::MAX {
                    let target_sec = seek_req / 1000;
                    let target_frac = (seek_req % 1000) as f64 / 1000.0;
                    let actual_ms = match format.seek(
                        symphonia::core::formats::SeekMode::Coarse,
                        symphonia::core::formats::SeekTo::Time {
                            time: symphonia::core::units::Time::new(target_sec, target_frac),
                            track_id: Some(track_id),
                        },
                    ) {
                        Ok(seeked_to) => {
                            if let Some(tb) = time_base {
                                let t = tb.calc_time(seeked_to.actual_ts);
                                t.seconds
                                    .saturating_mul(1000)
                                    .saturating_add((t.frac * 1000.0) as u64)
                            } else {
                                seek_req
                            }
                        }
                        Err(e) => {
                            host_log(
                                &callbacks,
                                EDMP_LOG_WARN,
                                &format!("Seek to {seek_req}ms failed: {e}"),
                            );
                            frames_to_ms(frames_decoded, sample_rate)
                        }
                    };
                    decoder.reset();
                    dsp.reset();
                    frames_decoded = ms_to_frames(actual_ms, sample_rate);
                    decode_position_ms.store(actual_ms, Ordering::Release);
                    if let Ok(guard) = ring.lock() {
                        if let Some(ref handle) = *guard {
                            handle.writer.signal_track_change(sample_rate);
                        }
                    }
                }

                // SponsorBlock skip check
                let pos_sec = (frames_decoded as f64) / (sample_rate.max(1) as f64);
                if let Some(end_sec) = sponsorblock::find_skip_target(&skip_segments, pos_sec) {
                    let target_ms = (end_sec * 1000.0) as u64;
                    decode_seek_ms.store(target_ms, Ordering::Release);
                    continue;
                }

                let packet = match format.next_packet() {
                    Ok(p) => p,
                    Err(_) => {
                        reached_eof = true;
                        break;
                    }
                };
                if packet.track_id() != track_id {
                    continue;
                }

                let decoded = match decoder.decode(&packet) {
                    Ok(d) => d,
                    Err(_) => continue,
                };

                let spec = *decoded.spec();
                let ch_count = spec.channels.count().max(1);
                if sample_buf.is_none()
                    || sample_buf
                        .as_ref()
                        .is_some_and(|b| b.capacity() < decoded.capacity())
                {
                    sample_buf = Some(SampleBuffer::<f32>::new(decoded.capacity() as u64, spec));
                }
                let sbuf = sample_buf.as_mut().unwrap();
                sbuf.copy_interleaved_ref(decoded);
                let src = sbuf.samples();

                stereo_buf.clear();
                if ch_count == 1 {
                    for &s in src {
                        stereo_buf.push(s);
                        stereo_buf.push(s);
                    }
                } else {
                    for frame in src.chunks_exact(ch_count) {
                        stereo_buf.push(frame[0]);
                        stereo_buf.push(frame[1]);
                    }
                }

                // Sync live EQ / normalization settings without blocking audio.
                if let Ok(st) = settings.try_lock() {
                    if dsp.normalize_enabled != st.loudness_norm {
                        dsp.normalize_enabled = st.loudness_norm;
                        dsp.set_track_loudness(loudness_db);
                    }
                    dsp.eq.set_preset(st.eq_preset);
                }

                // Pre-ring DSP at full 0 dBFS (never applies master volume).
                dsp.process_interleaved_in_place(&mut stereo_buf);

                let total_frames = stereo_buf.len() / 2;
                let mut offset_frames = 0usize;
                while offset_frames < total_frames {
                    if decode_stop.load(Ordering::Acquire)
                        || ring_detach_requested.load(Ordering::Acquire)
                        || shutdown_requested.load(Ordering::Acquire)
                        || decode_seek_ms.load(Ordering::Acquire) != u64::MAX
                    {
                        break;
                    }
                    let written = {
                        let guard = ring.lock().ok();
                        match guard.as_deref().and_then(|o| o.as_ref()) {
                            Some(handle) => handle.writer.push_interleaved(
                                &stereo_buf[offset_frames * 2..],
                                host_now_epoch_ms(&callbacks),
                            ),
                            None => break,
                        }
                    };
                    if written == 0 {
                        std::thread::sleep(Duration::from_millis(4));
                    } else {
                        offset_frames += written;
                        frames_decoded += written as u64;
                        decode_position_ms.store(
                            frames_to_ms(frames_decoded, sample_rate),
                            Ordering::Release,
                        );
                    }
                }
            }

            if reached_eof
                && !decode_stop.load(Ordering::Acquire)
                && !ring_detach_requested.load(Ordering::Acquire)
                && !shutdown_requested.load(Ordering::Acquire)
            {
                decode_finished.store(true, Ordering::Release);
            }

            if let Ok(guard) = ring.lock() {
                if let Some(ref handle) = *guard {
                    handle.writer.set_active(false);
                }
            }
        })
        .expect("spawn edmp-ytm-decode thread")
}


const ADTS_SAMPLE_RATES: [u32; 13] = [
    96_000, 88_200, 64_000, 48_000, 44_100, 32_000, 24_000, 22_050, 16_000, 12_000, 11_025, 8_000,
    7_350,
];
const ADTS_SAMPLES_PER_FRAME: u64 = 1024;

#[derive(Debug, PartialEq, Eq)]
struct AdtsFrame {
    payload_start: usize,
    payload_end: usize,
    sample_rate: u32,
    channels: u16,
    next_offset: usize,
}

fn parse_adts_frame(data: &[u8], off: usize) -> Option<AdtsFrame> {
    let h = data.get(off..off + 7)?;
    if h[0] != 0xFF || (h[1] & 0xF6) != 0xF0 {
        return None;
    }
    let header_len = if (h[1] & 1) == 1 { 7 } else { 9 };
    let sample_rate = *ADTS_SAMPLE_RATES.get(((h[2] >> 2) & 0xF) as usize)?;
    let channels = (((h[2] & 1) << 2) | (h[3] >> 6)) as u16;
    let frame_len =
        (((h[3] & 3) as usize) << 11) | ((h[4] as usize) << 3) | ((h[5] as usize) >> 5);
    if frame_len < header_len || off + frame_len > data.len() || (h[6] & 3) != 0 {
        return None;
    }
    Some(AdtsFrame {
        payload_start: off + header_len,
        payload_end: off + frame_len,
        sample_rate,
        channels,
        next_offset: off + frame_len,
    })
}

fn collect_adts_frame_offsets(data: &[u8]) -> Vec<usize> {
    let mut offsets = Vec::new();
    let mut off = 0usize;
    while off + 7 <= data.len() {
        if let Some(frame) = parse_adts_frame(data, off) {
            offsets.push(off);
            off = frame.next_offset;
        } else if let Some(rel) = (off + 1..data.len().saturating_sub(1))
            .find(|&i| data[i] == 0xFF && (data[i + 1] & 0xF6) == 0xF0)
        {
            off = rel;
        } else {
            break;
        }
    }
    offsets
}

#[allow(clippy::too_many_arguments)]
fn decode_adts_aac_loop(
    audio_bytes: &[u8],
    loudness_db: Option<f32>,
    skip_segments: &[SkipSegment],
    ring: &Arc<Mutex<Option<ActiveRingHandle>>>,
    callbacks: &Arc<EdmpHostCallbacks>,
    settings: &Arc<Mutex<YtmSettings>>,
    decode_stop: &Arc<AtomicBool>,
    decode_paused: &Arc<AtomicBool>,
    decode_seek_ms: &Arc<AtomicU64>,
    decode_position_ms: &Arc<AtomicU64>,
    decode_finished: &Arc<AtomicBool>,
    ring_detach_requested: &Arc<AtomicBool>,
    shutdown_requested: &Arc<AtomicBool>,
) {
    use symphonia::core::audio::Channels;
    use symphonia::core::codecs::{CodecParameters, Decoder, CODEC_TYPE_AAC};
    use symphonia::core::formats::Packet;
    use symphonia::default::codecs::AacDecoder;

    let frame_offsets = collect_adts_frame_offsets(audio_bytes);
    let Some(first) = frame_offsets
        .first()
        .and_then(|&off| parse_adts_frame(audio_bytes, off))
    else {
        host_log(callbacks, EDMP_LOG_ERROR, "No valid ADTS AAC frames in HLS stream");
        return;
    };

    let sample_rate = first.sample_rate;
    let channel_mask = if first.channels == 1 {
        Channels::FRONT_LEFT
    } else {
        Channels::FRONT_LEFT | Channels::FRONT_RIGHT
    };
    let mut params = CodecParameters::new();
    params
        .for_codec(CODEC_TYPE_AAC)
        .with_sample_rate(sample_rate)
        .with_channels(channel_mask);

    let mut decoder = match AacDecoder::try_new(&params, &DecoderOptions::default()) {
        Ok(d) => d,
        Err(e) => {
            host_log(
                callbacks,
                EDMP_LOG_ERROR,
                &format!("ADTS AAC decoder init failed: {e}"),
            );
            return;
        }
    };

    let mut dsp = DspChain::new(sample_rate);
    if let Ok(st) = settings.lock() {
        dsp.normalize_enabled = st.loudness_norm;
        dsp.eq.set_preset(st.eq_preset);
    }
    dsp.set_track_loudness(loudness_db);

    if let Ok(guard) = ring.lock() {
        if let Some(ref handle) = *guard {
            handle.writer.signal_track_change(sample_rate);
            handle.writer.set_active(true);
        }
    }

    let mut sample_buf: Option<SampleBuffer<f32>> = None;
    let mut stereo_buf: Vec<f32> = Vec::with_capacity(4096);
    let mut frame_idx: usize = 0;
    let mut frames_decoded: u64 = 0;

    while frame_idx < frame_offsets.len() {
        if decode_stop.load(Ordering::Acquire)
            || ring_detach_requested.load(Ordering::Acquire)
            || shutdown_requested.load(Ordering::Acquire)
        {
            break;
        }

        if decode_paused.load(Ordering::Acquire) {
            if let Ok(guard) = ring.lock() {
                if let Some(ref handle) = *guard {
                    handle.writer.touch_heartbeat(host_now_epoch_ms(callbacks));
                }
            }
            std::thread::sleep(Duration::from_millis(15));
            continue;
        }

        let seek_req = decode_seek_ms.swap(u64::MAX, Ordering::AcqRel);
        if seek_req != u64::MAX {
            let target_samples = ms_to_frames(seek_req, sample_rate);
            let target_frame = (target_samples / ADTS_SAMPLES_PER_FRAME) as usize;
            frame_idx = target_frame.min(frame_offsets.len());
            frames_decoded = (frame_idx as u64).saturating_mul(ADTS_SAMPLES_PER_FRAME);
            decode_position_ms.store(
                frames_to_ms(frames_decoded, sample_rate),
                Ordering::Release,
            );
            decoder.reset();
            dsp.reset();
            if let Ok(guard) = ring.lock() {
                if let Some(ref handle) = *guard {
                    handle.writer.signal_track_change(sample_rate);
                }
            }
            if frame_idx >= frame_offsets.len() {
                break;
            }
        }

        let pos_sec =
            (frame_idx as f64 * ADTS_SAMPLES_PER_FRAME as f64) / (sample_rate.max(1) as f64);
        if let Some(end_sec) = sponsorblock::find_skip_target(skip_segments, pos_sec) {
            let target_ms = (end_sec * 1000.0) as u64;
            decode_seek_ms.store(target_ms, Ordering::Release);
            continue;
        }

        let off = frame_offsets[frame_idx];
        frame_idx += 1;
        let Some(adts) = parse_adts_frame(audio_bytes, off) else {
            continue;
        };
        let packet = Packet::new_from_slice(
            0,
            0,
            ADTS_SAMPLES_PER_FRAME,
            &audio_bytes[adts.payload_start..adts.payload_end],
        );
        let decoded = match decoder.decode(&packet) {
            Ok(d) => d,
            Err(_) => continue,
        };

        let spec = *decoded.spec();
        let ch_count = spec.channels.count().max(1);
        if sample_buf.is_none()
            || sample_buf
                .as_ref()
                .is_some_and(|b| b.capacity() < decoded.capacity())
        {
            sample_buf = Some(SampleBuffer::<f32>::new(decoded.capacity() as u64, spec));
        }
        let sbuf = sample_buf.as_mut().unwrap();
        sbuf.copy_interleaved_ref(decoded);
        let src = sbuf.samples();

        stereo_buf.clear();
        if ch_count == 1 {
            for &s in src {
                stereo_buf.push(s);
                stereo_buf.push(s);
            }
        } else {
            for frame in src.chunks_exact(ch_count) {
                stereo_buf.push(frame[0]);
                stereo_buf.push(frame[1]);
            }
        }

        if let Ok(st) = settings.try_lock() {
            if dsp.normalize_enabled != st.loudness_norm {
                dsp.normalize_enabled = st.loudness_norm;
                dsp.set_track_loudness(loudness_db);
            }
            dsp.eq.set_preset(st.eq_preset);
        }

        dsp.process_interleaved_in_place(&mut stereo_buf);

        let total_frames = stereo_buf.len() / 2;
        let mut offset_frames = 0usize;
        while offset_frames < total_frames {
            if decode_stop.load(Ordering::Acquire)
                || ring_detach_requested.load(Ordering::Acquire)
                || shutdown_requested.load(Ordering::Acquire)
                || decode_seek_ms.load(Ordering::Acquire) != u64::MAX
            {
                break;
            }
            let written = {
                let guard = ring.lock().ok();
                match guard.as_deref().and_then(|o| o.as_ref()) {
                    Some(handle) => handle.writer.push_interleaved(
                        &stereo_buf[offset_frames * 2..],
                        host_now_epoch_ms(callbacks),
                    ),
                    None => break,
                }
            };
            if written == 0 {
                std::thread::sleep(Duration::from_millis(4));
            } else {
                offset_frames += written;
                frames_decoded += written as u64;
                decode_position_ms.store(
                    frames_to_ms(frames_decoded, sample_rate),
                    Ordering::Release,
                );
            }
        }
    }

    if frame_idx >= frame_offsets.len()
        && !decode_stop.load(Ordering::Acquire)
        && !ring_detach_requested.load(Ordering::Acquire)
        && !shutdown_requested.load(Ordering::Acquire)
    {
        decode_finished.store(true, Ordering::Release);
    }

    if let Ok(guard) = ring.lock() {
        if let Some(ref handle) = *guard {
            handle.writer.set_active(false);
        }
    }
}

async fn run_command_actor(
    mut rx: mpsc::Receiver<CommandMsg>,
    data_dir: PathBuf,
    locale: String,
    is_wine_or_proton: bool,
    callbacks: Arc<EdmpHostCallbacks>,
    settings: Arc<Mutex<YtmSettings>>,
    ring_active_ptr: Arc<AtomicPtr<AudioRingHeader>>,
    decoder_running: Arc<AtomicBool>,
    decode_stop: Arc<AtomicBool>,
    decode_paused: Arc<AtomicBool>,
    decode_seek_ms: Arc<AtomicU64>,
    decode_position_ms: Arc<AtomicU64>,
    decode_finished: Arc<AtomicBool>,
    ring_detach_requested: Arc<AtomicBool>,
    shutdown_requested: Arc<AtomicBool>,
    worker_done: Arc<AtomicBool>,
) {
    struct DoneGuard(Arc<AtomicBool>);
    impl Drop for DoneGuard {
        fn drop(&mut self) {
            self.0.store(true, Ordering::Release);
        }
    }
    let _done = DoneGuard(worker_done);

    let http = reqwest::Client::builder()
        .connect_timeout(Duration::from_secs(10))
        .timeout(Duration::from_secs(15))
        .build()
        .unwrap_or_else(|_| reqwest::Client::new());
    let download_http = reqwest::Client::builder()
        .connect_timeout(Duration::from_secs(15))
        .timeout(Duration::from_secs(90))
        .build()
        .unwrap_or_else(|_| http.clone());
    let client = InnerTubeClient::new(http.clone(), locale);
    let vault = CredentialVault::new(data_dir.clone(), is_wine_or_proton);
    let mut disk_cache = AudioDiskCache::new(&data_dir, 256);

    let mut auth: StoredAuth = vault
        .load()
        .ok()
        .flatten()
        .map(|v| StoredAuth {
            access_token: v.access_token,
            refresh_token: v.refresh_token,
            cookie_header: v.cookie_header,
            account_label: v.account_label,
        })
        .unwrap_or_default();

    if auth.access_token.is_some() || auth.cookie_header.is_some() {
        let label = auth
            .account_label
            .clone()
            .unwrap_or_else(|| "YouTube Music Account".to_string());
        emit_auth_state(&callbacks, EDMP_AUTH_AUTHENTICATED, 0, "", "", &label, "");
    } else {
        emit_auth_state(&callbacks, EDMP_AUTH_UNAUTHENTICATED, 0, "", "", "", "");
    }

    let ring_slot: Arc<Mutex<Option<ActiveRingHandle>>> = Arc::new(Mutex::new(None));
    let mut pb = PlaybackRuntime::default();
    let mut current_decode_join: Option<std::thread::JoinHandle<()>> = None;
    let mut progress_tick = tokio::time::interval(Duration::from_millis(250));
    progress_tick.set_missed_tick_behavior(tokio::time::MissedTickBehavior::Skip);

    loop {
        if shutdown_requested.load(Ordering::Acquire) {
            break;
        }
        let cmd = tokio::select! {
            maybe_cmd = rx.recv() => {
                match maybe_cmd {
                    Some(c) => c,
                    None => break,
                }
            }
            _ = progress_tick.tick() => {
                if shutdown_requested.load(Ordering::Acquire) {
                    break;
                }
                if pb.is_playing {
                    let raw_pos = decode_position_ms.load(Ordering::Acquire);
                    let clamped_pos = if pb.duration_ms > 0 {
                        raw_pos.min(pb.duration_ms)
                    } else {
                        raw_pos
                    };
                    if clamped_pos != pb.position_ms {
                        pb.position_ms = clamped_pos;
                        emit_playback_state(&callbacks, &mut pb);
                    }
                    if decode_finished.swap(false, Ordering::AcqRel) {
                        if let Some(j) = current_decode_join.take() {
                            let _ = j.join();
                        }
                        if let Some(next_idx) = next_track_index_on_eof(
                            pb.current_index,
                            pb.queue.len(),
                            pb.repeat_mode,
                        ) {
                            pb.current_index = Some(next_idx);
                            let next_id = pb.queue[next_idx].item_id.clone();
                            start_track(
                                &next_id,
                                &client,
                                &http,
                                &download_http,
                                &auth,
                                &disk_cache,
                                &callbacks,
                                &settings,
                                &ring_slot,
                                &mut pb,
                                &mut current_decode_join,
                                &decoder_running,
                                &decode_stop,
                                &decode_paused,
                                &decode_seek_ms,
                                &decode_position_ms,
                                &decode_finished,
                                &ring_detach_requested,
                                &shutdown_requested,
                            )
                            .await;
                        } else {
                            pb.is_playing = false;
                            if pb.duration_ms > 0 {
                                pb.position_ms = pb.duration_ms;
                            }
                            emit_playback_state(&callbacks, &mut pb);
                        }
                    }
                }
                continue;
            }
        };
        if shutdown_requested.load(Ordering::Acquire) {
            break;
        }
        match cmd {
            CommandMsg::AttachRing(writer) => {
                ring_detach_requested.store(false, Ordering::Release);
                if let Ok(mut guard) = ring_slot.lock() {
                    *guard = Some(ActiveRingHandle { writer });
                }
            }
            CommandMsg::DetachRing => {
                decode_stop.store(true, Ordering::Release);
                if let Some(j) = current_decode_join.take() {
                    let _ = j.join();
                }
                if let Ok(mut guard) = ring_slot.lock() {
                    if let Some(ref handle) = *guard {
                        handle.writer.set_active(false);
                    }
                    *guard = None;
                }
                ring_active_ptr.store(std::ptr::null_mut(), Ordering::Release);
            }
            CommandMsg::Play => {
                if !decoder_running.load(Ordering::Acquire) {
                    if let Some(idx) = pb.current_index.filter(|&i| i < pb.queue.len()) {
                        let id = pb.queue[idx].item_id.clone();
                        start_track(
                            &id,
                            &client,
                            &http,
                            &download_http,
                            &auth,
                            &disk_cache,
                            &callbacks,
                            &settings,
                            &ring_slot,
                            &mut pb,
                            &mut current_decode_join,
                            &decoder_running,
                            &decode_stop,
                            &decode_paused,
                            &decode_seek_ms,
                            &decode_position_ms,
                            &decode_finished,
                            &ring_detach_requested,
                            &shutdown_requested,
                        )
                        .await;
                        continue;
                    }
                }
                decode_paused.store(false, Ordering::Release);
                pb.is_playing = true;
                emit_playback_state(&callbacks, &mut pb);
            }
            CommandMsg::Pause => {
                decode_paused.store(true, Ordering::Release);
                pb.is_playing = false;
                emit_playback_state(&callbacks, &mut pb);
            }
            CommandMsg::PlayPause => {
                let next_play = !pb.is_playing;
                if next_play && !decoder_running.load(Ordering::Acquire) {
                    if let Some(idx) = pb.current_index.filter(|&i| i < pb.queue.len()) {
                        let id = pb.queue[idx].item_id.clone();
                        start_track(
                            &id,
                            &client,
                            &http,
                            &download_http,
                            &auth,
                            &disk_cache,
                            &callbacks,
                            &settings,
                            &ring_slot,
                            &mut pb,
                            &mut current_decode_join,
                            &decoder_running,
                            &decode_stop,
                            &decode_paused,
                            &decode_seek_ms,
                            &decode_position_ms,
                            &decode_finished,
                            &ring_detach_requested,
                            &shutdown_requested,
                        )
                        .await;
                        continue;
                    }
                }
                decode_paused.store(!next_play, Ordering::Release);
                pb.is_playing = next_play;
                emit_playback_state(&callbacks, &mut pb);
            }
            CommandMsg::Stop => {
                decode_stop.store(true, Ordering::Release);
                if let Some(j) = current_decode_join.take() {
                    let _ = j.join();
                }
                decode_position_ms.store(0, Ordering::Release);
                decode_finished.store(false, Ordering::Release);
                pb.is_playing = false;
                pb.position_ms = 0;
                emit_playback_state(&callbacks, &mut pb);
            }
            CommandMsg::SeekMs(ms) => {
                let clamped = if pb.duration_ms > 0 {
                    ms.min(pb.duration_ms)
                } else {
                    ms
                };
                decode_position_ms.store(clamped, Ordering::Release);
                decode_seek_ms.store(clamped, Ordering::Release);
                pb.position_ms = clamped;
                emit_playback_state(&callbacks, &mut pb);
            }
            CommandMsg::SetRepeat(mode) => {
                pb.repeat_mode = mode;
                emit_playback_state(&callbacks, &mut pb);
            }
            CommandMsg::SetShuffle(enabled) => {
                pb.shuffle = enabled;
                emit_playback_state(&callbacks, &mut pb);
            }
            CommandMsg::SetLike(like) => {
                pb.like_status = like;
                emit_playback_state(&callbacks, &mut pb);
            }
            CommandMsg::ClearQueue => {
                pb.queue.clear();
                pb.current_index = None;
                emit_queue(&callbacks, &mut pb);
            }
            CommandMsg::RemoveQueueItem(idx) => {
                let idx = idx as usize;
                if idx < pb.queue.len() {
                    pb.queue.remove(idx);
                    if let Some(cur) = pb.current_index {
                        if cur == idx {
                            pb.current_index = None;
                        } else if cur > idx {
                            pb.current_index = Some(cur - 1);
                        }
                    }
                    emit_queue(&callbacks, &mut pb);
                }
            }
            CommandMsg::MoveQueueItem(from, to) => {
                let from = from as usize;
                let to = to as usize;
                if from < pb.queue.len() && to < pb.queue.len() && from != to {
                    let item = pb.queue.remove(from);
                    pb.queue.insert(to, item);
                    emit_queue(&callbacks, &mut pb);
                }
            }
            CommandMsg::EnqueueTrack(item_id) => {
                pb.queue.push(QueueEntry {
                    item_id: item_id.clone(),
                    title: item_id,
                    artist: String::new(),
                    album: String::new(),
                    duration_ms: 0,
                });
                emit_queue(&callbacks, &mut pb);
            }
            CommandMsg::Search { query, filter, gen } => {
                match client.search(&query, filter, &auth).await {
                    Ok(items) => emit_catalog_results(&callbacks, false, &items, gen),
                    Err(e) => {
                        host_log(&callbacks, EDMP_LOG_WARN, &format!("Search failed: {e}"));
                        emit_catalog_results(&callbacks, false, &[], gen);
                    }
                }
            }
            CommandMsg::Browse {
                section,
                item_id,
                gen,
            } => {
                let override_id = if item_id.is_empty() {
                    None
                } else {
                    Some(item_id.as_str())
                };
                match client.browse(section, override_id, &auth).await {
                    Ok(items) => emit_catalog_results(&callbacks, true, &items, gen),
                    Err(e) => {
                        host_log(&callbacks, EDMP_LOG_WARN, &format!("Browse failed: {e}"));
                        emit_catalog_results(&callbacks, true, &[], gen);
                    }
                }
            }
            CommandMsg::Next => {
                if let Some(cur) = pb.current_index {
                    if cur + 1 < pb.queue.len() {
                        let next_id = pb.queue[cur + 1].item_id.clone();
                        pb.current_index = Some(cur + 1);
                        start_track(
                            &next_id,
                            &client,
                            &http,
                            &download_http,
                            &auth,
                            &disk_cache,
                            &callbacks,
                            &settings,
                            &ring_slot,
                            &mut pb,
                            &mut current_decode_join,
                            &decoder_running,
                            &decode_stop,
                            &decode_paused,
                            &decode_seek_ms,
                            &decode_position_ms,
                            &decode_finished,
                            &ring_detach_requested,
                            &shutdown_requested,
                        )
                        .await;
                    }
                }
            }
            CommandMsg::Prev => {
                if let Some(cur) = pb.current_index {
                    if cur > 0 {
                        let prev_id = pb.queue[cur - 1].item_id.clone();
                        pb.current_index = Some(cur - 1);
                        start_track(
                            &prev_id,
                            &client,
                            &http,
                            &download_http,
                            &auth,
                            &disk_cache,
                            &callbacks,
                            &settings,
                            &ring_slot,
                            &mut pb,
                            &mut current_decode_join,
                            &decoder_running,
                            &decode_stop,
                            &decode_paused,
                            &decode_seek_ms,
                            &decode_position_ms,
                            &decode_finished,
                            &ring_detach_requested,
                            &shutdown_requested,
                        )
                        .await;
                    }
                }
            }
            CommandMsg::PlayQueueIndex(idx) => {
                let idx = idx as usize;
                if idx < pb.queue.len() {
                    pb.current_index = Some(idx);
                    let id = pb.queue[idx].item_id.clone();
                    start_track(
                        &id,
                        &client,
                        &http,
                        &download_http,
                        &auth,
                        &disk_cache,
                        &callbacks,
                        &settings,
                        &ring_slot,
                        &mut pb,
                        &mut current_decode_join,
                        &decoder_running,
                        &decode_stop,
                        &decode_paused,
                        &decode_seek_ms,
                        &decode_position_ms,
                        &decode_finished,
                        &ring_detach_requested,
                        &shutdown_requested,
                    )
                    .await;
                }
            }
            CommandMsg::PlayCatalogItem(item_id) => {
                let target_video_id = if innertube::is_likely_video_id(&item_id) {
                    if !pb.queue.iter().any(|q| q.item_id == item_id) {
                        pb.queue.insert(
                            0,
                            QueueEntry {
                                item_id: item_id.clone(),
                                title: item_id.clone(),
                                artist: String::new(),
                                album: String::new(),
                                duration_ms: 0,
                            },
                        );
                        pb.current_index = Some(0);
                    } else if let Some(pos) = pb.queue.iter().position(|q| q.item_id == item_id) {
                        pb.current_index = Some(pos);
                    }
                    item_id
                } else {
                    match client.browse(0, Some(&item_id), &auth).await {
                        Ok(items) => {
                            let tracks: Vec<_> = items
                                .into_iter()
                                .filter(|i| {
                                    i.kind == EDMP_ITEM_TRACK
                                        && innertube::is_likely_video_id(&i.item_id)
                                })
                                .collect();
                            if tracks.is_empty() {
                                host_log(
                                    &callbacks,
                                    EDMP_LOG_WARN,
                                    &format!("Catalog item {item_id} contains no playable tracks"),
                                );
                                continue;
                            }
                            let first_id = tracks[0].item_id.clone();
                            pb.queue = tracks
                                .into_iter()
                                .map(|t| QueueEntry {
                                    item_id: t.item_id,
                                    title: t.title,
                                    artist: t.subtitle,
                                    album: String::new(),
                                    duration_ms: t.duration_ms,
                                })
                                .collect();
                            pb.current_index = Some(0);
                            emit_queue(&callbacks, &mut pb);
                            first_id
                        }
                        Err(e) => {
                            host_log(
                                &callbacks,
                                EDMP_LOG_ERROR,
                                &format!("Failed to expand catalog item {item_id}: {e}"),
                            );
                            continue;
                        }
                    }
                };
                start_track(
                    &target_video_id,
                    &client,
                    &http,
                    &download_http,
                    &auth,
                    &disk_cache,
                    &callbacks,
                    &settings,
                    &ring_slot,
                    &mut pb,
                    &mut current_decode_join,
                    &decoder_running,
                    &decode_stop,
                    &decode_paused,
                    &decode_seek_ms,
                    &decode_position_ms,
                    &decode_finished,
                    &ring_detach_requested,
                    &shutdown_requested,
                )
                .await;
                if let Ok(next_items) = client.fetch_next_queue(&target_video_id, &auth).await {
                    for ni in next_items {
                        if !pb.queue.iter().any(|q| q.item_id == ni.item_id) {
                            pb.queue.push(QueueEntry {
                                item_id: ni.item_id,
                                title: ni.title,
                                artist: ni.subtitle,
                                album: String::new(),
                                duration_ms: ni.duration_ms,
                            });
                        }
                    }
                    emit_queue(&callbacks, &mut pb);
                }
            }
            CommandMsg::BeginAuth(method) => {
                let client_id = settings
                    .lock()
                    .map(|s| s.oauth_client_id.clone())
                    .unwrap_or_default();
                if method == EDMP_AUTH_METHOD_MANUAL_TOKEN || client_id.is_empty() {
                    emit_auth_state(
                        &callbacks,
                        EDMP_AUTH_PENDING_TOKEN_INPUT,
                        0,
                        "https://music.youtube.com",
                        "",
                        "",
                        "",
                    );
                } else {
                    match client.start_device_code_auth(&client_id).await {
                        Ok(prompt) => {
                            emit_auth_state(
                                &callbacks,
                                EDMP_AUTH_PENDING_DEVICE_CODE,
                                prompt.expires_in,
                                &prompt.verification_url,
                                &prompt.user_code,
                                "",
                                "",
                            );
                        }
                        Err(e) => {
                            emit_auth_state(&callbacks, EDMP_AUTH_ERROR, 0, "", "", "", &e);
                        }
                    }
                }
            }
            CommandMsg::CancelAuth => {
                emit_auth_state(&callbacks, EDMP_AUTH_UNAUTHENTICATED, 0, "", "", "", "");
            }
            CommandMsg::SubmitToken(token) => {
                let trimmed = token.trim();
                if trimmed.is_empty() {
                    emit_auth_state(
                        &callbacks,
                        EDMP_AUTH_ERROR,
                        0,
                        "",
                        "",
                        "",
                        "Empty token or cookie header",
                    );
                } else {
                    if trimmed.contains('=') && trimmed.contains(';') {
                        auth.cookie_header = Some(trimmed.to_string());
                    } else {
                        auth.access_token = Some(trimmed.to_string());
                    }
                    auth.account_label = Some("YouTube Music Account".to_string());
                    let creds = VaultCredentials {
                        access_token: auth.access_token.clone(),
                        refresh_token: auth.refresh_token.clone(),
                        cookie_header: auth.cookie_header.clone(),
                        account_label: auth.account_label.clone(),
                        expires_at_epoch_sec: 0,
                    };
                    if let Err(e) = vault.save(&creds) {
                        host_log(&callbacks, EDMP_LOG_WARN, &format!("Vault save failed: {e}"));
                    }
                    emit_auth_state(
                        &callbacks,
                        EDMP_AUTH_AUTHENTICATED,
                        0,
                        "",
                        "",
                        "YouTube Music Account",
                        "",
                    );
                }
            }
            CommandMsg::Logout => {
                auth = StoredAuth::default();
                vault.clear();
                emit_auth_state(&callbacks, EDMP_AUTH_UNAUTHENTICATED, 0, "", "", "", "");
            }
            CommandMsg::ApplySetting { key, value } => {
                if let Ok(mut st) = settings.lock() {
                    match key.as_str() {
                        "ytm.loudness_norm" => {
                            st.loudness_norm = matches!(value.as_str(), "1" | "true" | "True");
                        }
                        "ytm.eq_preset" => {
                            st.eq_preset = EqPreset::from_str_name(&value);
                        }
                        "ytm.sponsorblock" => {
                            st.sponsorblock = matches!(value.as_str(), "1" | "true" | "True");
                        }
                        "ytm.cache_max_mb" => {
                            if let Ok(mb) = value.parse::<u64>() {
                                st.cache_max_mb = mb.min(2048);
                                disk_cache.set_max_mb(st.cache_max_mb);
                            }
                        }
                        "ytm.oauth_client_id" => {
                            st.oauth_client_id = value;
                        }
                        _ => {}
                    }
                }
            }
        }
    }

    decode_stop.store(true, Ordering::Release);
    if let Some(j) = current_decode_join.take() {
        let _ = j.join();
    }
}

#[allow(clippy::too_many_arguments)]
async fn start_track(
    video_id: &str,
    client: &InnerTubeClient,
    http: &reqwest::Client,
    download_http: &reqwest::Client,
    auth: &StoredAuth,
    disk_cache: &AudioDiskCache,
    callbacks: &Arc<EdmpHostCallbacks>,
    settings: &Arc<Mutex<YtmSettings>>,
    ring_slot: &Arc<Mutex<Option<ActiveRingHandle>>>,
    pb: &mut PlaybackRuntime,
    current_decode_join: &mut Option<std::thread::JoinHandle<()>>,
    decoder_running: &Arc<AtomicBool>,
    decode_stop: &Arc<AtomicBool>,
    decode_paused: &Arc<AtomicBool>,
    decode_seek_ms: &Arc<AtomicU64>,
    decode_position_ms: &Arc<AtomicU64>,
    decode_finished: &Arc<AtomicBool>,
    ring_detach_requested: &Arc<AtomicBool>,
    shutdown_requested: &Arc<AtomicBool>,
) {
    decode_stop.store(true, Ordering::Release);
    if let Some(j) = current_decode_join.take() {
        let _ = j.join();
    }
    decode_position_ms.store(0, Ordering::Release);
    decode_finished.store(false, Ordering::Release);

    let (resolved, audio_bytes) = if let Some(cached) = disk_cache.get(video_id) {
        match client.resolve_stream(video_id, auth).await {
            Ok(r) => {
                host_log(
                    callbacks,
                    EDMP_LOG_INFO,
                    &format!(
                        "Loaded cached track {video_id} via {} (itag={}, mime={}, bytes={})",
                        r.client_name,
                        r.itag,
                        r.mime_type,
                        cached.len()
                    ),
                );
                (r, cached)
            }
            Err(e) => {
                host_log(
                    callbacks,
                    EDMP_LOG_ERROR,
                    &format!("Resolve cached track metadata failed: {e}"),
                );
                pb.is_playing = false;
                pb.position_ms = 0;
                emit_playback_state(callbacks, pb);
                return;
            }
        }
    } else {
        match client
            .resolve_and_download_stream(video_id, auth, download_http)
            .await
        {
            Ok((downloaded, warnings)) => {
                if !warnings.is_empty() {
                    host_log(
                        callbacks,
                        EDMP_LOG_WARN,
                        &format!(
                            "Fallback attempts before success for {video_id}: {}",
                            warnings.join(" | ")
                        ),
                    );
                }
                let r = downloaded.resolution;
                let v = downloaded.audio_bytes;
                host_log(
                    callbacks,
                    EDMP_LOG_INFO,
                    &format!(
                        "Resolved track {video_id} via {} (itag={}, mime={}, bytes={})",
                        r.client_name,
                        r.itag,
                        r.mime_type,
                        v.len()
                    ),
                );
                disk_cache.put(video_id, &v);
                (r, v)
            }
            Err(e) => {
                host_log(
                    callbacks,
                    EDMP_LOG_ERROR,
                    &format!("Resolve/download track failed: {e}"),
                );
                pb.is_playing = false;
                pb.position_ms = 0;
                emit_playback_state(callbacks, pb);
                return;
            }
        }
    };

    pb.duration_ms = resolved.duration_ms;
    pb.position_ms = 0;
    pb.is_playing = true;
    emit_metadata(
        callbacks,
        pb,
        &resolved.video_id,
        &resolved.title,
        &resolved.artist,
        &resolved.album,
        resolved.artwork_url.as_deref().unwrap_or(""),
        resolved.duration_ms,
    );
    emit_playback_state(callbacks, pb);

    if let Some(idx) = pb.current_index {
        if let Some(q) = pb.queue.get_mut(idx) {
            q.title = resolved.title.clone();
            q.artist = resolved.artist.clone();
            q.duration_ms = resolved.duration_ms;
        }
        emit_queue(callbacks, pb);
    }

    let sb_enabled = settings.lock().map(|s| s.sponsorblock).unwrap_or(true);
    let skip_segments = if sb_enabled {
        tokio::time::timeout(
            Duration::from_secs(2),
            sponsorblock::fetch_skip_segments(http, video_id),
        )
        .await
        .ok()
        .and_then(|r| r.ok())
        .unwrap_or_default()
    } else {
        Vec::new()
    };

    decode_paused.store(false, Ordering::Release);
    *current_decode_join = Some(spawn_decode_loop(
        audio_bytes,
        resolved.mime_type,
        resolved.loudness_db,
        skip_segments,
        Arc::clone(ring_slot),
        Arc::clone(callbacks),
        Arc::clone(settings),
        Arc::clone(decoder_running),
        Arc::clone(decode_stop),
        Arc::clone(decode_paused),
        Arc::clone(decode_seek_ms),
        Arc::clone(decode_position_ms),
        Arc::clone(decode_finished),
        Arc::clone(ring_detach_requested),
        Arc::clone(shutdown_requested),
    ));

    if let Some(lyr) =
        lyrics::fetch_lyrics(http, &resolved.title, &resolved.artist, resolved.duration_ms).await
    {
        emit_lyrics(callbacks, pb, &lyr);
    }

    if let Some(art_url) = resolved.artwork_url.as_deref() {
        if let Ok(resp) = http.get(art_url).send().await {
            if resp.status().is_success() {
                let is_png = resp
                    .headers()
                    .get(reqwest::header::CONTENT_TYPE)
                    .and_then(|v| v.to_str().ok())
                    .is_some_and(|ct| ct.contains("png"));
                if let Ok(bytes) = resp.bytes().await {
                    emit_artwork(
                        callbacks,
                        pb,
                        if is_png {
                            EDMP_ARTWORK_PNG
                        } else {
                            EDMP_ARTWORK_JPEG
                        },
                        &bytes,
                    );
                }
            }
        }
    }
}

// ============================================================================
// C-ABI v1 Exported VTable Implementation
// ============================================================================

unsafe fn cstr_to_string(ptr: *const c_char) -> String {
    if ptr.is_null() {
        String::new()
    } else {
        CStr::from_ptr(ptr).to_string_lossy().into_owned()
    }
}

unsafe extern "C" fn ytm_get_info(out_info: *mut EdmpProviderInfo) -> EdmpProviderResult {
    ffi_guard(|| {
        if out_info.is_null() {
            return EDMP_PROVIDER_ERR_INVALID_ARG;
        }
        *out_info = EdmpProviderInfo {
            struct_size: std::mem::size_of::<EdmpProviderInfo>() as u32,
            abi_version: EDMP_PROVIDER_ABI_VERSION,
            id: PROVIDER_ID.as_ptr() as *const c_char,
            display_name: PROVIDER_NAME.as_ptr() as *const c_char,
            version: PROVIDER_VERSION.as_ptr() as *const c_char,
            capabilities_mask: YTM_CAPABILITIES,
        };
        EDMP_PROVIDER_OK
    })
}

unsafe extern "C" fn ytm_create(
    config: *const EdmpProviderInitConfig,
    callbacks: *const EdmpHostCallbacks,
    out_handle: *mut *mut EdmpProviderHandle,
) -> EdmpProviderResult {
    ffi_guard(|| {
        if config.is_null() || callbacks.is_null() || out_handle.is_null() {
            return EDMP_PROVIDER_ERR_INVALID_ARG;
        }
        let cfg = &*config;
        let cb = &*callbacks;
        if cfg.abi_version != EDMP_PROVIDER_ABI_VERSION
            || cb.abi_version != EDMP_PROVIDER_ABI_VERSION
            || (cfg.struct_size as usize) < std::mem::size_of::<EdmpProviderInitConfig>()
            || (cb.struct_size as usize) < std::mem::size_of::<EdmpHostCallbacks>()
        {
            return EDMP_PROVIDER_ERR_INVALID_ARG;
        }

        let data_dir = PathBuf::from(cstr_to_string(cfg.data_dir_utf8));
        let locale = {
            let s = cstr_to_string(cfg.locale_utf8);
            if s.is_empty() {
                "en-US".to_string()
            } else {
                s
            }
        };
        let is_wine = cfg.is_wine_or_proton != 0;

        let rt = match tokio::runtime::Builder::new_multi_thread()
            .worker_threads(2)
            .thread_name("edmp-ytm-rt")
            .enable_all()
            .build()
        {
            Ok(r) => r,
            Err(_) => return EDMP_PROVIDER_ERR_INTERNAL,
        };

        let (cmd_tx, cmd_rx) = mpsc::channel::<CommandMsg>(256);
        let shutdown_requested = Arc::new(AtomicBool::new(false));
        let ring_detach_requested = Arc::new(AtomicBool::new(false));
        let decoder_running = Arc::new(AtomicBool::new(false));
        let ring_active_ptr = Arc::new(AtomicPtr::new(std::ptr::null_mut()));
        let settings = Arc::new(Mutex::new(YtmSettings::default()));
        let cb_arc = Arc::new(*cb);
        let worker_done = Arc::new(AtomicBool::new(false));
        let decode_stop = Arc::new(AtomicBool::new(false));
        let decode_paused = Arc::new(AtomicBool::new(false));
        let decode_seek_ms = Arc::new(AtomicU64::new(u64::MAX));
        let decode_position_ms = Arc::new(AtomicU64::new(0));
        let decode_finished = Arc::new(AtomicBool::new(false));

        rt.spawn(run_command_actor(
            cmd_rx,
            data_dir,
            locale,
            is_wine,
            Arc::clone(&cb_arc),
            Arc::clone(&settings),
            Arc::clone(&ring_active_ptr),
            Arc::clone(&decoder_running),
            Arc::clone(&decode_stop),
            Arc::clone(&decode_paused),
            Arc::clone(&decode_seek_ms),
            Arc::clone(&decode_position_ms),
            Arc::clone(&decode_finished),
            Arc::clone(&ring_detach_requested),
            Arc::clone(&shutdown_requested),
            Arc::clone(&worker_done),
        ));

        let state = Box::new(ProviderState {
            shutdown_requested,
            ring_detach_requested,
            decoder_running,
            ring_active_ptr,
            cmd_tx,
            settings,
            callbacks: cb_arc,
            runtime: Mutex::new(Some(rt)),
            decoder_thread: Mutex::new(None),
            decode_stop,
        });

        *out_handle = Box::into_raw(state) as *mut EdmpProviderHandle;
        EDMP_PROVIDER_OK
    })
}

unsafe extern "C" fn ytm_attach_ring(
    handle: *mut EdmpProviderHandle,
    ring: *const EdmpSpscRingDesc,
) -> EdmpProviderResult {
    ffi_guard(|| {
        if handle.is_null() || ring.is_null() {
            return EDMP_PROVIDER_ERR_INVALID_ARG;
        }
        let state = &*(handle as *const ProviderState);
        if state.shutdown_requested.load(Ordering::Acquire) {
            return EDMP_PROVIDER_ERR_SHUTTING_DOWN;
        }
        let desc = &*ring;
        if desc.abi_version != EDMP_PROVIDER_ABI_VERSION
            || (desc.struct_size as usize) < std::mem::size_of::<EdmpSpscRingDesc>()
        {
            return EDMP_PROVIDER_ERR_INVALID_ARG;
        }
        let Some(writer) = SpscWriter::from_desc(desc) else {
            return EDMP_PROVIDER_ERR_INVALID_ARG;
        };
        state
            .ring_active_ptr
            .store(desc.header as *mut AudioRingHeader, Ordering::Release);
        state.ring_detach_requested.store(false, Ordering::Release);

        match state.cmd_tx.try_send(CommandMsg::AttachRing(writer)) {
            Ok(()) => EDMP_PROVIDER_OK,
            Err(mpsc::error::TrySendError::Closed(_)) => EDMP_PROVIDER_ERR_SHUTTING_DOWN,
            Err(mpsc::error::TrySendError::Full(_)) => EDMP_PROVIDER_ERR_RATE_LIMITED,
        }
    })
}

unsafe extern "C" fn ytm_detach_ring(handle: *mut EdmpProviderHandle) -> EdmpProviderResult {
    ffi_guard(|| {
        if handle.is_null() {
            return EDMP_PROVIDER_ERR_INVALID_ARG;
        }
        let state = &*(handle as *const ProviderState);
        state.ring_detach_requested.store(true, Ordering::Release);
        state.decode_stop.store(true, Ordering::Release);
        let _ = state.cmd_tx.try_send(CommandMsg::DetachRing);

        let deadline = Instant::now() + Duration::from_millis(200);
        while Instant::now() < deadline {
            if !state.decoder_running.load(Ordering::Acquire)
                && state.ring_active_ptr.load(Ordering::Acquire).is_null()
            {
                return EDMP_PROVIDER_OK;
            }
            std::thread::sleep(Duration::from_millis(2));
        }
        if !state.decoder_running.load(Ordering::Acquire) {
            let hdr = state
                .ring_active_ptr
                .swap(std::ptr::null_mut(), Ordering::AcqRel);
            if !hdr.is_null() {
                (*hdr).flags.fetch_and(!AUDIO_FLAG_ACTIVE, Ordering::Release);
            }
            return EDMP_PROVIDER_OK;
        }
        EDMP_PROVIDER_ERR_TIMEOUT
    })
}

unsafe extern "C" fn ytm_send_command(
    handle: *mut EdmpProviderHandle,
    cmd: *const EdmpCommand,
) -> EdmpProviderResult {
    ffi_guard(|| {
        if handle.is_null() || cmd.is_null() {
            return EDMP_PROVIDER_ERR_INVALID_ARG;
        }
        let state = &*(handle as *const ProviderState);
        if state.shutdown_requested.load(Ordering::Acquire) {
            return EDMP_PROVIDER_ERR_SHUTTING_DOWN;
        }
        let c = &*cmd;
        if c.abi_version != EDMP_PROVIDER_ABI_VERSION
            || (c.struct_size as usize) < std::mem::size_of::<EdmpCommand>()
        {
            return EDMP_PROVIDER_ERR_INVALID_ARG;
        }

        let msg = match c.type_ {
            EDMP_CMD_PLAY => CommandMsg::Play,
            EDMP_CMD_PAUSE => CommandMsg::Pause,
            EDMP_CMD_PLAY_PAUSE => CommandMsg::PlayPause,
            EDMP_CMD_STOP => CommandMsg::Stop,
            EDMP_CMD_NEXT => CommandMsg::Next,
            EDMP_CMD_PREV => CommandMsg::Prev,
            EDMP_CMD_SEEK_MS => CommandMsg::SeekMs(c.arg_u64),
            EDMP_CMD_SET_VOLUME => return EDMP_PROVIDER_OK, // Master volume stays in Wwise RTPC
            EDMP_CMD_SET_REPEAT => CommandMsg::SetRepeat(c.arg_u32_a as u8),
            EDMP_CMD_SET_SHUFFLE => CommandMsg::SetShuffle(c.arg_u32_a != 0),
            EDMP_CMD_SET_LIKE => CommandMsg::SetLike(c.arg_u32_a as u8),
            EDMP_CMD_PLAY_QUEUE_INDEX => CommandMsg::PlayQueueIndex(c.arg_u32_a),
            EDMP_CMD_REMOVE_QUEUE_ITEM => CommandMsg::RemoveQueueItem(c.arg_u32_a),
            EDMP_CMD_MOVE_QUEUE_ITEM => CommandMsg::MoveQueueItem(c.arg_u32_a, c.arg_u32_b),
            EDMP_CMD_CLEAR_QUEUE => CommandMsg::ClearQueue,
            EDMP_CMD_ENQUEUE_TRACK => CommandMsg::EnqueueTrack(cstr_to_string(c.str_arg_a)),
            EDMP_CMD_SEARCH => CommandMsg::Search {
                query: cstr_to_string(c.str_arg_a),
                filter: c.arg_u32_a,
                gen: c.request_generation,
            },
            EDMP_CMD_BROWSE => CommandMsg::Browse {
                section: c.arg_u32_a,
                item_id: cstr_to_string(c.str_arg_a),
                gen: c.request_generation,
            },
            EDMP_CMD_PLAY_CATALOG_ITEM => CommandMsg::PlayCatalogItem(cstr_to_string(c.str_arg_a)),
            EDMP_CMD_BEGIN_AUTH => CommandMsg::BeginAuth(c.arg_u32_a),
            EDMP_CMD_CANCEL_AUTH => CommandMsg::CancelAuth,
            EDMP_CMD_SUBMIT_TOKEN => CommandMsg::SubmitToken(cstr_to_string(c.str_arg_a)),
            EDMP_CMD_LOGOUT => CommandMsg::Logout,
            EDMP_CMD_APPLY_SETTING => CommandMsg::ApplySetting {
                key: cstr_to_string(c.str_arg_a),
                value: cstr_to_string(c.str_arg_b),
            },
            _ => return EDMP_PROVIDER_ERR_UNSUPPORTED,
        };

        match state.cmd_tx.try_send(msg) {
            Ok(()) => EDMP_PROVIDER_OK,
            Err(mpsc::error::TrySendError::Closed(_)) => EDMP_PROVIDER_ERR_SHUTTING_DOWN,
            Err(mpsc::error::TrySendError::Full(_)) => EDMP_PROVIDER_ERR_RATE_LIMITED,
        }
    })
}

unsafe extern "C" fn ytm_enumerate_settings(
    handle: *mut EdmpProviderHandle,
    visitor: Option<unsafe extern "C" fn(ctx: *mut c_void, desc: *const EdmpSettingDesc)>,
    ctx: *mut c_void,
) -> EdmpProviderResult {
    ffi_guard(|| {
        if handle.is_null() {
            return EDMP_PROVIDER_ERR_INVALID_ARG;
        }
        let Some(visit) = visitor else {
            return EDMP_PROVIDER_ERR_INVALID_ARG;
        };
        let state = &*(handle as *const ProviderState);
        let st = match state.settings.lock() {
            Ok(g) => g.clone(),
            Err(_) => return EDMP_PROVIDER_ERR_INTERNAL,
        };

        let eq_labels: [*const c_char; 4] = [
            b"flat\0".as_ptr() as *const c_char,
            b"bass_boost\0".as_ptr() as *const c_char,
            b"vocal\0".as_ptr() as *const c_char,
            b"treble\0".as_ptr() as *const c_char,
        ];

        let entries: Vec<(u32, &str, &str, String, f32, f32, *const *const c_char, u32)> = vec![
            (
                EDMP_SETTING_BOOL,
                "ytm.loudness_norm",
                "Loudness Normalization (-14 LUFS)",
                if st.loudness_norm { "true" } else { "false" }.to_string(),
                0.0,
                1.0,
                std::ptr::null(),
                0,
            ),
            (
                EDMP_SETTING_ENUM,
                "ytm.eq_preset",
                "3-Band EQ Preset",
                st.eq_preset.as_str().to_string(),
                0.0,
                3.0,
                eq_labels.as_ptr(),
                eq_labels.len() as u32,
            ),
            (
                EDMP_SETTING_BOOL,
                "ytm.sponsorblock",
                "SponsorBlock Auto-Skip",
                if st.sponsorblock { "true" } else { "false" }.to_string(),
                0.0,
                1.0,
                std::ptr::null(),
                0,
            ),
            (
                EDMP_SETTING_INT,
                "ytm.cache_max_mb",
                "Audio Disk Cache (MB)",
                st.cache_max_mb.to_string(),
                0.0,
                2048.0,
                std::ptr::null(),
                0,
            ),
        ];

        for (ty, key, label, val, min_v, max_v, enum_ptr, enum_cnt) in entries {
            let c_key = CString::new(key).unwrap_or_default();
            let c_lbl = CString::new(label).unwrap_or_default();
            let c_val = CString::new(val).unwrap_or_default();
            let desc = EdmpSettingDesc {
                struct_size: std::mem::size_of::<EdmpSettingDesc>() as u32,
                abi_version: EDMP_PROVIDER_ABI_VERSION,
                type_: ty,
                requires_restart: 0,
                key: c_key.as_ptr(),
                label: c_lbl.as_ptr(),
                current_value_utf8: c_val.as_ptr(),
                min_value: min_v,
                max_value: max_v,
                enum_count: enum_cnt,
                reserved: 0,
                enum_labels: enum_ptr,
            };
            visit(ctx, &desc);
        }
        EDMP_PROVIDER_OK
    })
}

unsafe extern "C" fn ytm_destroy(
    handle: *mut EdmpProviderHandle,
    process_terminating: u32,
) -> EdmpProviderResult {
    ffi_guard(|| {
        if handle.is_null() {
            return EDMP_PROVIDER_ERR_INVALID_ARG;
        }

        // CRITICAL INVARIANT (DllMain / DLL_PROCESS_DETACH):
        // When process_terminating != 0, NEVER call Box::from_raw, Runtime::shutdown_timeout,
        // JoinHandle::join, Mutex::lock, or disk I/O. Only flip atomic flags via shared ref.
        if process_terminating != 0 {
            let state = &*(handle as *const ProviderState);
            state.shutdown_requested.store(true, Ordering::Release);
            state.ring_detach_requested.store(true, Ordering::Release);
            state.decode_stop.store(true, Ordering::Release);
            let hdr = state.ring_active_ptr.load(Ordering::Acquire);
            if !hdr.is_null() {
                (*hdr).flags.fetch_and(!AUDIO_FLAG_ACTIVE, Ordering::Release);
            }
            return EDMP_PROVIDER_OK;
        }

        // Graceful shutdown path (<= 1500 ms).
        {
            let state = &*(handle as *const ProviderState);
            state.shutdown_requested.store(true, Ordering::Release);
            state.ring_detach_requested.store(true, Ordering::Release);
            state.decode_stop.store(true, Ordering::Release);
            let _ = state.cmd_tx.try_send(CommandMsg::DetachRing);
        }

        let deadline = Instant::now() + Duration::from_millis(1500);
        while Instant::now() < deadline {
            let state = &*(handle as *const ProviderState);
            if !state.decoder_running.load(Ordering::Acquire)
                && state.ring_active_ptr.load(Ordering::Acquire).is_null()
            {
                break;
            }
            std::thread::sleep(Duration::from_millis(5));
        }

        let timed_out = {
            let state = &*(handle as *const ProviderState);
            state.decoder_running.load(Ordering::Acquire)
        };
        if timed_out {
            // Intentional leak to prevent UAF on stuck decoder thread.
            return EDMP_PROVIDER_ERR_TIMEOUT;
        }

        let boxed = Box::from_raw(handle as *mut ProviderState);
        if let Ok(mut guard) = boxed.decoder_thread.lock() {
            if let Some(j) = guard.take() {
                let _ = j.join();
            }
        }
        if let Ok(mut rt_guard) = boxed.runtime.lock() {
            if let Some(rt) = rt_guard.take() {
                rt.shutdown_timeout(Duration::from_millis(300));
            }
        }
        let _ = &boxed.callbacks;
        drop(boxed);
        EDMP_PROVIDER_OK
    })
}

static YTM_VTABLE: EdmpProviderVTable = EdmpProviderVTable {
    struct_size: std::mem::size_of::<EdmpProviderVTable>() as u32,
    abi_version: EDMP_PROVIDER_ABI_VERSION,
    get_info: Some(ytm_get_info),
    create: Some(ytm_create),
    attach_ring: Some(ytm_attach_ring),
    detach_ring: Some(ytm_detach_ring),
    send_command: Some(ytm_send_command),
    enumerate_settings: Some(ytm_enumerate_settings),
    destroy: Some(ytm_destroy),
};

/// Trivially panic-free C-ABI entry point returning a static VTable reference.
#[no_mangle]
pub extern "C" fn edmp_provider_ytm_get_vtable() -> *const EdmpProviderVTable {
    &YTM_VTABLE
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::atomic::AtomicU32;

    unsafe extern "C" fn test_now(_ud: *mut c_void) -> u64 {
        1_700_000_000_000
    }

    unsafe extern "C" fn count_settings(ctx: *mut c_void, desc: *const EdmpSettingDesc) {
        assert!(!desc.is_null());
        let counter = &*(ctx as *const AtomicU32);
        counter.fetch_add(1, Ordering::Relaxed);
    }

    #[test]
    fn vtable_lifecycle_and_settings() {
        let vt = unsafe { &*edmp_provider_ytm_get_vtable() };
        assert_eq!(vt.abi_version, EDMP_PROVIDER_ABI_VERSION);

        let mut info = std::mem::MaybeUninit::<EdmpProviderInfo>::zeroed();
        let res = unsafe { (vt.get_info.unwrap())(info.as_mut_ptr()) };
        assert_eq!(res, EDMP_PROVIDER_OK);
        let info = unsafe { info.assume_init() };
        let id = unsafe { CStr::from_ptr(info.id).to_str().unwrap() };
        assert_eq!(id, "ytm");
        assert_ne!(info.capabilities_mask & EDMP_CAP_SUPPORTS_SEARCH, 0);
        assert_ne!(info.capabilities_mask & EDMP_CAP_SUPPORTS_SPONSORBLOCK, 0);

        let dir = std::env::temp_dir().join(format!("edmp_ytm_vt_{}", std::process::id()));
        let c_dir = CString::new(dir.to_string_lossy().as_ref()).unwrap();
        let c_loc = CString::new("en-US").unwrap();
        let cfg = EdmpProviderInitConfig {
            struct_size: std::mem::size_of::<EdmpProviderInitConfig>() as u32,
            abi_version: EDMP_PROVIDER_ABI_VERSION,
            data_dir_utf8: c_dir.as_ptr(),
            locale_utf8: c_loc.as_ptr(),
            is_wine_or_proton: 0,
            reserved: 0,
        };
        let cbs = EdmpHostCallbacks {
            struct_size: std::mem::size_of::<EdmpHostCallbacks>() as u32,
            abi_version: EDMP_PROVIDER_ABI_VERSION,
            user_data: std::ptr::null_mut(),
            now_epoch_ms: Some(test_now),
            on_playback_state: None,
            on_metadata: None,
            on_queue: None,
            on_search_results: None,
            on_browse_results: None,
            on_auth_state: None,
            on_lyrics: None,
            on_artwork: None,
            on_log: None,
        };

        let mut handle: *mut EdmpProviderHandle = std::ptr::null_mut();
        assert_eq!(
            unsafe { (vt.create.unwrap())(&cfg, &cbs, &mut handle) },
            EDMP_PROVIDER_OK
        );
        assert!(!handle.is_null());

        let count = AtomicU32::new(0);
        assert_eq!(
            unsafe {
                (vt.enumerate_settings.unwrap())(
                    handle,
                    Some(count_settings),
                    &count as *const AtomicU32 as *mut c_void,
                )
            },
            EDMP_PROVIDER_OK
        );
        assert_eq!(count.load(Ordering::Relaxed), 4);

        assert_eq!(unsafe { (vt.detach_ring.unwrap())(handle) }, EDMP_PROVIDER_OK);
        assert_eq!(unsafe { (vt.destroy.unwrap())(handle, 0) }, EDMP_PROVIDER_OK);
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn parses_adts_aac_frame_headers_and_offsets() {
        // Minimal 7-byte ADTS header (MPEG-4, AAC-LC, 44100 Hz idx=4, 2 ch, total len=9 bytes -> 2 byte payload).
        let frame1: [u8; 9] = [0xFF, 0xF1, 0x50, 0x80, 0x01, 0x3F, 0xFC, 0xAA, 0xBB];
        let mut buf = Vec::new();
        buf.extend_from_slice(&frame1);
        buf.extend_from_slice(&frame1);
        let parsed = parse_adts_frame(&buf, 0).expect("valid ADTS header");
        assert_eq!(parsed.sample_rate, 44_100);
        assert_eq!(parsed.channels, 2);
        assert_eq!(parsed.payload_start, 7);
        assert_eq!(parsed.payload_end, 9);
        assert_eq!(parsed.next_offset, 9);
        assert_eq!(collect_adts_frame_offsets(&buf), vec![0, 9]);
    }

    #[test]
    fn frame_ms_conversions_roundtrip_without_overflow() {
        assert_eq!(frames_to_ms(0, 44_100), 0);
        assert_eq!(frames_to_ms(44_100, 44_100), 1000);
        assert_eq!(frames_to_ms(48_000 * 3600, 48_000), 3_600_000);
        assert_eq!(frames_to_ms(1234, 0), 0);
        assert_eq!(ms_to_frames(95_000, 44_100), 4_189_500);
        assert_eq!(frames_to_ms(ms_to_frames(95_000, 44_100), 44_100), 95_000);
    }

    #[test]
    fn eof_next_track_respects_repeat_modes() {
        assert_eq!(next_track_index_on_eof(Some(0), 3, EDMP_REPEAT_OFF), Some(1));
        assert_eq!(next_track_index_on_eof(Some(2), 3, EDMP_REPEAT_OFF), None);
        assert_eq!(next_track_index_on_eof(Some(2), 3, EDMP_REPEAT_ALL), Some(0));
        assert_eq!(next_track_index_on_eof(Some(1), 3, EDMP_REPEAT_ONE), Some(1));
        assert_eq!(next_track_index_on_eof(Some(0), 0, EDMP_REPEAT_ALL), None);
    }

    #[test]
    fn process_terminating_destroy_clears_active_flag_lock_free() {
        let vt = unsafe { &*edmp_provider_ytm_get_vtable() };
        let dir = std::env::temp_dir().join(format!("edmp_ytm_term_{}", std::process::id()));
        let c_dir = CString::new(dir.to_string_lossy().as_ref()).unwrap();
        let c_loc = CString::new("en-US").unwrap();
        let cfg = EdmpProviderInitConfig {
            struct_size: std::mem::size_of::<EdmpProviderInitConfig>() as u32,
            abi_version: EDMP_PROVIDER_ABI_VERSION,
            data_dir_utf8: c_dir.as_ptr(),
            locale_utf8: c_loc.as_ptr(),
            is_wine_or_proton: 0,
            reserved: 0,
        };
        let cbs = EdmpHostCallbacks {
            struct_size: std::mem::size_of::<EdmpHostCallbacks>() as u32,
            abi_version: EDMP_PROVIDER_ABI_VERSION,
            user_data: std::ptr::null_mut(),
            now_epoch_ms: Some(test_now),
            on_playback_state: None,
            on_metadata: None,
            on_queue: None,
            on_search_results: None,
            on_browse_results: None,
            on_auth_state: None,
            on_lyrics: None,
            on_artwork: None,
            on_log: None,
        };

        let mut handle: *mut EdmpProviderHandle = std::ptr::null_mut();
        assert_eq!(
            unsafe { (vt.create.unwrap())(&cfg, &cbs, &mut handle) },
            EDMP_PROVIDER_OK
        );

        let mut hdr = AudioRingHeader {
            magic: AUDIO_RING_MAGIC,
            version: AUDIO_RING_VERSION,
            sample_rate: 48_000,
            channels: 2,
            capacity_frames: 64,
            flags: std::sync::atomic::AtomicU32::new(AUDIO_FLAG_ACTIVE | AUDIO_FLAG_PAUSED),
            reserved0: 0,
            pad0: [0; 32],
            write_pos: AtomicU64::new(0),
            producer_heartbeat_ms: AtomicU64::new(0),
            stream_generation: std::sync::atomic::AtomicU32::new(0),
            producer_sample_rate: std::sync::atomic::AtomicU32::new(48_000),
            pad1: [0; 40],
            read_pos: AtomicU64::new(0),
            underrun_count: AtomicU64::new(0),
            overrun_count: AtomicU64::new(0),
            pad2: [0; 40],
        };
        let mut samples = vec![0.0f32; 128];
        let desc = EdmpSpscRingDesc {
            struct_size: std::mem::size_of::<EdmpSpscRingDesc>() as u32,
            abi_version: EDMP_PROVIDER_ABI_VERSION,
            header: &mut hdr as *mut AudioRingHeader as *mut c_void,
            samples: samples.as_mut_ptr(),
            capacity_frames: 64,
            channels: 2,
            initial_sample_rate: 48_000,
            reserved: 0,
        };
        assert_eq!(
            unsafe { (vt.attach_ring.unwrap())(handle, &desc) },
            EDMP_PROVIDER_OK
        );

        // Lock-free process-terminating destroy must clear AUDIO_FLAG_ACTIVE while preserving AUDIO_FLAG_PAUSED.
        assert_eq!(unsafe { (vt.destroy.unwrap())(handle, 1) }, EDMP_PROVIDER_OK);
        assert_eq!(hdr.flags.load(Ordering::Acquire), AUDIO_FLAG_PAUSED);
        let _ = std::fs::remove_dir_all(&dir);
    }
}
