//! SponsorBlock client (ported from ytm-rs): SHA-256 4-hex prefix lookup for music_offtopic/sponsor segments.

use serde::Deserialize;
use sha2::{Digest, Sha256};

const API: &str = "https://sponsor.ajay.app/api/skipSegments";
const CATEGORIES: &str = r#"["music_offtopic","sponsor","selfpromo","interaction"]"#;

#[derive(Clone, Copy, Debug)]
pub struct SkipSegment {
    pub start_sec: f64,
    pub end_sec: f64,
    pub video_duration_sec: f64,
}

impl SkipSegment {
    pub fn fits(&self, duration_sec: f64) -> bool {
        self.video_duration_sec <= 0.0 || (self.video_duration_sec - duration_sec).abs() < 3.0
    }
}

#[derive(Deserialize)]
struct VideoEntry {
    #[serde(rename = "videoID")]
    video_id: String,
    segments: Vec<RawSegment>,
}

#[derive(Deserialize)]
struct RawSegment {
    segment: [f64; 2],
    #[serde(rename = "actionType")]
    action: String,
    #[serde(rename = "videoDuration", default)]
    duration: f64,
}

pub async fn fetch_skip_segments(
    http: &reqwest::Client,
    video_id: &str,
) -> Result<Vec<SkipSegment>, String> {
    let hash = Sha256::digest(video_id.as_bytes());
    let prefix = format!("{:02x}{:02x}", hash[0], hash[1]);
    let url = url::Url::parse_with_params(
        &format!("{API}/{prefix}"),
        [("categories", CATEGORIES), ("actionType", "skip")],
    )
    .map_err(|e| format!("sponsorblock url error: {e}"))?;

    let resp = http
        .get(url)
        .timeout(std::time::Duration::from_secs(5))
        .send()
        .await
        .map_err(|e| format!("sponsorblock network error: {e}"))?;
    if resp.status() == reqwest::StatusCode::NOT_FOUND {
        return Ok(Vec::new());
    }
    let videos: Vec<VideoEntry> = resp
        .error_for_status()
        .map_err(|e| format!("sponsorblock status error: {e}"))?
        .json()
        .await
        .map_err(|e| format!("sponsorblock json error: {e}"))?;

    let mut out: Vec<SkipSegment> = videos
        .into_iter()
        .filter(|v| v.video_id == video_id)
        .flat_map(|v| v.segments)
        .filter(|s| s.action == "skip" && s.segment[1] > s.segment[0] + 0.5)
        .map(|s| SkipSegment {
            start_sec: s.segment[0],
            end_sec: s.segment[1],
            video_duration_sec: s.duration,
        })
        .collect();
    out.sort_by(|a, b| a.start_sec.total_cmp(&b.start_sec));
    Ok(out)
}

pub fn find_skip_target(segments: &[SkipSegment], pos_sec: f64) -> Option<f64> {
    segments
        .iter()
        .find(|s| pos_sec >= s.start_sec && pos_sec < s.end_sec - 0.15)
        .map(|s| s.end_sec)
}
