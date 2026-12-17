//! Log redaction filter (Invariant 5): strips secrets, auth headers, tokens,
//! and signed stream URL query parameters before any string is passed to `on_log`.

const SENSITIVE_KEYS: &[&str] = &[
    "authorization",
    "cookie",
    "set-cookie",
    "x-goog-authuser",
    "media-user-token",
    "music-user-token",
    "access_token",
    "refresh_token",
    "id_token",
    "client_secret",
    "code_verifier",
    "device_code",
];

const SENSITIVE_QUERY_PARAMS: &[&str] = &["sig", "s", "n", "token", "key", "expire"];

/// Redacts sensitive key-value pairs and signed stream URL query parameters.
pub fn redact_log_message(input: &str) -> String {
    let pre = redact_header_patterns(input);
    let mut out = String::with_capacity(pre.len());
    for (idx, word) in pre.split(' ').enumerate() {
        if idx > 0 {
            out.push(' ');
        }
        if word.starts_with("http://") || word.starts_with("https://") {
            out.push_str(&redact_url(word));
        } else {
            out.push_str(&redact_token_segment(word));
        }
    }
    out
}

fn redact_url(raw: &str) -> String {
    let Ok(mut parsed) = url::Url::parse(raw) else {
        return raw.to_string();
    };
    if parsed.query().is_none() {
        return raw.to_string();
    }
    let pairs: Vec<(String, String)> = parsed
        .query_pairs()
        .map(|(k, v)| {
            let lower = k.to_ascii_lowercase();
            if SENSITIVE_QUERY_PARAMS.contains(&lower.as_str())
                || SENSITIVE_KEYS.contains(&lower.as_str())
            {
                (k.into_owned(), "REDACTED".to_string())
            } else {
                (k.into_owned(), v.into_owned())
            }
        })
        .collect();
    {
        let mut qp = parsed.query_pairs_mut();
        qp.clear();
        for (k, v) in pairs {
            qp.append_pair(&k, &v);
        }
    }
    parsed.to_string()
}

fn redact_token_segment(seg: &str) -> String {
    for sep in ['=', ':'] {
        if let Some(pos) = seg.find(sep) {
            let key = seg[..pos].trim_matches(|c: char| !c.is_ascii_alphanumeric() && c != '_' && c != '-');
            let lower = key.to_ascii_lowercase();
            if SENSITIVE_KEYS.contains(&lower.as_str()) {
                return format!("{}{}[REDACTED]", &seg[..pos], sep);
            }
        }
    }
    seg.to_string()
}

fn redact_header_patterns(s: &str) -> String {
    let lower = s.to_ascii_lowercase();
    for key in SENSITIVE_KEYS {
        let needle = format!("{key}: ");
        if let Some(pos) = lower.find(&needle) {
            let mut result = String::with_capacity(s.len());
            result.push_str(&s[..pos + needle.len()]);
            result.push_str("[REDACTED]");
            return result;
        }
    }
    s.to_string()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_redacts_tokens_and_signed_stream_url() {
        let msg = "fetch https://rr1.googlevideo.com/videoplayback?itag=251&sig=SECRET123&expire=999999&token=TOK456&n=NNN&key=K1 access_token=ya29.abc refresh_token=1//xyz";
        let clean = redact_log_message(msg);
        assert!(!clean.contains("SECRET123"));
        assert!(!clean.contains("TOK456"));
        assert!(!clean.contains("999999"));
        assert!(!clean.contains("ya29.abc"));
        assert!(!clean.contains("1//xyz"));
        assert!(clean.contains("itag=251"));
        assert!(clean.contains("REDACTED"));
    }

    #[test]
    fn test_redacts_auth_headers() {
        let msg = "Authorization: Bearer super_secret_token";
        let clean = redact_log_message(msg);
        assert!(!clean.contains("super_secret_token"));
        assert!(clean.contains("[REDACTED]"));

        let cookie = "Cookie: SAPISID=abc123; SID=def456";
        let clean_cookie = redact_log_message(cookie);
        assert!(!clean_cookie.contains("abc123"));
    }
}
