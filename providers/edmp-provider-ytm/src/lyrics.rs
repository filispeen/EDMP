//! LRCLIB synced and plain lyrics fetcher and LRC parser (adapted from ytm-rs).

use serde::Deserialize;

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct LyricLine {
    pub time_ms: u64,
    pub text: String,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct LyricsResult {
    pub is_synced: bool,
    pub lines: Vec<LyricLine>,
    pub source_attribution: String,
}

#[derive(Deserialize)]
#[serde(rename_all = "camelCase")]
struct LrclibItem {
    #[serde(default)]
    synced_lyrics: Option<String>,
    #[serde(default)]
    plain_lyrics: Option<String>,
    #[serde(default)]
    duration: Option<f64>,
}

/// Parses standard LRC timestamps `[mm:ss.xx]` or `[mm:ss.xxx]` into sorted `LyricLine`s.
pub fn parse_lrc(raw: &str) -> Vec<LyricLine> {
    let mut lines = Vec::new();
    for line in raw.lines() {
        let mut rest = line.trim();
        let mut timestamps = Vec::new();
        while let Some(stripped) = rest.strip_prefix('[') {
            let Some(close) = stripped.find(']') else {
                break;
            };
            let tag = &stripped[..close];
            if let Some(ms) = parse_lrc_timestamp(tag) {
                timestamps.push(ms);
                rest = &stripped[close + 1..];
            } else {
                break;
            }
        }
        if timestamps.is_empty() {
            continue;
        }
        let text = rest.trim().to_string();
        for time_ms in timestamps {
            lines.push(LyricLine {
                time_ms,
                text: text.clone(),
            });
        }
    }
    lines.sort_by_key(|l| l.time_ms);
    lines
}

fn parse_lrc_timestamp(tag: &str) -> Option<u64> {
    let (min_s, sec_part) = tag.split_once(':')?;
    let minutes: u64 = min_s.trim().parse().ok()?;
    let (sec_s, frac_s) = match sec_part.split_once('.') {
        Some((s, f)) => (s, Some(f)),
        None => (sec_part, None),
    };
    let seconds: u64 = sec_s.trim().parse().ok()?;
    let millis: u64 = match frac_s {
        None => 0,
        Some(f) => {
            let digits: String = f.chars().take(3).collect();
            match digits.len() {
                0 => 0,
                1 => digits.parse::<u64>().ok()? * 100,
                2 => digits.parse::<u64>().ok()? * 10,
                _ => digits.parse::<u64>().ok()?,
            }
        }
    };
    Some(minutes * 60_000 + seconds * 1_000 + millis)
}

pub async fn fetch_lyrics(
    client: &reqwest::Client,
    title: &str,
    artist: &str,
    duration_ms: u64,
) -> Option<LyricsResult> {
    if title.trim().is_empty() {
        return None;
    }
    let query = if artist.trim().is_empty() {
        title.trim().to_string()
    } else {
        format!("{} {}", artist.trim(), title.trim())
    };
    let mut url = url::Url::parse("https://lrclib.net/api/search").ok()?;
    url.query_pairs_mut().append_pair("q", &query);

    let resp = client.get(url).send().await.ok()?;
    if !resp.status().is_success() {
        return None;
    }
    let items: Vec<LrclibItem> = resp.json().await.ok()?;
    let target_sec = (duration_ms as f64) / 1000.0;

    // Prefer synced lyrics closest in duration, falling back to plain lyrics.
    let best = items
        .into_iter()
        .filter(|i| i.synced_lyrics.is_some() || i.plain_lyrics.is_some())
        .min_by(|a, b| {
            let a_synced = a.synced_lyrics.is_some();
            let b_synced = b.synced_lyrics.is_some();
            if a_synced != b_synced {
                return b_synced.cmp(&a_synced);
            }
            let a_diff = a
                .duration
                .map(|d| (d - target_sec).abs())
                .unwrap_or(f64::MAX);
            let b_diff = b
                .duration
                .map(|d| (d - target_sec).abs())
                .unwrap_or(f64::MAX);
            a_diff.total_cmp(&b_diff)
        })?;

    if let Some(synced) = best.synced_lyrics {
        let lines = parse_lrc(&synced);
        if !lines.is_empty() {
            return Some(LyricsResult {
                is_synced: true,
                lines,
                source_attribution: "LRCLIB (synced)".to_string(),
            });
        }
    }

    if let Some(plain) = best.plain_lyrics {
        let lines: Vec<LyricLine> = plain
            .lines()
            .map(|l| LyricLine {
                time_ms: 0,
                text: l.trim().to_string(),
            })
            .filter(|l| !l.text.is_empty())
            .collect();
        if !lines.is_empty() {
            return Some(LyricsResult {
                is_synced: false,
                lines,
                source_attribution: "LRCLIB".to_string(),
            });
        }
    }
    None
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_synced_lrc_lines() {
        let raw = "[00:12.34]First line\n[01:05.5]Second line\n[00:01.005]Intro\n";
        let lines = parse_lrc(raw);
        assert_eq!(lines.len(), 3);
        assert_eq!(lines[0].time_ms, 1005);
        assert_eq!(lines[0].text, "Intro");
        assert_eq!(lines[1].time_ms, 12340);
        assert_eq!(lines[1].text, "First line");
        assert_eq!(lines[2].time_ms, 65500);
        assert_eq!(lines[2].text, "Second line");
    }
}
