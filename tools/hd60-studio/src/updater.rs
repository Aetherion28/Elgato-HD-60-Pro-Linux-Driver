use std::fs;
use std::io::{BufRead, BufReader};
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::sync::{Arc, Mutex};
use std::thread;

pub const GITHUB_LATEST_API: &str =
    "https://api.github.com/repos/Aetherion28/Elgato-HD-60-Pro-Linux-Driver/releases/latest";
pub const GITHUB_RELEASES_URL: &str =
    "https://github.com/Aetherion28/Elgato-HD-60-Pro-Linux-Driver/releases/latest";
const ALLOWED_URL_PREFIX_1: &str =
    "https://github.com/Aetherion28/Elgato-HD-60-Pro-Linux-Driver/releases/download/";
const ALLOWED_URL_PREFIX_2: &str = "https://objects.githubusercontent.com/";

#[derive(Clone, Debug, Default)]
pub struct DriverInstallInfo {
    pub loaded: bool,
    pub installed_version: Option<String>,
    pub pci_card_present: bool,
    pub has_deb_installer: bool,
}

#[derive(Clone, Debug)]
pub struct ReleaseAsset {
    pub name: String,
    pub url: String,
    pub sha256: Option<String>,
}

#[derive(Clone, Debug)]
pub struct LatestRelease {
    pub tag: String,
    pub html_url: String,
    pub deb: Option<ReleaseAsset>,
    pub run: Option<ReleaseAsset>,
}

#[derive(Clone, Debug, Default)]
pub struct UpdateCheckState {
    pub checking: bool,
    pub checked_once: bool,
    pub release: Option<LatestRelease>,
    pub error: Option<String>,
}

#[derive(Clone, Debug, Default)]
pub struct InstallJobState {
    pub running: bool,
    pub finished: bool,
    pub success: bool,
    pub needs_mok_enroll: bool,
    pub mok_command: Option<String>,
    pub needs_preview_restart: bool,
    pub status_line: String,
    pub log_lines: Vec<String>,
}

impl InstallJobState {
    fn push_log(&mut self, line: impl Into<String>) {
        let s = line.into();
        if self.log_lines.len() >= 400 {
            self.log_lines.remove(0);
        }
        self.log_lines.push(s);
    }
}

pub fn normalize_version(raw: &str) -> String {
    let trimmed = raw.trim().trim_start_matches(['v', 'V']);
    trimmed
        .split(['-', '+', ' '])
        .next()
        .unwrap_or(trimmed)
        .to_string()
}

pub fn parse_semver(raw: &str) -> Option<(u32, u32, u32)> {
    let norm = normalize_version(raw);
    let mut parts = norm.split('.');
    let maj: u32 = parts.next()?.parse().ok()?;
    let min: u32 = parts.next().unwrap_or("0").parse().ok()?;
    let pat: u32 = parts.next().unwrap_or("0").parse().ok()?;
    Some((maj, min, pat))
}

pub fn is_newer_version(latest: &str, installed: &str) -> bool {
    match (parse_semver(latest), parse_semver(installed)) {
        (Some(l), Some(i)) => l > i,
        _ => false,
    }
}

pub fn detect_pci_card() -> bool {
    let Ok(entries) = fs::read_dir("/sys/bus/pci/devices") else {
        return false;
    };
    for entry in entries.flatten() {
        let p = entry.path();
        let vendor = fs::read_to_string(p.join("vendor")).unwrap_or_default();
        if !vendor.trim().eq_ignore_ascii_case("0x12ab") {
            continue;
        }
        let dev = fs::read_to_string(p.join("device")).unwrap_or_default();
        let dev = dev.trim();
        if dev.eq_ignore_ascii_case("0x0380") || dev.eq_ignore_ascii_case("0x0381") {
            return true;
        }
    }
    false
}

pub fn detect_installed_driver() -> DriverInstallInfo {
    let loaded = Path::new("/sys/module/mz0380").is_dir();
    let mut installed_version = fs::read_to_string("/sys/module/mz0380/version")
        .ok()
        .map(|s| s.trim().to_string())
        .filter(|s| !s.is_empty());

    if installed_version.is_none() {
        for bin in ["modinfo", "/sbin/modinfo", "/usr/sbin/modinfo"] {
            if let Ok(out) = Command::new(bin)
                .args(["-F", "version", "mz0380"])
                .stdin(Stdio::null())
                .stderr(Stdio::null())
                .output()
            {
                if out.status.success() {
                    let v = String::from_utf8_lossy(&out.stdout).trim().to_string();
                    if !v.is_empty() {
                        installed_version = Some(v);
                        break;
                    }
                }
            }
        }
    }

    let has_deb_installer =
        Path::new("/usr/bin/apt-get").exists() && Path::new("/usr/bin/dpkg").exists();

    DriverInstallInfo {
        loaded,
        installed_version,
        pci_card_present: detect_pci_card(),
        has_deb_installer,
    }
}

fn fetch_url_text(url: &str) -> Result<String, String> {
    if let Ok(out) = Command::new("curl")
        .args([
            "-fsSL",
            "--max-time",
            "10",
            "-H",
            "Accept: application/vnd.github+json",
            "-H",
            "User-Agent: hd60-studio",
            url,
        ])
        .stdin(Stdio::null())
        .stderr(Stdio::piped())
        .output()
    {
        if out.status.success() {
            return Ok(String::from_utf8_lossy(&out.stdout).into_owned());
        }
        let err = String::from_utf8_lossy(&out.stderr).trim().to_string();
        return Err(if err.is_empty() {
            format!("curl failed (exit {:?})", out.status.code())
        } else {
            err
        });
    }

    let out = Command::new("wget")
        .args([
            "-qO-",
            "--timeout=10",
            "--header=Accept: application/vnd.github+json",
            "--user-agent=hd60-studio",
            url,
        ])
        .stdin(Stdio::null())
        .stderr(Stdio::piped())
        .output()
        .map_err(|e| format!("neither curl nor wget available ({e})"))?;
    if out.status.success() {
        Ok(String::from_utf8_lossy(&out.stdout).into_owned())
    } else {
        Err(format!("wget failed (exit {:?})", out.status.code()))
    }
}

fn parse_json_string_at(bytes: &[u8], start: usize) -> Option<(String, usize)> {
    if bytes.get(start) != Some(&b'"') {
        return None;
    }
    let mut out = String::new();
    let mut i = start + 1;
    while i < bytes.len() {
        let b = bytes[i];
        if b == b'"' {
            return Some((out, i + 1));
        }
        if b == b'\\' {
            i += 1;
            let esc = *bytes.get(i)?;
            match esc {
                b'"' => out.push('"'),
                b'\\' => out.push('\\'),
                b'/' => out.push('/'),
                b'n' => out.push('\n'),
                b'r' => out.push('\r'),
                b't' => out.push('\t'),
                b'u' => {
                    if i + 4 < bytes.len() {
                        if let Ok(hex_str) = std::str::from_utf8(&bytes[i + 1..i + 5]) {
                            if let Ok(cp) = u32::from_str_radix(hex_str, 16) {
                                if let Some(ch) = char::from_u32(cp) {
                                    out.push(ch);
                                }
                            }
                        }
                        i += 4;
                    }
                }
                other => out.push(other as char),
            }
            i += 1;
        } else {
            let s = std::str::from_utf8(&bytes[i..]).ok()?;
            let ch = s.chars().next()?;
            out.push(ch);
            i += ch.len_utf8();
        }
    }
    None
}

fn find_json_string_field(slice: &str, key: &str) -> Option<String> {
    let needle = format!("\"{key}\"");
    let bytes = slice.as_bytes();
    let mut pos = 0;
    while let Some(rel) = slice[pos..].find(&needle) {
        let mut i = pos + rel + needle.len();
        while i < bytes.len() && bytes[i].is_ascii_whitespace() {
            i += 1;
        }
        if bytes.get(i) == Some(&b':') {
            i += 1;
            while i < bytes.len() && bytes[i].is_ascii_whitespace() {
                i += 1;
            }
            if bytes.get(i) == Some(&b'"') {
                if let Some((val, _)) = parse_json_string_at(bytes, i) {
                    return Some(val);
                }
            }
        }
        pos = pos + rel + needle.len();
    }
    None
}

fn split_top_level_objects(array_body: &str) -> Vec<&str> {
    let mut objs = Vec::new();
    let bytes = array_body.as_bytes();
    let mut i = 0;
    let mut depth = 0i32;
    let mut in_str = false;
    let mut obj_start = None;

    while i < bytes.len() {
        let b = bytes[i];
        if in_str {
            if b == b'\\' {
                i += 2;
                continue;
            }
            if b == b'"' {
                in_str = false;
            }
        } else {
            match b {
                b'"' => in_str = true,
                b'{' => {
                    if depth == 0 {
                        obj_start = Some(i);
                    }
                    depth += 1;
                }
                b'}' => {
                    depth -= 1;
                    if depth == 0 {
                        if let Some(st) = obj_start.take() {
                            objs.push(&array_body[st..=i]);
                        }
                    }
                }
                _ => {}
            }
        }
        i += 1;
    }
    objs
}

fn extract_assets_array(json: &str) -> Option<&str> {
    let idx = json.find("\"assets\"")?;
    let rest = &json[idx + 8..];
    let lb = rest.find('[')?;
    let bytes = rest.as_bytes();
    let mut i = lb;
    let mut depth = 0i32;
    let mut in_str = false;

    while i < bytes.len() {
        let b = bytes[i];
        if in_str {
            if b == b'\\' {
                i += 2;
                continue;
            }
            if b == b'"' {
                in_str = false;
            }
        } else {
            match b {
                b'"' => in_str = true,
                b'[' => depth += 1,
                b']' => {
                    depth -= 1;
                    if depth == 0 {
                        return Some(&rest[lb + 1..i]);
                    }
                }
                _ => {}
            }
        }
        i += 1;
    }
    None
}

pub fn fetch_latest_release() -> Result<LatestRelease, String> {
    let json = fetch_url_text(GITHUB_LATEST_API)?;
    let tag = find_json_string_field(&json, "tag_name")
        .ok_or_else(|| "GitHub response missing tag_name".to_string())?;
    let html_url = find_json_string_field(&json, "html_url")
        .unwrap_or_else(|| GITHUB_RELEASES_URL.to_string());

    let mut deb: Option<ReleaseAsset> = None;
    let mut run: Option<ReleaseAsset> = None;

    if let Some(arr) = extract_assets_array(&json) {
        for obj in split_top_level_objects(arr) {
            let Some(name) = find_json_string_field(obj, "name") else {
                continue;
            };
            let Some(url) = find_json_string_field(obj, "browser_download_url") else {
                continue;
            };
            if !url.starts_with(ALLOWED_URL_PREFIX_1) && !url.starts_with(ALLOWED_URL_PREFIX_2) {
                continue;
            }
            let sha256 = find_json_string_field(obj, "digest")
                .and_then(|d| d.strip_prefix("sha256:").map(|h| h.to_ascii_lowercase()))
                .filter(|h| h.len() == 64 && h.bytes().all(|c| c.is_ascii_hexdigit()));

            let asset = ReleaseAsset { name, url, sha256 };
            if asset.name.ends_with(".deb") && asset.name.contains("mz0380") {
                deb = Some(asset);
            } else if asset.name.ends_with(".run") && asset.name.contains("mz0380") {
                run = Some(asset);
            }
        }
    }

    Ok(LatestRelease {
        tag,
        html_url,
        deb,
        run,
    })
}

fn download_file(url: &str, dest: &Path) -> Result<(), String> {
    if let Ok(status) = Command::new("curl")
        .args([
            "-fSL",
            "--max-time",
            "120",
            "-H",
            "User-Agent: hd60-studio",
            "-o",
        ])
        .arg(dest)
        .arg(url)
        .stdin(Stdio::null())
        .stdout(Stdio::null())
        .stderr(Stdio::null())
        .status()
    {
        if status.success() {
            return Ok(());
        }
        return Err(format!("download failed (curl exit {:?})", status.code()));
    }

    let status = Command::new("wget")
        .args(["-q", "--timeout=120", "-O"])
        .arg(dest)
        .arg(url)
        .stdin(Stdio::null())
        .stdout(Stdio::null())
        .stderr(Stdio::null())
        .status()
        .map_err(|e| format!("download failed ({e})"))?;
    if status.success() {
        Ok(())
    } else {
        Err(format!("download failed (wget exit {:?})", status.code()))
    }
}

fn verify_sha256(path: &Path, expected: &str) -> Result<(), String> {
    let out = Command::new("sha256sum")
        .arg(path)
        .stdin(Stdio::null())
        .stderr(Stdio::null())
        .output()
        .map_err(|e| format!("sha256sum failed: {e}"))?;
    if !out.status.success() {
        return Err("sha256sum exited with error".into());
    }
    let got = String::from_utf8_lossy(&out.stdout)
        .split_whitespace()
        .next()
        .unwrap_or("")
        .to_ascii_lowercase();
    if got != expected.to_ascii_lowercase() {
        return Err(format!(
            "SHA-256 mismatch! expected {expected}, got {got}"
        ));
    }
    Ok(())
}

fn has_command(name: &str) -> bool {
    Command::new("sh")
        .args(["-c", &format!("command -v {name} >/dev/null 2>&1")])
        .stdin(Stdio::null())
        .stdout(Stdio::null())
        .stderr(Stdio::null())
        .status()
        .map(|s| s.success())
        .unwrap_or(false)
}

fn find_mok_key_hint() -> String {
    for p in [
        "/var/lib/shim-signed/mok/MOK.der",
        "/var/lib/dkms/mok.pub",
        "/etc/dkms/mok.pub",
    ] {
        if Path::new(p).exists() {
            return format!("sudo mokutil --import {p}");
        }
    }
    "sudo mokutil --import /var/lib/dkms/mok.pub".to_string()
}

pub fn spawn_update_check(state: Arc<Mutex<UpdateCheckState>>, ctx: eframe::egui::Context) {
    if let Ok(mut s) = state.lock() {
        if s.checking {
            return;
        }
        s.checking = true;
        s.error = None;
    }
    ctx.request_repaint();

    thread::spawn(move || {
        let res = fetch_latest_release();
        if let Ok(mut s) = state.lock() {
            s.checking = false;
            s.checked_once = true;
            match res {
                Ok(rel) => {
                    s.release = Some(rel);
                    s.error = None;
                }
                Err(e) => {
                    s.error = Some(e);
                }
            }
        }
        ctx.request_repaint();
    });
}

pub fn spawn_driver_install(
    release: Option<LatestRelease>,
    has_deb_installer: bool,
    job: Arc<Mutex<InstallJobState>>,
    ctx: eframe::egui::Context,
) {
    if let Ok(mut j) = job.lock() {
        if j.running {
            return;
        }
        *j = InstallJobState {
            running: true,
            finished: false,
            success: false,
            needs_mok_enroll: false,
            mok_command: None,
            needs_preview_restart: false,
            status_line: "Preparing driver install...".into(),
            log_lines: vec!["Starting Elgato HD60 Pro (mz0380) driver installer...".into()],
        };
    }
    ctx.request_repaint();

    thread::spawn(move || {
        let log = |msg: &str| {
            if let Ok(mut j) = job.lock() {
                j.push_log(msg.to_string());
            }
            ctx.request_repaint();
        };
        let set_status = |msg: &str| {
            if let Ok(mut j) = job.lock() {
                j.status_line = msg.to_string();
            }
            ctx.request_repaint();
        };
        let fail = |msg: String| {
            if let Ok(mut j) = job.lock() {
                j.push_log(format!("ERROR: {msg}"));
                j.status_line = msg;
                j.running = false;
                j.finished = true;
                j.success = false;
            }
            ctx.request_repaint();
        };

        let rel = match release {
            Some(r) => r,
            None => {
                set_status("Checking latest release on GitHub...");
                match fetch_latest_release() {
                    Ok(r) => r,
                    Err(e) => {
                        fail(format!("Could not fetch release from GitHub: {e}"));
                        return;
                    }
                }
            }
        };

        let (asset, is_deb) = if has_deb_installer {
            if let Some(deb) = rel.deb.clone() {
                (deb, true)
            } else if let Some(run) = rel.run.clone() {
                (run, false)
            } else {
                fail(format!("Release {} has no installer assets.", rel.tag));
                return;
            }
        } else if let Some(run) = rel.run.clone() {
            (run, false)
        } else if let Some(deb) = rel.deb.clone() {
            (deb, true)
        } else {
            fail(format!("Release {} has no installer assets.", rel.tag));
            return;
        };

        let tmp_dir = PathBuf::from(format!("/tmp/hd60-driver-install-{}", std::process::id()));
        let _ = fs::remove_dir_all(&tmp_dir);
        if let Err(e) = fs::create_dir_all(&tmp_dir) {
            fail(format!("Cannot create temp directory: {e}"));
            return;
        }
        let pkg_path = tmp_dir.join(&asset.name);

        set_status(&format!("Downloading {} ({})...", asset.name, rel.tag));
        log(&format!("Downloading {}", asset.url));
        if let Err(e) = download_file(&asset.url, &pkg_path) {
            let _ = fs::remove_dir_all(&tmp_dir);
            fail(e);
            return;
        }

        if let Some(expected_hash) = &asset.sha256 {
            set_status("Verifying SHA-256 checksum...");
            if let Err(e) = verify_sha256(&pkg_path, expected_hash) {
                let _ = fs::remove_dir_all(&tmp_dir);
                fail(e);
                return;
            }
            log(&format!("SHA-256 verified ({}...).", &expected_hash[..12]));
        }

        if !has_command("pkexec") {
            let cmd = if is_deb {
                format!("sudo apt install -y \"{}\"", pkg_path.display())
            } else {
                format!("sudo bash \"{}\"", pkg_path.display())
            };
            log("pkexec is not available on this desktop session.");
            log(&format!("Run this in a terminal to complete install: {cmd}"));
            fail(format!("Run in terminal: {cmd}"));
            return;
        }

        set_status("Waiting for administrator password (pkexec)...");
        log("Requesting administrator permission via pkexec...");

        let mut cmd = Command::new("pkexec");
        if is_deb {
            cmd.args([
                "sh",
                "-c",
                "DEBIAN_FRONTEND=noninteractive apt-get install -y --reinstall \"$1\" 2>&1",
                "_",
            ])
            .arg(&pkg_path);
        } else {
            cmd.args(["sh", "-c", "bash \"$1\" 2>&1", "_"])
                .arg(&pkg_path);
        }

        let mut child = match cmd
            .stdin(Stdio::null())
            .stdout(Stdio::piped())
            .stderr(Stdio::null())
            .spawn()
        {
            Ok(c) => c,
            Err(e) => {
                let _ = fs::remove_dir_all(&tmp_dir);
                fail(format!("Could not launch pkexec: {e}"));
                return;
            }
        };

        set_status(&format!("Installing mz0380 {} (building DKMS module)...", rel.tag));
        let mut saw_mok_notice = false;
        let mut extracted_mok_cmd: Option<String> = None;

        if let Some(stdout) = child.stdout.take() {
            let reader = BufReader::new(stdout);
            for line in reader.lines().map_while(Result::ok) {
                let trimmed = line.trim();
                if trimmed.contains("Key was rejected by service")
                    || trimmed.contains("mokutil --import")
                    || trimmed.contains("Secure Boot blocked")
                {
                    saw_mok_notice = true;
                }
                if let Some(idx) = trimmed.find("sudo mokutil --import ") {
                    extracted_mok_cmd = Some(trimmed[idx..].trim().to_string());
                }
                if !trimmed.is_empty() {
                    log(trimmed);
                }
            }
        }

        let exit_ok = child.wait().map(|s| s.success()).unwrap_or(false);
        let _ = fs::remove_dir_all(&tmp_dir);

        let after = detect_installed_driver();
        if exit_ok && after.loaded {
            if let Ok(mut j) = job.lock() {
                j.push_log(format!(
                    "Driver {} installed and loaded successfully!",
                    after
                        .installed_version
                        .as_deref()
                        .unwrap_or(&rel.tag)
                ));
                j.status_line = format!("Driver {} installed & active!", rel.tag);
                j.running = false;
                j.finished = true;
                j.success = true;
                j.needs_preview_restart = true;
            }
        } else if exit_ok && (saw_mok_notice || after.installed_version.is_some()) {
            let mok_cmd = extracted_mok_cmd.unwrap_or_else(find_mok_key_hint);
            if let Ok(mut j) = job.lock() {
                j.status_line =
                    "Driver built! Secure Boot requires a one-time MOK key enrollment + reboot."
                        .into();
                j.needs_mok_enroll = true;
                j.mok_command = Some(mok_cmd);
                j.running = false;
                j.finished = true;
                j.success = true;
            }
        } else {
            fail("Installation was cancelled or failed (see log above).".into());
        }
        ctx.request_repaint();
    });
}
