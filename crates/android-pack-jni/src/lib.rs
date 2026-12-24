//! The app's Rust library, `libpeanuts_pack.so`, which `dev.peanuts.build.PnkNative` loads. Every APK carries it. Its
//! first export is its version, which each game's log records. The others read, check and install `.pnk` build kits
//! (peanuts-docs/development/pnk-kits.md) through the `pnk` crates: each answers JSON, `{"ok":false,"code":…,"error":…}`
//! when it fails.

pub mod feed;
pub mod oldkit;
pub mod trust;

use std::ffi::CStr;
use std::panic::{AssertUnwindSafe, catch_unwind};
use std::path::Path;
use std::ptr;

use jni_sys::{JNIEnv, jboolean, jbyte, jbyteArray, jclass, jint, jlong, jsize, jstring};
use pnk::AppSupport;
use pnk::ops::{self as kit_ops, error_json, to_json_string};
use pnk_format::{BaselineWindow, PnkError, TrustPolicy};

const MAX_TRUST_FILE_BYTES: usize = 4 << 20;

/// The library's version: the workspace's (`crates/Cargo.toml`).
pub fn pack_version() -> &'static str {
    env!("CARGO_PKG_VERSION")
}

/// The app's baseline window `[F .. E]` (`packer/env_switches.py` `window()`): F the newest epoch of a retired default
/// gate, E the newest of any. A kit's `engine_baseline` above E needs a newer app, below F it counts on old defaults that
/// are gone. tests/test_pnk_importer.py fails when a default gate moves either and these are not moved with it.
pub const EPOCH_FLOOR: u32 = 0;
pub const EPOCH_CURRENT: u32 = 4;

/// What this app can do that a `.pnk` kit may ask for in its `[abi] needs`. A kit that names a feature missing here waits for a
/// newer app, whatever this build's version is called. A change that kits rely on adds its name with the change itself
/// (peanuts-docs/development/pnk-kits.md, "What a kit needs of the app"); a name is never removed or given another meaning.
pub const FEATURES: &[&str] = &["arch.a32", "kit.options", "kit.recommend"];

fn app_support() -> AppSupport<'static> {
    AppSupport::new(EPOCH_FLOOR, EPOCH_CURRENT, FEATURES)
}

pub(crate) fn app_baseline_window() -> BaselineWindow {
    BaselineWindow::new(EPOCH_FLOOR, EPOCH_CURRENT)
}

/// `{"ok":true,…}`: the `pnk` result's fields after the flag the app reads first.
pub(crate) fn with_ok(json: String) -> String {
    match json.strip_prefix('{') {
        Some("}") => "{\"ok\":true}".to_string(),
        Some(rest) => format!("{{\"ok\":true,{rest}"),
        None => json,
    }
}

/// What a `.pnk` kit is and may do (trust tier, capabilities, modules, baseline), read and checked without installing it.
pub fn probe_kit_file(pnk_path: &Path, policy: &TrustPolicy) -> Result<String, PnkError> {
    let probe = kit_ops::probe_kit_file(pnk_path, policy, Some(app_baseline_window()))?;
    let missing = missing_features(&probe.needs);
    let mut answer =
        serde_json::to_value(&probe).map_err(|e| PnkError::new("json", e.to_string()))?;
    answer["missing"] = missing.into();
    to_json_string(&answer).map(with_ok)
}

/// The features of `needs` this app does not have.
fn missing_features(needs: &[String]) -> Vec<String> {
    let lacks = |n: &&String| !FEATURES.contains(&n.as_str());
    needs.iter().filter(lacks).cloned().collect()
}

/// Checks and unpacks the kit into `dest_dir` and compiles its `profile.bin`; a tier 2 (local or unsigned) kit only with `allow_tier2`.
pub fn install_kit_file(
    pnk_path: &Path,
    dest_dir: &Path,
    policy: &TrustPolicy,
    allow_tier2: bool,
) -> Result<String, PnkError> {
    to_json_string(&kit_ops::install_kit_file(
        pnk_path,
        dest_dir,
        policy,
        allow_tier2,
    )?)
    .map(with_ok)
}

/// Compiles a kit's `profile/runtime.toml` into `profile.bin`.
pub fn compile_profile_file(
    runtime_toml: &Path,
    out_profile_bin: &Path,
) -> Result<String, PnkError> {
    to_json_string(&kit_ops::compile_profile_file(
        runtime_toml,
        out_profile_bin,
        None,
    )?)
    .map(with_ok)
}

/// What installing the kit over the one unpacked in `current_pack_dir` changes: play only, or the shaders or the code to rebuild.
pub fn diff_kit_impact_files(
    pnk_path: &Path,
    current_pack_dir: &Path,
    policy: &TrustPolicy,
) -> Result<String, PnkError> {
    to_json_string(&kit_ops::diff_kit_impact_files(
        pnk_path,
        current_pack_dir,
        policy,
    )?)
    .map(with_ok)
}

/// A Java string of any text (UTF-16, so a kit's name in any script arrives whole), or null when the JVM cannot make one.
///
/// # Safety
/// `env` is the JNIEnv of the calling thread, as the JVM passes it to a native method.
unsafe fn new_string_utf16(env: *mut JNIEnv, s: &str) -> jstring {
    let units: Vec<u16> = s.encode_utf16().collect();
    match unsafe { (**env).NewString } {
        Some(new_string) => unsafe { new_string(env, units.as_ptr(), units.len() as jsize) },
        None => ptr::null_mut(),
    }
}

/// The text of a Java string argument.
///
/// # Safety
/// As [`new_string_utf16`]; `s` is a local reference the JVM passed to the native method, or null.
unsafe fn rust_string(env: *mut JNIEnv, s: jstring) -> Result<String, PnkError> {
    if s.is_null() {
        return Err(PnkError::new("jni", "a null string argument"));
    }
    let missing = || PnkError::new("jni", "the JVM's string calls are missing");
    unsafe {
        let len = (**env).GetStringLength.ok_or_else(missing)?(env, s);
        let chars = (**env).GetStringChars.ok_or_else(missing)?(env, s, ptr::null_mut());
        if chars.is_null() {
            return Err(PnkError::new(
                "jni",
                "the JVM could not give the string's characters",
            ));
        }
        let text = String::from_utf16(std::slice::from_raw_parts(chars, len.max(0) as usize));
        if let Some(release) = (**env).ReleaseStringChars {
            release(env, s, chars);
        }
        text.map_err(|e| {
            PnkError::new("jni", format!("a string argument is not valid UTF-16: {e}"))
        })
    }
}

/// A kit call's JSON answer; a panic never unwinds into the JVM, it answers `{"ok":false,"code":"panic",…}`.
fn json_call(env: *mut JNIEnv, call: impl FnOnce() -> Result<String, PnkError>) -> jstring {
    let json = catch_unwind(AssertUnwindSafe(|| {
        call().unwrap_or_else(|e| error_json(&e))
    }))
    .unwrap_or_else(|_| {
        "{\"ok\":false,\"code\":\"panic\",\"error\":\"internal panic\"}".to_string()
    });
    unsafe { new_string_utf16(env, &json) }
}

/// `PnkNative.nativeVersion()`: the version as a Java string, or null when the JVM cannot make one (it has then thrown).
/// A panic never unwinds into the JVM: the call then returns null.
///
/// # Safety
/// Only the JVM calls it, with the calling thread's `JNIEnv`.
#[unsafe(no_mangle)]
pub unsafe extern "system" fn Java_dev_peanuts_build_PnkNative_nativeVersion(
    env: *mut JNIEnv,
    _cls: jclass,
) -> jstring {
    const VERSION: &str = concat!(env!("CARGO_PKG_VERSION"), "\0");
    catch_unwind(|| {
        let version = CStr::from_bytes_with_nul(VERSION.as_bytes()).expect("one NUL, at the end");
        // NewStringUTF takes modified UTF-8: the version is ASCII
        match unsafe { (**env).NewStringUTF } {
            Some(new_string_utf) => unsafe { new_string_utf(env, version.as_ptr()) },
            None => ptr::null_mut(),
        }
    })
    .unwrap_or(ptr::null_mut())
}

/// Copies an optional Java `byte[]` into Rust (bounded to `MAX_TRUST_FILE_BYTES`).
///
/// # Safety
/// `env` is the calling thread's `JNIEnv`; `arr` is a local reference passed by the JVM or null.
unsafe fn opt_byte_array(env: *mut JNIEnv, arr: jbyteArray) -> Result<Option<Vec<u8>>, PnkError> {
    if arr.is_null() {
        return Ok(None);
    }
    let missing = || PnkError::new("jni", "the JVM's byte-array calls are missing");
    unsafe {
        let len = (**env).GetArrayLength.ok_or_else(missing)?(env, arr);
        if len < 0 {
            return Err(PnkError::new("jni", "negative byte array length"));
        }
        let len_usize = len as usize;
        if len_usize > MAX_TRUST_FILE_BYTES {
            return Err(PnkError::new("size", "trust document exceeds 4 MiB limit"));
        }
        let mut buf = vec![0u8; len_usize];
        if len_usize > 0 {
            let region = (**env).GetByteArrayRegion.ok_or_else(missing)?;
            region(env, arr, 0, len, buf.as_mut_ptr() as *mut jbyte);
        }
        Ok(Some(buf))
    }
}

/// Verifies and diffs a feed JSON against either an explicit `pubkey_hex` or (when empty) all active
/// trusted feed signing keys loaded via `nativeSetTrust`.
pub fn verify_and_filter_feed_trusted(
    feed_json: &str,
    sig_hex: &str,
    pubkey_hex: &str,
    installed_json: &str,
) -> String {
    let trimmed = pubkey_hex.trim();
    if !trimmed.is_empty() {
        return verify_and_filter_feed_with_keys(
            feed_json,
            sig_hex,
            &[trimmed.to_string()],
            installed_json,
        );
    }
    let keys = trust::active_feed_pubkeys_hex();
    verify_and_filter_feed_with_keys(feed_json, sig_hex, &keys, installed_json)
}

fn verify_and_filter_feed_with_keys(
    feed_json: &str,
    sig_hex: &str,
    keys: &[String],
    installed_json: &str,
) -> String {
    if keys.is_empty() {
        return serde_json::json!({
            "ok": false,
            "error": "no trusted feed signing keys are loaded",
            "signature_verified": false,
            "channel": "",
            "generated_at": "",
            "entries": []
        })
        .to_string();
    }
    let mut last_err = "feed signature did not verify against any active trusted key".to_string();
    for key in keys {
        let res =
            feed::verify_and_evaluate_feed(feed_json, sig_hex, key, installed_json, &app_support());
        if res.signature_verified {
            return serde_json::to_string(&res).unwrap_or_else(|e| {
                serde_json::json!({
                    "ok": false,
                    "error": format!("serialization failed: {e}"),
                    "signature_verified": false,
                    "channel": "",
                    "generated_at": "",
                    "entries": []
                })
                .to_string()
            });
        }
        if let Some(err) = res.error {
            last_err = err;
        }
    }
    serde_json::json!({
        "ok": false,
        "error": last_err,
        "signature_verified": false,
        "channel": "",
        "generated_at": "",
        "entries": []
    })
    .to_string()
}

/// `PnkNative.nativeProbeKit(pnkPath)`
///
/// # Safety
/// The JVM calls it, with the calling thread's JNIEnv and the arguments' local references.
#[unsafe(no_mangle)]
pub unsafe extern "system" fn Java_dev_peanuts_build_PnkNative_nativeProbeKit(
    env: *mut JNIEnv,
    _cls: jclass,
    pnk_path: jstring,
) -> jstring {
    json_call(env, || {
        let pnk = unsafe { rust_string(env, pnk_path)? };
        trust::probe_kit_file_trusted(Path::new(&pnk))
    })
}

/// `PnkNative.nativeInstallKit(pnkPath, destDir, allowTier2)`
///
/// # Safety
/// The JVM calls it, with the calling thread's JNIEnv and the arguments' local references.
#[unsafe(no_mangle)]
pub unsafe extern "system" fn Java_dev_peanuts_build_PnkNative_nativeInstallKit(
    env: *mut JNIEnv,
    _cls: jclass,
    pnk_path: jstring,
    dest_dir: jstring,
    allow_tier2: jboolean,
) -> jstring {
    json_call(env, || {
        let (pnk, dest) = unsafe { (rust_string(env, pnk_path)?, rust_string(env, dest_dir)?) };
        let path = Path::new(&pnk);
        let policy = trust::policy_for_kit_file(path)?;
        install_kit_file(path, Path::new(&dest), &policy, allow_tier2 != 0)
    })
}

/// `PnkNative.nativeCompileProfile(runtimeTomlPath, outProfileBinPath)`
///
/// # Safety
/// The JVM calls it, with the calling thread's JNIEnv and the arguments' local references.
#[unsafe(no_mangle)]
pub unsafe extern "system" fn Java_dev_peanuts_build_PnkNative_nativeCompileProfile(
    env: *mut JNIEnv,
    _cls: jclass,
    runtime_toml_path: jstring,
    out_profile_bin_path: jstring,
) -> jstring {
    json_call(env, || {
        let (rt, out) = unsafe {
            (
                rust_string(env, runtime_toml_path)?,
                rust_string(env, out_profile_bin_path)?,
            )
        };
        compile_profile_file(Path::new(&rt), Path::new(&out))
    })
}

/// `PnkNative.nativeDiffKitImpact(pnkPath, currentPackDir)`
///
/// # Safety
/// The JVM calls it, with the calling thread's JNIEnv and the arguments' local references.
#[unsafe(no_mangle)]
pub unsafe extern "system" fn Java_dev_peanuts_build_PnkNative_nativeDiffKitImpact(
    env: *mut JNIEnv,
    _cls: jclass,
    pnk_path: jstring,
    current_pack_dir: jstring,
) -> jstring {
    json_call(env, || {
        let (pnk, cur) = unsafe {
            (
                rust_string(env, pnk_path)?,
                rust_string(env, current_pack_dir)?,
            )
        };
        let path = Path::new(&pnk);
        let policy = trust::policy_for_kit_file(path)?;
        diff_kit_impact_files(path, Path::new(&cur), &policy)
    })
}

/// A GPU and its driver under the names test reports use: `{"gpu":"Adreno 740","group":"adreno-7xx","driver":"turnip"}`. The driver
/// goes by its `VkDriverId`, and by the text only when that is not known (0) or is none of the kinds.
fn gpu_json(name: &str, driver_id: u32, driver: &str) -> String {
    let gpu = pnk::gpu_name(name);
    let kind = match pnk::driver_kind_of_id(driver_id) {
        "other" => pnk::driver_kind(driver),
        k => k,
    };
    serde_json::json!({"gpu": gpu.model, "group": gpu.group, "driver": kind}).to_string()
}

/// `PnkNative.nativeGpu(name, driverId, driver)`
///
/// # Safety
/// The JVM calls it, with the calling thread's JNIEnv and the arguments' local references.
#[unsafe(no_mangle)]
pub unsafe extern "system" fn Java_dev_peanuts_build_PnkNative_nativeGpu(
    env: *mut JNIEnv,
    _cls: jclass,
    name: jstring,
    driver_id: jint,
    driver: jstring,
) -> jstring {
    json_call(env, || {
        let (name, driver) = unsafe { (rust_string(env, name)?, rust_string(env, driver)?) };
        Ok(with_ok(gpu_json(
            &name,
            u32::try_from(driver_id).unwrap_or(0),
            &driver,
        )))
    })
}

/// `PnkNative.nativePnkFromFolder(dir, out)`
///
/// # Safety
/// The JVM calls it, with the calling thread's JNIEnv and the arguments' local references.
#[unsafe(no_mangle)]
pub unsafe extern "system" fn Java_dev_peanuts_build_PnkNative_nativePnkFromFolder(
    env: *mut JNIEnv,
    _cls: jclass,
    dir: jstring,
    out: jstring,
) -> jstring {
    json_call(env, || {
        let (dir, out) = unsafe { (rust_string(env, dir)?, rust_string(env, out)?) };
        oldkit::pnk_from_folder(Path::new(&dir), Path::new(&out))
    })
}

/// `PnkNative.nativeSetTrust(rootKeys, delegations, revocations, minDelegationsSerial, minRevocationsSerial)`
///
/// # Safety
/// The JVM calls it, with the calling thread's JNIEnv and the arguments' local references.
#[unsafe(no_mangle)]
pub unsafe extern "system" fn Java_dev_peanuts_build_PnkNative_nativeSetTrust(
    env: *mut JNIEnv,
    _cls: jclass,
    root_keys: jbyteArray,
    delegations: jbyteArray,
    revocations: jbyteArray,
    min_delegations_serial: jlong,
    min_revocations_serial: jlong,
) -> jstring {
    json_call(env, || {
        let root = unsafe { opt_byte_array(env, root_keys)? };
        let del = unsafe { opt_byte_array(env, delegations)? };
        let rev = unsafe { opt_byte_array(env, revocations)? };
        trust::set_trust(
            root.as_deref(),
            del.as_deref(),
            rev.as_deref(),
            min_delegations_serial.max(0) as u64,
            min_revocations_serial.max(0) as u64,
        )
    })
}

/// `PnkNative.nativeVerifyAndFilterFeed(feedJson, sigHex, pubkeyHex, installedJson)`
///
/// # Safety
/// The JVM calls it, with the calling thread's JNIEnv and the arguments' local references.
#[unsafe(no_mangle)]
pub unsafe extern "system" fn Java_dev_peanuts_build_PnkNative_nativeVerifyAndFilterFeed(
    env: *mut JNIEnv,
    _cls: jclass,
    feed_json: jstring,
    sig_hex: jstring,
    pubkey_hex: jstring,
    installed_json: jstring,
) -> jstring {
    json_call(env, || {
        let feed = unsafe { rust_string(env, feed_json)? };
        let sig = unsafe { rust_string(env, sig_hex)? };
        let pubkey = unsafe { rust_string(env, pubkey_hex)? };
        let installed = unsafe { rust_string(env, installed_json)? };
        Ok(verify_and_filter_feed_trusted(
            &feed, &sig, &pubkey, &installed,
        ))
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_gpu_and_its_driver_go_by_the_reports_names() {
        for (name, id, text, json) in [
            (
                "Adreno (TM) 740",
                18,
                "Mr. Purple T30",
                r#"{"driver":"turnip","gpu":"Adreno 740","group":"adreno-7xx"}"#,
            ),
            (
                "Adreno (TM) 740",
                0,
                "Adreno (TM) 740",
                r#"{"driver":"qualcomm","gpu":"Adreno 740","group":"adreno-7xx"}"#,
            ),
            (
                "Mali-G57 MC4",
                0,
                "PanVK_faux123_universal",
                r#"{"driver":"panvk","gpu":"Mali-G57","group":"mali"}"#,
            ),
        ] {
            assert_eq!(gpu_json(name, id, text), json);
        }
    }

    #[test]
    fn version_is_three_numbers() {
        let parts: Vec<&str> = pack_version().split('.').collect();
        assert_eq!(parts.len(), 3, "{}", pack_version());
        assert!(
            parts
                .iter()
                .all(|p| !p.is_empty() && p.bytes().all(|b| b.is_ascii_digit())),
            "{}",
            pack_version()
        );
    }

    #[test]
    fn answers_put_ok_first() {
        assert_eq!(with_ok("{}".into()), "{\"ok\":true}");
        assert_eq!(with_ok("{\"a\":1}".into()), "{\"ok\":true,\"a\":1}");
    }

    #[test]
    fn features_are_names_and_a_kit_learns_what_is_missing() {
        let own: Vec<String> = FEATURES.iter().map(|f| f.to_string()).collect();
        pnk_format::check_needs(&own).unwrap();
        assert!(missing_features(&own).is_empty());
        assert_eq!(
            missing_features(&["kit.options".into(), "kit.next".into()]),
            ["kit.next"]
        );
    }

    #[test]
    fn a_missing_kit_is_an_error_answer() {
        let err = probe_kit_file(Path::new("no/such.pnk"), &TrustPolicy::default()).unwrap_err();
        assert!(
            error_json(&err).starts_with("{\"ok\":false,"),
            "{}",
            error_json(&err)
        );
    }

    #[test]
    fn verify_and_filter_feed_trusted_enforces_active_keys_and_accepts_fixes_size() {
        use base64::Engine;
        use ed25519_dalek::{Signer, SigningKey};
        use pnk_format::{
            DelegationEntry, DelegationRole, RevocationEntry, format_delegations_toml,
            format_revocations_toml, key_id_hex, sign_signed_toml,
        };

        fn pk(seed: &[u8; 32]) -> [u8; 32] {
            SigningKey::from_bytes(seed).verifying_key().to_bytes()
        }
        fn b64(b: &[u8]) -> String {
            base64::engine::general_purpose::STANDARD.encode(b)
        }
        fn hex_bytes(b: &[u8]) -> String {
            let mut s = String::with_capacity(b.len() * 2);
            for x in b {
                use std::fmt::Write;
                let _ = write!(&mut s, "{x:02x}");
            }
            s
        }
        fn sig_hex(seed: &[u8; 32], msg: &[u8]) -> String {
            let sig = SigningKey::from_bytes(seed).sign(msg);
            hex_bytes(&sig.to_bytes())
        }
        fn del_entry(
            seed: &[u8; 32],
            role: DelegationRole,
            scope: &[&str],
            expires_at: Option<&str>,
        ) -> DelegationEntry {
            let mut e = DelegationEntry::new(pk(seed), role);
            e.scope_title_ids = scope.iter().map(|s| s.to_string()).collect();
            e.expires_at = expires_at.map(str::to_string);
            e
        }

        let root_seed = [0x11u8; 32];
        let official_seed = [0x22u8; 32];
        let ci_seed = [0x33u8; 32];
        let maint_seed = [0x44u8; 32];
        let scoped_seed = [0x55u8; 32];
        let expired_seed = [0x66u8; 32];
        let revoked_seed = [0x77u8; 32];

        let root_pk = pk(&root_seed);
        let root_toml = format!(
            "[root_keys]\n{} = \"{}\"\n",
            key_id_hex(&root_pk),
            b64(&root_pk)
        );
        let del_entries = [
            del_entry(&official_seed, DelegationRole::OfficialCatalog, &[], None),
            del_entry(&ci_seed, DelegationRole::TrustedCi, &[], None),
            del_entry(&maint_seed, DelegationRole::Maintainer, &[], None),
            del_entry(
                &scoped_seed,
                DelegationRole::OfficialCatalog,
                &["01000000000abc10"],
                None,
            ),
            del_entry(
                &expired_seed,
                DelegationRole::OfficialCatalog,
                &[],
                Some("2020-01-01"),
            ),
            del_entry(&revoked_seed, DelegationRole::OfficialCatalog, &[], None),
        ];
        let del_toml = sign_signed_toml(
            &root_seed,
            format_delegations_toml(1, &del_entries).as_bytes(),
        )
        .unwrap();
        let rev_toml = sign_signed_toml(
            &root_seed,
            format_revocations_toml(1, &[RevocationEntry::new(key_id_hex(&pk(&revoked_seed)))])
                .as_bytes(),
        )
        .unwrap();

        let store =
            trust::TrustStore::load(root_toml.as_bytes(), Some(&del_toml), Some(&rev_toml), 0, 0)
                .unwrap();
        let active_keys = store.feed_pubkeys_hex("2026-12-20");

        let feed = serde_json::json!({
            "version": 1,
            "channel": "stable",
            "generated_at": "2026-12-20T12:00:00Z",
            "kits": [
                {
                    "title_id": "fixes",
                    "name": "Fixes",
                    "kit_version": "1.0.0",
                    "tier": "official",
                    "engine_baseline": 1,
                    "core_api": 2,
                    "sha256": "a".repeat(64),
                    "download_url": "https://example.com/fixes.pnk",
                    "size": 12345
                }
            ]
        })
        .to_string();

        // Authorized signers: root, unscoped official_catalog, unscoped trusted_ci.
        for seed in [&root_seed, &official_seed, &ci_seed] {
            let out = verify_and_filter_feed_with_keys(
                &feed,
                &sig_hex(seed, feed.as_bytes()),
                &active_keys,
                "[]",
            );
            let v: serde_json::Value = serde_json::from_str(&out).unwrap();
            assert_eq!(v["ok"], true, "expected ok: {out}");
            assert_eq!(v["signature_verified"], true, "expected verified: {out}");
            assert_eq!(v["entries"][0]["title_id"], "fixes");
            assert_eq!(v["entries"][0]["size"], 12345);
        }

        // Rejected signers: maintainer, title-scoped, expired, revoked.
        for seed in [&maint_seed, &scoped_seed, &expired_seed, &revoked_seed] {
            let out = verify_and_filter_feed_with_keys(
                &feed,
                &sig_hex(seed, feed.as_bytes()),
                &active_keys,
                "[]",
            );
            let v: serde_json::Value = serde_json::from_str(&out).unwrap();
            assert_eq!(v["ok"], false, "expected rejection: {out}");
            assert_eq!(v["signature_verified"], false, "expected unverified: {out}");
        }

        // Empty active key list fails closed.
        let out_empty = verify_and_filter_feed_with_keys(
            &feed,
            &sig_hex(&root_seed, feed.as_bytes()),
            &[],
            "[]",
        );
        let v_empty: serde_json::Value = serde_json::from_str(&out_empty).unwrap();
        assert_eq!(v_empty["ok"], false);
        assert_eq!(v_empty["signature_verified"], false);
    }
}
