//! YouTube Music InnerTube API client and OAuth Device Code flow (adapted from ytm-rs).

use serde::{Deserialize, Serialize};
use serde_json::{json, Value};

const YTM_BASE: &str = "https://music.youtube.com/youtubei/v1";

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

struct PlayerClientProfile {
    name: &'static str,
    endpoint: &'static str,
    client_id_header: &'static str,
    client_version: &'static str,
    user_agent: &'static str,
    allow_cookie: bool,
    context: Value,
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

    fn capture_visitor_data(&self, val: &Value) {
        if let Some(vd) = val["responseContext"]["visitorData"].as_str() {
            if !vd.is_empty() {
                if let Ok(mut guard) = self.visitor_data.lock() {
                    *guard = Some(vd.to_string());
                }
            }
        }
    }

    fn cached_visitor_data(&self) -> Option<String> {
        self.visitor_data.lock().ok().and_then(|g| g.clone())
    }

    async fn ensure_visitor_data(&self) -> Option<String> {
        if let Some(vd) = self.cached_visitor_data() {
            return Some(vd);
        }
        let body = json!({ "context": self.web_remix_context() });
        let resp = self
            .http
            .post(format!("{YTM_BASE}/visitor_id?prettyPrint=false"))
            .header("Origin", "https://music.youtube.com")
            .header("Referer", "https://music.youtube.com/")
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

    fn player_client_profiles(&self) -> Vec<PlayerClientProfile> {
        let hl = self.lang_code();
        vec![
            PlayerClientProfile {
                name: "ANDROID_VR",
                endpoint: "https://youtubei.googleapis.com/youtubei/v1/player?prettyPrint=false",
                client_id_header: "28",
                client_version: "1.60.19",
                user_agent: "com.google.android.apps.youtube.vr.oculus/1.60.19 (Linux; U; Android 12L; eureka-user Build/SQ3A.220605.009.A1) gzip",
                allow_cookie: false,
                context: json!({
                    "client": {
                        "clientName": "ANDROID_VR",
                        "clientVersion": "1.60.19",
                        "deviceMake": "Oculus",
                        "deviceModel": "Quest 3",
                        "androidSdkVersion": 32,
                        "osName": "Android",
                        "osVersion": "12L",
                        "hl": hl,
                        "gl": "US"
                    }
                }),
            },
            PlayerClientProfile {
                name: "IOS",
                endpoint: "https://youtubei.googleapis.com/youtubei/v1/player?prettyPrint=false",
                client_id_header: "5",
                client_version: "20.10.4",
                user_agent: "com.google.ios.youtube/20.10.4 (iPhone16,2; U; CPU iOS 18_3_2 like Mac OS X;)",
                allow_cookie: false,
                context: json!({
                    "client": {
                        "clientName": "IOS",
                        "clientVersion": "20.10.4",
                        "deviceMake": "Apple",
                        "deviceModel": "iPhone16,2",
                        "osName": "iPhone",
                        "osVersion": "18.3.2.22D82",
                        "hl": hl,
                        "gl": "US"
                    }
                }),
            },
            PlayerClientProfile {
                name: "TVHTML5_SIMPLY_EMBEDDED_PLAYER",
                endpoint: "https://www.youtube.com/youtubei/v1/player?prettyPrint=false",
                client_id_header: "85",
                client_version: "2.0",
                user_agent: "Mozilla/5.0 (ChromiumStylePlatform) Cobalt/Version",
                allow_cookie: true,
                context: json!({
                    "client": {
                        "clientName": "TVHTML5_SIMPLY_EMBEDDED_PLAYER",
                        "clientVersion": "2.0",
                        "hl": hl,
                        "gl": "US"
                    },
                    "thirdParty": {
                        "embedUrl": "https://music.youtube.com"
                    }
                }),
            },
        ]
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

    fn apply_player_auth(
        &self,
        mut req: reqwest::RequestBuilder,
        auth: &StoredAuth,
        allow_cookie: bool,
    ) -> reqwest::RequestBuilder {
        if let Some(tok) = auth.access_token.as_deref() {
            if !tok.is_empty() {
                req = req.header("Authorization", format!("Bearer {tok}"));
            }
        }
        if allow_cookie {
            if let Some(cookie) = auth.cookie_header.as_deref() {
                if !cookie.is_empty() {
                    req = req.header("Cookie", cookie);
                }
            }
        }
        req
    }

    /// Resolves a YouTube Music video_id into a direct audio stream URL and track metadata.
    pub async fn resolve_stream(
        &self,
        video_id: &str,
        auth: &StoredAuth,
    ) -> Result<StreamResolution, String> {
        let visitor_data = self.ensure_visitor_data().await;
        let mut attempt_errors: Vec<String> = Vec::new();

        for profile in self.player_client_profiles() {
            let mut body = json!({
                "context": profile.context,
                "videoId": video_id,
                "contentCheckOk": true,
                "racyCheckOk": true
            });
            if let Some(vd) = visitor_data.as_deref() {
                body["context"]["client"]["visitorData"] = json!(vd);
            }

            let mut req = self
                .http
                .post(profile.endpoint)
                .header("User-Agent", profile.user_agent)
                .header("X-YouTube-Client-Name", profile.client_id_header)
                .header("X-YouTube-Client-Version", profile.client_version)
                .json(&body);
            if let Some(vd) = visitor_data.as_deref() {
                req = req.header("X-Goog-Visitor-Id", vd);
            }
            if profile.allow_cookie {
                req = req
                    .header("Origin", "https://music.youtube.com")
                    .header("Referer", "https://music.youtube.com/");
            }

            let resp = match self.apply_player_auth(req, auth, profile.allow_cookie).send().await {
                Ok(r) => r,
                Err(e) => {
                    attempt_errors.push(format!(
                        "{}: {}",
                        profile.name,
                        crate::redaction::redact_log_message(&e.to_string())
                    ));
                    continue;
                }
            };

            if !resp.status().is_success() {
                attempt_errors.push(format!("{}: HTTP {}", profile.name, resp.status()));
                continue;
            }

            let val: Value = match resp.json().await {
                Ok(v) => v,
                Err(e) => {
                    attempt_errors.push(format!(
                        "{}: json parse error ({})",
                        profile.name,
                        crate::redaction::redact_log_message(&e.to_string())
                    ));
                    continue;
                }
            };

            self.capture_visitor_data(&val);

            let Some((itag, stream_url, mime_type)) =
                select_best_audio_format(&val["streamingData"])
            else {
                let status = val["playabilityStatus"]["status"]
                    .as_str()
                    .unwrap_or("UNKNOWN");
                let reason = val["playabilityStatus"]["reason"]
                    .as_str()
                    .unwrap_or("no playable non-opus direct stream");
                attempt_errors.push(format!("{}: {} ({})", profile.name, status, reason));
                continue;
            };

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

            let loudness_db = val["playerConfig"]["audioConfig"]["loudnessDb"]
                .as_f64()
                .map(|v| v as f32);

            return Ok(StreamResolution {
                video_id: video_id.to_string(),
                title,
                artist,
                album: String::new(),
                duration_ms,
                loudness_db,
                stream_url,
                stream_user_agent: profile.user_agent.to_string(),
                client_name: profile.name.to_string(),
                itag,
                mime_type,
                artwork_url,
            });
        }

        Err(format!(
            "All InnerTube /player clients failed for {video_id}: {}",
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
            edmp_provider_abi::EDMP_SEARCH_FILTER_TRACKS => Some("EgWKAQIIAWoKEAkQBRAKEAMQBA%3D%3D"),
            edmp_provider_abi::EDMP_SEARCH_FILTER_ALBUMS => Some("EgWKAQIYAWoKEAkQBRAKEAMQBA%3D%3D"),
            edmp_provider_abi::EDMP_SEARCH_FILTER_ARTISTS => Some("EgWKAQIgAWoKEAkQBRAKEAMQBA%3D%3D"),
            edmp_provider_abi::EDMP_SEARCH_FILTER_PLAYLISTS => Some("EgWKAQIoAWoKEAkQBRAKEAMQBA%3D%3D"),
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
            .header("Origin", "https://music.youtube.com")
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
            .header("Origin", "https://music.youtube.com")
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
            .header("Origin", "https://music.youtube.com")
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

/// Selects the highest-priority direct audio stream decodable by Symphonia (no Opus).
pub(crate) fn select_best_audio_format(streaming_data: &Value) -> Option<(u64, String, String)> {
    fn consider(
        best: &mut Option<(u64, u64, String, String)>,
        fmt: &Value,
        allow_progressive_mp4: bool,
    ) {
        let mime = fmt["mimeType"].as_str().unwrap_or("");
        let mime_lower = mime.to_ascii_lowercase();
        // Symphonia 0.5.5 does not ship a built-in Opus decoder; skip Opus streams.
        if mime_lower.contains("opus") {
            return;
        }
        let Some(url) = fmt["url"].as_str() else {
            return;
        };
        if url.is_empty() {
            return;
        }
        let bitrate = fmt["bitrate"].as_u64().unwrap_or(0);
        let itag = fmt["itag"].as_u64().unwrap_or(0);

        let bonus = if mime_lower.starts_with("audio/mp4") {
            match itag {
                141 => 3_000_000,
                140 => 2_500_000,
                _ => 2_000_000,
            }
        } else if mime_lower.starts_with("audio/") {
            1_000_000
        } else if allow_progressive_mp4
            && mime_lower.starts_with("video/mp4")
            && mime_lower.contains("mp4a")
        {
            100_000
        } else {
            return;
        };

        let score = bonus + bitrate;
        if best.as_ref().is_none_or(|(s, _, _, _)| score > *s) {
            *best = Some((score, itag, url.to_string(), mime.to_string()));
        }
    }

    let mut best: Option<(u64, u64, String, String)> = None;
    if let Some(adaptive) = streaming_data["adaptiveFormats"].as_array() {
        for fmt in adaptive {
            consider(&mut best, fmt, false);
        }
    }
    if best.is_none() {
        if let Some(formats) = streaming_data["formats"].as_array() {
            for fmt in formats {
                consider(&mut best, fmt, true);
            }
        }
    }

    best.map(|(_, itag, url, mime)| (itag, url, mime))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn skips_opus_and_prefers_aac_mp4() {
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
                    "url": "https://example.invalid/aac140"
                }
            ]
        });
        let (itag, url, mime) = select_best_audio_format(&sd).expect("should select itag 140");
        assert_eq!(itag, 140);
        assert_eq!(url, "https://example.invalid/aac140");
        assert!(mime.contains("audio/mp4"));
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
        let (itag, url, _) = select_best_audio_format(&sd).expect("should fall back to itag 18");
        assert_eq!(itag, 18);
        assert_eq!(url, "https://example.invalid/mp4_18");
    }

    #[test]
    fn distinguishes_video_id_from_browse_id() {
        assert!(is_likely_video_id("dQw4w9WgXcQ"));
        assert!(!is_likely_video_id("MPREb_123456789"));
        assert!(!is_likely_video_id("VLPL1234567890"));
        assert!(!is_likely_video_id("UC_x5XG1OV2P6uZZ5FSM9Ttw"));
        assert!(!is_likely_video_id("FEmusic_home"));
    }
}
