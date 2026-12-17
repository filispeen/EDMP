//! Encrypted credential vault (`<data_dir>/vault.bin`) with atomic writes:
//! - Native Windows (`is_wine_or_proton == false`): Windows DPAPI (`CryptProtectData` with `CRYPTPROTECT_UI_FORBIDDEN`).
//! - Wine/Proton (`is_wine_or_proton == true`) & non-Windows CI: `XChaCha20-Poly1305` with 256-bit key in `vault.key`.

use chacha20poly1305::aead::{Aead, KeyInit};
use chacha20poly1305::{XChaCha20Poly1305, XNonce};
use serde::{Deserialize, Serialize};
use std::fs;
use std::io::Write;
use std::path::{Path, PathBuf};

const VAULT_MAGIC_XCHACHA: &[u8; 4] = b"EDV1";
const VAULT_MAGIC_DPAPI: &[u8; 4] = b"EDP1";

#[derive(Clone, Debug, Default, Serialize, Deserialize, Eq, PartialEq)]
pub struct VaultCredentials {
    pub access_token: Option<String>,
    pub refresh_token: Option<String>,
    pub cookie_header: Option<String>,
    pub account_label: Option<String>,
    pub expires_at_epoch_sec: u64,
}

pub struct CredentialVault {
    data_dir: PathBuf,
    is_wine_or_proton: bool,
}

impl CredentialVault {
    pub fn new(data_dir: PathBuf, is_wine_or_proton: bool) -> Self {
        Self {
            data_dir,
            is_wine_or_proton,
        }
    }

    fn vault_path(&self) -> PathBuf {
        self.data_dir.join("vault.bin")
    }

    fn key_path(&self) -> PathBuf {
        self.data_dir.join("vault.key")
    }

    pub fn save(&self, creds: &VaultCredentials) -> Result<(), String> {
        fs::create_dir_all(&self.data_dir).map_err(|e| format!("vault mkdir failed: {e}"))?;
        let plaintext = serde_json::to_vec(creds).map_err(|e| format!("vault encode failed: {e}"))?;

        let blob = if !self.is_wine_or_proton {
            #[cfg(windows)]
            {
                let ct = dpapi_protect(&plaintext)?;
                let mut out = Vec::with_capacity(4 + ct.len());
                out.extend_from_slice(VAULT_MAGIC_DPAPI);
                out.extend_from_slice(&ct);
                out
            }
            #[cfg(not(windows))]
            {
                self.encrypt_xchacha(&plaintext)?
            }
        } else {
            self.encrypt_xchacha(&plaintext)?
        };

        atomic_write_file(&self.vault_path(), &blob)
    }

    pub fn load(&self) -> Result<Option<VaultCredentials>, String> {
        let path = self.vault_path();
        if !path.exists() {
            return Ok(None);
        }
        let blob = fs::read(&path).map_err(|e| format!("vault read failed: {e}"))?;
        if blob.len() < 4 {
            return Err("vault file truncated".to_string());
        }

        let plaintext = if &blob[..4] == VAULT_MAGIC_DPAPI {
            #[cfg(windows)]
            {
                dpapi_unprotect(&blob[4..])?
            }
            #[cfg(not(windows))]
            {
                return Err("DPAPI vault cannot be decrypted on non-Windows host".to_string());
            }
        } else if &blob[..4] == VAULT_MAGIC_XCHACHA {
            self.decrypt_xchacha(&blob[4..])?
        } else {
            return Err("unknown vault magic".to_string());
        };

        let creds: VaultCredentials =
            serde_json::from_slice(&plaintext).map_err(|e| format!("vault decode failed: {e}"))?;
        Ok(Some(creds))
    }

    pub fn clear(&self) {
        let _ = fs::remove_file(self.vault_path());
    }

    fn load_or_create_key(&self) -> Result<[u8; 32], String> {
        let kp = self.key_path();
        if kp.exists() {
            let bytes = fs::read(&kp).map_err(|e| format!("vault key read failed: {e}"))?;
            if bytes.len() == 32 {
                let mut key = [0u8; 32];
                key.copy_from_slice(&bytes);
                return Ok(key);
            }
        }
        let mut key = [0u8; 32];
        getrandom::getrandom(&mut key).map_err(|e| format!("rng failed: {e}"))?;
        atomic_write_file(&kp, &key)?;
        #[cfg(unix)]
        {
            use std::os::unix::fs::PermissionsExt;
            let _ = fs::set_permissions(&kp, fs::Permissions::from_mode(0o600));
        }
        Ok(key)
    }

    fn encrypt_xchacha(&self, plaintext: &[u8]) -> Result<Vec<u8>, String> {
        let key = self.load_or_create_key()?;
        let cipher = XChaCha20Poly1305::new((&key).into());
        let mut nonce_bytes = [0u8; 24];
        getrandom::getrandom(&mut nonce_bytes).map_err(|e| format!("nonce rng failed: {e}"))?;
        let nonce = XNonce::from_slice(&nonce_bytes);
        let ct = cipher
            .encrypt(nonce, plaintext)
            .map_err(|_| "xchacha20poly1305 encrypt failed".to_string())?;
        let mut out = Vec::with_capacity(4 + 24 + ct.len());
        out.extend_from_slice(VAULT_MAGIC_XCHACHA);
        out.extend_from_slice(&nonce_bytes);
        out.extend_from_slice(&ct);
        Ok(out)
    }

    fn decrypt_xchacha(&self, payload: &[u8]) -> Result<Vec<u8>, String> {
        if payload.len() < 24 {
            return Err("xchacha payload truncated".to_string());
        }
        let key = self.load_or_create_key()?;
        let cipher = XChaCha20Poly1305::new((&key).into());
        let nonce = XNonce::from_slice(&payload[..24]);
        cipher
            .decrypt(nonce, &payload[24..])
            .map_err(|_| "xchacha20poly1305 decrypt failed".to_string())
    }
}

/// Atomic file write: writes to `.tmp` sibling and replaces destination atomically.
pub fn atomic_write_file(dest: &Path, bytes: &[u8]) -> Result<(), String> {
    if let Some(parent) = dest.parent() {
        fs::create_dir_all(parent).map_err(|e| format!("mkdir failed: {e}"))?;
    }
    let tmp = dest.with_extension("tmp");
    {
        let mut f = fs::File::create(&tmp).map_err(|e| format!("create tmp failed: {e}"))?;
        f.write_all(bytes).map_err(|e| format!("write tmp failed: {e}"))?;
        f.sync_all().map_err(|e| format!("sync tmp failed: {e}"))?;
    }

    #[cfg(windows)]
    {
        use std::os::windows::ffi::OsStrExt;
        use windows_sys::Win32::Storage::FileSystem::{MoveFileExW, MOVEFILE_REPLACE_EXISTING};
        let src_w: Vec<u16> = tmp.as_os_str().encode_wide().chain(Some(0)).collect();
        let dst_w: Vec<u16> = dest.as_os_str().encode_wide().chain(Some(0)).collect();
        let ok = unsafe { MoveFileExW(src_w.as_ptr(), dst_w.as_ptr(), MOVEFILE_REPLACE_EXISTING) };
        if ok == 0 {
            let _ = fs::remove_file(&tmp);
            return Err("MoveFileExW failed".to_string());
        }
        Ok(())
    }

    #[cfg(not(windows))]
    {
        fs::rename(&tmp, dest).map_err(|e| {
            let _ = fs::remove_file(&tmp);
            format!("rename failed: {e}")
        })
    }
}

#[cfg(windows)]
fn dpapi_protect(plaintext: &[u8]) -> Result<Vec<u8>, String> {
    use windows_sys::Win32::Security::Cryptography::{
        CryptProtectData, CRYPTPROTECT_UI_FORBIDDEN, CRYPT_INTEGER_BLOB,
    };
    use windows_sys::Win32::System::Memory::LocalFree;

    const ENTROPY: &[u8] = b"EDMP-ProviderVault-v1:ytm";
    let in_blob = CRYPT_INTEGER_BLOB {
        cbData: plaintext.len() as u32,
        pbData: plaintext.as_ptr() as *mut u8,
    };
    let entropy_blob = CRYPT_INTEGER_BLOB {
        cbData: ENTROPY.len() as u32,
        pbData: ENTROPY.as_ptr() as *mut u8,
    };
    let mut out_blob = CRYPT_INTEGER_BLOB {
        cbData: 0,
        pbData: std::ptr::null_mut(),
    };

    let ok = unsafe {
        CryptProtectData(
            &in_blob,
            std::ptr::null(),
            &entropy_blob,
            std::ptr::null_mut(),
            std::ptr::null_mut(),
            CRYPTPROTECT_UI_FORBIDDEN,
            &mut out_blob,
        )
    };
    if ok == 0 || out_blob.pbData.is_null() {
        return Err("CryptProtectData failed".to_string());
    }
    let slice = unsafe { std::slice::from_raw_parts(out_blob.pbData, out_blob.cbData as usize) };
    let result = slice.to_vec();
    unsafe {
        LocalFree(out_blob.pbData as _);
    }
    Ok(result)
}

#[cfg(windows)]
fn dpapi_unprotect(ciphertext: &[u8]) -> Result<Vec<u8>, String> {
    use windows_sys::Win32::Security::Cryptography::{
        CryptUnprotectData, CRYPTPROTECT_UI_FORBIDDEN, CRYPT_INTEGER_BLOB,
    };
    use windows_sys::Win32::System::Memory::LocalFree;

    const ENTROPY: &[u8] = b"EDMP-ProviderVault-v1:ytm";
    let in_blob = CRYPT_INTEGER_BLOB {
        cbData: ciphertext.len() as u32,
        pbData: ciphertext.as_ptr() as *mut u8,
    };
    let entropy_blob = CRYPT_INTEGER_BLOB {
        cbData: ENTROPY.len() as u32,
        pbData: ENTROPY.as_ptr() as *mut u8,
    };
    let mut out_blob = CRYPT_INTEGER_BLOB {
        cbData: 0,
        pbData: std::ptr::null_mut(),
    };

    let ok = unsafe {
        CryptUnprotectData(
            &in_blob,
            std::ptr::null_mut(),
            &entropy_blob,
            std::ptr::null_mut(),
            std::ptr::null_mut(),
            CRYPTPROTECT_UI_FORBIDDEN,
            &mut out_blob,
        )
    };
    if ok == 0 || out_blob.pbData.is_null() {
        return Err("CryptUnprotectData failed".to_string());
    }
    let slice = unsafe { std::slice::from_raw_parts(out_blob.pbData, out_blob.cbData as usize) };
    let result = slice.to_vec();
    unsafe {
        LocalFree(out_blob.pbData as _);
    }
    Ok(result)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_vault_xchacha_roundtrip() {
        let dir = std::env::temp_dir().join(format!("edmp_vault_test_{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);

        let vault = CredentialVault::new(dir.clone(), true);
        let creds = VaultCredentials {
            access_token: Some("ya29.test_access".to_string()),
            refresh_token: Some("1//test_refresh".to_string()),
            cookie_header: None,
            account_label: Some("CMDR Test".to_string()),
            expires_at_epoch_sec: 1900000000,
        };
        vault.save(&creds).expect("save vault");

        let raw = fs::read(dir.join("vault.bin")).expect("read raw");
        assert!(!raw.windows(10).any(|w| w == b"ya29.test_"));

        let loaded = vault.load().expect("load vault").expect("some creds");
        assert_eq!(loaded, creds);

        vault.clear();
        assert!(vault.load().expect("load after clear").is_none());
        let _ = fs::remove_dir_all(&dir);
    }
}
