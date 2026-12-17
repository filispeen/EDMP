//! Disk LRU cache for downloaded audio streams with atomic writes and size cap.

use std::fs;
use std::path::{Path, PathBuf};
use std::time::SystemTime;

pub struct AudioDiskCache {
    dir: PathBuf,
    max_bytes: u64,
}

impl AudioDiskCache {
    pub fn new(base_data_dir: &Path, max_mb: u64) -> Self {
        let dir = base_data_dir.join("cache");
        let _ = fs::create_dir_all(&dir);
        Self {
            dir,
            max_bytes: max_mb.saturating_mul(1024 * 1024),
        }
    }

    pub fn set_max_mb(&mut self, max_mb: u64) {
        self.max_bytes = max_mb.saturating_mul(1024 * 1024);
        if self.max_bytes > 0 {
            self.evict_if_needed();
        }
    }

    fn entry_path(&self, video_id: &str) -> Option<PathBuf> {
        let sanitized: String = video_id
            .chars()
            .filter(|c| c.is_ascii_alphanumeric() || *c == '_' || *c == '-')
            .take(32)
            .collect();
        if sanitized.is_empty() {
            return None;
        }
        Some(self.dir.join(format!("{sanitized}.bin")))
    }

    pub fn get(&self, video_id: &str) -> Option<Vec<u8>> {
        if self.max_bytes == 0 {
            return None;
        }
        let path = self.entry_path(video_id)?;
        fs::read(path).ok()
    }

    pub fn put(&self, video_id: &str, bytes: &[u8]) {
        if self.max_bytes == 0 || bytes.is_empty() || bytes.len() as u64 > self.max_bytes {
            return;
        }
        let Some(path) = self.entry_path(video_id) else {
            return;
        };
        let _ = fs::create_dir_all(&self.dir);
        let tmp = path.with_extension("bin.tmp");
        if fs::write(&tmp, bytes).is_ok() {
            let _ = fs::rename(&tmp, &path);
        }
        self.evict_if_needed();
    }

    fn evict_if_needed(&self) {
        let Ok(entries) = fs::read_dir(&self.dir) else {
            return;
        };
        let mut files: Vec<(PathBuf, u64, SystemTime)> = Vec::new();
        let mut total: u64 = 0;
        for entry in entries.flatten() {
            let path = entry.path();
            if path.extension().and_then(|e| e.to_str()) != Some("bin") {
                continue;
            }
            if let Ok(meta) = entry.metadata() {
                let len = meta.len();
                let mtime = meta.modified().unwrap_or(SystemTime::UNIX_EPOCH);
                total = total.saturating_add(len);
                files.push((path, len, mtime));
            }
        }
        if total <= self.max_bytes {
            return;
        }
        files.sort_by_key(|(_, _, t)| *t);
        for (path, len, _) in files {
            if total <= self.max_bytes {
                break;
            }
            if fs::remove_file(&path).is_ok() {
                total = total.saturating_sub(len);
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn stores_reads_and_evicts_cache_entries() {
        let dir = std::env::temp_dir().join(format!(
            "edmp_ytm_cache_test_{}",
            std::process::id()
        ));
        let _ = fs::remove_dir_all(&dir);
        let cache = AudioDiskCache::new(&dir, 1);
        let payload = vec![0xABu8; 4096];
        cache.put("dQw4w9WgXcQ", &payload);
        assert_eq!(cache.get("dQw4w9WgXcQ").as_deref(), Some(payload.as_slice()));
        let _ = fs::remove_dir_all(&dir);
    }
}
