//! YouTube Music InnerTube API client and OAuth Device Code flow (adapted from ytm-rs).

use serde::{Deserialize, Serialize};
use serde_json::{json, Value};

const YTM_BASE: &str = "https://music.youtube.com/youtubei/v1";
const YT_BASE: &str = "https://youtubei.googleapis.com/youtubei/v1";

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

pub struct InnerTubeClient {
    http: reqwest::Client,
    locale: String,
}

impl InnerTubeClient {
    pub fn new(http: reqwest::Client, locale: String) -> Self {
        Self { http, locale }
    }

    pub fn http(&self) -> &reqwest::Client {
        &self.http
    }

    fn web_remix_context(&self) -> Value {
        let hl = self.locale.split(['-', '_']).next().unwrap_or("en");
        json!({
            "client": {
                "clientName": "WEB_REMIX",
                "clientVersion": "1.20250101.01.00",
                "hl": hl,
                "gl": "US"
            }
        })
    }

    fn android_vr_context(&self) -> Value {
        let hl = self.locale.split(['-', '_']).next().unwrap_or("en");
        json!({
            "client": {
                "clientName": "ANDROID_VR",
                "clientVersion": "1.73.21",
                "deviceMake": "Oculus",
                "deviceModel": "Quest 3",
                "osName": "Android",
                "osVersion": "12L",
                "hl": hl,
                "gl": "US"
            }
        })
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

    /// Resolves a YouTube Music video_id into a direct audio stream URL and track metadata.
    pub async fn resolve_stream(
        &self,
        video_id: &str,
        auth: &StoredAuth,
    ) -> Result<StreamResolution, String> {
        let body = json!({
            "context": self.android_vr_context(),
            "videoId": video_id,
            "contentCheckOk": true,
            "racyCheckOk": true
        });
        let req = self
            .http
            .post(format!("{YT_BASE}/player?prettyPrint=false"))
            .header("User-Agent", "com.google.android.apps.youtube.vr.oculus/1.73.21 (Linux; U; Android 12L) gzip")
            .json(&body);
        let resp = self
            .apply_auth(req, auth)
            .send()
            .await
            .map_err(|e| crate::redaction::redact_log_message(&e.to_string()))?;

        if !resp.status().is_success() {
            return Err(format!("InnerTube /player HTTP {}", resp.status()));
        }
        let val: Value = resp
            .json()
            .await
            .map_err(|e| crate::redaction::redact_log_message(&e.to_string()))?;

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

        let formats = val["streamingData"]["adaptiveFormats"]
            .as_array()
            .ok_or_else(|| "No adaptiveFormats returned by InnerTube".to_string())?;

        // Prefer highest-bitrate audio/webm (itag 251) or audio/mp4 (itag 140) with direct URL.
        let mut best: Option<(u64, String, String)> = None;
        for fmt in formats {
            let mime = fmt["mimeType"].as_str().unwrap_or("");
            if !mime.starts_with("audio/") {
                continue;
            }
            let Some(url) = fmt["url"].as_str() else {
                continue;
            };
            let bitrate = fmt["bitrate"].as_u64().unwrap_or(0);
            let itag = fmt["itag"].as_u64().unwrap_or(0);
            let bonus = if itag == 140 || itag == 251 { 1_000_000 } else { 0 };
            let score = bitrate + bonus;
            if best.as_ref().is_none_or(|(s, _, _)| score > *s) {
                best = Some((score, url.to_string(), mime.to_string()));
            }
        }

        let (_, stream_url, mime_type) =
            best.ok_or_else(|| "No playable direct audio stream found".to_string())?;

        Ok(StreamResolution {
            video_id: video_id.to_string(),
            title,
            artist,
            album: String::new(),
            duration_ms,
            loudness_db,
            stream_url,
            mime_type,
            artwork_url,
        })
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
