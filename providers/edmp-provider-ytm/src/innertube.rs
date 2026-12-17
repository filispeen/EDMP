//! YouTube Music InnerTube API client and OAuth Device Code flow (ported from grapedjuice/ytm-rs).

use std::sync::Arc;
use std::time::Duration;

use serde::{Deserialize, Serialize};
use serde_json::{json, Value};

const YTM_BASE: &str = "https://music.youtube.com/youtubei/v1";
const YTM_ORIGIN: &str = "https://music.youtube.com";
const PLAYER_ENDPOINT: &str = "https://www.youtube.com/youtubei/v1/player?prettyPrint=false";
const PLAYER_ORIGIN: &str = "https://www.youtube.com";
const CONSENT_COOKIE: &str = "SOCS=CAISAiAD";

/// Exact visionOS Safari User-Agent used by ytm-rs (`src/innertube.rs`).
pub const VISIONOS_UA: &str = "Mozilla/5.0 (Macintosh; Intel Mac OS X 15_7_3) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/26.0 Safari/605.1.15";
/// Exact iOS Producer User-Agent used by ytm-rs (`src/innertube.rs`) for Made for Kids fallback.
pub const IOS_PRODUCER_UA: &str =
    "com.google.ios.youtubeproducer/0.147.945 (iPhone16,2; U; CPU iOS 18_3_2 like Mac OS X;)";
/// Desktop web User-Agent used by ytm-rs (`src/webmusic.rs`) for fetching visitorData.
const WEB_MUSIC_UA: &str = "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/140.0.0.0 Safari/537.36";

/// Chunk sizes for googlevideo `&range=a-b` downloads (matches ytm-rs `src/stream.rs`).
const FIRST_RANGE_BLOCK: u64 = 64 * 1024;
const RANGE_BLOCK: u64 = 256 * 1024;
const MAX_CONCURRENT_CHUNKS: usize = 4;
const CHUNK_TIMEOUT: Duration = Duration::from_secs(20);
const PLAYER_TIMEOUT: Duration = Duration::from_secs(10);

#[derive(Clone, Debug)]
pub struct CatalogItem {
    pub kind: u32,
    pub item_id: String,
    pub title: String,
    pub subtitle: String,
    pub duration_ms: u64,
}

#[derive(Clone, Debug)]
pub struct StreamResolution {
    pub video_id: String,
    pub title: String,
    pub artist: String,
    pub album: String,
    pub duration_ms: u64,
    pub loudness_db: Option<f32>,
    pub stream_url: String,
    pub stream_user_agent: String,
    pub client_name: String,
    pub itag: u64,
    pub mime_type: String,
    pub artwork_url: Option<String>,
}

#[derive(Clone, Debug)]
pub struct DownloadedStream {
    pub resolution: StreamResolution,
    pub audio_bytes: Vec<u8>,
}

#[derive(Clone, Debug, Serialize, Deserialize)]
pub struct DeviceCodePrompt {
    pub device_code: String,
    pub user_code: String,
    pub verification_url: String,
    pub expires_in: u32,
    pub interval: u32,
}

#[derive(Clone, Debug, Serialize, Deserialize, Default)]
pub struct StoredAuth {
    pub access_token: Option<String>,
    pub refresh_token: Option<String>,
    pub cookie_header: Option<String>,
    pub account_label: Option<String>,
}

#[derive(Clone, Copy, Debug)]
struct PlayerClient {
    name: &'static str,
    id: &'static str,
    version: &'static str,
    ua: &'static str,
    model: &'static str,
    os: &'static str,
    os_version: &'static str,
}

const VISIONOS: PlayerClient = PlayerClient {
    name: "VISIONOS",
    id: "101",
    version: "1.02",
    ua: VISIONOS_UA,
    model: "RealityDevice17,1",
    os: "visionOS",
    os_version: "26.5.23O471",
};

const IOS_PRODUCER: PlayerClient = PlayerClient {
    name: "IOS_PRODUCER",
    id: "92",
    version: "0.147.945",
    ua: IOS_PRODUCER_UA,
    model: "iPhone16,2",
    os: "iPhone",
    os_version: "18.3.2.22D82",
};

#[derive(Clone, Debug, PartialEq, Eq)]
pub(crate) struct AudioCandidate {
    pub itag: u64,
    pub url: String,
    pub mime_type: String,
    pub content_length: Option<u64>,
    pub audio_track_id: Option<String>,
}

pub struct InnerTubeClient {
    http: reqwest::Client,
    locale: String,
    visitor_data: std::sync::Mutex<Option<String>>,
}

impl InnerTubeClient {
    pub fn new(http: reqwest::Client, locale: String) -> Self {
        Self {
            http,
            locale,
            visitor_data: std::sync::Mutex::new(None),
        }
    }

    pub fn http(&self) -> &reqwest::Client {
        &self.http
    }

    fn lang_code(&self) -> &str {
        self.locale.split(['-', '_']).next().unwrap_or("en")
    }

    fn web_remix_context(&self) -> Value {
        json!({
            "client": {
                "clientName": "WEB_REMIX",
                "clientVersion": "1.20250101.01.00",
                "hl": self.lang_code(),
                "gl": "US"
            }
        })
    }

    fn store_visitor_data(&self, vd: &str) {
        if !vd.is_empty() {
            if let Ok(mut guard) = self.visitor_data.lock() {
                *guard = Some(vd.to_string());
            }
        }
    }

    fn capture_visitor_data(&self, val: &Value) {
        if let Some(vd) = val["responseContext"]["visitorData"].as_str() {
            self.store_visitor_data(vd);
        }
    }

    fn cached_visitor_data(&self) -> Option<String> {
        self.visitor_data.lock().ok().and_then(|g| g.clone())
    }

    /// Fetches an anonymous visitor ID (matches ytm-rs `ytmapi.rs::read_web` with `sw.js_data`
    /// and `/visitor_id` fallbacks).
    async fn ensure_visitor_data(&self, force_refresh: bool) -> Option<String> {
        if !force_refresh {
            if let Some(vd) = self.cached_visitor_data() {
                return Some(vd);
            }
        }

        // 1. Primary (ytm-rs): GET https://music.youtube.com with Cookie: SOCS=CAISAiAD
        if let Ok(resp) = self
            .http
            .get(YTM_ORIGIN)
            .header("User-Agent", WEB_MUSIC_UA)
            .header("Cookie", CONSENT_COOKIE)
            .timeout(Duration::from_secs(15))
            .send()
            .await
        {
            if resp.status().is_success() {
                let cookie_vd = resp
                    .headers()
                    .get_all(reqwest::header::SET_COOKIE)
                    .iter()
                    .find_map(|c| {
                        let v = c
                            .to_str()
                            .ok()?
                            .strip_prefix("__Secure-YEC=")?
                            .split(';')
                            .next()?;
                        (!v.is_empty()).then(|| v.to_owned())
                    });
                if let Some(vd) = cookie_vd {
                    self.store_visitor_data(&vd);
                    return Some(vd);
                }
                if let Ok(html) = resp.text().await {
                    if let Some(vd) = extract_between(&html, "\"VISITOR_DATA\":\"", "\"") {
                        self.store_visitor_data(vd);
                        return Some(vd.to_string());
                    }
                }
            }
        }

        // 2. Fallback: music.youtube.com/sw.js_data (JSON pointer /0/2/0/0/13).
        if let Ok(resp) = self
            .http
            .get("https://music.youtube.com/sw.js_data")
            .header("User-Agent", WEB_MUSIC_UA)
            .header("Origin", YTM_ORIGIN)
            .header("Referer", "https://music.youtube.com/")
            .timeout(PLAYER_TIMEOUT)
            .send()
            .await
        {
            if resp.status().is_success() {
                if let Ok(text) = resp.text().await {
                    if let Some(vd) = extract_sw_js_visitor_data(&text) {
                        self.store_visitor_data(&vd);
                        return Some(vd);
                    }
                }
            }
        }

        // 3. Fallback: InnerTube /visitor_id endpoint.
        let body = json!({ "context": self.web_remix_context() });
        let resp = self
            .http
            .post(format!("{YTM_BASE}/visitor_id?prettyPrint=false"))
            .header("User-Agent", WEB_MUSIC_UA)
            .header("Origin", YTM_ORIGIN)
            .header("Referer", "https://music.youtube.com/")
            .timeout(PLAYER_TIMEOUT)
            .json(&body)
            .send()
            .await
            .ok()?;
        if !resp.status().is_success() {
            return None;
        }
        let val: Value = resp.json().await.ok()?;
        self.capture_visitor_data(&val);
        self.cached_visitor_data()
    }

    async fn fetch_player_json(
        &self,
        video_id: &str,
        visitor_data: &str,
        client: &PlayerClient,
    ) -> Result<Value, String> {
        let body = build_player_body(video_id, visitor_data, client);
        let mut req = self
            .http
            .post(PLAYER_ENDPOINT)
            .header("User-Agent", client.ua)
            .header("X-YouTube-Client-Name", client.id)
            .header("X-YouTube-Client-Version", client.version)
            .header("Origin", PLAYER_ORIGIN)
            .timeout(PLAYER_TIMEOUT)
            .json(&body);
        if !visitor_data.is_empty() {
            req = req.header("X-Goog-Visitor-Id", visitor_data);
        }

        let resp = req
            .send()
            .await
            .map_err(|e| crate::redaction::redact_log_message(&e.to_string()))?;
        if !resp.status().is_success() {
            return Err(format!("HTTP {}", resp.status()));
        }
        let val: Value = resp
            .json()
            .await
            .map_err(|e| format!("json error: {}", crate::redaction::redact_log_message(&e.to_string())))?;

        self.capture_visitor_data(&val);

        let status = val["playabilityStatus"]["status"]
            .as_str()
            .unwrap_or("UNPLAYABLE");
        if status != "OK" {
            let reason = val["playabilityStatus"]["reason"]
                .as_str()
                .unwrap_or("no reason given");
            return Err(format!("{status}: {reason}"));
        }
        Ok(val)
    }

    async fn fetch_visionos_player_with_retry(&self, video_id: &str) -> Result<Value, String> {
        let vd = self.ensure_visitor_data(false).await.unwrap_or_default();
        match self.fetch_player_json(video_id, &vd, &VISIONOS).await {
            Ok(val) => Ok(val),
            Err(first_err) if first_err.starts_with("LOGIN_REQUIRED") => Err(first_err),
            Err(first_err) => {
                // Match ytm-rs `backend.rs`: stale/flagged visitorData is the usual cause;
                // refresh once and retry.
                let fresh_vd = self.ensure_visitor_data(true).await.unwrap_or_default();
                if fresh_vd.is_empty() || fresh_vd == vd {
                    return Err(first_err);
                }
                self.fetch_player_json(video_id, &fresh_vd, &VISIONOS).await
            }
        }
    }

    fn apply_auth(
        &self,
        mut req: reqwest::RequestBuilder,
        auth: &StoredAuth,
    ) -> reqwest::RequestBuilder {
        if let Some(tok) = auth.access_token.as_deref() {
            if !tok.is_empty() {
                req = req.header("Authorization", format!("Bearer {tok}"));
            }
        }
        if let Some(cookie) = auth.cookie_header.as_deref() {
            if !cookie.is_empty() {
                req = req.header("Cookie", cookie);
            }
        }
        req
    }

    /// Resolves a YouTube Music video_id into track metadata and a direct audio stream URL
    /// (used for cached tracks and metadata lookup).
    pub async fn resolve_stream(
        &self,
        video_id: &str,
        _auth: &StoredAuth,
    ) -> Result<StreamResolution, String> {
        let mut errors: Vec<String> = Vec::new();

        match self.fetch_visionos_player_with_retry(video_id).await {
            Ok(val) => {
                if let Some(cand) = select_audio_formats(&val["streamingData"]).into_iter().next() {
                    return Ok(build_stream_resolution(video_id, &val, &VISIONOS, cand));
                }
                if let Some(hls_url) = val["streamingData"]["hlsManifestUrl"].as_str() {
                    let meta = extract_video_metadata(&val);
                    return Ok(StreamResolution {
                        video_id: video_id.to_string(),
                        title: meta.title,
                        artist: meta.artist,
                        album: String::new(),
                        duration_ms: meta.duration_ms,
                        loudness_db: meta.loudness_db,
                        stream_url: hls_url.to_string(),
                        stream_user_agent: VISIONOS.ua.to_string(),
                        client_name: "VISIONOS-HLS".to_string(),
                        itag: 234,
                        mime_type: "audio/aac".to_string(),
                        artwork_url: meta.artwork_url,
                    });
                }
                errors.push("VISIONOS: no playable non-opus stream".to_string());
            }
            Err(e) => errors.push(format!("VISIONOS: {e}")),
        }

        let vd = self.ensure_visitor_data(false).await.unwrap_or_default();
        match self.fetch_player_json(video_id, &vd, &IOS_PRODUCER).await {
            Ok(val) => {
                if let Some(cand) = select_audio_formats(&val["streamingData"]).into_iter().next() {
                    return Ok(build_stream_resolution(video_id, &val, &IOS_PRODUCER, cand));
                }
                errors.push("IOS_PRODUCER: no playable non-opus stream".to_string());
            }
            Err(e) => errors.push(format!("IOS_PRODUCER: {e}")),
        }

        Err(format!(
            "Player resolve failed for {video_id}: {}",
            errors.join(" | ")
        ))
    }

    /// Resolves and downloads a playable non-Opus audio stream using ytm-rs's exact pipeline:
    /// 1. `VISIONOS` `/player` -> chunked `&range=a-b` download of `itag=140`/`139`
    /// 2. `VISIONOS` HLS fallback (`hlsManifestUrl`, `GROUP-ID="234"`, ADTS AAC segments)
    /// 3. `IOS_PRODUCER` `/player` fallback (Made for Kids / direct AAC) -> `&range=a-b` download
    pub async fn resolve_and_download_stream(
        &self,
        video_id: &str,
        _auth: &StoredAuth,
        download_http: &reqwest::Client,
    ) -> Result<(DownloadedStream, Vec<String>), String> {
        let mut attempt_errors: Vec<String> = Vec::new();

        // Step 1 & 2: VISIONOS progressive (&range=a-b) + VISIONOS HLS (itag 234)
        match self.fetch_visionos_player_with_retry(video_id).await {
            Ok(val) => {
                let candidates = select_audio_formats(&val["streamingData"]);
                let original_track_id = candidates
                    .iter()
                    .find(|c| c.itag == 140)
                    .and_then(|c| c.audio_track_id.clone());

                for cand in candidates {
                    match download_googlevideo_ranged(
                        download_http,
                        &cand.url,
                        cand.content_length,
                        VISIONOS.ua,
                    )
                    .await
                    {
                        Ok(audio_bytes) => {
                            let resolution =
                                build_stream_resolution(video_id, &val, &VISIONOS, cand);
                            return Ok((
                                DownloadedStream {
                                    resolution,
                                    audio_bytes,
                                },
                                attempt_errors,
                            ));
                        }
                        Err(e) => {
                            attempt_errors.push(format!("VISIONOS itag={}: {e}", cand.itag));
                        }
                    }
                }

                // Fallback to VISIONOS HLS audio (itag 234, AAC-LC) — works on networks where
                // googlevideo refuses progressive file URLs past 1 MiB or at byte 0.
                if let Some(master_url) = val["streamingData"]["hlsManifestUrl"].as_str() {
                    match download_visionos_hls(
                        download_http,
                        master_url,
                        original_track_id.as_deref(),
                    )
                    .await
                    {
                        Ok((audio_bytes, hls_duration_ms)) => {
                            let meta = extract_video_metadata(&val);
                            let duration_ms = if meta.duration_ms > 0 {
                                meta.duration_ms
                            } else {
                                hls_duration_ms
                            };
                            let resolution = StreamResolution {
                                video_id: video_id.to_string(),
                                title: meta.title,
                                artist: meta.artist,
                                album: String::new(),
                                duration_ms,
                                loudness_db: meta.loudness_db,
                                stream_url: master_url.to_string(),
                                stream_user_agent: VISIONOS.ua.to_string(),
                                client_name: "VISIONOS-HLS".to_string(),
                                itag: 234,
                                mime_type: "audio/aac".to_string(),
                                artwork_url: meta.artwork_url,
                            };
                            return Ok((
                                DownloadedStream {
                                    resolution,
                                    audio_bytes,
                                },
                                attempt_errors,
                            ));
                        }
                        Err(e) => {
                            attempt_errors.push(format!("VISIONOS-HLS: {e}"));
                        }
                    }
                }
            }
            Err(e) => {
                attempt_errors.push(format!("VISIONOS /player: {e}"));
            }
        }

        // Step 3: IOS_PRODUCER fallback (Made for Kids & direct AAC)
        let vd = self.ensure_visitor_data(false).await.unwrap_or_default();
        match self.fetch_player_json(video_id, &vd, &IOS_PRODUCER).await {
            Ok(val) => {
                let candidates = select_audio_formats(&val["streamingData"]);
                if candidates.is_empty() {
                    attempt_errors.push("IOS_PRODUCER: no playable non-opus stream".to_string());
                }
                for cand in candidates {
                    match download_googlevideo_ranged(
                        download_http,
                        &cand.url,
                        cand.content_length,
                        IOS_PRODUCER.ua,
                    )
                    .await
                    {
                        Ok(audio_bytes) => {
                            let resolution =
                                build_stream_resolution(video_id, &val, &IOS_PRODUCER, cand);
                            return Ok((
                                DownloadedStream {
                                    resolution,
                                    audio_bytes,
                                },
                                attempt_errors,
                            ));
                        }
                        Err(e) => {
                            attempt_errors.push(format!("IOS_PRODUCER itag={}: {e}", cand.itag));
                        }
                    }
                }
            }
            Err(e) => {
                attempt_errors.push(format!("IOS_PRODUCER /player: {e}"));
            }
        }

        Err(format!(
            "Playback failed for {video_id}: {}",
            attempt_errors.join(" | ")
        ))
    }

    /// Searches YouTube Music catalog via WEB_REMIX `/search`.
    pub async fn search(
        &self,
        query: &str,
        filter: u32,
        auth: &StoredAuth,
    ) -> Result<Vec<CatalogItem>, String> {
        let params = match filter {
            edmp_provider_abi::EDMP_SEARCH_FILTER_TRACKS => {
                Some("EgWKAQIIAWoKEAkQBRAKEAMQBA%3D%3D")
            }
            edmp_provider_abi::EDMP_SEARCH_FILTER_ALBUMS => {
                Some("EgWKAQIYAWoKEAkQBRAKEAMQBA%3D%3D")
            }
            edmp_provider_abi::EDMP_SEARCH_FILTER_ARTISTS => {
                Some("EgWKAQIgAWoKEAkQBRAKEAMQBA%3D%3D")
            }
            edmp_provider_abi::EDMP_SEARCH_FILTER_PLAYLISTS => {
                Some("EgWKAQIoAWoKEAkQBRAKEAMQBA%3D%3D")
            }
            _ => None,
        };
        let mut body = json!({
            "context": self.web_remix_context(),
            "query": query
        });
        if let Some(p) = params {
            body["params"] = json!(p);
        }

        let req = self
            .http
            .post(format!("{YTM_BASE}/search?prettyPrint=false"))
            .header("Origin", YTM_ORIGIN)
            .header("Referer", "https://music.youtube.com/")
            .json(&body);
        let resp = self
            .apply_auth(req, auth)
            .send()
            .await
            .map_err(|e| crate::redaction::redact_log_message(&e.to_string()))?;

        if !resp.status().is_success() {
            return Err(format!("YTM search HTTP {}", resp.status()));
        }
        let val: Value = resp
            .json()
            .await
            .map_err(|e| crate::redaction::redact_log_message(&e.to_string()))?;

        self.capture_visitor_data(&val);
        let mut items = Vec::new();
        collect_music_list_items(&val, &mut items, 40);
        Ok(items)
    }

    /// Browses YouTube Music Home / Library / Playlists / Liked sections via WEB_REMIX `/browse`.
    pub async fn browse(
        &self,
        section: u32,
        browse_id_override: Option<&str>,
        auth: &StoredAuth,
    ) -> Result<Vec<CatalogItem>, String> {
        let browse_id = match browse_id_override {
            Some(id) if !id.is_empty() => id,
            _ => match section {
                edmp_provider_abi::EDMP_BROWSE_SECTION_HOME => "FEmusic_home",
                edmp_provider_abi::EDMP_BROWSE_SECTION_LIBRARY => "FEmusic_library_landing",
                edmp_provider_abi::EDMP_BROWSE_SECTION_PLAYLISTS => "FEmusic_liked_playlists",
                edmp_provider_abi::EDMP_BROWSE_SECTION_LIKED => "FEmusic_liked_videos",
                _ => "FEmusic_home",
            },
        };
        let body = json!({
            "context": self.web_remix_context(),
            "browseId": browse_id
        });
        let req = self
            .http
            .post(format!("{YTM_BASE}/browse?prettyPrint=false"))
            .header("Origin", YTM_ORIGIN)
            .header("Referer", "https://music.youtube.com/")
            .json(&body);
        let resp = self
            .apply_auth(req, auth)
            .send()
            .await
            .map_err(|e| crate::redaction::redact_log_message(&e.to_string()))?;
        if !resp.status().is_success() {
            return Err(format!("YTM browse HTTP {}", resp.status()));
        }
        let val: Value = resp
            .json()
            .await
            .map_err(|e| crate::redaction::redact_log_message(&e.to_string()))?;

        self.capture_visitor_data(&val);
        let mut items = Vec::new();
        collect_music_list_items(&val, &mut items, 50);
        Ok(items)
    }

    /// Fetches Up-Next radio / autoplay queue for a video ID.
    pub async fn fetch_next_queue(
        &self,
        video_id: &str,
        auth: &StoredAuth,
    ) -> Result<Vec<CatalogItem>, String> {
        let body = json!({
            "context": self.web_remix_context(),
            "videoId": video_id,
            "isAudioOnly": true
        });
        let req = self
            .http
            .post(format!("{YTM_BASE}/next?prettyPrint=false"))
            .header("Origin", YTM_ORIGIN)
            .header("Referer", "https://music.youtube.com/")
            .json(&body);
        let resp = self
            .apply_auth(req, auth)
            .send()
            .await
            .map_err(|e| crate::redaction::redact_log_message(&e.to_string()))?;
        if !resp.status().is_success() {
            return Err(format!("YTM next HTTP {}", resp.status()));
        }
        let val: Value = resp
            .json()
            .await
            .map_err(|e| crate::redaction::redact_log_message(&e.to_string()))?;

        let mut items = Vec::new();
        collect_playlist_panel_items(&val, &mut items, 30);
        Ok(items)
    }

    /// Starts Google OAuth Device Code authorization (if client_id is configured).
    pub async fn start_device_code_auth(
        &self,
        client_id: &str,
    ) -> Result<DeviceCodePrompt, String> {
        if client_id.trim().is_empty() {
            return Err("OAuth client_id is not configured; use manual token input".to_string());
        }
        let resp = self
            .http
            .post("https://oauth2.googleapis.com/device/code")
            .form(&[
                ("client_id", client_id),
                ("scope", "https://www.googleapis.com/auth/youtube"),
            ])
            .send()
            .await
            .map_err(|e| crate::redaction::redact_log_message(&e.to_string()))?;
        if !resp.status().is_success() {
            return Err(format!("OAuth device/code HTTP {}", resp.status()));
        }
        resp.json::<DeviceCodePrompt>()
            .await
            .map_err(|e| crate::redaction::redact_log_message(&e.to_string()))
    }
}

struct VideoMetadata {
    title: String,
    artist: String,
    duration_ms: u64,
    loudness_db: Option<f32>,
    artwork_url: Option<String>,
}

fn extract_video_metadata(val: &Value) -> VideoMetadata {
    let vd = &val["videoDetails"];
    let title = vd["title"].as_str().unwrap_or("Unknown Track").to_string();
    let artist = vd["author"].as_str().unwrap_or("").to_string();
    let duration_ms = vd["lengthSeconds"]
        .as_str()
        .and_then(|s| s.parse::<u64>().ok())
        .unwrap_or(0)
        * 1000;
    let artwork_url = vd["thumbnail"]["thumbnails"]
        .as_array()
        .and_then(|arr| arr.last())
        .and_then(|t| t["url"].as_str())
        .map(|s| s.to_string());

    let audio_cfg = &val["playerConfig"]["audioConfig"];
    let loudness_db = audio_cfg["loudnessDb"].as_f64().map(|v| v as f32).or_else(|| {
        let track = audio_cfg["trackAbsoluteLoudnessLkfs"]
            .as_f64()
            .or_else(|| audio_cfg["perceptualLoudnessDb"].as_f64())?;
        let target = audio_cfg["loudnessTargetLkfs"].as_f64().unwrap_or(-14.0);
        Some((track - target) as f32)
    });

    VideoMetadata {
        title,
        artist,
        duration_ms,
        loudness_db,
        artwork_url,
    }
}

fn build_stream_resolution(
    video_id: &str,
    val: &Value,
    client: &PlayerClient,
    cand: AudioCandidate,
) -> StreamResolution {
    let meta = extract_video_metadata(val);
    StreamResolution {
        video_id: video_id.to_string(),
        title: meta.title,
        artist: meta.artist,
        album: String::new(),
        duration_ms: meta.duration_ms,
        loudness_db: meta.loudness_db,
        stream_url: cand.url,
        stream_user_agent: client.ua.to_string(),
        client_name: format!("{}/{}", client.name, client.version),
        itag: cand.itag,
        mime_type: cand.mime_type,
        artwork_url: meta.artwork_url,
    }
}

fn build_player_body(video_id: &str, visitor_data: &str, client: &PlayerClient) -> Value {
    json!({
        "context": {
            "client": {
                "clientName": client.name,
                "clientVersion": client.version,
                "deviceMake": "Apple",
                "deviceModel": client.model,
                "userAgent": client.ua,
                "osName": client.os,
                "osVersion": client.os_version,
                "hl": "en",
                "gl": "US",
                "visitorData": visitor_data,
            }
        },
        "videoId": video_id,
        "contentCheckOk": true,
        "racyCheckOk": true,
    })
}

/// Computes the `(start, end)` inclusive byte ranges for a googlevideo `&range=a-b` download
/// matching ytm-rs (`FIRST_RANGE_BLOCK` = 64 KiB, `RANGE_BLOCK` = 256 KiB).
pub(crate) fn build_range_blocks(total: u64) -> Vec<(u64, u64)> {
    if total == 0 {
        return Vec::new();
    }
    let mut blocks = Vec::new();
    let first_end = FIRST_RANGE_BLOCK.min(total) - 1;
    blocks.push((0, first_end));
    let mut pos = first_end + 1;
    while pos < total {
        let end = (pos + RANGE_BLOCK).min(total) - 1;
        blocks.push((pos, end));
        pos = end + 1;
    }
    blocks
}

async fn fetch_bytes_with_fallback(
    http: &reqwest::Client,
    url: &str,
    ua: &str,
) -> Result<Vec<u8>, String> {
    match fetch_bytes_once(http, url, ua).await {
        Ok(bytes) => Ok(bytes),
        Err(first_err) if !first_err.contains("HTTP 403") => {
            if let Some(alt) = second_host(url) {
                fetch_bytes_once(http, &alt, ua).await.map_err(|_| first_err)
            } else {
                Err(first_err)
            }
        }
        Err(err) => Err(err),
    }
}

async fn fetch_bytes_once(
    http: &reqwest::Client,
    url: &str,
    ua: &str,
) -> Result<Vec<u8>, String> {
    let resp = http
        .get(url)
        .header(reqwest::header::USER_AGENT, ua)
        .timeout(CHUNK_TIMEOUT)
        .send()
        .await
        .map_err(|e| crate::redaction::redact_log_message(&e.without_url().to_string()))?;
    if !resp.status().is_success() {
        return Err(format!("HTTP {}", resp.status()));
    }
    let bytes = resp
        .bytes()
        .await
        .map_err(|e| crate::redaction::redact_log_message(&e.without_url().to_string()))?;
    Ok(bytes.to_vec())
}

/// Downloads a googlevideo audio file in `&range=a-b` chunks (up to 4 concurrent workers),
/// matching ytm-rs `src/stream.rs`. Probes block 0 first so HTTP 403 fails fast.
async fn download_googlevideo_ranged(
    http: &reqwest::Client,
    url: &str,
    content_length: Option<u64>,
    ua: &str,
) -> Result<Vec<u8>, String> {
    let Some(total) = content_length.filter(|&n| n > 0) else {
        let bytes = fetch_bytes_with_fallback(http, url, ua).await?;
        if bytes.is_empty() {
            return Err("empty audio body".to_string());
        }
        return Ok(bytes);
    };

    let blocks = build_range_blocks(total);
    let mut results: Vec<Option<Vec<u8>>> = vec![None; blocks.len()];

    // Fetch block 0 first so a 403 immediately falls back without firing parallel requests.
    let (a0, b0) = blocks[0];
    let first_url = format!("{url}&range={a0}-{b0}");
    let first_chunk = fetch_bytes_with_fallback(http, &first_url, ua).await?;
    let expected0 = (b0 - a0 + 1) as usize;
    if first_chunk.len() != expected0 {
        return Err(format!(
            "short read on range {a0}-{b0}: {} of {expected0} bytes",
            first_chunk.len()
        ));
    }
    results[0] = Some(first_chunk);

    if blocks.len() > 1 {
        let sem = Arc::new(tokio::sync::Semaphore::new(MAX_CONCURRENT_CHUNKS));
        let mut set = tokio::task::JoinSet::new();
        for (idx, &(a, b)) in blocks.iter().enumerate().skip(1) {
            let http = http.clone();
            let chunk_url = format!("{url}&range={a}-{b}");
            let ua = ua.to_string();
            let sem = sem.clone();
            set.spawn(async move {
                let _permit = sem
                    .acquire_owned()
                    .await
                    .map_err(|_| "semaphore closed".to_string())?;
                let data = fetch_bytes_with_fallback(&http, &chunk_url, &ua).await?;
                let expected = (b - a + 1) as usize;
                if data.len() != expected {
                    return Err(format!(
                        "short read on range {a}-{b}: {} of {expected} bytes",
                        data.len()
                    ));
                }
                Ok::<(usize, Vec<u8>), String>((idx, data))
            });
        }

        while let Some(joined) = set.join_next().await {
            match joined {
                Ok(Ok((idx, data))) => results[idx] = Some(data),
                Ok(Err(e)) => {
                    set.abort_all();
                    return Err(e);
                }
                Err(e) => {
                    set.abort_all();
                    return Err(format!("download worker panicked: {e}"));
                }
            }
        }
    }

    let mut out = Vec::with_capacity(total as usize);
    for chunk in results {
        let Some(c) = chunk else {
            return Err("incomplete ranged download".to_string());
        };
        out.extend_from_slice(&c);
    }
    Ok(out)
}

/// Downloads visionOS HLS audio (itag 234, AAC-LC packed audio segments), strips each segment's
/// Apple ID3 timestamp header, and concatenates the raw ADTS AAC frames for Symphonia.
async fn download_visionos_hls(
    http: &reqwest::Client,
    master_url: &str,
    track_id: Option<&str>,
) -> Result<(Vec<u8>, u64), String> {
    let master_bytes = fetch_bytes_with_fallback(http, master_url, VISIONOS_UA).await?;
    let master = String::from_utf8_lossy(&master_bytes);
    let media_url = hls_audio_playlist(&master, "234", track_id)
        .ok_or_else(|| "no AAC audio (234) in HLS manifest".to_string())?;

    let media_bytes = fetch_bytes_with_fallback(http, &media_url, VISIONOS_UA).await?;
    let media = String::from_utf8_lossy(&media_bytes);
    let (segments, listed_secs) = hls_segments(&media);
    if segments.is_empty() {
        return Err("empty HLS audio playlist".to_string());
    }

    let mut results: Vec<Option<Vec<u8>>> = vec![None; segments.len()];
    let sem = Arc::new(tokio::sync::Semaphore::new(MAX_CONCURRENT_CHUNKS));
    let mut set = tokio::task::JoinSet::new();

    for (idx, (_, seg_url)) in segments.into_iter().enumerate() {
        let http = http.clone();
        let sem = sem.clone();
        set.spawn(async move {
            let _permit = sem
                .acquire_owned()
                .await
                .map_err(|_| "semaphore closed".to_string())?;
            let data = fetch_bytes_with_fallback(&http, &seg_url, VISIONOS_UA).await?;
            Ok::<(usize, Vec<u8>), String>((idx, data))
        });
    }

    while let Some(joined) = set.join_next().await {
        match joined {
            Ok(Ok((idx, data))) => results[idx] = Some(data),
            Ok(Err(e)) => {
                set.abort_all();
                return Err(e);
            }
            Err(e) => {
                set.abort_all();
                return Err(format!("HLS worker panicked: {e}"));
            }
        }
    }

    let mut adts_out = Vec::new();
    for seg in results {
        let Some(data) = seg else {
            return Err("incomplete HLS segment download".to_string());
        };
        let adts_slice = strip_id3_prefix(&data);
        adts_out.extend_from_slice(adts_slice);
    }

    if adts_out.is_empty() {
        return Err("HLS segments contained no ADTS audio".to_string());
    }
    Ok((adts_out, (listed_secs * 1000.0).round() as u64))
}

/// Extracts the URI of an HLS master playlist's audio rendition in `group` (matches ytm-rs
/// `src/innertube.rs::hls_audio_playlist`).
pub(crate) fn hls_audio_playlist(master: &str, group: &str, track: Option<&str>) -> Option<String> {
    let group_token = format!("GROUP-ID=\"{group}\"");
    let renditions = || {
        master.lines().filter(|l| {
            l.starts_with("#EXT-X-MEDIA:")
                && l.contains("TYPE=AUDIO")
                && l.contains(&group_token)
                && l.contains("URI=\"")
        })
    };
    let wanted = track.map(|t| format!("YT-EXT-AUDIO-CONTENT-ID=\"{t}\""));
    let line = wanted
        .and_then(|w| renditions().find(|l| l.contains(&w)))
        .or_else(|| renditions().next())?;
    let uri = &line[line.find("URI=\"")? + 5..];
    Some(uri[..uri.find('"')?].to_owned())
}

/// Parses a media playlist's segments into `(start_secs, url)` pairs and total duration
/// (matches ytm-rs `src/innertube.rs::hls_segments`).
pub(crate) fn hls_segments(media: &str) -> (Vec<(f64, String)>, f64) {
    let (mut out, mut at, mut dur) = (Vec::new(), 0.0, 0.0);
    for line in media.lines().map(str::trim) {
        if let Some(d) = line.strip_prefix("#EXTINF:") {
            dur = d
                .split(',')
                .next()
                .and_then(|d| d.trim().parse().ok())
                .unwrap_or(0.0);
        } else if !line.is_empty() && !line.starts_with('#') {
            out.push((at, line.to_owned()));
            at += dur;
            dur = 0.0;
        }
    }
    (out, at)
}

/// Strips Apple's leading ID3v2 timestamp tag from an HLS packed-audio segment so the remaining
/// slice starts directly at the first ADTS AAC frame (matches ytm-rs `src/hls.rs::id3`).
pub(crate) fn strip_id3_prefix(data: &[u8]) -> &[u8] {
    if data.len() < 10 || &data[..3] != b"ID3" {
        return data;
    }
    let size = data[6..10]
        .iter()
        .fold(0usize, |n, &b| (n << 7) | (b & 0x7F) as usize);
    let footer = if data[5] & 0x10 != 0 { 10 } else { 0 };
    let end = (10 + size + footer).min(data.len());
    &data[end..]
}

fn host_of(url: &str) -> Option<&str> {
    let rest = url.split_once("://")?.1;
    rest.split(['/', ':', '?']).next()
}

/// Returns the same googlevideo URL on the fallback cluster host (`rr{fvip}---{mn[1]}`)
/// if present and different from the current host (matches ytm-rs `src/stream.rs::second_host`).
pub(crate) fn second_host(url: &str) -> Option<String> {
    let host = host_of(url)?;
    if !host.ends_with(".googlevideo.com") {
        return None;
    }
    let param = |name: &str| {
        let (path, query) = url.split_once('?').unwrap_or((url, ""));
        query
            .split('&')
            .find_map(|p| p.strip_prefix(name)?.strip_prefix('='))
            .or_else(|| {
                let mut parts = path.split('/');
                parts.find(|p| *p == name)?;
                parts.next()
            })
    };
    let mn = param("mn")?.replace("%2C", ",").replace("%2c", ",");
    let cluster = mn.split(',').nth(1)?;
    let server = param("fvip")?;
    let fits = |s: &str, ok: fn(char) -> bool| !s.is_empty() && s.chars().all(ok);
    if !cluster.starts_with("sn-")
        || !fits(cluster, |c| c.is_ascii_alphanumeric() || c == '-')
        || !fits(server, |c| c.is_ascii_digit())
    {
        return None;
    }
    let next = format!("rr{server}---{cluster}.googlevideo.com");
    (next != host).then(|| url.replacen(&format!("//{host}"), &format!("//{next}"), 1))
}

fn extract_between<'a>(text: &'a str, start: &str, end: &str) -> Option<&'a str> {
    let rest = text.split_once(start)?.1;
    let val = rest.split_once(end)?.0;
    (!val.is_empty()).then_some(val)
}

/// Minimal URL-safe base64 decoder for YouTube's `xtags` field (zero extra crate dependencies).
fn decode_base64_url_safe(input: &str) -> Option<Vec<u8>> {
    let trimmed = input.trim_end_matches('=');
    let mut out = Vec::with_capacity((trimmed.len() * 3) / 4);
    let mut buf: u32 = 0;
    let mut bits: u32 = 0;
    for b in trimmed.bytes() {
        let val = match b {
            b'A'..=b'Z' => (b - b'A') as u32,
            b'a'..=b'z' => (b - b'a' + 26) as u32,
            b'0'..=b'9' => (b - b'0' + 52) as u32,
            b'-' | b'+' => 62,
            b'_' | b'/' => 63,
            _ => return None,
        };
        buf = (buf << 6) | val;
        bits += 6;
        if bits >= 8 {
            bits -= 8;
            out.push(((buf >> bits) & 0xFF) as u8);
        }
    }
    Some(out)
}

/// Returns true if `xtags` (URL-safe base64 protobuf) marks the original audio track
/// (`acont=original`, matches ytm-rs `src/innertube.rs::is_original`).
pub(crate) fn is_original_audio_xtags(xtags: &str) -> bool {
    const PAIR: &[u8] = b"\x05acont\x12\x08original";
    decode_base64_url_safe(xtags)
        .is_some_and(|bytes| bytes.windows(PAIR.len()).any(|w| w == PAIR))
}

/// Selects the original-language format for a given `itag` (matches ytm-rs `audio_format`).
fn pick_original_format(formats: &[Value], itag: u64) -> Option<&Value> {
    let same = || {
        formats
            .iter()
            .filter(move |f| f["itag"].as_u64() == Some(itag) && f["url"].as_str().is_some_and(|u| !u.is_empty()))
    };
    same()
        .find(|f| f["xtags"].as_str().is_some_and(is_original_audio_xtags))
        .or_else(|| same().find(|f| f["audioTrack"]["audioIsDefault"] == true))
        .or_else(|| same().next())
}

fn format_to_candidate(fmt: &Value) -> Option<AudioCandidate> {
    let url = fmt["url"].as_str().filter(|u| !u.is_empty())?.to_string();
    let itag = fmt["itag"].as_u64().unwrap_or(0);
    let mime_type = fmt["mimeType"].as_str().unwrap_or("audio/mp4").to_string();
    let content_length = fmt["contentLength"]
        .as_str()
        .and_then(|s| s.parse::<u64>().ok())
        .or_else(|| fmt["contentLength"].as_u64());
    let audio_track_id = fmt["audioTrack"]["id"].as_str().map(|s| s.to_string());
    Some(AudioCandidate {
        itag,
        url,
        mime_type,
        content_length,
        audio_track_id,
    })
}

/// Returns all playable direct audio streams decodable by Symphonia (no Opus),
/// prioritizing original-language AAC-LC (`141`/`140`) then HE-AAC (`139`) and progressive MP4.
pub(crate) fn select_audio_formats(streaming_data: &Value) -> Vec<AudioCandidate> {
    let mut result = Vec::new();
    let mut seen_itags = std::collections::HashSet::new();

    if let Some(adaptive) = streaming_data["adaptiveFormats"].as_array() {
        // Preferred Symphonia-decodable AAC itags (matches ytm-rs Want::Aac priority + 141).
        for &itag in &[141u64, 140, 139] {
            if let Some(fmt) = pick_original_format(adaptive, itag) {
                if let Some(cand) = format_to_candidate(fmt) {
                    seen_itags.insert(cand.itag);
                    result.push(cand);
                }
            }
        }

        // Any other non-Opus adaptive audio format.
        let mut extras: Vec<(u64, AudioCandidate)> = Vec::new();
        for fmt in adaptive {
            let mime = fmt["mimeType"].as_str().unwrap_or("");
            let mime_lower = mime.to_ascii_lowercase();
            if !mime_lower.starts_with("audio/") || mime_lower.contains("opus") {
                continue;
            }
            let itag = fmt["itag"].as_u64().unwrap_or(0);
            if itag != 0 && seen_itags.contains(&itag) {
                continue;
            }
            if let Some(cand) = format_to_candidate(fmt) {
                let bitrate = fmt["bitrate"].as_u64().unwrap_or(0);
                extras.push((bitrate, cand));
            }
        }
        extras.sort_by(|a, b| b.0.cmp(&a.0));
        for (_, cand) in extras {
            if cand.itag == 0 || seen_itags.insert(cand.itag) {
                result.push(cand);
            }
        }
    }

    // Last resort: progressive MP4 with AAC audio (e.g. itag 18).
    if let Some(formats) = streaming_data["formats"].as_array() {
        let mut prog: Vec<(u64, AudioCandidate)> = Vec::new();
        for fmt in formats {
            let mime = fmt["mimeType"].as_str().unwrap_or("");
            let mime_lower = mime.to_ascii_lowercase();
            if !(mime_lower.starts_with("video/mp4") && mime_lower.contains("mp4a")) {
                continue;
            }
            let itag = fmt["itag"].as_u64().unwrap_or(0);
            if itag != 0 && seen_itags.contains(&itag) {
                continue;
            }
            if let Some(cand) = format_to_candidate(fmt) {
                let bitrate = fmt["bitrate"].as_u64().unwrap_or(0);
                prog.push((bitrate, cand));
            }
        }
        prog.sort_by(|a, b| b.0.cmp(&a.0));
        for (_, cand) in prog {
            if cand.itag == 0 || seen_itags.insert(cand.itag) {
                result.push(cand);
            }
        }
    }

    result
}

fn collect_music_list_items(v: &Value, out: &mut Vec<CatalogItem>, limit: usize) {
    if out.len() >= limit {
        return;
    }
    if let Some(obj) = v.as_object() {
        if let Some(item) = obj.get("musicResponsiveListItemRenderer") {
            if let Some(parsed) = parse_responsive_item(item) {
                out.push(parsed);
                if out.len() >= limit {
                    return;
                }
            }
        }
        if let Some(item) = obj.get("musicTwoRowItemRenderer") {
            if let Some(parsed) = parse_two_row_item(item) {
                out.push(parsed);
                if out.len() >= limit {
                    return;
                }
            }
        }
        for child in obj.values() {
            collect_music_list_items(child, out, limit);
            if out.len() >= limit {
                return;
            }
        }
    } else if let Some(arr) = v.as_array() {
        for child in arr {
            collect_music_list_items(child, out, limit);
            if out.len() >= limit {
                return;
            }
        }
    }
}

fn collect_playlist_panel_items(v: &Value, out: &mut Vec<CatalogItem>, limit: usize) {
    if out.len() >= limit {
        return;
    }
    if let Some(obj) = v.as_object() {
        if let Some(r) = obj.get("playlistPanelVideoRenderer") {
            let video_id = r["videoId"].as_str().unwrap_or("");
            if !video_id.is_empty() {
                let title = extract_runs(&r["title"]);
                let artist = extract_runs(&r["shortBylineText"]);
                let duration_ms = parse_duration_text(&extract_runs(&r["lengthText"]));
                out.push(CatalogItem {
                    kind: edmp_provider_abi::EDMP_ITEM_TRACK,
                    item_id: video_id.to_string(),
                    title,
                    subtitle: artist,
                    duration_ms,
                });
            }
        }
        for child in obj.values() {
            collect_playlist_panel_items(child, out, limit);
            if out.len() >= limit {
                return;
            }
        }
    } else if let Some(arr) = v.as_array() {
        for child in arr {
            collect_playlist_panel_items(child, out, limit);
            if out.len() >= limit {
                return;
            }
        }
    }
}

fn parse_responsive_item(item: &Value) -> Option<CatalogItem> {
    let cols = item["flexColumns"].as_array()?;
    let title = cols
        .first()
        .map(|c| extract_runs(&c["musicResponsiveListItemFlexColumnRenderer"]["text"]))
        .unwrap_or_default();
    let subtitle = cols
        .get(1)
        .map(|c| extract_runs(&c["musicResponsiveListItemFlexColumnRenderer"]["text"]))
        .unwrap_or_default();

    let video_id = item["playlistItemData"]["videoId"]
        .as_str()
        .or_else(|| {
            item["overlay"]["musicItemThumbnailOverlayRenderer"]["content"]
                ["musicPlayButtonRenderer"]["playNavigationEndpoint"]["watchEndpoint"]["videoId"]
                .as_str()
        });
    let browse_id = item["navigationEndpoint"]["browseEndpoint"]["browseId"].as_str();

    let (kind, item_id) = if let Some(vid) = video_id {
        (edmp_provider_abi::EDMP_ITEM_TRACK, vid.to_string())
    } else if let Some(bid) = browse_id {
        let k = if bid.starts_with("MPRE") {
            edmp_provider_abi::EDMP_ITEM_ALBUM
        } else if bid.starts_with("UC") {
            edmp_provider_abi::EDMP_ITEM_ARTIST
        } else {
            edmp_provider_abi::EDMP_ITEM_PLAYLIST
        };
        (k, bid.to_string())
    } else {
        return None;
    };

    if title.is_empty() {
        return None;
    }

    Some(CatalogItem {
        kind,
        item_id,
        title,
        subtitle,
        duration_ms: 0,
    })
}

fn parse_two_row_item(item: &Value) -> Option<CatalogItem> {
    let title = extract_runs(&item["title"]);
    if title.is_empty() {
        return None;
    }
    let subtitle = extract_runs(&item["subtitle"]);
    if let Some(vid) = item["navigationEndpoint"]["watchEndpoint"]["videoId"].as_str() {
        return Some(CatalogItem {
            kind: edmp_provider_abi::EDMP_ITEM_TRACK,
            item_id: vid.to_string(),
            title,
            subtitle,
            duration_ms: 0,
        });
    }
    if let Some(bid) = item["navigationEndpoint"]["browseEndpoint"]["browseId"].as_str() {
        return Some(CatalogItem {
            kind: edmp_provider_abi::EDMP_ITEM_PLAYLIST,
            item_id: bid.to_string(),
            title,
            subtitle,
            duration_ms: 0,
        });
    }
    None
}

fn extract_runs(v: &Value) -> String {
    if let Some(s) = v["simpleText"].as_str() {
        return s.to_string();
    }
    v["runs"]
        .as_array()
        .map(|arr| {
            arr.iter()
                .filter_map(|r| r["text"].as_str())
                .collect::<String>()
        })
        .unwrap_or_default()
}

fn parse_duration_text(text: &str) -> u64 {
    let parts: Vec<u64> = text
        .trim()
        .split(':')
        .filter_map(|p| p.parse::<u64>().ok())
        .collect();
    match parts.as_slice() {
        [m, s] => (m * 60 + s) * 1000,
        [h, m, s] => (h * 3600 + m * 60 + s) * 1000,
        _ => 0,
    }
}

/// Returns true if `id` looks like an 11-character YouTube videoId rather than a browseId.
pub fn is_likely_video_id(id: &str) -> bool {
    id.len() == 11
        && id
            .bytes()
            .all(|b| b.is_ascii_alphanumeric() || b == b'_' || b == b'-')
        && !id.starts_with("MPRE")
        && !id.starts_with("FEmusic")
}

pub(crate) fn extract_sw_js_visitor_data(body: &str) -> Option<String> {
    let trimmed = body.trim_start();
    let json_str = trimmed
        .strip_prefix(")]}'")
        .map(str::trim_start)
        .unwrap_or(trimmed);
    let val: Value = serde_json::from_str(json_str).ok()?;
    val.pointer("/0/2/0/0/13")
        .and_then(|v| v.as_str())
        .filter(|s| !s.is_empty())
        .map(|s| s.to_string())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn skips_opus_and_prefers_original_aac_mp4() {
        let dub = "Cg8KBWFjb250EgZkdWJiZWQKCgoEbGFuZxICYXI";
        let original = "ChEKBWFjb250EghvcmlnaW5hbAoNCgRsYW5nEgVlbi1VUw";
        let sd = json!({
            "adaptiveFormats": [
                {
                    "itag": 251,
                    "mimeType": "audio/webm; codecs=\"opus\"",
                    "bitrate": 160000,
                    "url": "https://example.invalid/opus"
                },
                {
                    "itag": 140,
                    "mimeType": "audio/mp4; codecs=\"mp4a.40.2\"",
                    "bitrate": 128000,
                    "contentLength": "3500000",
                    "xtags": dub,
                    "audioTrack": {"id": "ar.3", "audioIsDefault": true},
                    "url": "https://example.invalid/aac140-ar"
                },
                {
                    "itag": 140,
                    "mimeType": "audio/mp4; codecs=\"mp4a.40.2\"",
                    "bitrate": 128000,
                    "contentLength": "3500000",
                    "xtags": original,
                    "audioTrack": {"id": "en-US.4", "audioIsDefault": false},
                    "url": "https://example.invalid/aac140-en"
                }
            ]
        });
        let list = select_audio_formats(&sd);
        assert_eq!(list.len(), 1);
        assert_eq!(list[0].itag, 140);
        assert_eq!(list[0].url, "https://example.invalid/aac140-en");
        assert_eq!(list[0].content_length, Some(3_500_000));
        assert_eq!(list[0].audio_track_id.as_deref(), Some("en-US.4"));
    }

    #[test]
    fn falls_back_to_progressive_mp4_when_no_adaptive_aac() {
        let sd = json!({
            "adaptiveFormats": [
                {
                    "itag": 251,
                    "mimeType": "audio/webm; codecs=\"opus\"",
                    "bitrate": 160000,
                    "url": "https://example.invalid/opus"
                }
            ],
            "formats": [
                {
                    "itag": 18,
                    "mimeType": "video/mp4; codecs=\"avc1.42001E, mp4a.40.2\"",
                    "bitrate": 500000,
                    "url": "https://example.invalid/mp4_18"
                }
            ]
        });
        let list = select_audio_formats(&sd);
        assert_eq!(list.len(), 1);
        assert_eq!(list[0].itag, 18);
        assert_eq!(list[0].url, "https://example.invalid/mp4_18");
    }

    #[test]
    fn distinguishes_video_id_from_browse_id() {
        assert!(is_likely_video_id("dQw4w9WgXcQ"));
        assert!(!is_likely_video_id("MPREb_123456789"));
        assert!(!is_likely_video_id("VLPL1234567890"));
        assert!(!is_likely_video_id("UC_x5XG1OV2P6uZZ5FSM9Ttw"));
        assert!(!is_likely_video_id("FEmusic_home"));
    }

    #[test]
    fn extracts_visitor_data_from_sw_js_data() {
        let payload = ")]}\'\n[[0,0,[[[0,0,0,0,0,0,0,0,0,0,0,0,0,\"CgtTestVisitor123\"]]]]]";
        assert_eq!(
            extract_sw_js_visitor_data(payload).as_deref(),
            Some("CgtTestVisitor123")
        );
    }

    #[test]
    fn build_range_blocks_matches_ytmrs_chunking() {
        assert!(build_range_blocks(0).is_empty());
        assert_eq!(build_range_blocks(1000), vec![(0, 999)]);
        assert_eq!(
            build_range_blocks(FIRST_RANGE_BLOCK + RANGE_BLOCK + 10),
            vec![
                (0, FIRST_RANGE_BLOCK - 1),
                (FIRST_RANGE_BLOCK, FIRST_RANGE_BLOCK + RANGE_BLOCK - 1),
                (
                    FIRST_RANGE_BLOCK + RANGE_BLOCK,
                    FIRST_RANGE_BLOCK + RANGE_BLOCK + 9
                ),
            ]
        );
    }

    #[test]
    fn hls_playlist_and_segments_match_ytmrs() {
        let master = "#EXTM3U\n\
            #EXT-X-MEDIA:URI=\"https://m/234/ar\",TYPE=AUDIO,GROUP-ID=\"234\",LANGUAGE=\"ar\",YT-EXT-AUDIO-CONTENT-ID=\"ar.3\",DEFAULT=NO\n\
            #EXT-X-MEDIA:URI=\"https://m/234/en\",TYPE=AUDIO,GROUP-ID=\"234\",LANGUAGE=\"en-US\",YT-EXT-AUDIO-CONTENT-ID=\"en-US.4\",DEFAULT=NO\n";
        assert_eq!(
            hls_audio_playlist(master, "234", Some("en-US.4")).as_deref(),
            Some("https://m/234/en")
        );
        assert_eq!(
            hls_audio_playlist(master, "234", None).as_deref(),
            Some("https://m/234/ar")
        );
        let media = "#EXTM3U\n#EXTINF:7.0,\nhttps://s/0\n#EXTINF:5.04,\nhttps://s/1\n#EXT-X-ENDLIST\n";
        assert_eq!(
            hls_segments(media),
            (
                vec![
                    (0.0, "https://s/0".to_string()),
                    (7.0, "https://s/1".to_string())
                ],
                12.04
            )
        );
    }

    #[test]
    fn strip_id3_prefix_skips_synchsafe_header() {
        // ID3v2.4 header with 5-byte payload followed by ADTS sync word 0xFF 0xF1.
        let seg = [b'I', b'D', b'3', 4, 0, 0, 0, 0, 0, 5, 1, 2, 3, 4, 5, 0xFF, 0xF1];
        assert_eq!(strip_id3_prefix(&seg), &[0xFF, 0xF1]);
        assert_eq!(strip_id3_prefix(&[0xFF, 0xF1, 0x50]), &[0xFF, 0xF1, 0x50]);
    }

    #[test]
    fn second_host_rewrites_googlevideo_cluster() {
        let url = "https://rr1---sn-aaa.googlevideo.com/videoplayback?mn=sn-aaa%2Csn-bbb&fvip=3&itag=140";
        assert_eq!(
            second_host(url).as_deref(),
            Some("https://rr3---sn-bbb.googlevideo.com/videoplayback?mn=sn-aaa%2Csn-bbb&fvip=3&itag=140")
        );
    }

    #[test]
    fn player_body_includes_ytmrs_visionos_fields() {
        let body = build_player_body("hmzlgMhbefo", "CgtVisitor", &VISIONOS);
        assert_eq!(body["context"]["client"]["clientName"], "VISIONOS");
        assert_eq!(body["context"]["client"]["clientVersion"], "1.02");
        assert_eq!(body["context"]["client"]["userAgent"], VISIONOS_UA);
        assert_eq!(body["context"]["client"]["visitorData"], "CgtVisitor");
        assert_eq!(body["context"]["client"]["osVersion"], "26.5.23O471");
    }
}
